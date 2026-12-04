/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "config.h"
#include "rt_compositor.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* Only the producer touches layer references. A snapshot moves intact from
 * producer to mailbox to consumer and back. Three slots cover a writer, a
 * pending publication, and an active reader without unbounded retirement. */
struct RtCompositor
{
  TileVkContext context;
  TileExecState executor;
  pthread_t thread;
  sem_t started;
  int wake[2];
  ImmutableSceneSnapshot slots[3];
  _Atomic (ImmutableSceneSnapshot *) pending;
  TileRecycleRing recycled;
  atomic_bool stop;
  atomic_int result;
  atomic_uint_fast64_t heartbeats;
  atomic_uint_fast64_t last_sequence;
  atomic_uint_fast64_t consumed;
  atomic_uint_fast64_t binned_tiles;
  atomic_uint_fast64_t layers_processed;
  atomic_uint_fast64_t mode_switches;
  atomic_uint_fast64_t ewma_comp_us;
  atomic_int exec_mode;

  /* Lock-free Late Latching input delta for active dragged surface. */
  atomic_uint_fast64_t latch_surface_id;
  atomic_uint_fast32_t latch_dx_bits;
  atomic_uint_fast32_t latch_dy_bits;

  /* Lock-free GPU timing mailbox for hysteresis (ROP <-> Async Compute). */
  atomic_uint_fast64_t timing_gfx_wait_us;
  atomic_uint_fast64_t timing_budget_us;
  atomic_bool timing_missed_vblank;
  atomic_bool timing_dirty;

  uint64_t tid;
  atomic_bool measure_heartbeat;
};

static uint32_t
float_to_bits (float v)
{
  uint32_t bits;
  memcpy (&bits, &v, sizeof (bits));
  return bits;
}

static float
bits_to_float (uint32_t bits)
{
  float v;
  memcpy (&v, &bits, sizeof (v));
  return v;
}

static uint64_t
monotonic_us (void)
{
  struct timespec ts;
  clock_gettime (CLOCK_MONOTONIC, &ts);
  return (uint64_t) ts.tv_sec * 1000000ull + (uint64_t) ts.tv_nsec / 1000ull;
}

static void
release_buffer (TileBufferRef *buffer)
{
  if (buffer && atomic_fetch_sub (&buffer->ref_count, 1) == 1)
    {
      if (buffer->main_thread_destroy_cb)
        buffer->main_thread_destroy_cb (buffer->owner_userdata);
      free (buffer);
    }
}

static void
release_layers (ImmutableSceneSnapshot *snapshot)
{
  for (uint32_t i = 0; i < snapshot->layer_count; i++)
    release_buffer (snapshot->layers[i].buf_ref);
  snapshot->layer_count = 0;
  snapshot->damage_rect_count = 0;
}

static void
drain_recycled (TileRecycleRing *ring)
{
  uint32_t tail = atomic_load (&ring->tail);
  uint32_t head = atomic_load_explicit (&ring->head, memory_order_acquire);

  while (tail != head)
    {
      release_buffer (ring->slots[tail % TILE_RECYCLE_RING_CAP]);
      tail++;
    }
  atomic_store_explicit (&ring->tail, tail, memory_order_release);
}

static void
retire_snapshot (TileRecycleRing *ring, ImmutableSceneSnapshot *snapshot)
{
  uint32_t head = atomic_load (&ring->head);
  uint32_t tail = atomic_load_explicit (&ring->tail, memory_order_acquire);

  /* If the main thread is stalled, return a full slot with its refs intact
   * instead of blocking or dropping a destructor when the ring is full. */
  if (snapshot->layer_count <= TILE_RECYCLE_RING_CAP - (head - tail))
    {
      for (uint32_t i = 0; i < snapshot->layer_count; i++)
        ring->slots[head++ % TILE_RECYCLE_RING_CAP] = snapshot->layers[i].buf_ref;
      atomic_store_explicit (&ring->head, head, memory_order_release);
      snapshot->layer_count = 0;
    }
  atomic_store (&snapshot->ref_count, 0);
}

static void
wake_worker (RtCompositor *rt)
{
  char byte = 1;
  ssize_t written;

  do
    written = write (rt->wake[1], &byte, 1);
  while (written < 0 && errno == EINTR);
  /* EAGAIN means an unread notification already exists. */
}

static void *
run (void *data)
{
  RtCompositor *rt = data;
  struct pollfd fd = { .fd = rt->wake[0], .events = POLLIN };
  struct sched_param param = { .sched_priority = sched_get_priority_min (SCHED_FIFO) };
  VkResult result = tile_vk_context_submit_probe (&rt->context);

  rt->tid = gettid ();
  pthread_setname_np (pthread_self (), "mutter-tile-rt");
  if (pthread_setschedparam (pthread_self (), SCHED_FIFO, &param) != 0)
    {
      struct sched_param normal = { 0 };
      sched_setscheduler (0, SCHED_OTHER | SCHED_RESET_ON_FORK, &normal);
    }
  if (result == VK_SUCCESS)
    result = vkWaitForFences (rt->context.vk.device, 1, &rt->context.startup_fence,
                              VK_TRUE, UINT64_MAX);
  atomic_store (&rt->result, result);
  sem_post (&rt->started); /* Return queue ownership and the completed probe result. */
  if (result != VK_SUCCESS)
    return NULL;
  while (!atomic_load (&rt->stop))
    {
      int ready = poll (&fd, 1, rt->measure_heartbeat ? 5 : -1);
      ImmutableSceneSnapshot *snapshot;

      if (ready < 0)
        {
          if (errno == EINTR)
            continue;
          atomic_store (&rt->result, VK_ERROR_INITIALIZATION_FAILED);
          break;
        }
      if (fd.revents & POLLIN)
        {
          char bytes[64];
          ssize_t n = read (fd.fd, bytes, sizeof bytes);
          if (n < 0 && errno != EINTR && errno != EAGAIN)
            {
              atomic_store (&rt->result, VK_ERROR_INITIALIZATION_FAILED);
              break;
            }
        }
      if (atomic_exchange (&rt->timing_dirty, false))
        {
          uint64_t wait_us = atomic_load (&rt->timing_gfx_wait_us);
          uint64_t budget_us = atomic_load (&rt->timing_budget_us);
          bool missed = atomic_load (&rt->timing_missed_vblank);
          tile_exec_update_timing (&rt->executor, wait_us, budget_us, missed);
          atomic_store (&rt->exec_mode, (int) rt->executor.mode);
          atomic_store (&rt->mode_switches, rt->executor.mode_switches);
          atomic_store (&rt->ewma_comp_us, (uint64_t) rt->executor.ewma_comp_us);
        }
      snapshot = atomic_exchange (&rt->pending, NULL);
      if (snapshot)
        {
          uint64_t t0 = monotonic_us ();
          uint64_t sid = atomic_load (&rt->latch_surface_id);
          if (sid != 0)
            {
              float dx = bits_to_float (atomic_load (&rt->latch_dx_bits));
              float dy = bits_to_float (atomic_load (&rt->latch_dy_bits));
              tile_exec_apply_late_latch (snapshot, sid, dx, dy);
            }
          if (snapshot->layer_count > 0 && snapshot->damage_rect_count > 0)
            {
              TileDrawList list;
              if (tile_exec_bin_snapshot (&rt->executor, snapshot, &list))
                {
                  atomic_store (&rt->binned_tiles, rt->executor.total_binned_tiles);
                  atomic_store (&rt->layers_processed, rt->executor.total_layers_processed);
                  tile_draw_list_clear (&list);
                }
            }
          uint64_t dt_us = monotonic_us () - t0;
          if (!atomic_load (&rt->timing_dirty))
            {
              tile_exec_update_timing (&rt->executor, dt_us, 0, false);
              atomic_store (&rt->ewma_comp_us, (uint64_t) rt->executor.ewma_comp_us);
            }
          atomic_store (&rt->last_sequence, snapshot->sequence_id);
          atomic_fetch_add (&rt->consumed, 1);
          retire_snapshot (&rt->recycled, snapshot);
        }
      atomic_fetch_add (&rt->heartbeats, 1);
    }
  return NULL;
}

VkResult
rt_compositor_new (const TileVkDevice *vk, bool has_dedicated_async_compute,
                   bool measure_heartbeat, RtCompositor **out)
{
  RtCompositor *rt = calloc (1, sizeof *rt);
  VkResult result;

  *out = NULL;
  if (!rt)
    return VK_ERROR_OUT_OF_HOST_MEMORY;
  rt->measure_heartbeat = measure_heartbeat;
  tile_exec_init (&rt->executor, has_dedicated_async_compute);
  for (size_t i = 0; i < 3; i++)
    atomic_init (&rt->slots[i].ref_count, 0);
  result = tile_vk_context_init (&rt->context, vk);
  if (result != VK_SUCCESS)
    goto fail_context;
  result = VK_ERROR_INITIALIZATION_FAILED;
  if (pipe2 (rt->wake, O_NONBLOCK | O_CLOEXEC) < 0)
    goto fail_context;
  if (sem_init (&rt->started, 0, 0) != 0)
    goto fail_pipe;
  if (pthread_create (&rt->thread, NULL, run, rt) != 0)
    goto fail_semaphore;
  while (sem_wait (&rt->started) < 0 && errno == EINTR)
    ;
  result = atomic_load (&rt->result);
  if (result != VK_SUCCESS)
    {
      pthread_join (rt->thread, NULL);
      goto fail_semaphore;
    }
  *out = rt;
  return VK_SUCCESS;

fail_semaphore:
  sem_destroy (&rt->started);
fail_pipe:
  close (rt->wake[0]);
  close (rt->wake[1]);
fail_context:
  tile_vk_context_clear (&rt->context);
  free (rt);
  return result;
}

ImmutableSceneSnapshot *
rt_compositor_begin (RtCompositor *rt)
{
  drain_recycled (&rt->recycled);
  for (size_t i = 0; i < 3; i++)
    {
      ImmutableSceneSnapshot *snapshot = &rt->slots[i];
      uint32_t available = 0;

      if (atomic_compare_exchange_strong (&snapshot->ref_count, &available, 1))
        {
          release_layers (snapshot);
          return snapshot;
        }
    }
  return NULL;
}

void
rt_compositor_publish (RtCompositor *rt, ImmutableSceneSnapshot *snapshot)
{
  ImmutableSceneSnapshot *unused = atomic_exchange (&rt->pending, snapshot);

  if (unused)
    atomic_store (&unused->ref_count, 0);
  wake_worker (rt);
}

void
rt_compositor_set_late_latch (RtCompositor *rt, uint64_t surface_id,
                              float dx, float dy)
{
  atomic_store (&rt->latch_dx_bits, float_to_bits (dx));
  atomic_store (&rt->latch_dy_bits, float_to_bits (dy));
  atomic_store (&rt->latch_surface_id, surface_id);
}

void
rt_compositor_report_gpu_timing (RtCompositor *rt, uint64_t gfx_wait_us,
                                 uint64_t budget_us, bool missed_vblank)
{
  atomic_store (&rt->timing_gfx_wait_us, gfx_wait_us);
  atomic_store (&rt->timing_budget_us, budget_us);
  atomic_store (&rt->timing_missed_vblank, missed_vblank);
  atomic_store (&rt->timing_dirty, true);
}

uint64_t
rt_compositor_get_tid (RtCompositor *rt)
{
  return rt->tid;
}

void
rt_compositor_end_measurement (RtCompositor *rt)
{
  atomic_store (&rt->measure_heartbeat, false);
  wake_worker (rt);
}

VkResult
rt_compositor_get_result (RtCompositor *rt)
{
  return atomic_load (&rt->result);
}

RtCompositorStats
rt_compositor_get_stats (RtCompositor *rt)
{
  int policy = sched_getscheduler (rt->tid);
  return (RtCompositorStats) {
    .heartbeats = atomic_load (&rt->heartbeats),
    .last_sequence = atomic_load (&rt->last_sequence),
    .consumed = atomic_load (&rt->consumed),
    .binned_tiles = atomic_load (&rt->binned_tiles),
    .layers_processed = atomic_load (&rt->layers_processed),
    .mode_switches = atomic_load (&rt->mode_switches),
    .ewma_comp_us = atomic_load (&rt->ewma_comp_us),
    .exec_mode = (TileExecMode) atomic_load (&rt->exec_mode),
    .realtime = policy >= 0 && ((policy & ~SCHED_RESET_ON_FORK) == SCHED_FIFO ||
                                (policy & ~SCHED_RESET_ON_FORK) == SCHED_RR),
    .result = atomic_load (&rt->result),
  };
}

void
rt_compositor_free (RtCompositor *rt)
{
  atomic_store (&rt->stop, true);
  wake_worker (rt);
  pthread_join (rt->thread, NULL);
  drain_recycled (&rt->recycled);
  for (size_t i = 0; i < 3; i++)
    release_layers (&rt->slots[i]);
  sem_destroy (&rt->started);
  close (rt->wake[0]);
  close (rt->wake[1]);
  tile_vk_context_clear (&rt->context);
  free (rt);
}

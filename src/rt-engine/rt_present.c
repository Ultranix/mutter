/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "config.h"
#include "rt_present.h"

#include <errno.h>
#include <stdatomic.h>
#include <string.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

/* Global lock-free counter of active KMS-thread atomic commits.
 * When non-zero, mutter-tile-rt yields to avoid -EBUSY contention on the CRTC. */
static _Atomic uint32_t g_kms_commits_in_flight = 0;

void
rt_present_kms_commit_begin (void)
{
  atomic_fetch_add_explicit (&g_kms_commits_in_flight, 1, memory_order_acq_rel);
}

void
rt_present_kms_commit_end (void)
{
  atomic_fetch_sub_explicit (&g_kms_commits_in_flight, 1, memory_order_acq_rel);
}

bool
rt_present_is_kms_busy (void)
{
  return atomic_load_explicit (&g_kms_commits_in_flight, memory_order_acquire) != 0;
}

static uint32_t
find_plane_prop_id (int drm_fd, uint32_t plane_id, const char *name)
{
  drmModeObjectProperties *props =
    drmModeObjectGetProperties (drm_fd, plane_id, DRM_MODE_OBJECT_PLANE);
  uint32_t found = 0;

  if (!props)
    return 0;

  for (uint32_t i = 0; i < props->count_props; i++)
    {
      drmModePropertyRes *prop = drmModeGetProperty (drm_fd, props->props[i]);
      if (!prop)
        continue;
      if (strcmp (prop->name, name) == 0)
        {
          found = prop->prop_id;
          drmModeFreeProperty (prop);
          break;
        }
      drmModeFreeProperty (prop);
    }

  drmModeFreeObjectProperties (props);
  return found;
}

bool
rt_present_init_plane_target (RtKmsPlaneTarget *target,
                              int               drm_fd,
                              uint32_t          crtc_id,
                              uint32_t          plane_id)
{
  if (!target || drm_fd < 0 || crtc_id == 0 || plane_id == 0)
    return false;

  memset (target, 0, sizeof (*target));
  target->drm_fd = drm_fd;
  target->crtc_id = crtc_id;
  target->plane_id = plane_id;
  target->prop_fb_id = find_plane_prop_id (drm_fd, plane_id, "FB_ID");
  target->prop_crtc_id = find_plane_prop_id (drm_fd, plane_id, "CRTC_ID");
  target->prop_in_fence_fd = find_plane_prop_id (drm_fd, plane_id, "IN_FENCE_FD");
  target->prop_src_x = find_plane_prop_id (drm_fd, plane_id, "SRC_X");
  target->prop_src_y = find_plane_prop_id (drm_fd, plane_id, "SRC_Y");
  target->prop_src_w = find_plane_prop_id (drm_fd, plane_id, "SRC_W");
  target->prop_src_h = find_plane_prop_id (drm_fd, plane_id, "SRC_H");
  target->prop_crtc_x = find_plane_prop_id (drm_fd, plane_id, "CRTC_X");
  target->prop_crtc_y = find_plane_prop_id (drm_fd, plane_id, "CRTC_Y");
  target->prop_crtc_w = find_plane_prop_id (drm_fd, plane_id, "CRTC_W");
  target->prop_crtc_h = find_plane_prop_id (drm_fd, plane_id, "CRTC_H");

  target->valid = target->prop_fb_id != 0 && target->prop_crtc_id != 0 &&
                  target->prop_src_w != 0 && target->prop_src_h != 0 &&
                  target->prop_crtc_w != 0 && target->prop_crtc_h != 0;
  return target->valid;
}

bool
rt_present_pool_add_plane (RtKmsPlanePool *pool,
                           int             drm_fd,
                           uint32_t        crtc_id,
                           uint32_t        plane_id)
{
  if (!pool || pool->count >= RT_MAX_OVERLAY_PLANES)
    return false;
  for (uint32_t i = 0; i < pool->count; i++)
    if (pool->planes[i].plane_id == plane_id)
      return true;
  if (!rt_present_init_plane_target (&pool->planes[pool->count], drm_fd, crtc_id, plane_id))
    return false;
  pool->count++;
  return true;
}

bool
rt_present_direct_flip (RtKmsPlaneTarget *target,
                        uint32_t          fb_id,
                        int               in_fence_fd,
                        uint32_t          src_w,
                        uint32_t          src_h,
                        int32_t           dst_x,
                        int32_t           dst_y,
                        uint32_t          dst_w,
                        uint32_t          dst_h)
{
  if (!target || !target->valid || target->drm_fd < 0 || fb_id == 0 ||
      src_w == 0 || src_h == 0 || dst_w == 0 || dst_h == 0 ||
      rt_present_is_kms_busy ())
    {
      if (in_fence_fd >= 0)
        close (in_fence_fd);
      return false;
    }

  drmModeAtomicReq *req = drmModeAtomicAlloc ();
  if (!req)
    {
      if (in_fence_fd >= 0)
        close (in_fence_fd);
      return false;
    }

  uint32_t plane = target->plane_id;
  int err = 0;
  err |= drmModeAtomicAddProperty (req, plane, target->prop_fb_id, fb_id) < 0;
  err |= drmModeAtomicAddProperty (req, plane, target->prop_crtc_id, target->crtc_id) < 0;
  err |= drmModeAtomicAddProperty (req, plane, target->prop_src_x, 0) < 0;
  err |= drmModeAtomicAddProperty (req, plane, target->prop_src_y, 0) < 0;
  err |= drmModeAtomicAddProperty (req, plane, target->prop_src_w, (uint64_t) src_w << 16) < 0;
  err |= drmModeAtomicAddProperty (req, plane, target->prop_src_h, (uint64_t) src_h << 16) < 0;
  err |= drmModeAtomicAddProperty (req, plane, target->prop_crtc_x, (uint64_t) (int64_t) dst_x) < 0;
  err |= drmModeAtomicAddProperty (req, plane, target->prop_crtc_y, (uint64_t) (int64_t) dst_y) < 0;
  err |= drmModeAtomicAddProperty (req, plane, target->prop_crtc_w, dst_w) < 0;
  err |= drmModeAtomicAddProperty (req, plane, target->prop_crtc_h, dst_h) < 0;
  if (in_fence_fd >= 0 && target->prop_in_fence_fd != 0)
    err |= drmModeAtomicAddProperty (req, plane, target->prop_in_fence_fd,
                                     (uint64_t) (int64_t) in_fence_fd) < 0;

  bool ok = false;
  if (!err)
    {
      bool geom_changed = !target->tested_ok ||
                          target->tested_src_w != src_w ||
                          target->tested_src_h != src_h ||
                          target->tested_dst_x != dst_x ||
                          target->tested_dst_y != dst_y ||
                          target->tested_dst_w != dst_w ||
                          target->tested_dst_h != dst_h;
      bool can_commit = true;
      if (geom_changed)
        {
          if (drmModeAtomicCommit (target->drm_fd, req, DRM_MODE_ATOMIC_TEST_ONLY, NULL) == 0)
            {
              target->tested_src_w = src_w;
              target->tested_src_h = src_h;
              target->tested_dst_x = dst_x;
              target->tested_dst_y = dst_y;
              target->tested_dst_w = dst_w;
              target->tested_dst_h = dst_h;
              target->tested_ok = true;
            }
          else
            {
              target->tested_ok = false;
              can_commit = false;
            }
        }
      if (can_commit && !rt_present_is_kms_busy ())
        {
          int ret = drmModeAtomicCommit (target->drm_fd, req, DRM_MODE_ATOMIC_NONBLOCK, NULL);
          ok = (ret == 0);
        }
    }

  drmModeAtomicFree (req);
  if (in_fence_fd >= 0)
    close (in_fence_fd);
  return ok;
}

bool
rt_present_pool_direct_flip (RtKmsPlanePool *pool,
                             uint32_t        slot_idx,
                             uint32_t        fb_id,
                             int             in_fence_fd,
                             uint32_t        src_w,
                             uint32_t        src_h,
                             int32_t         dst_x,
                             int32_t         dst_y,
                             uint32_t        dst_w,
                             uint32_t        dst_h)
{
  if (!pool || pool->count == 0)
    {
      if (in_fence_fd >= 0)
        close (in_fence_fd);
      return false;
    }
  return rt_present_direct_flip (&pool->planes[slot_idx % pool->count],
                                 fb_id, in_fence_fd,
                                 src_w, src_h, dst_x, dst_y, dst_w, dst_h);
}

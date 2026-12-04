/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "config.h"
#include "rt_present.h"

#include <string.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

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
rt_present_direct_flip (const RtKmsPlaneTarget *target,
                        uint32_t                fb_id,
                        int                     in_fence_fd,
                        uint32_t                src_w,
                        uint32_t                src_h,
                        int32_t                 dst_x,
                        int32_t                 dst_y,
                        uint32_t                dst_w,
                        uint32_t                dst_h)
{
  if (!target || !target->valid || target->drm_fd < 0 || fb_id == 0 ||
      src_w == 0 || src_h == 0 || dst_w == 0 || dst_h == 0)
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
    ok = drmModeAtomicCommit (target->drm_fd, req, DRM_MODE_ATOMIC_NONBLOCK, NULL) == 0;

  drmModeAtomicFree (req);
  if (in_fence_fd >= 0)
    close (in_fence_fd);
  return ok;
}

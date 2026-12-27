/*
 * Copyright (c) 2026 Luca Machiedo
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

#include "cursor.h"
#include "drm_types.h"
#include "fb.h"
#include "kms.h"
#include "libliftoff.h"
#include "src/core/profiling.h"

#include <errno.h>
#include <inttypes.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <xf86drmMode.h>

#include "atomic.h"

#define _SUBSYS_NAME "DRM"

static bool _atomic_add_cached_planes(struct vt_drm_backend_state_t *drm,
                                      struct vt_drm_kms_commit_t    *commit,
                                      drmModeAtomicReq              *req);

static bool _atomic_add_cached_planes(struct vt_drm_backend_state_t *drm,
                                      struct vt_drm_kms_commit_t    *commit,
                                      drmModeAtomicReq              *req) {
  struct vt_drm_output_state_t *output = commit->output;

  if (drmModeAtomicMerge(req, output->layer_plan_req) < 0)
    return false;

  bool                         have_composition = false;
  struct vt_drm_layer_state_t *layer;

  wl_array_for_each(layer, &commit->layers) {
    if (layer->role == VT_DRM_LAYER_COMPOSITED)
      continue;

    if (layer->role == VT_DRM_LAYER_COMPOSITED_SCENE) {
      if (have_composition ||
          memcmp(&layer->fb.layout, &output->layer_plan_composition_layout,
                 sizeof(layer->fb.layout)) != 0)
        return false;

      have_composition = true;
    }

    struct liftoff_layer *liftoff_layer =
        layer->role == VT_DRM_LAYER_COMPOSITED_SCENE
            ? output->liftoff_composition_layer
            : layer->liftoff_layer;
    struct liftoff_plane *allocation = liftoff_layer_get_plane(liftoff_layer);

    if (!allocation)
      return false;

    uint32_t               plane_id = liftoff_plane_get_id(allocation);
    struct vt_drm_plane_t *plane;
    bool                   found = false;

    wl_array_for_each(plane, &drm->planes) {
      if (plane->id != plane_id)
        continue;

      /* libdrm keeps the last value when we replace a cached property. */
      if (layer->acquire_fence_fd >= 0 &&
          !plane->props[VT_DRM_PLANE_IN_FENCE_FD])
        return false;

      if (drmModeAtomicAddProperty(req, plane_id,
                                   plane->props[VT_DRM_PLANE_FB_ID],
                                   layer->fb.id) < 0)
        return false;

      if (layer->position_changed &&
          (drmModeAtomicAddProperty(req, plane_id,
                                    plane->props[VT_DRM_PLANE_CRTC_X],
                                    layer->dst.x) < 0 ||
           drmModeAtomicAddProperty(req, plane_id,
                                    plane->props[VT_DRM_PLANE_CRTC_Y],
                                    layer->dst.y) < 0))
        return false;

      if (plane->props[VT_DRM_PLANE_IN_FENCE_FD] &&
          drmModeAtomicAddProperty(
              req, plane_id, plane->props[VT_DRM_PLANE_IN_FENCE_FD],
              (uint64_t)(int64_t)layer->acquire_fence_fd) < 0)
        return false;

      found = true;
      break;
    }

    if (!found)
      return false;
  }

  return have_composition ==
         (output->layer_plan_composition_layout.num_planes != 0);
}

static bool _atomic_add_prop(struct vt_drm_backend_state_t *drm,
                             drmModeAtomicReq *req, uint32_t obj, uint32_t prop,
                             uint64_t value) {
  VT_PROFILE_SCOPE();

  if (!drm || !req || prop == 0)
    return false;

  if (drmModeAtomicAddProperty(req, obj, prop, value) < 0) {
    VT_ERROR(drm->comp->log,
             "Failed to add atomic property %" PRIu32 " on object %" PRIu32 ".",
             prop, obj);
    return false;
  }

  return true;
}

static bool _atomic_disable(struct vt_drm_backend_state_t *drm,
                            struct vt_drm_output_state_t  *output) {
  VT_PROFILE_SCOPE();

  if (!drm || !output || !output->crtc)
    return false;

  drmModeAtomicReq *req = drmModeAtomicAlloc();

  if (!req)
    return false;

  struct vt_drm_crtc_t *crtc = output->crtc;
  bool                  ok = true;

  struct vt_drm_plane_t *plane;

  wl_array_for_each(plane, &drm->planes) {
    drmModePlane *drm_plane = drmModeGetPlane(drm->drm_fd, plane->id);

    if (!drm_plane)
      continue;

    bool attached = drm_plane->crtc_id == crtc->id;
    drmModeFreePlane(drm_plane);

    if (!attached)
      continue;

    if (!_atomic_add_prop(drm, req, plane->id, plane->props[VT_DRM_PLANE_FB_ID],
                          0) ||
        !_atomic_add_prop(drm, req, plane->id,
                          plane->props[VT_DRM_PLANE_CRTC_ID], 0)) {
      ok = false;
      break;
    }
  }

  if (ok) {
    ok = _atomic_add_prop(drm, req, output->conn_id,
                          output->conn_props[VT_DRM_CONNECTOR_CRTC_ID], 0) &&
         _atomic_add_prop(drm, req, crtc->id, crtc->props[VT_DRM_CRTC_ACTIVE],
                          0) &&
         _atomic_add_prop(drm, req, crtc->id, crtc->props[VT_DRM_CRTC_MODE_ID],
                          0);
  }

  if (ok && drmModeAtomicCommit(drm->drm_fd, req, DRM_MODE_ATOMIC_ALLOW_MODESET,
                                NULL) != 0) {
    VT_WARN(drm->comp->log, "Failed to disable atomic DRM output: %s",
            strerror(errno));
    ok = false;
  }

  drmModeAtomicFree(req);
  return ok;
}

static uint32_t _atomic_commit_flags(const struct vt_drm_kms_commit_t *commit,
                                     bool                              async) {
  VT_PROFILE_SCOPE();
  uint32_t flags = 0;

  if (commit->test_only) {
    flags |= DRM_MODE_ATOMIC_TEST_ONLY;
  } else if (!commit->modeset) {
    flags |= DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT;
  }

  if (commit->modeset)
    flags |= DRM_MODE_ATOMIC_ALLOW_MODESET;

  if (async && !commit->test_only && !commit->modeset && !commit->cursor_only)
    flags |= DRM_MODE_PAGE_FLIP_ASYNC;

  return flags;
}

static bool
_liftoff_set_drm_layer_props(struct vt_drm_backend_state_t     *drm,
                             struct liftoff_layer              *liftoff_layer,
                             const struct vt_drm_layer_state_t *layer,
                             bool composited, bool keep_fence) {
  VT_PROFILE_SCOPE();

  if (!drm || !liftoff_layer || !layer)
    return false;

  if (!composited && (!layer->has_fb || layer->fb.id == 0))
    return false;

  if (layer->src.x < 0 || layer->src.y < 0 || layer->src.width == 0 ||
      layer->src.height == 0 || layer->dst.width == 0 ||
      layer->dst.height == 0) {
    return false;
  }

  if (!composited &&
      liftoff_layer_set_property(liftoff_layer, "FB_ID", layer->fb.id) < 0) {
    return false;
  }

  if (liftoff_layer_set_property(liftoff_layer, "SRC_X",
                                 (uint64_t)(uint32_t)layer->src.x << 16) < 0 ||
      liftoff_layer_set_property(liftoff_layer, "SRC_Y",
                                 (uint64_t)(uint32_t)layer->src.y << 16) < 0 ||
      liftoff_layer_set_property(liftoff_layer, "SRC_W",
                                 (uint64_t)layer->src.width << 16) < 0 ||
      liftoff_layer_set_property(liftoff_layer, "SRC_H",
                                 (uint64_t)layer->src.height << 16) < 0 ||
      liftoff_layer_set_property(liftoff_layer, "CRTC_X",
                                 (uint64_t)(int64_t)layer->dst.x) < 0 ||
      liftoff_layer_set_property(liftoff_layer, "CRTC_Y",
                                 (uint64_t)(int64_t)layer->dst.y) < 0 ||
      liftoff_layer_set_property(liftoff_layer, "CRTC_W", layer->dst.width) <
          0 ||
      liftoff_layer_set_property(liftoff_layer, "CRTC_H", layer->dst.height) <
          0 ||
      liftoff_layer_set_property(liftoff_layer, "zpos", layer->zpos) < 0) {
    return false;
  }

  if (composited) {
    liftoff_layer_set_fb_composited(liftoff_layer);
  } else if (layer->acquire_fence_fd >= 0 || keep_fence) {
    if (liftoff_layer_set_property(liftoff_layer, "IN_FENCE_FD",
                                   (uint64_t)(int64_t)layer->acquire_fence_fd) <
        0) {
      return false;
    }
  } else {
    /* Don't unnecessarily constrain plane selection to planes which
     * advertise IN_FENCE_FD when there is no fence.*/
    liftoff_layer_unset_property(liftoff_layer, "IN_FENCE_FD");
  }

  return true;
}

static bool _atomic_prepare_liftoff(struct vt_drm_backend_state_t *drm,
                                    struct vt_drm_kms_commit_t    *commit,
                                    struct vt_drm_fb_layout_t *composition) {
  VT_PROFILE_SCOPE();

  if (!drm || !commit || !commit->output)
    return false;

  struct vt_drm_output_state_t *output = commit->output;

  if (!output->liftoff_output || !output->liftoff_composition_layer) {
    return false;
  }

  if (output->layer_plan_reused && !drm_refresh_liftoff_layers(commit))
    return false;

  bool have_composition = false;

  struct vt_drm_layer_state_t *layer;

  wl_array_for_each(layer, &commit->layers) {
    struct liftoff_layer *liftoff_layer = NULL;

    switch (layer->role) {
    case VT_DRM_LAYER_DIRECT:
    case VT_DRM_LAYER_COMPOSITED:
      /* client properties and candidate FBs are retained from the test. */
      continue;
    case VT_DRM_LAYER_COMPOSITED_SCENE:
      if (have_composition) {
        VT_ERROR(drm->comp->log, "multiple composition layers in one commit.");
        return false;
      }

      have_composition = true;
      *composition = layer->fb.layout;

      liftoff_layer = output->liftoff_composition_layer;

      break;

    default:
      VT_ERROR(drm->comp->log, "invalid logical layer role.");
      return false;
    }

    if (!_liftoff_set_drm_layer_props(
            drm, liftoff_layer, layer, layer->role == VT_DRM_LAYER_COMPOSITED,
            output->crtc->plane_primary->props[VT_DRM_PLANE_IN_FENCE_FD] !=
                0)) {
      VT_ERROR(drm->comp->log,
               "failed to configure Liftoff layer "
               "role=%d fb=%" PRIu32 ".",
               layer->role, layer->fb.id);
      return false;
    }
  }

  /* liftoff omits the composition layer when there are no layers to blend */
  bool only_composed_frame =
      have_composition && commit->layers.size == sizeof(*layer);
  liftoff_output_set_composition_layer(
      output->liftoff_output,
      only_composed_frame ? NULL : output->liftoff_composition_layer);

  return true;
}

static bool
_atomic_validate_liftoff_allocation(struct vt_drm_backend_state_t *drm,
                                    struct vt_drm_kms_commit_t    *commit) {
  VT_PROFILE_SCOPE();
  struct vt_drm_output_state_t *output = commit->output;

  struct vt_drm_layer_state_t *layer;

  wl_array_for_each(layer, &commit->layers) {
    struct liftoff_layer *liftoff_layer = NULL;

    switch (layer->role) {
    case VT_DRM_LAYER_DIRECT:
      liftoff_layer = layer->liftoff_layer;

      if (!liftoff_layer)
        return false;

      if (liftoff_layer_needs_composition(liftoff_layer)) {
        VT_WARN(drm->comp->log,
                "final Liftoff allocation changed DIRECT "
                "layer surface=%p into a composited layer.",
                (void *)layer->surface);
        return false;
      }

      break;

    case VT_DRM_LAYER_COMPOSITED_SCENE:
      liftoff_layer = output->liftoff_composition_layer;
      break;

    case VT_DRM_LAYER_COMPOSITED:
      /* Cached requests have no plane properties for GPU-only layers. */
      if (commit->used_plane_plan && !layer->has_fb)
        continue;
      liftoff_layer = layer->liftoff_layer;

      if (!liftoff_layer)
        return false;

      if (!liftoff_layer_needs_composition(liftoff_layer)) {
        VT_WARN(drm->comp->log,
                "final Liftoff allocation changed COMPOSITED "
                "layer surface=%p into a direct layer.",
                (void *)layer->surface);
        return false;
      }

      continue;
    default:
      return false;
    }

    struct liftoff_plane *plane = liftoff_layer_get_plane(liftoff_layer);

    if (!plane) {
      VT_WARN(drm->comp->log,
              "final Liftoff allocation left role=%d "
              "fb=%" PRIu32 " without a hardware plane.",
              layer->role, layer->fb.id);
      return false;
    }

    VT_TRACE(drm->comp->log,
             "Liftoff final allocation "
             "role=%d fb=%" PRIu32 " -> plane=%" PRIu32 ".",
             layer->role, layer->fb.id, liftoff_plane_get_id(plane));
  }

  return true;
}

static void
_atomic_trace_liftoff_allocation(struct vt_drm_backend_state_t *drm,
                                 struct vt_drm_kms_commit_t    *commit) {
  VT_PROFILE_SCOPE();

  if (!drm || !drm->comp || !commit || !commit->output)
    return;

  size_t index = 0;

  struct vt_drm_layer_state_t *layer;

  wl_array_for_each(layer, &commit->layers) {
    if (layer->role == VT_DRM_LAYER_COMPOSITED_SCENE)
      continue;

    const char           *status = layer->role == VT_DRM_LAYER_COMPOSITED
                                       ? "composited"
                                       : "direct scanout";
    struct liftoff_layer *liftoff_layer =
        layer->role == VT_DRM_LAYER_COMPOSITED
            ? commit->output->liftoff_composition_layer
            : layer->liftoff_layer;
    struct liftoff_plane *liftoff_plane =
        liftoff_layer ? liftoff_layer_get_plane(liftoff_layer) : NULL;
    const char *plane_name = liftoff_plane ? "unknown plane" : "no plane";

    if (liftoff_plane) {
      uint32_t               plane_id = liftoff_plane_get_id(liftoff_plane);
      struct vt_drm_plane_t *plane;

      wl_array_for_each(plane, &drm->planes) {
        if (plane->id != plane_id)
          continue;

        switch (plane->type) {
        case DRM_PLANE_TYPE_PRIMARY:
          plane_name = "primary plane";
          break;
        case DRM_PLANE_TYPE_OVERLAY:
          plane_name = "overlay plane";
          break;
        case DRM_PLANE_TYPE_CURSOR:
          plane_name = "cursor plane";
          break;
        }
        break;
      }
    }

    if (layer->is_background) {
      VT_TRACE(drm->comp->log, "background: %dx%d, %s (%s)", layer->dst.width,
               layer->dst.height, status, plane_name);
    } else {
      VT_TRACE(drm->comp->log, "layer %zu: %dx%d, %s (%s)", index++,
               layer->dst.width, layer->dst.height, status, plane_name);
    }
  }
}

static bool _atomic_add_cursor(struct vt_drm_backend_state_t *drm,
                               struct vt_drm_kms_commit_t    *commit,
                               drmModeAtomicReq              *req) {
  VT_PROFILE_SCOPE();
  struct vt_drm_output_state_t *output = commit->output;
  struct vt_drm_plane_t        *plane = output->crtc->plane_cursor;

  if (!plane)
    return true;

  if (!commit->cursor_visible || !commit->cursor_image) {
    if (!_atomic_add_prop(drm, req, plane->id, plane->props[VT_DRM_PLANE_FB_ID],
                          0) ||
        !_atomic_add_prop(drm, req, plane->id,
                          plane->props[VT_DRM_PLANE_CRTC_ID], 0))
      return false;

    return true;
  }

  struct vt_drm_cursor_image_t *image = commit->cursor_image;

  if (!_atomic_add_prop(drm, req, plane->id, plane->props[VT_DRM_PLANE_FB_ID],
                        image->fb.id) ||
      !_atomic_add_prop(drm, req, plane->id, plane->props[VT_DRM_PLANE_CRTC_ID],
                        output->crtc->id) ||
      !_atomic_add_prop(drm, req, plane->id, plane->props[VT_DRM_PLANE_CRTC_X],
                        (uint64_t)(int64_t)commit->cursor_x) ||
      !_atomic_add_prop(drm, req, plane->id, plane->props[VT_DRM_PLANE_CRTC_Y],
                        (uint64_t)(int64_t)commit->cursor_y) ||
      !_atomic_add_prop(drm, req, plane->id, plane->props[VT_DRM_PLANE_CRTC_W],
                        image->width) ||
      !_atomic_add_prop(drm, req, plane->id, plane->props[VT_DRM_PLANE_CRTC_H],
                        image->height) ||
      !_atomic_add_prop(drm, req, plane->id, plane->props[VT_DRM_PLANE_SRC_X],
                        0) ||
      !_atomic_add_prop(drm, req, plane->id, plane->props[VT_DRM_PLANE_SRC_Y],
                        0) ||
      !_atomic_add_prop(drm, req, plane->id, plane->props[VT_DRM_PLANE_SRC_W],
                        (uint64_t)image->width << 16) ||
      !_atomic_add_prop(drm, req, plane->id, plane->props[VT_DRM_PLANE_SRC_H],
                        (uint64_t)image->height << 16))
    return false;

  return true;
}

static drmModeAtomicReq *_atomic_build_req(struct vt_drm_backend_state_t *drm,
                                           struct vt_drm_kms_commit_t *commit,
                                           uint32_t flags, uint32_t *mode_blob,
                                           int *out_fence_fd) {
  VT_PROFILE_SCOPE();

  if (!drm || !commit || !commit->output || !commit->output->crtc ||
      !mode_blob || !out_fence_fd) {
    return NULL;
  }

  struct vt_drm_output_state_t *output = commit->output;
  struct vt_drm_crtc_t         *crtc = output->crtc;

  *mode_blob = 0;
  *out_fence_fd = -1;
  commit->used_plane_plan = false;

  drmModeAtomicReq *req = drmModeAtomicAlloc();

  if (!req)
    return NULL;

  if (commit->cursor_only) {
    if (!_atomic_add_prop(drm, req, crtc->id, crtc->props[VT_DRM_CRTC_ACTIVE],
                          commit->active ? 1 : 0) ||
        !_atomic_add_cursor(drm, commit, req)) {
      goto fail;
    }

    return req;
  }

  /* Connector/CRTC properties still are set by vortex,
   * Liftoff only owns hardware plane assignment. */
  if (commit->modeset) {
    if (drmModeCreatePropertyBlob(drm->drm_fd, &output->mode,
                                  sizeof(output->mode), mode_blob) != 0) {
      VT_ERROR(drm->comp->log, "Failed to create DRM mode property blob: %s",
               strerror(errno));
      goto fail;
    }

    if (!_atomic_add_prop(drm, req, output->conn_id,
                          output->conn_props[VT_DRM_CONNECTOR_CRTC_ID],
                          crtc->id) ||
        !_atomic_add_prop(drm, req, crtc->id, crtc->props[VT_DRM_CRTC_MODE_ID],
                          *mode_blob) ||
        !_atomic_add_prop(drm, req, crtc->id, crtc->props[VT_DRM_CRTC_ACTIVE],
                          commit->active ? 1 : 0) ||
        (crtc->props[VT_DRM_CRTC_VRR_ENABLED] &&
         !_atomic_add_prop(drm, req, crtc->id,
                           crtc->props[VT_DRM_CRTC_VRR_ENABLED], 0))) {
      goto fail;
    }
  }

  if (commit->content_type_set &&
      !_atomic_add_prop(drm, req, output->conn_id,
                        output->conn_props[VT_DRM_CONNECTOR_CONTENT_TYPE],
                        commit->content_type))
    goto fail;

  bool cached = !commit->modeset && !commit->content_type_set &&
                output->layer_plan_req &&
                output->tested_layer_plan_generation ==
                    output->base->layer_plan_generation &&
                output->layer_plan_req_flags == flags;

  if (cached) {
    int cursor = drmModeAtomicGetCursor(req);

    if (_atomic_add_cached_planes(drm, commit, req)) {
      commit->used_plane_plan = true;
    } else {
      drmModeAtomicSetCursor(req, cursor);
      commit->plane_plan_rejected = true;
    }
  }

  struct vt_drm_fb_layout_t composition = {0};

  if (!commit->used_plane_plan &&
      !_atomic_prepare_liftoff(drm, commit, &composition))
    goto fail;

  if (commit->modeset) {
    /* liftoff needs the new connector and CRTC state in its plane tests */
    int ret = liftoff_output_apply(output->liftoff_output, req, flags, NULL);

    if (ret < 0) {
      VT_TRACE(drm->comp->log,
               "modeset Liftoff request failed for output=%p: %s",
               (void *)output->base, strerror(-ret));
      goto fail;
    }
  } else if (!commit->used_plane_plan) {
    /* keep only plane properties; mode blobs and out fences belong to this
     * commit. */
    drmModeAtomicReq *planes = drmModeAtomicAlloc();

    if (!planes)
      goto fail;

    int ret;
    {
      VT_PROFILE_SCOPE_NAMED("DRM: test final planes");
      ret = liftoff_output_apply(output->liftoff_output, planes, flags, NULL);
    }

    if (ret == 0)
      ret = drmModeAtomicMerge(req, planes);

    drmModeAtomicFree(output->layer_plan_req);
    output->layer_plan_req = NULL;

    if (ret == 0 && output->layer_plan_valid &&
        output->tested_layer_plan_generation ==
            output->base->layer_plan_generation) {
      output->layer_plan_req = planes;
      output->layer_plan_composition_layout = composition;
      output->layer_plan_req_flags = flags;
    } else {
      drmModeAtomicFree(planes);
    }

    if (ret < 0) {
      VT_TRACE(drm->comp->log, "final Liftoff request failed for output=%p: %s",
               (void *)output->base, strerror(-ret));
      goto fail;
    }
  }

  _atomic_trace_liftoff_allocation(drm, commit);

  if (!_atomic_validate_liftoff_allocation(drm, commit)) {
    goto fail;
  }

  if (!_atomic_add_cursor(drm, commit, req))
    goto fail;

  if (!commit->test_only && crtc->props[VT_DRM_CRTC_OUT_FENCE_PTR] != 0) {
    if (!_atomic_add_prop(drm, req, crtc->id,
                          crtc->props[VT_DRM_CRTC_OUT_FENCE_PTR],
                          (uint64_t)(uintptr_t)out_fence_fd)) {
      goto fail;
    }
  }

  return req;

fail:
  if (*mode_blob != 0) {
    drmModeDestroyPropertyBlob(drm->drm_fd, *mode_blob);
    *mode_blob = 0;
  }

  drmModeAtomicFree(req);
  return NULL;
}

static bool _atomic_commit(struct vt_drm_backend_state_t *drm,
                           struct vt_drm_kms_commit_t    *commit) {
  VT_PROFILE_SCOPE();

  if (!drm || !commit || !commit->output || !commit->output->crtc)
    return false;

  struct vt_drm_output_state_t *output = commit->output;

  if (commit->cursor_only) {
    if (!output->crtc->plane_cursor || commit->modeset)
      return false;
  } else if (!output->liftoff_output || commit->layers.size == 0) {
    return false;
  }

  /* snapshots desired cursor state onto the commit */
  drm_kms_commit_snapshot_cursor(commit);

  bool want_async = commit->async && !commit->test_only && !commit->modeset &&
                    !commit->cursor_only;

  const uint32_t max_attempts =
      want_async || commit->content_type_set ? 2u : 1u;

  for (uint32_t attempt = 0; attempt < max_attempts;) {
    bool use_async = want_async && attempt == 0;
    attempt++;

    uint32_t flags = _atomic_commit_flags(commit, use_async);

    uint32_t mode_blob = 0;
    int      out_fence_fd = -1;

    drmModeAtomicReq *req =
        _atomic_build_req(drm, commit, flags, &mode_blob, &out_fence_fd);

    if (!req) {
      if (out_fence_fd >= 0)
        close(out_fence_fd);

      if (use_async) {
        VT_TRACE(drm->comp->log, "async Liftoff allocation failed; "
                                 "retrying without async page flip.");
        continue;
      }

      if (commit->content_type_set) {
        commit->content_type_set = false;
        continue;
      }

      goto fail;
    }

    int ret, commit_errno;
    {
      VT_PROFILE_SCOPE_NAMED("DRM: atomic commit ioctl");
      ret = drmModeAtomicCommit(drm->drm_fd, req, flags,
                                commit->test_only ? NULL : output->base);
      commit_errno = errno;
    }

    drmModeAtomicFree(req);

    if (mode_blob != 0)
      drmModeDestroyPropertyBlob(drm->drm_fd, mode_blob);

    if (ret == 0) {
      commit->async = use_async;

      if (commit->content_type_set)
        output->content_type = commit->content_type;
      commit->event_pending = !commit->test_only && !commit->modeset;

      commit->out_fence_fd = out_fence_fd;
      out_fence_fd = -1;

      VT_TRACE(drm->comp->log,
               "atomic %s commit succeeded "
               "output=%p async=%d flags=0x%" PRIx32 ".",
               commit->cursor_only ? "cursor-only" : "Liftoff",
               (void *)output->base, use_async, flags);

      if (commit->test_only)
        drm_kms_commit_release_cursor(commit);

      return true;
    }

    if (out_fence_fd >= 0)
      close(out_fence_fd);

    if (commit->used_plane_plan) {
      /* retry with the real buffers through the final plane test */
      drmModeAtomicFree(output->layer_plan_req);
      output->layer_plan_req = NULL;
      commit->plane_plan_rejected = true;
      attempt--;
      continue;
    }

    if (use_async) {
      VT_TRACE(drm->comp->log,
               "async atomic commit failed for output=%p: %s; "
               "retrying with normal page flip.",
               (void *)output->base, strerror(commit_errno));
      continue;
    }

    if (commit->content_type_set) {
      commit->content_type_set = false;
      output->content_type_unsupported =
          commit_errno == EINVAL || commit_errno == EOPNOTSUPP;
      continue;
    }

    VT_ERROR(drm->comp->log, "Atomic DRM/%s commit failed for output=%p: %s",
             commit->cursor_only ? "cursor" : "Liftoff", (void *)output->base,
             strerror(commit_errno));

    goto fail;
  }

fail:
  if (!commit->cursor_only) {
    drmModeAtomicFree(output->layer_plan_req);
    output->layer_plan_req = NULL;
    output->layer_plan_valid = false;
    vt_output_invalidate_layer_plan(output->base);
  }

  drm_kms_commit_release_cursor(commit);
  return false;
}

drmModeAtomicReq *
drm_atomic_create_test_req(struct vt_drm_backend_state_t *drm,
                           struct vt_drm_output_state_t  *output,
                           uint32_t *mode_blob, uint32_t *flags) {
  VT_PROFILE_SCOPE();
  assert(drm && output && output->crtc);
  assert(mode_blob && flags);

  struct vt_drm_crtc_t *crtc = output->crtc;

  *mode_blob = 0;
  *flags = DRM_MODE_ATOMIC_TEST_ONLY;

  drmModeAtomicReq *req = drmModeAtomicAlloc();

  if (!req) {
    VT_ERROR(drm->comp->log, "Failed to allocate atomic DRM test request.");
    return NULL;
  }

  if (output->needs_modeset) {
    if (drmModeCreatePropertyBlob(drm->drm_fd, &output->mode,
                                  sizeof(output->mode), mode_blob) != 0) {
      VT_ERROR(drm->comp->log,
               "Failed to create DRM mode property blob for test: %s",
               strerror(errno));
      goto fail;
    }

    if (!_atomic_add_prop(drm, req, output->conn_id,
                          output->conn_props[VT_DRM_CONNECTOR_CRTC_ID],
                          crtc->id) ||
        !_atomic_add_prop(drm, req, crtc->id, crtc->props[VT_DRM_CRTC_MODE_ID],
                          *mode_blob) ||
        !_atomic_add_prop(drm, req, crtc->id, crtc->props[VT_DRM_CRTC_ACTIVE],
                          1) ||
        (crtc->props[VT_DRM_CRTC_VRR_ENABLED] &&
         !_atomic_add_prop(drm, req, crtc->id,
                           crtc->props[VT_DRM_CRTC_VRR_ENABLED], 0))) {
      goto fail;
    }

    *flags |= DRM_MODE_ATOMIC_ALLOW_MODESET;
  }

  return req;

fail:
  if (*mode_blob != 0) {
    drmModeDestroyPropertyBlob(drm->drm_fd, *mode_blob);
    *mode_blob = 0;
  }

  drmModeAtomicFree(req);
  return NULL;
}

bool drm_liftoff_set_layer_props(struct liftoff_layer *liftoff_layer,
                                 const struct vt_output_layer_state_t *layer,
                                 uint32_t fb_id, int in_fence_fd, uint64_t zpos,
                                 bool keep_fence) {
  VT_PROFILE_SCOPE();
  assert(liftoff_layer && layer);

  if (fb_id == 0)
    return false;

  if (layer->src.x < 0 || layer->src.y < 0 || layer->src.width == 0 ||
      layer->src.height == 0 || layer->dst.width == 0 ||
      layer->dst.height == 0) {
    return false;
  }

  if (liftoff_layer_set_property(liftoff_layer, "FB_ID", fb_id) < 0 ||
      liftoff_layer_set_property(liftoff_layer, "SRC_X",
                                 (uint64_t)(uint32_t)layer->src.x << 16) < 0 ||
      liftoff_layer_set_property(liftoff_layer, "SRC_Y",
                                 (uint64_t)(uint32_t)layer->src.y << 16) < 0 ||
      liftoff_layer_set_property(liftoff_layer, "SRC_W",
                                 (uint64_t)layer->src.width << 16) < 0 ||
      liftoff_layer_set_property(liftoff_layer, "SRC_H",
                                 (uint64_t)layer->src.height << 16) < 0 ||
      liftoff_layer_set_property(liftoff_layer, "CRTC_X",
                                 (uint64_t)(int64_t)layer->dst.x) < 0 ||
      liftoff_layer_set_property(liftoff_layer, "CRTC_Y",
                                 (uint64_t)(int64_t)layer->dst.y) < 0 ||
      liftoff_layer_set_property(liftoff_layer, "CRTC_W", layer->dst.width) <
          0 ||
      liftoff_layer_set_property(liftoff_layer, "CRTC_H", layer->dst.height) <
          0 ||
      liftoff_layer_set_property(liftoff_layer, "zpos", zpos) < 0) {
    return false;
  }

  /* keep the composition fence property in the test too, so the final fence
   * only changes its value instead of invalidating liftoff's allocation. */
  if (in_fence_fd >= 0 || keep_fence) {
    if (liftoff_layer_set_property(liftoff_layer, "IN_FENCE_FD",
                                   (uint64_t)(int64_t)in_fence_fd) < 0) {
      return false;
    }
  } else {
    liftoff_layer_unset_property(liftoff_layer, "IN_FENCE_FD");
  }

  return true;
}

bool drm_liftoff_set_layer_props_composited(
    struct liftoff_layer                 *liftoff_layer,
    const struct vt_output_layer_state_t *layer, uint64_t zpos) {
  VT_PROFILE_SCOPE();

  if (!liftoff_layer || !layer || layer->dst.width == 0 ||
      layer->dst.height == 0)
    return false;

  if (liftoff_layer_set_property(liftoff_layer, "CRTC_X",
                                 (uint64_t)(int64_t)layer->dst.x) < 0 ||
      liftoff_layer_set_property(liftoff_layer, "CRTC_Y",
                                 (uint64_t)(int64_t)layer->dst.y) < 0 ||
      liftoff_layer_set_property(liftoff_layer, "CRTC_W", layer->dst.width) <
          0 ||
      liftoff_layer_set_property(liftoff_layer, "CRTC_H", layer->dst.height) <
          0 ||
      liftoff_layer_set_property(liftoff_layer, "zpos", zpos) < 0) {
    return false;
  }

  liftoff_layer_set_fb_composited(liftoff_layer);
  return true;
}

void drm_liftoff_testing_finish(struct vt_drm_backend_state_t      *drm,
                                struct vt_drm_liftoff_test_layer_t *test_layers,
                                size_t layer_count) {
  VT_PROFILE_SCOPE();

  if (!drm || !test_layers)
    return;

  for (size_t i = 0; i < layer_count; i++) {
    struct vt_drm_liftoff_test_layer_t *test = &test_layers[i];

    if (test->has_fb)
      drm_fb_finish(drm, &test->fb);

    if (test->use)
      vt_buffer_use_unref(&test->use);
  }

  /* no free(test_layers); (arena allocated)*/
}

const struct vt_drm_kms_impl_t drm_kms_atomic_impl = {
    .name = "atomic",
    .atomic = true,
    .commit = _atomic_commit,
    .disable = _atomic_disable,
};

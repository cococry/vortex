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

#define _GNU_SOURCE

#include "core/core_types.h"
#include "src/core/profiling.h"
#include <drm/drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <gbm.h>
#include <inttypes.h>
#include <libinput.h>
#include <linux/dma-buf.h>
#include <linux/kd.h>
#include <linux/sync_file.h>
#include <linux/vt.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <wayland-server-core.h>
#include <wayland-util.h>

#include "core/compositor.h"
#include "core/output.h"
#include "core/surface.h"
#include "protocols/vt_shell.h"
#include "render/renderer.h"

#include "./drm.h"
#include "./session_drm.h"

#include "core/session.h"
#include "core/util.h"
#include "input/wl_seat.h"
#include "protocols/linux_dmabuf.h"
#include "protocols/linux_drm_syncobj.h"
#include "protocols/linux_explicit_sync.h"
#include "protocols/wl_output.h"
#include "protocols/wl_shm.h"
#include "protocols/xdg_shell.h"
#include "render/dmabuf.h"
#include "render/dmabuf_attr.h"
#include "render/drm_format.h"
#include "src/protocols/content_type.h"
#include "src/protocols/fifo.h"
#include "src/protocols/presentation.h"
#include "src/protocols/session_lock.h"

#include "atomic.h"
#include "cursor.h"
#include "drm_backend.h"
#include "drm_types.h"
#include "fb.h"
#include "gbm_allocator.h"
#include "kms.h"
#include "liftoff_log.h"
#include "prime.h"

#include "props.h"

#include <libliftoff.h>
#include <linux/input-event-codes.h>

#define _SUBSYS_NAME               "DRM"
#define VT_DRM_FLIP_PROBE_DELAY_MS 250

static void _drm_page_flip_handler(int fd, unsigned int frame, unsigned int sec,
                                   unsigned int usec, void *data);
static const char *_drm_probe_fence_state(int fd, struct sync_file_info *info);
static void        _drm_finish_flip_probe(struct vt_drm_output_state_t *output);
static int         _drm_probe_pending_flip(void *data);
static void        _drm_release_all_layers(struct vt_output_t *output);
static bool        _drm_scanout_fence_ready(struct vt_surface_t    *surface,
                                            struct vt_buffer_use_t *use);
static void        _drm_layers_finish(struct vt_drm_output_state_t *drm_output,
                                      struct wl_array *layers, int release_fence_fd);
static void
_drm_invalidate_device_layer_plans(struct vt_drm_backend_state_t *drm);
static void
_drm_update_layer_plan_output(struct vt_drm_output_state_t *drm_output);
static bool
            _drm_layer_scanout_blocked(struct vt_drm_output_state_t         *output,
                                       const struct vt_output_layer_state_t *layer);
static bool _drm_reuse_output_layers(struct vt_backend_t            *backend,
                                     struct vt_output_t             *output,
                                     struct vt_output_layer_state_t *layers,
                                     size_t layer_count);
static bool _drm_devices_equal(drmDevicePtr a, drmDevicePtr b);
static bool
            _drm_output_scanout_formats(struct vt_drm_backend_state_t *drm,
                                        struct vt_drm_output_state_t  *drm_output,
                                        struct wl_array               *formats);
static bool _drm_ensure_scanout_formats(struct vt_backend_t          *backend,
                                        struct vt_drm_output_state_t *output);
static bool _drm_layer_format_eligible(struct vt_drm_output_state_t *output,
                                       struct vt_buffer_t *buf, size_t index,
                                       bool *changed);

static void
_drm_invalidate_scanout_formats(struct vt_drm_output_state_t *output) {
  output->scanout_formats_valid = false;
  output->scanout_eligibility.size = 0;
}

static bool        _drm_can_share_dmabuf(struct vt_device_t *main_dev,
                                         struct vt_device_t *dev);
static const char *_fourcc_to_str(uint32_t fmt);
static const char *_modifier_to_str(uint64_t mod, char *buf, size_t len);
static void        _log_dmabuf_tranche(struct vt_compositor_t           *comp,
                                       const struct vt_dmabuf_tranche_t *tranche,
                                       const char                       *device_path);
static bool
_drm_build_dmabuf_feedback(struct vt_drm_backend_master_state_t *master,
                           struct vt_dmabuf_feedback_t          *feedback);
static bool _drm_suspend(struct vt_drm_backend_state_t *backend);
static bool _drm_resume(struct vt_drm_backend_state_t *backend);
static int  _drm_dispatch(int fd, uint32_t mask, void *data);
static void _drm_create_render_gbm(struct vt_drm_backend_state_t *drm);
static bool _drm_init_for_device(struct vt_compositor_t        *comp,
                                 struct vt_drm_backend_state_t *drm,
                                 struct vt_device_t            *dev);
static struct vt_output_mode_t *
_drm_create_output_mode(struct wl_list *list, drmModeModeInfo *mode_info);
static uint32_t    _drm_subpixel_to_wl(drmModeSubPixel subpixel);
static const char *_drm_connector_type_name(uint32_t type);
static bool _drm_create_output_for_device(struct vt_drm_backend_state_t *drm,
                                          struct vt_output_t            *output,
                                          void                          *data);
static bool _drm_destroy_output_for_device(struct vt_drm_backend_state_t *drm,
                                           struct vt_output_t *output);
static bool _drm_terminate_for_device(struct vt_drm_backend_state_t *drm);
static void _drm_on_session_terminate(struct wl_listener *listener, void *data);
static void _drm_on_seat_disable(struct wl_listener *listener, void *data);

static void _drm_keybind_switch_vt(struct vt_compositor_t *comp,
                                   void                   *user_data);
static void _drm_on_seat_enable(struct wl_listener *listener, void *data);
static bool _drm_handle_frame_for_device(struct vt_drm_backend_state_t *drm,
                                         struct vt_output_t            *output);
static bool
_drm_handle_cursor_commit_for_device(struct vt_drm_backend_state_t *drm,
                                     struct vt_output_t            *output);

static uint32_t _drm_mode_refresh_ns(const drmModeModeInfo *mode);

static const drmModeModeInfo *
_drm_pick_output_mode(const drmModeConnector *conn);

static uint32_t
_drm_frame_content_type(struct vt_drm_output_state_t *drm_output);

static bool _drm_frame_allows_tearing(struct vt_drm_output_state_t *drm_output);

static void _drm_update_tearing_cap(struct vt_drm_backend_state_t *drm);

static bool _drm_verify_caps(struct vt_drm_backend_state_t *drm);
static bool _drm_resources_init(struct vt_drm_backend_state_t *drm);
static bool _drm_scan_connectors(struct vt_drm_backend_state_t *drm);
static struct vt_drm_crtc_t *_drm_pick_crtc(struct vt_drm_backend_state_t *drm,
                                            drmModeConnector *conn);
static void _drm_assign_crtc_planes(struct vt_drm_backend_state_t *drm);
static bool _drm_output_sync_refresh(struct vt_drm_output_state_t *drm_output);
static bool _drm_plane_has_format(struct vt_drm_plane_t *plane, uint32_t format,
                                  uint64_t modifier);
static void _drm_on_drm_change(struct wl_listener *listener, void *data);

static void _drm_output_move_cursor(struct vt_output_t *output, int32_t x,
                                    int32_t y);
static bool _drm_output_update_cursor_image(struct vt_output_t     *output,
                                            struct vt_buffer_use_t *use);
static bool _drm_import_cursor_image(struct vt_drm_output_state_t *drm_output,
                                     struct vt_buffer_use_t       *use,
                                     struct vt_drm_cursor_image_t *next);
static void
_drm_take_commited_cursor_image(struct vt_drm_output_state_t *drm_output,
                                struct vt_drm_kms_commit_t   *commit);

static void
_drm_output_cursor_update_visibility(struct vt_output_t           *output,
                                     struct vt_drm_cursor_state_t *cursor);

static bool _added_global_keybinds = false;

static bool _drm_keep_scanout(struct vt_drm_output_state_t *state,
                              uint32_t                      fb_id);
static void _drm_render_buffer_finish(struct vt_drm_output_state_t *state,
                                      unsigned                      i);
static bool _drm_render_buffer_create(struct vt_drm_output_state_t *state,
                                      unsigned i, uint32_t format,
                                      const uint64_t *mods, size_t count);
static bool _drm_replace_render_buffer(struct vt_drm_output_state_t *state,
                                       unsigned                      i);
static void _drm_retire_render_buffers(struct vt_output_t *output);
static void _drm_repaint_failed(struct vt_output_t *output);
static struct vt_output_render_buffer_t *
_drm_acquire_render_buffer(struct vt_output_t *output, bool shell);

static struct vt_output_implementation_t drm_output_impl = {
    .acquire_render_buffer = _drm_acquire_render_buffer,
    .retire_render_buffers = _drm_retire_render_buffers,
    .repaint_failed = _drm_repaint_failed,
    .move_cursor = _drm_output_move_cursor,
    .update_cursor_image = _drm_output_update_cursor_image};

static uint32_t _drm_mode_refresh_ns(const drmModeModeInfo *mode) {
  if (!mode->clock || !mode->htotal || !mode->vtotal)
    return 0;

  double interval = 1000000.0 * mode->htotal * mode->vtotal / mode->clock;

  if (mode->flags & DRM_MODE_FLAG_INTERLACE)
    interval *= 0.5;

  if (mode->flags & DRM_MODE_FLAG_DBLSCAN)
    interval *= 2;

  if (mode->vscan > 1)
    interval *= mode->vscan;

  return interval < UINT32_MAX - 0.5 ? (uint32_t)(interval + 0.5) : 0;
}

static const drmModeModeInfo *
_drm_pick_output_mode(const drmModeConnector *conn) {
  if (conn->count_modes <= 0)
    return NULL;

  const drmModeModeInfo *preferred = &conn->modes[0];

  for (int i = 0; i < conn->count_modes; i++) {
    if (conn->modes[i].type & DRM_MODE_TYPE_PREFERRED) {
      preferred = &conn->modes[i];
      break;
    }
  }

  if (getenv("VT_DRM_PREFERRED_MODE"))
    return preferred;

  /* keep the preferred resolution and look for the fastest timing */
  const drmModeModeInfo *selected = preferred;
  uint32_t               interval = _drm_mode_refresh_ns(selected);

  for (int i = 0; i < conn->count_modes; i++) {
    const drmModeModeInfo *mode = &conn->modes[i];

    if (mode->hdisplay != preferred->hdisplay ||
        mode->vdisplay != preferred->vdisplay)
      continue;

    uint32_t candidate_interval = _drm_mode_refresh_ns(mode);

    if (candidate_interval && (!interval || candidate_interval < interval)) {
      selected = mode;
      interval = candidate_interval;
    }
  }

  return selected;
}

static uint32_t
_drm_frame_content_type(struct vt_drm_output_state_t *drm_output) {
  struct vt_output_t *output = drm_output->base;
  struct vt_scene_t  *scene = output->backend->comp->scene;

  if (!scene || !scene->n_layers)
    return DRM_MODE_CONTENT_TYPE_NO_DATA;

  /* the connector hint applies to the whole display */
  struct vt_output_layer_state_t *layer = &scene->layers[scene->n_layers - 1];
  struct vt_surface_t            *surf = layer->surface;

  if (!surf || layer->dst.x || layer->dst.y ||
      layer->dst.width != (int32_t)output->width ||
      layer->dst.height != (int32_t)output->height ||
      surf->applied.alpha_factor != UINT32_MAX ||
      !vt_surface_has_role(surf, VT_SURFACE_ROLE_XDG_TOPLEVEL))
    return DRM_MODE_CONTENT_TYPE_NO_DATA;

  const struct vt_xdg_surface_t *xdg = surf->role.data;

  if (!xdg || !xdg->toplevel || !xdg->toplevel->applied_fullscreen)
    return DRM_MODE_CONTENT_TYPE_NO_DATA;

  switch (surf->applied.content_type) {
  case VT_CONTENT_TYPE_PHOTO:
    return DRM_MODE_CONTENT_TYPE_PHOTO;
  case VT_CONTENT_TYPE_VIDEO:
    return DRM_MODE_CONTENT_TYPE_CINEMA;
  case VT_CONTENT_TYPE_GAME:
    return DRM_MODE_CONTENT_TYPE_GAME;
  default:
    return DRM_MODE_CONTENT_TYPE_NO_DATA;
  }
}

static bool
_drm_frame_allows_tearing(struct vt_drm_output_state_t *drm_output) {
  struct vt_output_t *output = drm_output->base;

  if (!drm_output->drm_backend->caps[VT_DRM_CAP_TEARING_PAGE_FLIPS] ||
      drm_output->needs_modeset || output->cursor_dirty ||
      !wl_list_empty(&output->fifo_pending) ||
      drm_output->pending_layers.size != sizeof(struct vt_drm_layer_state_t))
    return false;

  /* keep async flips to a single fullscreen client buffer */
  struct vt_drm_layer_state_t *layer = drm_output->pending_layers.data;

  if (layer->role != VT_DRM_LAYER_DIRECT || !layer->surface ||
      !layer->surface->applied.tearing_async || layer->dst.x || layer->dst.y ||
      layer->dst.width != (int32_t)output->width ||
      layer->dst.height != (int32_t)output->height ||
      !vt_surface_has_role(layer->surface, VT_SURFACE_ROLE_XDG_TOPLEVEL))
    return false;

  struct vt_xdg_surface_t *xdg = layer->surface->role.data;
  return xdg && xdg->toplevel && xdg->toplevel->applied_fullscreen;
}

static const char *_drm_probe_fence_state(int fd, struct sync_file_info *info) {
  if (fd < 0 || ioctl(fd, SYNC_IOC_FILE_INFO, info) != 0)
    return "unavailable";

  if (info->status < 0)
    return "error";
  return info->status > 0 ? "ready" : "pending";
}

static void _drm_finish_flip_probe(struct vt_drm_output_state_t *output) {
  wl_event_source_timer_update(output->flip_probe_timer, 0);

  if (output->flip_probe_writer_fd >= 0) {
    close(output->flip_probe_writer_fd);
    output->flip_probe_writer_fd = -1;
  }
}

static int _drm_probe_pending_flip(void *data) {
  struct vt_drm_output_state_t *output = data;
  struct vt_drm_layer_state_t  *layer;

  if (!output->flip_inflight || !output->pending_valid)
    return 0;

  wl_array_for_each(layer, &output->pending_layers) {
    struct gbm_bo *bo = layer->fb._gbm_bo;

    if (!layer->fb._gbm_surface || !bo)
      continue;

    /* keep a snapshot of the implicit writers so we can see a fence error
     * even after the DMA-BUF reservation stops reporting that fence. */
    if (output->flip_probe_writer_fd < 0) {
      int fd = gbm_bo_get_fd_for_plane(bo, 0);

      if (fd >= 0) {
        struct dma_buf_export_sync_file snapshot = {.flags = DMA_BUF_SYNC_READ};

        if (ioctl(fd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &snapshot) == 0)
          output->flip_probe_writer_fd = snapshot.fd;

        close(fd);
      }
    }

    struct sync_file_info writer_info = {0}, kms_info = {0};
    const char           *writer =
        _drm_probe_fence_state(output->flip_probe_writer_fd, &writer_info);
    const char *kms =
        _drm_probe_fence_state(output->pending_out_fence_fd, &kms_info);

    VT_WARN(output->drm_backend->comp->log,
            "GL/DRM flip pending for %u ms: CRTC %u FB %u "
            "format=0x%08" PRIx32 " modifier=0x%016" PRIx64
            " GBM writer=%s(%d, %.32s) KMS out-fence=%s(%d, %.32s)",
            (uint32_t)vt_util_get_time_msec() - output->flip_probe_start_ms,
            output->crtc->id, layer->fb.id, gbm_bo_get_format(bo),
            gbm_bo_get_modifier(bo), writer, writer_info.status,
            writer_info.name, kms, kms_info.status, kms_info.name);

    wl_event_source_timer_update(output->flip_probe_timer, 1000);
    break;
  }

  return 0;
}

static void
_drm_invalidate_device_layer_plans(struct vt_drm_backend_state_t *drm) {
  struct vt_output_t *output;

  wl_list_for_each(output, &drm->outputs, link_local) {
    vt_output_invalidate_layer_plan(output);
  }
}

static void
_drm_invalidate_device_scanout_formats(struct vt_drm_backend_state_t *drm) {
  struct vt_output_t *output;

  wl_list_for_each(output, &drm->outputs, link_local) {
    if (output->user_data)
      _drm_invalidate_scanout_formats(
          BACKEND_DATA(output, struct vt_drm_output_state_t));
    vt_output_invalidate_layer_plan(output);
  }
}

static void
_drm_update_layer_plan_output(struct vt_drm_output_state_t *drm_output) {
  struct vt_output_t               *output = drm_output->base;
  struct vt_drm_layer_plan_output_t state;
  memset(&state, 0, sizeof(state));
  /* The plane rectangles are local to the CRTC, even when the desktop moves. */
  state.geometry =
      (struct vt_box_t){.width = output->width, .height = output->height};
  state.format = output->format;
  state.refresh = output->refresh_rate;
  state.transform = output->transform;
  state.scale = output->scale_120;
  state.cursor_mode = output->cursor_mode;
  state.no_direct_scanout = drm_output->drm_backend->no_direct_scanout;
  state.render_buffers = output->render_buffers;
  state.n_render_buffers = output->n_render_buffers;
  state.crtc = drm_output->crtc;
  state.mode = drm_output->mode;

  if (memcmp(&state, &drm_output->layer_plan_output, sizeof(state)) != 0) {
    memcpy(&drm_output->layer_plan_output, &state, sizeof(state));
    vt_output_invalidate_layer_plan(output);
  }
}

static bool
_drm_layer_scanout_blocked(struct vt_drm_output_state_t         *output,
                           const struct vt_output_layer_state_t *layer) {
  struct vt_surface_t    *surface = layer->surface;
  struct vt_buffer_use_t *use = layer->use;
  const struct vt_box_t  *src = &layer->src;
  return !use->buf->impl->get_dmabuf || src->x < 0 || src->y < 0 ||
         src->width <= 0 || src->height <= 0 ||
         (int64_t)src->x + src->width > use->buf->width ||
         (int64_t)src->y + src->height > use->buf->height ||
         output->force_composition || output->drm_backend->no_direct_scanout ||
         output->base->cursor_mode != VT_CURSOR_MODE_HARDWARE ||
         (surface && (vt_surface_has_buffer_mapping(surface) ||
                      surface->applied.alpha_factor != UINT32_MAX)) ||
         (use && use->release && vt_buffer_release_needs_fence(use->release) &&
          !output->crtc->props[VT_DRM_CRTC_OUT_FENCE_PTR]);
}

static bool _drm_boxes_overlap(const struct vt_box_t *a,
                               const struct vt_box_t *b) {
  return a->x < (int64_t)b->x + b->width && b->x < (int64_t)a->x + a->width &&
         a->y < (int64_t)b->y + b->height && b->y < (int64_t)a->y + a->height;
}

static bool _drm_fits_output(const struct vt_output_t *output,
                             const struct vt_box_t    *dst) {
  return dst->x >= 0 && dst->y >= 0 && dst->width > 0 && dst->height > 0 &&
         (int64_t)dst->x + dst->width <= output->width &&
         (int64_t)dst->y + dst->height <= output->height;
}

/* GPU-only layers share one plane. Only a new stacking constraint between
 * that plane and a direct layer can make a different allocation necessary. */
static bool _drm_stack_compatible(const struct vt_drm_layer_plan_t *plan,
                                  struct wl_array                  *frames) {
  struct vt_drm_layer_state_t *frame;

  wl_array_for_each(frame, frames) {
    if (frame->role != VT_DRM_LAYER_DIRECT)
      continue;

    const struct vt_drm_layer_plan_t *previous = &plan[frame->plan_index];
    struct vt_drm_layer_state_t      *other;

    wl_array_for_each(other, frames) {
      if (other->role == VT_DRM_LAYER_COMPOSITED) {
        bool already_overlapped = other->zpos < frame->zpos
                                      ? previous->composition_below
                                      : previous->composition_above;

        if (!already_overlapped && _drm_boxes_overlap(&frame->dst, &other->dst))
          return false;
        continue;
      }

      /* Check each pair of direct planes once. A previously disjoint pair
       * may have been assigned in either hardware stacking order. */
      if (other->zpos > frame->zpos &&
          _drm_boxes_overlap(&frame->dst, &other->dst) &&
          !_drm_boxes_overlap(&previous->dst, &plan[other->plan_index].dst))
        return false;
    }
  }
  return true;
}

static bool _drm_reuse_output_layers(struct vt_backend_t            *backend,
                                     struct vt_output_t             *output,
                                     struct vt_output_layer_state_t *layers,
                                     size_t layer_count) {
  VT_PROFILE_SCOPE();
  struct vt_drm_output_state_t *drm_output =
      BACKEND_DATA(output, struct vt_drm_output_state_t);

  struct vt_drm_backend_state_t *drm = drm_output->drm_backend;

  if (drm_output->frame_layers.size)
    _drm_layers_finish(drm_output, &drm_output->frame_layers, -1);

  _drm_update_layer_plan_output(drm_output);

  if (backend->comp->session_lock.active || drm_output->force_composition ||
      !drm_output->layer_plan_valid ||
      drm_output->tested_layer_plan_generation != output->layer_plan_generation)
    return false;

  if (!_drm_ensure_scanout_formats(backend, drm_output))
    goto miss;

  uint64_t                     direct_layers = 0, direct_fenced = 0;
  struct vt_drm_layer_state_t *current = drm_output->current_layers.data;
  size_t current_count = drm_output->current_layers.size / sizeof(*current);
  size_t current_index = 0;
  struct vt_drm_layer_plan_t *plan = drm_output->layer_plan.data;
  size_t plan_count = drm_output->layer_plan.size / sizeof(*plan);
  size_t next = 0;
  bool   needs_compositing = layer_count == 0;

  for (size_t i = 0; i < layer_count; i++) {
    struct vt_output_layer_state_t *layer = &layers[i];
    struct vt_buffer_use_t         *use = layer->use;
    bool is_background = i == 0 && output->background.node &&
                         use == output->background.node->use;

    layer->accepted = false;

    if (!use || !use->buf ||
        vt_surface_has_role(layer->surface, VT_SURFACE_ROLE_CURSOR)) {
      needs_compositing = true;
      continue;
    }

    struct vt_drm_layer_state_t *frame =
        wl_array_add(&drm_output->frame_layers, sizeof(*frame));

    if (!frame)
      goto miss;

    *frame = (struct vt_drm_layer_state_t){
        .role = VT_DRM_LAYER_COMPOSITED,
        .is_background = is_background,
        .surface = layer->surface,
        .src = layer->src,
        .dst = layer->dst,
        .zpos = i,
        .acquire_fence_fd = -1,
    };

    /* Match only framebuffer candidates. SHM can move, appear or disappear
     * between them without changing the set of available planes. */
    bool changed = false;

    if (_drm_layer_scanout_blocked(drm_output, layer) ||
        !_drm_layer_format_eligible(drm_output, use->buf, i, &changed) ||
        !_drm_scanout_fence_ready(layer->surface, use)) {
      needs_compositing = true;
      continue;
    }

    if (next == plan_count)
      goto miss;
    frame->plan_index = next;
    const struct vt_drm_layer_plan_t *entry = &plan[next++];

    if (entry->is_background != is_background ||
        memcmp(&entry->src, &layer->src, sizeof(layer->src)) != 0 ||
        entry->dst.width != layer->dst.width ||
        entry->dst.height != layer->dst.height)
      goto miss;

    frame->position_changed =
        entry->dst.x != layer->dst.x || entry->dst.y != layer->dst.y;

    if (frame->position_changed && (!_drm_fits_output(output, &entry->dst) ||
                                    !_drm_fits_output(output, &layer->dst)))
      goto miss;

    frame->liftoff_layer = entry->liftoff_layer;
    frame->role = entry->role;
    layer->accepted = entry->role == VT_DRM_LAYER_DIRECT;
    needs_compositing |= !layer->accepted;

    while (current_index < current_count && !current[current_index].has_fb)
      current_index++;
    struct vt_drm_layer_state_t *previous =
        current_index < current_count ? &current[current_index++] : NULL;

    /* we can copy the displayed framebuffer while its buffer is still held. */
    if (previous && previous->liftoff_layer == frame->liftoff_layer &&
        previous->has_fb && previous->fb.cached &&
        previous->fb.buf == use->buf) {
      frame->fb = previous->fb;
      frame->fb.buf = vt_buffer_ref(use->buf);
    } else if (!drm_fb_init_from_buffer(drm, &frame->fb, use->buf)) {
      /* if it changed, we need to re-check if we can import/init it. this takes
       * some frametime, so we first try if we can reuse the previously
       * displayed one. */
      goto miss;
    }

    frame->has_fb = true;

    if (frame->fb.id == 0 || memcmp(&frame->fb.layout, &entry->fb_layout,
                                    sizeof(frame->fb.layout)) != 0)
      goto miss;

    frame->acquire_fence_fd = vt_buffer_use_acquire_fence(use);

    if (frame->role == VT_DRM_LAYER_DIRECT) {
      frame->use = vt_buffer_use_ref(use);

      if (!frame->use)
        goto miss;

      direct_layers++;

      if (frame->acquire_fence_fd >= 0)
        direct_fenced++;
    }
  }

  if (next != plan_count ||
      needs_compositing != drm_output->needs_compositing ||
      !_drm_stack_compatible(plan, &drm_output->frame_layers))
    goto miss;

  drm_output->layer_plan_reused = true;
  drm_output->frame_stats.direct_layers += direct_layers;
  drm_output->frame_stats.direct_fenced += direct_fenced;
  return true;

miss:
  drm_output->layer_plan_valid = false;
  vt_output_invalidate_layer_plan(output);
  _drm_layers_finish(drm_output, &drm_output->frame_layers, -1);

  for (size_t i = 0; i < layer_count; i++)
    layers[i].accepted = false;

  return false;
}

static struct liftoff_layer *
_drm_output_get_liftoff_layer(struct vt_drm_output_state_t *drm_output,
                              size_t                        index) {
  VT_PROFILE_SCOPE();

  if (!drm_output || !drm_output->liftoff_output)
    return NULL;

  struct wl_array *pool = &drm_output->liftoff_layers;
  size_t           count = pool->size / sizeof(struct liftoff_layer *);

  while (count <= index) {
    struct liftoff_layer **slot = wl_array_add(pool, sizeof(*slot));

    if (!slot)
      return NULL;

    *slot = liftoff_layer_create(drm_output->liftoff_output);

    if (!*slot) {
      pool->size -= sizeof(*slot);
      return NULL;
    }

    count++;
  }

  return ((struct liftoff_layer **)pool->data)[index];
}

static void _drm_output_disable_unused_liftoff_layers(
    struct vt_drm_output_state_t *drm_output, size_t used_count) {
  VT_PROFILE_SCOPE();

  if (!drm_output)
    return;

  struct wl_array       *pool = &drm_output->liftoff_layers;
  size_t                 count = pool->size / sizeof(struct liftoff_layer *);
  struct liftoff_layer **layers = pool->data;

  for (size_t i = used_count; i < count; i++) {
    liftoff_layer_set_property(layers[i], "FB_ID", 0);
    liftoff_layer_unset_property(layers[i], "IN_FENCE_FD");
  }
}

static bool _drm_save_layer_plan(struct vt_drm_output_state_t *output,
                                 struct wl_array              *frames) {
  output->layer_plan.size = 0;
  struct vt_drm_layer_state_t *frame;

  wl_array_for_each(frame, frames) {
    if (!frame->has_fb || frame->role == VT_DRM_LAYER_COMPOSITED_SCENE)
      continue;

    struct vt_drm_layer_plan_t *entry =
        wl_array_add(&output->layer_plan, sizeof(*entry));

    if (!entry)
      return false;
    *entry = (struct vt_drm_layer_plan_t){
        .src = frame->src,
        .dst = frame->dst,
        .liftoff_layer = frame->liftoff_layer,
        .role = frame->role,
        .is_background = frame->is_background,
        .fb_layout = frame->fb.layout,
    };

    if (frame->role != VT_DRM_LAYER_DIRECT)
      continue;

    /* Keep only the ordering constraints, never the SHM layers themselves. */
    struct vt_drm_layer_state_t *other;

    wl_array_for_each(other, frames) {
      if (other->role != VT_DRM_LAYER_COMPOSITED ||
          !_drm_boxes_overlap(&frame->dst, &other->dst))
        continue;

      if (other->zpos < frame->zpos)
        entry->composition_below = true;
      else
        entry->composition_above = true;
    }
  }
  return true;
}

/* A cached request only needs the active planes. If we have to allocate
 * again, restore the complete current stack, including GPU-only blockers. */
bool drm_refresh_liftoff_layers(struct vt_drm_kms_commit_t *commit) {
  struct vt_drm_output_state_t *output = commit->output;
  size_t                        used = 0;
  struct vt_drm_layer_state_t  *frame;

  wl_array_for_each(frame, &commit->layers) {
    if (frame->role == VT_DRM_LAYER_COMPOSITED_SCENE)
      continue;

    frame->liftoff_layer = _drm_output_get_liftoff_layer(output, used++);

    if (!frame->liftoff_layer)
      return false;

    struct vt_output_layer_state_t layer = {.src = frame->src,
                                            .dst = frame->dst};

    if (!frame->has_fb) {
      if (!drm_liftoff_set_layer_props_composited(frame->liftoff_layer, &layer,
                                                  frame->zpos))
        return false;
      continue;
    }

    if (!drm_liftoff_set_layer_props(frame->liftoff_layer, &layer, frame->fb.id,
                                     frame->acquire_fence_fd, frame->zpos,
                                     false))
      return false;
  }
  _drm_output_disable_unused_liftoff_layers(output, used);
  return _drm_save_layer_plan(output, &commit->layers);
}

static void
_drm_output_finish_liftoff_layers(struct vt_drm_output_state_t *drm_output) {
  VT_PROFILE_SCOPE();

  if (!drm_output)
    return;

  struct liftoff_layer **layer;

  wl_array_for_each(layer, &drm_output->liftoff_layers) {
    if (*layer)
      liftoff_layer_destroy(*layer);
  }

  wl_array_release(&drm_output->liftoff_layers);
  wl_array_init(&drm_output->liftoff_layers);
}

static void _drm_layer_finish(struct vt_drm_output_state_t *drm_output,
                              struct vt_drm_layer_state_t  *layer,
                              int                           release_fence_fd) {
  VT_PROFILE_SCOPE();

  if (!drm_output || !drm_output->drm_backend || !layer)
    return;

  if (layer->use && release_fence_fd >= 0 && layer->use->release &&
      vt_buffer_release_needs_fence(layer->use->release)) {
    vt_buffer_use_set_release_fence_fd(layer->use, release_fence_fd);
  }

  if (layer->pool_buffer) {
    layer->pool_buffer->busy = false;
    layer->pool_buffer->ready = false;
  }

  if (layer->has_fb && !layer->pool_buffer) {
    struct gbm_bo *retired = layer->retired ? layer->fb._gbm_bo : NULL;
    drm_fb_finish(drm_output->drm_backend, &layer->fb);

    if (retired)
      gbm_bo_destroy(retired);

    layer->has_fb = false;
  }

  if (layer->use)
    vt_buffer_use_unref(&layer->use);

  memset(layer, 0, sizeof(*layer));
}

static void _drm_layers_finish(struct vt_drm_output_state_t *drm_output,
                               struct wl_array *layers, int release_fence_fd) {
  VT_PROFILE_SCOPE();

  if (!drm_output || !layers)
    return;

  struct vt_drm_layer_state_t *layer;

  wl_array_for_each(layer, layers) {
    _drm_layer_finish(drm_output, layer, release_fence_fd);
  }

  wl_array_release(layers);
  wl_array_init(layers);
}
static void _drm_complete_pending(struct vt_drm_output_state_t *drm_output) {
  VT_PROFILE_SCOPE();

  if (!drm_output || !drm_output->base || !drm_output->pending_valid)
    return;

  if (drm_output->pending_layers.size != 0) {
    if (drm_output->current_valid) {
      _drm_layers_finish(drm_output, &drm_output->current_layers,
                         drm_output->pending_out_fence_fd);
    }

    drm_output->current_layers = drm_output->pending_layers;
    wl_array_init(&drm_output->pending_layers);

    drm_output->current_valid = drm_output->current_layers.size != 0;

    /* wait until the first desktop flip has retired the lock screen */
    struct vt_output_t *output = drm_output->base;

    while (output->n_render_buffers > VT_OUTPUT_POOL_SIZE &&
           !drm_output->drm_backend->comp->session_lock.active &&
           !output->render_buffers[output->n_render_buffers - 1].busy) {
      output->n_render_buffers--;
      _drm_render_buffer_finish(drm_output, output->n_render_buffers);
    }
  }

  if (drm_output->have_pending_cursor_image) {
    /* replace old scanned out KMS cursor image with newly scanned out image
     * (pending_cursor_image was scanned out at this time)*/
    if (drm_output->kms_cursor_image)
      drm_cursor_image_unref(&drm_output->kms_cursor_image);
    drm_output->kms_cursor_image = drm_output->pending_cursor_image;
    drm_output->pending_cursor_image = NULL;
    drm_output->have_pending_cursor_image = false;
  }

  drm_output->pending_valid = false;
  drm_output->flip_inflight = false;
  drm_output->modeset_bootstrapped = true;

  if (drm_output->pending_out_fence_fd >= 0) {
    close(drm_output->pending_out_fence_fd);
    drm_output->pending_out_fence_fd = -1;
  }
}

static void _drm_frame_stats_record(struct vt_drm_output_state_t *drm_output,
                                    unsigned int sec, unsigned int usec,
                                    bool busy) {
  VT_PROFILE_SCOPE();
  uint64_t now = (uint64_t)sec * 1000000 + usec;
  uint32_t hz = drm_output->mode.vrefresh;

  // only a frame wanted right after the last one can miss a vblank
  if (drm_output->frame_stats.busy && drm_output->frame_stats.last_us && hz) {
    uint64_t interval = now - drm_output->frame_stats.last_us;
    uint64_t expected = 1000000 / hz;

    if (interval > expected + expected / 2)
      drm_output->frame_stats.missed++;

    if (interval > drm_output->frame_stats.worst_us)
      drm_output->frame_stats.worst_us = interval;
  }

  drm_output->frame_stats.frames++;
  drm_output->frame_stats.last_us = now;
  drm_output->frame_stats.busy = busy;
}

static void _drm_frame_stats_log(struct vt_drm_output_state_t *drm_output) {
  struct vt_compositor_t *comp = drm_output->base->backend->comp;

  VT_INFO(comp->log,
          "CRTC %u (%u Hz): %" PRIu64 " of %" PRIu64
          " frames missed a vblank, worst interval %.2f ms, %" PRIu64
          " direct scanout layers (%" PRIu64 " with IN_FENCE_FD), %" PRIu64
          " mixed plane commits.",
          drm_output->crtc->id, drm_output->mode.vrefresh,
          drm_output->frame_stats.missed, drm_output->frame_stats.frames,
          drm_output->frame_stats.worst_us / 1000.0,
          drm_output->frame_stats.direct_layers,
          drm_output->frame_stats.direct_fenced,
          drm_output->frame_stats.mixed_frames);
}

static void _drm_page_flip_handler(int fd, unsigned int frame, unsigned int sec,
                                   unsigned int usec, void *data) {
  VT_PROFILE_SCOPE();
  (void)fd;

  struct vt_output_t *output = (struct vt_output_t *)data;

  if (!output || !output->user_data || !output->backend ||
      !output->backend->comp) {
    VT_PARAM_CHECK_FAIL_HEADLESS();
    return;
  }

  struct vt_drm_output_state_t *drm_output =
      BACKEND_DATA(output, struct vt_drm_output_state_t);

  if (!drm_output || !drm_output->flip_inflight || !drm_output->pending_valid) {
    VT_WARN(output->backend->comp->log,
            "Ignoring page flip without pending scanout state.");
    return;
  }

  bool frame_commit = drm_output->pending_layers.size != 0;

  if (frame_commit && drm_output->flip_probe_timer &&
      drm_output->needs_compositing) {
    uint32_t elapsed =
        (uint32_t)vt_util_get_time_msec() - drm_output->flip_probe_start_ms;

    if (elapsed >= VT_DRM_FLIP_PROBE_DELAY_MS) {
      struct sync_file_info writer_info = {0}, kms_info = {0};
      const char           *writer = _drm_probe_fence_state(
          drm_output->flip_probe_writer_fd, &writer_info);
      const char *kms =
          _drm_probe_fence_state(drm_output->pending_out_fence_fd, &kms_info);
      VT_WARN(output->backend->comp->log,
              "GL/DRM received late page flip after %u ms on CRTC %u: "
              "GBM writer=%s(%d) KMS out-fence=%s(%d).",
              elapsed, drm_output->crtc->id, writer, writer_info.status, kms,
              kms_info.status);
    }

    _drm_finish_flip_probe(drm_output);
  }

  _drm_complete_pending(drm_output);

  uint64_t previous = drm_output->presentation_sequence;
  uint64_t sequence = (previous & UINT64_C(0xffffffff00000000)) | frame;

  if ((uint32_t)previous > frame && (uint32_t)previous - frame > INT32_MAX)
    sequence += UINT64_C(1) << 32;

  drm_output->presentation_sequence = sequence;

  if (frame_commit && !wl_list_empty(&output->presentation_feedbacks)) {
    struct timespec shown = {.tv_sec = sec, .tv_nsec = usec * 1000u};

    if (!drm_output->drm_backend->caps[VT_DRM_CAP_MONOTONIC_TIMESTAMP] ||
        (!sec && !usec) || usec >= 1000000)
      clock_gettime(CLOCK_MONOTONIC, &shown);

    vt_proto_presentation_presented(output, shown.tv_sec, shown.tv_nsec,
                                    sequence, drm_output->presentation_vsync,
                                    true);
  }

  if (!drm_output->connector_seen) {
    _drm_destroy_output_for_device(drm_output->drm_backend, output);
    return;
  }

  /* We only send frame_done's to our clients when this page flip event was not
   * caused by a cursor-only commit */
  if (frame_commit) {
    VT_TRACE(output->backend->comp->log,
             "Frame presented on CRTC %u sequence=%" PRIu64 " at %u.%06u",
             drm_output->crtc->id, sequence, sec, usec);

    uint32_t t = vt_util_get_time_msec();
    vt_comp_frame_done(output->backend->comp, output, t);
    vt_proto_fifo_output_presented(output);
    vt_proto_session_lock_output_presented(output);
  }

  if (frame_commit)
    _drm_frame_stats_record(drm_output, sec, usec, output->needs_repaint);

  if (output->needs_repaint) {
    vt_comp_schedule_repaint(output->backend->comp, output);
  } else if (output->cursor_dirty) {
    vt_comp_schedule_cursor_commit(output->backend->comp, output);
  }
}

static void _drm_release_all_layers(struct vt_output_t *output) {
  if (!output || !output->user_data)
    return;

  struct vt_drm_output_state_t *drm_output =
      BACKEND_DATA(output, struct vt_drm_output_state_t);

  if (!drm_output)
    return;

  if (drm_output->flip_probe_timer)
    _drm_finish_flip_probe(drm_output);

  if (drm_output->pending_valid) {
    _drm_layers_finish(drm_output, &drm_output->pending_layers, -1);
    drm_output->pending_valid = false;
  }

  if (drm_output->current_valid) {
    _drm_layers_finish(drm_output, &drm_output->current_layers, -1);
    drm_output->current_valid = false;
  }

  _drm_layers_finish(drm_output, &drm_output->frame_layers, -1);
  drm_output->layer_plan_valid = false;
  _drm_invalidate_device_layer_plans(drm_output->drm_backend);
  drmModeAtomicFree(drm_output->layer_plan_req);
  drm_output->layer_plan_req = NULL;
  wl_array_release(&drm_output->layer_plan);
  wl_array_init(&drm_output->layer_plan);

  if (drm_output->pending_out_fence_fd >= 0) {
    close(drm_output->pending_out_fence_fd);
    drm_output->pending_out_fence_fd = -1;
  }

  /* realease cursor resources*/
  if (drm_output->pending_cursor_image)
    drm_cursor_image_unref(&drm_output->pending_cursor_image);

  if (drm_output->kms_cursor_image)
    drm_cursor_image_unref(&drm_output->kms_cursor_image);
}

static bool _drm_devices_equal(drmDevicePtr a, drmDevicePtr b) {
  if (!a || !b)
    return false;
  return drmDevicesEqual(a, b) != 0;
}

static bool _drm_can_share_dmabuf(struct vt_device_t *main_dev,
                                  struct vt_device_t *dev) {
  if (!main_dev || !dev || !main_dev)
    return false;

  drmDevicePtr main_dev_drm = NULL, dev_drm = NULL;

  if (drmGetDevice(main_dev->fd, &main_dev_drm) != 0 ||
      drmGetDevice(dev->fd, &dev_drm) != 0) {
    fprintf(stderr, "drmGetDevice() failed\n");

    if (main_dev_drm)
      drmFreeDevice(&main_dev_drm);

    if (dev_drm)
      drmFreeDevice(&dev_drm);
    return false;
  }

  if (_drm_devices_equal(dev_drm, main_dev_drm)) {
    drmFreeDevice(&main_dev_drm);
    drmFreeDevice(&dev_drm);
    return true;
  }

  bool compatible = false;

  // if the devices do not have the same bustype, they cannot share memory
  if (dev_drm->bustype == main_dev_drm->bustype) {
    if (main_dev_drm->bustype == DRM_BUS_PCI) {
      if (main_dev_drm->businfo.pci && dev_drm->businfo.pci &&
          main_dev_drm->businfo.pci->domain == dev_drm->businfo.pci->domain &&
          main_dev_drm->businfo.pci->bus == dev_drm->businfo.pci->bus &&
          main_dev_drm->businfo.pci->dev == dev_drm->businfo.pci->dev &&
          main_dev_drm->businfo.pci->func == dev_drm->businfo.pci->func) {
        compatible = true;
      }
    } else if (memcmp(&main_dev_drm->businfo, &dev_drm->businfo,
                      sizeof(dev_drm->businfo)) == 0) {
      compatible = true;
    }
  }

  if (!compatible) {
    char card_main_dev[64], card_dev[64];
    // the card paths are '/dev/dri/cardX', we need to get only 'cardX':
    const char *base_main = strrchr(main_dev->path, '/');
    const char *base_other = strrchr(dev->path, '/');

    if (!base_main || !base_other) {
      compatible = false;
    } else {
      // If the devices share the same IOMMU group, they can share dmabufs
      snprintf(card_main_dev, sizeof(card_main_dev), "%s", base_main + 1);
      snprintf(card_dev, sizeof(card_dev), "%s", base_other + 1);
      char path_a[256], path_b[256];
      snprintf(path_a, sizeof(path_a), "/sys/class/drm/%s/device/iommu_group",
               card_main_dev);
      snprintf(path_b, sizeof(path_b), "/sys/class/drm/%s/device/iommu_group",
               card_dev);

      char    link_a[256], link_b[256];
      ssize_t len_a = readlink(path_a, link_a, sizeof(link_a) - 1);
      ssize_t len_b = readlink(path_b, link_b, sizeof(link_b) - 1);

      if (len_a < 0 || len_b < 0) {
        compatible = false;
      } else {
        link_a[len_a] = 0;
        link_b[len_b] = 0;
        compatible = strcmp(link_a, link_b) == 0;
      }
    }
  }

  drmFreeDevice(&main_dev_drm);
  drmFreeDevice(&dev_drm);
  return compatible;
}

static const char *_fourcc_to_str(uint32_t fmt) {
  static char str[5];
  str[0] = fmt & 0xFF;
  str[1] = (fmt >> 8) & 0xFF;
  str[2] = (fmt >> 16) & 0xFF;
  str[3] = (fmt >> 24) & 0xFF;
  str[4] = '\0';
  return str;
}

static const char *_modifier_to_str(uint64_t mod, char *buf, size_t len) {
  if (!buf || len == 0)
    return NULL;

  char *vendor = drmGetFormatModifierVendor(mod);
  char *name = drmGetFormatModifierName(mod);

  if (vendor && name) {
    snprintf(buf, len, "%s:%s (0x%016" PRIx64 ")", vendor, name, mod);
  } else if (name) {
    snprintf(buf, len, "%s (0x%016" PRIx64 ")", name, mod);
  } else if (vendor) {
    snprintf(buf, len, "%s:UNKNOWN (0x%016" PRIx64 ")", vendor, mod);
  } else {
    snprintf(buf, len, "UNKNOWN (0x%016" PRIx64 ")", mod);
  }

  free(vendor);
  free(name);

  return buf;
}

static void _log_dmabuf_tranche(struct vt_compositor_t           *comp,
                                const struct vt_dmabuf_tranche_t *tranche,
                                const char                       *device_path) {
  if (!comp || !tranche || !tranche->target_device || !device_path)
    return;

  char dev_path[64];
  snprintf(dev_path, sizeof(dev_path), "%s", device_path);

  VT_TRACE(
      comp->log,
      "========== Added DMABUF Tranche for device '%s'  ========== ", dev_path);

  VT_TRACE(comp->log, "      target_device: %u:%u  (dev_t: 0x%lx)",
           major(tranche->target_device->dev),
           minor(tranche->target_device->dev),
           (unsigned long)tranche->target_device->dev);

  VT_TRACE(
      comp->log, "      flags: 0x%x%s%s", tranche->flags,
      tranche->flags & VT_DMABUF_TRANCHE_FLAG_DIRECT_SCANOUT ? " DIRECT_SCANOUT"
                                                             : "",
      tranche->flags & VT_DMABUF_TRANCHE_FLAG_COMPOSITE ? " COMPOSITE" : "");

  size_t n_formats = vt_drm_format_array_count(&tranche->formats);
  VT_TRACE(comp->log, "      formats: %zu total", n_formats);

  struct vt_drm_format_t *fmt;

  wl_array_for_each(fmt, &tranche->formats) {
    const char *format_name = drmGetFormatName(fmt->format);

    VT_TRACE(comp->log, "        • %s (%4.4s), %zu modifiers:",
             format_name ? format_name : "UNKNOWN", _fourcc_to_str(fmt->format),
             vt_drm_format_mod_count(fmt));

    struct vt_drm_format_modifier_t *mod;

    wl_array_for_each(mod, &fmt->mods) {
      char mod_str[256];
      _modifier_to_str(mod->mod, mod_str, sizeof(mod_str));

      VT_TRACE(comp->log, "            - %s%s", mod_str,
               mod->_egl_ext_only ? " (EXT_ONLY)" : "");
    }
  }

  VT_TRACE(comp->log,
           "=========================================================== ");
}
static bool
_drm_build_dmabuf_feedback(struct vt_drm_backend_master_state_t *master,
                           struct vt_dmabuf_feedback_t          *feedback) {
  if (!feedback || !master || !master->comp || !master->comp->renderer ||
      !master->main_drm || !master->main_drm->dev)
    return false;

  drmDevicePtr dev_main_drm = NULL;

  if (drmGetDevice(master->main_drm->dev->fd, &dev_main_drm) != 0 ||
      !dev_main_drm) {
    VT_ERROR(master->comp->log,
             "Cannot get DRM device pointer of device with fd=%i",
             master->main_drm->dev->fd);
    return false;
  }

  VT_TRACE(master->comp->log, "Building default DMABUF feedback...");

  uint32_t      n_devs = 0;
  drmDevicePtr *devs = calloc(master->n_drm, sizeof(*devs));

  if (master->n_drm > 0 && !devs) {
    drmFreeDevice(&dev_main_drm);
    return false;
  }

  struct vt_drm_backend_state_t *drm;

  wl_list_for_each(drm, &master->backends, link) {
    struct vt_device_t *dev = drm->dev;

    if (!dev) {
      VT_TRACE(master->comp->log,
               "Skipping possible tranche device: No device associated.");
      continue;
    }

    VT_TRACE(master->comp->log,
             "Iterating possible DMABUF tranche device '%s' (FD: %i)...",
             dev->path, dev->fd);

    drmDevicePtr dev_drm = NULL;

    if (drmGetDevice(dev->fd, &dev_drm) != 0) {
      VT_WARN(
          master->comp->log,
          "Failed to retrieve DRM device pointer from internal DRM device '%s'",
          dev->path);

      if (dev_drm)
        drmFreeDevice(&dev_drm);
      continue;
    }

    devs[n_devs++] = dev_drm;

    if (!(dev_drm->available_nodes & (1 << DRM_NODE_RENDER))) {
      VT_TRACE(master->comp->log,
               "Skipping possible tranche device '%s': Has no available render "
               "nodes.",
               dev->path);
      continue;
    }

    if (!_drm_can_share_dmabuf(master->main_drm->dev, dev)) {
      VT_TRACE(master->comp->log,
               "Skipping possible tranche device '%s': Cannot share DMABUFs "
               "with main device '%s'.",
               dev->path, master->main_drm->dev->path);
      continue;
    }

    struct vt_dmabuf_tranche_t *main_tranche = vt_dmabuf_feedback_add_tranche(
        feedback, dev, VT_DMABUF_TRANCHE_FLAG_COMPOSITE);

    struct vt_renderer_t *r = master->comp->renderer;

    if (dev == master->main_drm->dev) {
      if (r->impl.query_dmabuf_formats_with_renderer) {
        if (!r->impl.query_dmabuf_formats_with_renderer(
                r, &drm->sampling_formats)) {
          VT_WARN(master->comp->log,
                  "Cannot query DMABUF formats for main device '%s' from EGL.",
                  dev->path);
          continue;
        }
      }
    } else {
      if (r->impl.query_dmabuf_formats) {
        if (!r->impl.query_dmabuf_formats(master->comp, drm->gbm_dev,
                                          &drm->sampling_formats)) {
          VT_WARN(
              master->comp->log,
              "Cannot query DMABUF formats for tranche device '%s' from EGL.",
              dev->path);
          continue;
        }
      }
    }

    if (!vt_drm_format_array_copy(&main_tranche->formats,
                                  &drm->sampling_formats)) {
      VT_ERROR(master->comp->log,
               "Failed to copy renderer formats into fallback tranche");
      return false;
    }

    _log_dmabuf_tranche(master->comp, main_tranche, dev->path);
  }

  if (master->comp->renderer->impl.query_render_formats)
    goto formats_done;

  struct vt_dmabuf_tranche_t *fallback_tranche =
      vt_dmabuf_feedback_add_tranche(feedback, feedback->dev_main, 0);
  wl_array_init(&fallback_tranche->formats);

  struct vt_drm_format_t fallback_fmt = {0};
  vt_drm_format_init(&fallback_fmt, DRM_FORMAT_XRGB8888);

  if (!vt_drm_format_add_mod(&fallback_fmt, DRM_FORMAT_MOD_LINEAR) ||
      !vt_drm_format_add_mod(&fallback_fmt, DRM_FORMAT_MOD_INVALID)) {
    vt_drm_format_fini(&fallback_fmt);
    goto fail;
  }

  if (!vt_drm_format_array_push(&fallback_tranche->formats, &fallback_fmt)) {
    vt_drm_format_fini(&fallback_fmt);
    goto fail;
  }

  vt_drm_format_fini(&fallback_fmt);

formats_done:
  /* Renderer sampling capabilities feed every output's scanout intersection. */
  {
    struct vt_drm_backend_state_t *drm;

    wl_list_for_each(drm, &master->backends, link)
        _drm_invalidate_device_scanout_formats(drm);
  }
  drmFreeDevice(&dev_main_drm);

  for (uint32_t i = 0; i < n_devs; i++) {
    drmFreeDevice(&devs[i]);
  }
  free(devs);

  static const uint32_t shm_formats[] = {
      DRM_FORMAT_ARGB8888,
      DRM_FORMAT_XRGB8888,
  };

  if (!vt_proto_wl_shm_init(master->comp, shm_formats,
                            sizeof(shm_formats) / sizeof(shm_formats[0]))) {
    VT_ERROR(master->comp->log, "Failed to initialize wl_shm protocol");
    return false;
  }

  VT_TRACE(master->comp->log,
           "Added default fallback tranche (LINEAR DRM_FORMAT_XRGB8888).\n");

  return true;

fail:
  drmFreeDevice(&dev_main_drm);

  for (uint32_t i = 0; i < n_devs; i++)
    drmFreeDevice(&devs[i]);
  free(devs);
  return false;
}

#define VT_DRM_SCANOUT_BACKOFF_FRAMES 60

static bool _drm_scanout_fence_ready(struct vt_surface_t    *surface,
                                     struct vt_buffer_use_t *use) {
  VT_PROFILE_SCOPE();
  /* the shell already composed the output. let KMS wait on its render
   * fence just like the built-in renderer's, instead of sampling it again. */
  if (vt_surface_has_role(surface, VT_SURFACE_ROLE_VT_SHELL_OUTPUT))
    return true;

  int fd = vt_buffer_use_acquire_fence(use);

  if (fd >= 0 && !use->acquire_fence_signaled) {

    struct pollfd pfd = {.fd = fd, .events = POLLIN};

    if (poll(&pfd, 1, 0) <= 0 || !(pfd.revents & POLLIN)) {
      if (surface)
        surface->scanout_backoff = VT_DRM_SCANOUT_BACKOFF_FRAMES;
      return false;
    }

    /* we only poll again when a new buffer use brings a new fence. */
    use->acquire_fence_signaled = true;
  }

  if (surface && surface->scanout_backoff > 0) {
    surface->scanout_backoff--;
    return false;
  }
  return true;
}

static bool _drm_any_flip_inflight(struct vt_drm_backend_state_t *drm) {
  VT_PROFILE_SCOPE();
  struct vt_output_t *output;

  wl_list_for_each(output, &drm->outputs, link_local) {
    if (output->user_data &&
        BACKEND_DATA(output, struct vt_drm_output_state_t)->flip_inflight)
      return true;
  }
  return false;
}

/* libseat hands out a non-blocking fd: reading before the flip event
 * arrives fails with EAGAIN, so wait for it instead */
static bool _drm_drain_flips(struct vt_drm_backend_state_t *drm) {
  while (_drm_any_flip_inflight(drm)) {
    struct pollfd pfd = {.fd = drm->drm_fd, .events = POLLIN};
    int           ret = poll(&pfd, 1, 1000);

    if (ret < 0 && errno == EINTR)
      continue;

    if (ret <= 0) {
      VT_WARN(drm->comp->log, "Waiting for DRM flips failed: %s",
              ret == 0 ? "timed out" : strerror(errno));
      return false;
    }

    if (drmHandleEvent(drm->drm_fd, &drm->evctx) != 0 && errno != EAGAIN) {
      VT_WARN(drm->comp->log, "Failed to drain DRM events: %s",
              strerror(errno));
      return false;
    }
  }
  return true;
}

static bool _drm_suspend(struct vt_drm_backend_state_t *backend) {
  if (!backend || !backend->comp || backend->drm_fd < 0 || !backend->impl)
    return false;

  vt_proto_linux_drm_syncobj_v1_log_stats();

  VT_TRACE(backend->comp->log, "Suspending seat session (VT switch away)...");

  struct vt_output_t *output;

  wl_list_for_each(output, &backend->outputs, link_local) {
    output->needs_repaint = false;
  }

  /* we still need to detach scanout buffers if a flip event never arrives. */
  bool ok = _drm_drain_flips(backend);

  wl_list_for_each(output, &backend->outputs, link_local) {
    if (!output->user_data)
      continue;

    struct vt_drm_output_state_t *drm_output =
        BACKEND_DATA(output, struct vt_drm_output_state_t);

    // a VT switch often ends a run, report what was measured so far
    _drm_frame_stats_log(drm_output);

    if (!backend->impl->disable(backend, drm_output)) {
      VT_WARN(backend->comp->log,
              "Failed to disable connector %u while suspending.",
              drm_output->conn_id);
      ok = false;
    }
  }

  /* drop cached client framebuffers before giving their buffers back, even if
   * disabling an output failed. */
  drm_fb_cache_finish(backend);

  wl_list_for_each(output, &backend->outputs, link_local) {
    if (!output->user_data)
      continue;

    struct vt_drm_output_state_t *drm_output =
        BACKEND_DATA(output, struct vt_drm_output_state_t);

    _drm_release_all_layers(output);
    drm_output->needs_modeset = true;
    drm_output->flip_inflight = false;
    // time spent switched away is not a missed vblank
    drm_output->frame_stats.busy = false;
  }

  return ok;
}

static bool _drm_resume(struct vt_drm_backend_state_t *backend) {
  if (!backend || !backend->comp || backend->drm_fd < 0)
    return false;

  _drm_invalidate_device_scanout_formats(backend);
  VT_TRACE(backend->comp->log, "Resuming seat session (VT switch back)...");

  if (!backend->event_source) {
    backend->event_source =
        wl_event_loop_add_fd(backend->comp->wl.evloop, backend->drm_fd,
                             WL_EVENT_READABLE, _drm_dispatch, backend);

    if (!backend->event_source) {
      VT_ERROR(backend->comp->log, "Failed to restore DRM event source.");
      return false;
    }
  }

  struct vt_output_t *output;

  wl_list_for_each(output, &backend->outputs, link_local) {
    if (!output->user_data)
      continue;

    struct vt_drm_output_state_t *drm_output =
        BACKEND_DATA(output, struct vt_drm_output_state_t);

    drm_output->needs_modeset = true;
    drm_output->flip_inflight = false;

    pixman_region32_clear(&output->damage);
    pixman_region32_union_rect(&output->damage, &output->damage, 0, 0,
                               output->width, output->height);
    output->needs_repaint = true;
    vt_comp_schedule_repaint(backend->comp, output);
  }

  uint32_t t = vt_util_get_time_msec();
  vt_comp_frame_done_all(backend->comp, t);
  wl_display_flush_clients(backend->comp->wl.dsp);

  return true;
}

static int _drm_dispatch(int fd, uint32_t mask, void *data) {
  VT_PROFILE_SCOPE();

  if (!data || fd < 0)
    return 0;
  struct vt_drm_backend_state_t *drm = (struct vt_drm_backend_state_t *)data;

  if (mask & (WL_EVENT_ERROR | WL_EVENT_HANGUP)) {
    VT_ERROR(drm->comp->log, "DRM event source failed.");
    return -1;
  }
  // the libseat fd is non-blocking: EAGAIN only means nothing to read yet

  if ((mask & WL_EVENT_READABLE) && drmHandleEvent(fd, &drm->evctx) != 0 &&
      errno != EAGAIN) {
    VT_ERROR(drm->comp->log, "Failed to handle DRM event: %s", strerror(errno));
    return -1;
  }
  return 0;
}

static void _drm_create_render_gbm(struct vt_drm_backend_state_t *drm) {
  char *node = drmGetRenderDeviceNameFromFd(drm->drm_fd);

  if (!node)
    node = drmGetPrimaryDeviceNameFromFd(drm->drm_fd);

  if (!node)
    return;

  /* PRIME imports share GEM handles on the same DRM file. Because of that, we
   * need to open a separate file for EGL so closing KMS handles cannot
   * invalidate Mesa's handles. */
  int fd = open(node, O_RDWR | O_CLOEXEC);

  if (fd >= 0) {
    struct gbm_device *gbm = gbm_create_device(fd);

    if (gbm) {
      drm->render_fd = fd;
      drm->native_handle = gbm;
      VT_INFO(drm->comp->log, "Opened separate GBM rendering device %s.", node);
    } else {
      close(fd);
    }
  }

  free(node);
}

static bool _drm_init_for_device(struct vt_compositor_t        *comp,
                                 struct vt_drm_backend_state_t *drm,
                                 struct vt_device_t            *dev) {
  if (!comp || !drm || !dev || dev->fd < 0 || !drm->backend)
    return false;

  drm->drm_fd = -1;
  drm->render_fd = -1;
  drm->res = NULL;
  drm->gbm_dev = NULL;
  drm->native_handle = NULL;
  drm->event_source = NULL;
  drm->impl = NULL;

  wl_list_init(&drm->outputs);
  wl_list_init(&drm->framebuffer_attachments);
  wl_array_init(&drm->crtcs);
  wl_array_init(&drm->sampling_formats);
  wl_array_init(&drm->planes);

  drm->drm_fd = dev->fd;
  drm->dev = dev;
  drm->comp = comp;

  VT_TRACE(comp->log, "Initializing DRM/KMS backend...");

  struct vt_drm_backend_master_state_t *drm_master =
      BACKEND_DATA(drm->backend, struct vt_drm_backend_master_state_t);

  if (!drm_master || !comp->renderer || !comp->renderer->impl.init ||
      !comp->renderer->impl.is_handle_renderable) {
    VT_ERROR(comp->log, "Must allocate renderer before initializing backend.");
    _drm_terminate_for_device(drm);
    return false;
  }

  if (!drm_master->main_drm && !comp->renderer->impl.query_render_formats)
    _drm_create_render_gbm(drm);

  if (!(drm->gbm_dev = gbm_create_device(drm->drm_fd))) {
    VT_ERROR(comp->log, "cannot create GBM device (fd: %i)", drm->drm_fd);
    _drm_terminate_for_device(drm);
    return false;
  }

  VT_TRACE(comp->log, "Successfully created GBM device on FD: %i", drm->drm_fd);

  drm->evctx.version = DRM_EVENT_CONTEXT_VERSION;
  drm->evctx.page_flip_handler = _drm_page_flip_handler;
  drm->evctx.vblank_handler = NULL;

  drm->event_source = wl_event_loop_add_fd(
      comp->wl.evloop, drm->drm_fd, WL_EVENT_READABLE, _drm_dispatch, drm);

  if (!drm->event_source) {
    VT_ERROR(comp->log, "Failed to add DRM event source for FD %i.",
             drm->drm_fd);
    _drm_terminate_for_device(drm);
    return false;
  }

  if (!drm->native_handle) {
    drm->native_handle = drm->gbm_dev;

    if (!drm_master->main_drm && !comp->renderer->impl.query_render_formats)
      VT_WARN(comp->log,
              "Unable to open a separate GBM rendering device for %s.",
              dev->path);
  }

  if (!_drm_verify_caps(drm)) {
    _drm_terminate_for_device(drm);
    return false;
  }

  bool use_atomic =
      getenv("VT_DRM_NO_ATOMIC") ? false : drm->caps[VT_DRM_CAP_ATOMIC_MODESET];
  // the bench forwards unset variables as empty strings
  const char *no_direct = getenv("VT_DRM_NO_DIRECT_SCANOUT");
  drm->no_direct_scanout = no_direct && *no_direct;
  const char *no_layer_plan_cache = getenv("VT_DRM_NO_LAYER_PLAN_CACHE");
  drm->no_layer_plan_cache = no_layer_plan_cache && *no_layer_plan_cache;
  drm->impl = use_atomic ? &drm_kms_atomic_impl : &drm_kms_legacy_impl;

  _drm_update_tearing_cap(drm);

  /* Renderer is only initialized on the main DRM device */
  if (!drm_master->main_drm) {
    comp->renderer->device = dev->dev;
  }

  if (!drm_master->main_drm) {
    if (!comp->renderer->impl.init(comp->backend, comp->renderer,
                                   drm->native_handle)) {
      if (!vt_renderer_try_fallback(comp->renderer, drm->native_handle)) {
        return false;
      }
    }

    if (!comp->renderer->impl.is_handle_renderable(comp->renderer,
                                                   drm->native_handle)) {
      log_fatal(comp->log,
                "Renderer initialized, but DRM handle is not renderable.");
      return false;
    }

    drm_master->main_drm = drm;

    VT_TRACE(comp->log, "Chose DRM main device: GPU %s (FD: %i).", dev->path,
             drm->drm_fd);
  }

  VT_TRACE(comp->log, "Using %s KMS implementation for GPU %s.",
           drm->impl->name, dev->path);

  return true;
}

static bool
_drm_plane_init_cursor_sizes(struct vt_drm_plane_t            *plane,
                             const struct drm_plane_size_hint *hints,
                             size_t                            hints_len) {
  assert(plane && hints && hints_len > 0);

  plane->cursor_sizes = calloc(hints_len, sizeof(plane->cursor_sizes[0]));

  if (plane->cursor_sizes == NULL) {
    return false;
  }
  plane->n_cursor_sizes = hints_len;

  for (size_t i = 0; i < hints_len; i++) {
    const struct drm_plane_size_hint hint = hints[i];
    plane->cursor_sizes[i] = (struct vt_output_cursor_size_t){
        .width = hint.width,
        .height = hint.height,
    };
  }

  return true;
}

static const char *_drm_plane_type_name(uint64_t type) {
  switch (type) {
  case DRM_PLANE_TYPE_PRIMARY:
    return "primary";
  case DRM_PLANE_TYPE_CURSOR:
    return "cursor";
  case DRM_PLANE_TYPE_OVERLAY:
    return "overlay";
  default:
    return "unknown";
  }
}

static bool _drm_plane_init(struct vt_drm_backend_state_t *drm,
                            struct vt_drm_plane_t         *plane,
                            drmModePlane *drm_plane, struct wl_array *crtcs,
                            uint32_t plane_id) {
  assert(drm && drm->comp && drm->drm_fd >= 0);
  (void)crtcs;

  if (!plane || !drm_plane)
    return false;

  int                     drm_fd = drm->drm_fd;
  struct vt_compositor_t *comp = drm->comp;

  if (!drm_kms_props_get_plane(drm_fd, plane_id, plane->props)) {
    VT_ERROR(comp->log, "Failed to get properties of plane with ID %" PRIu32,
             plane_id);
    return false;
  }

  uint64_t plane_type;

  if (!drm_kms_props_get_prop(drm_fd, plane_id, plane->props[VT_DRM_PLANE_TYPE],
                              &plane_type)) {
    VT_ERROR(comp->log,
             "Failed to get 'type' property of plane with ID %" PRIu32,
             plane_id);
    return false;
  }

  plane->id = plane_id;
  plane->id_crtc_init = drm_plane->crtc_id;
  plane->possible_crtcs = drm_plane->possible_crtcs;
  plane->type = plane_type;

  bool in_formats_supported = plane->props[VT_DRM_PLANE_IN_FORMATS] != 0 &&
                              drm->caps[VT_DRM_CAP_ADDFB2_MODIFIERS];

  VT_TRACE(comp->log,
           "discovering plane %" PRIu32 ": type=%s crtc=%" PRIu32
           " possible_crtcs=0x%" PRIx32 " legacy_formats=%u in_formats=%s.",
           plane_id, _drm_plane_type_name(plane_type), drm_plane->crtc_id,
           drm_plane->possible_crtcs, drm_plane->count_formats,
           in_formats_supported ? "yes" : "no");

  for (size_t i = 0; i < drm_plane->count_formats; ++i) {
    uint32_t format = drm_plane->formats[i];

    const char *format_name = drmGetFormatName(format);

    if (!in_formats_supported && plane_type == DRM_PLANE_TYPE_CURSOR) {

      VT_TRACE(comp->log,
               "plane %" PRIu32 " supports legacy format=%s" PRIx32
               " modifier=LINEAR.",
               plane_id, format_name);

      if (!vt_drm_format_array_push_pair(&plane->formats, format,
                                         DRM_FORMAT_MOD_LINEAR)) {
        return false;
      }
    }

    if (plane_type != DRM_PLANE_TYPE_CURSOR) {
      VT_TRACE(comp->log,
               "plane %" PRIu32 " supports legacy format=%s" PRIx32
               " modifier=INVALID.",
               plane_id, format_name);

      if (!vt_drm_format_array_push_pair(&plane->formats, format,
                                         DRM_FORMAT_MOD_INVALID)) {
        return false;
      }
    }
  }

  if (in_formats_supported) {
    uint64_t in_formats_id;

    if (!drm_kms_props_get_prop(drm_fd, plane->id,
                                plane->props[VT_DRM_PLANE_IN_FORMATS],
                                &in_formats_id) ||
        !in_formats_id) {
      VT_ERROR(comp->log,
               "Failed to get 'IN_FORMATS' property of plane with ID %" PRIu32,
               plane_id);
      return false;
    }

    VT_TRACE(comp->log, "plane %" PRIu32 " has IN_FORMATS blob id=%" PRIu64 ".",
             plane_id, in_formats_id);

    drmModePropertyBlobRes *blob =
        drmModeGetPropertyBlob(drm_fd, in_formats_id);

    if (!blob) {
      VT_ERROR(comp->log,
               "Failed to read 'IN_FORMATS' blob of plane with ID %" PRIu32,
               plane_id);
      return false;
    }

    size_t modifier_count = 0;

    drmModeFormatModifierIterator iter = {0};

    while (drmModeFormatModifierBlobIterNext(blob, &iter)) {
      const char *format_name = drmGetFormatName(iter.fmt);
      char        mod_str[256];
      _modifier_to_str(iter.mod, mod_str, sizeof(mod_str));
      VT_TRACE(comp->log,
               "plane %" PRIu32 " supports format=%s" PRIx32 " modifier=%s.",
               plane_id, format_name, mod_str);

      if (!vt_drm_format_array_push_pair(&plane->formats, iter.fmt, iter.mod)) {
        VT_ERROR(comp->log,
                 "Failed to add DRM format %s"
                 " with modifier 0x%016" PRIx64 " to plane %" PRIu32
                 " format list.",
                 format_name, iter.mod, plane_id);

        drmModeFreePropertyBlob(blob);
        return false;
      }

      modifier_count++;
    }

    VT_TRACE(comp->log,
             "plane %" PRIu32 " IN_FORMATS parsed: %zu format/modifier pairs.",
             plane_id, modifier_count);

    drmModeFreePropertyBlob(blob);
  }

  uint64_t size_hints_id = 0;

  if (plane->props[VT_DRM_PLANE_SIZE_HINTS] != 0 &&
      !drm_kms_props_get_prop(drm_fd, plane->id,
                              plane->props[VT_DRM_PLANE_SIZE_HINTS],
                              &size_hints_id)) {
    VT_ERROR(comp->log,
             "Failed to get 'SIZE_HINTS' property of plane with ID %" PRIu32,
             plane_id);
    return false;
  }

  if (size_hints_id != 0) {
    drmModePropertyBlobRes *blob =
        drmModeGetPropertyBlob(drm_fd, size_hints_id);

    if (!blob) {
      VT_ERROR(comp->log,
               "Failed to read 'SIZE_HINTS' blob of plane with ID %" PRIu32,
               plane_id);
      return false;
    }

    const struct drm_plane_size_hint *size_hints = blob->data;
    size_t size_hints_len = blob->length / sizeof(size_hints[0]);

    if (size_hints_len == 0 ||
        !_drm_plane_init_cursor_sizes(plane, size_hints, size_hints_len)) {
      drmModeFreePropertyBlob(blob);
      return false;
    }

    drmModeFreePropertyBlob(blob);
  } else if (plane->type == DRM_PLANE_TYPE_CURSOR) {
    const struct drm_plane_size_hint size_hint = {
        .width = drm->cursor_w,
        .height = drm->cursor_h,
    };

    if (!_drm_plane_init_cursor_sizes(plane, &size_hint, 1))
      return false;
  }

  return true;
}

static void _drm_liftoff_finish(struct vt_drm_backend_state_t *drm) {
  struct vt_drm_crtc_t *crtc;

  wl_array_for_each(crtc, &drm->crtcs) {
    // also destroys the device's planes
    liftoff_device_destroy(crtc->liftoff_dev);
    crtc->liftoff_dev = NULL;
  }

  struct vt_drm_plane_t *plane;

  wl_array_for_each(plane, &drm->planes) { plane->liftoff_plane = NULL; }
}

static bool _drm_liftoff_init(struct vt_drm_backend_state_t *drm) {
  struct vt_drm_crtc_t *crtc;

  wl_array_for_each(crtc, &drm->crtcs) {
    // liftoff dups the fd itself
    crtc->liftoff_dev = liftoff_device_create(drm->drm_fd);

    if (!crtc->liftoff_dev) {
      VT_ERROR(drm->comp->log, "Failed to create liftoff device for CRTC %u.",
               crtc->id);
      goto fail;
    }

    struct vt_drm_plane_t *plane;

    wl_array_for_each(plane, &drm->planes) {
      // a plane shared between CRTCs goes to the first one only
      if (plane->type == DRM_PLANE_TYPE_CURSOR || plane->liftoff_plane ||
          !(plane->possible_crtcs & (1u << crtc->index)))
        continue;

      plane->liftoff_crtc = crtc;
      plane->liftoff_plane = liftoff_plane_create(crtc->liftoff_dev, plane->id);

      if (!plane->liftoff_plane) {
        VT_ERROR(drm->comp->log,
                 "Failed to create liftoff plane %u for CRTC %u.", plane->id,
                 crtc->id);
        goto fail;
      }
    }
  }

  return true;

fail:
  _drm_liftoff_finish(drm);
  return false;
}

static bool _drm_planes_init(struct vt_drm_backend_state_t *drm) {
  assert(drm && drm->comp && drm->drm_fd >= 0);

  drmModePlaneRes *plane_res = drmModeGetPlaneResources(drm->drm_fd);

  if (!plane_res) {
    int err = errno;
    VT_ERROR(drm->comp->log, "drmModeGetPlaneResources() failed: %s (%d)",
             strerror(err), err);
    return false;
  }

  size_t plane_bytes = plane_res->count_planes * sizeof(struct vt_drm_plane_t);

  struct vt_drm_plane_t *planes = wl_array_add(&drm->planes, plane_bytes);

  if (!planes) {
    VT_ERROR(drm->comp->log, "Out of memory");
    goto fail_planes;
  }

  assert(drm->planes.size / sizeof(*planes) == plane_res->count_planes);

  memset(planes, 0, plane_bytes);

  for (uint32_t i = 0; i < plane_res->count_planes; i++) {
    struct vt_drm_plane_t *plane = &planes[i];
    uint32_t               plane_id = plane_res->planes[i];
    drmModePlane          *drm_plane = drmModeGetPlane(drm->drm_fd, plane_id);

    if (!drm_plane) {
      int err = errno;
      VT_ERROR(drm->comp->log,
               "drmModeGetPlane() for plane ID %" PRIu32 " failed: %s (%d)",
               plane_id, strerror(err), err);
      goto fail_planes;
    }

    if (!_drm_plane_init(drm, plane, drm_plane, &drm->crtcs, plane_id)) {
      goto fail_this_plane;
    }

    drmModeFreePlane(drm_plane);

    continue;
  fail_this_plane:
    drmModeFreePlane(drm_plane);
    goto fail_planes;
  }

  drmModeFreePlaneResources(plane_res);
  return true;

fail_planes:
  drmModeFreePlaneResources(plane_res);
  return false;
}

static bool _drm_init_crtc(struct vt_compositor_t *comp,
                           struct vt_drm_crtc_t *crtc, int drm_fd, uint32_t id,
                           uint32_t index) {
  assert(comp);

  if (!crtc)
    return false;

  // wl_array_add memory is uninitialized
  *crtc = (struct vt_drm_crtc_t){.id = id, .index = index};

  if (!drm_kms_props_get_crtc(drm_fd, id, crtc->props)) {
    memset(crtc->props, 0, sizeof(crtc->props));
    VT_WARN(comp->log,
            "Failed to populate DRM properties of CRTC with ID: %" PRIu32, id);
  }

  return true;
}

static bool _drm_init_crtcs_and_planes(struct vt_drm_backend_state_t *drm) {
  if (!drm || !drm->comp)
    return false;

  struct vt_compositor_t *comp = drm->comp;

  VT_TRACE(comp->log, "Initializing CRTCs");

  drmModeRes *res = drmModeGetResources(drm->drm_fd);

  if (!res) {
    int err = errno;
    VT_ERROR(comp->log, "drmModeGetResources() failed: %s (%d)", strerror(err),
             err);
    return false;
  }

  if (res->count_crtcs == 0) {
    VT_WARN(comp->log, "No CRTCs are available");
    drmModeFreeResources(res);
    return true;
  }

  size_t crtc_bytes = res->count_crtcs * sizeof(struct vt_drm_crtc_t);

  struct vt_drm_crtc_t *crtcs = wl_array_add(&drm->crtcs, crtc_bytes);

  if (!crtcs) {
    VT_ERROR(comp->log, "Out of memory");
    goto fail_resources;
  }

  assert(drm->crtcs.size / sizeof(*crtcs) == (size_t)res->count_crtcs);

  memset(crtcs, 0, crtc_bytes);

  for (int i = 0; i < res->count_crtcs; ++i) {
    uint32_t crtc_id = res->crtcs[i];

    if (!_drm_init_crtc(comp, &crtcs[i], drm->drm_fd, crtc_id, i)) {
      VT_ERROR(comp->log, "Failed to initialize CRTC with ID: %" PRIu32 "\n",
               crtc_id);
      goto fail_crtc;
    }
  }

  if (!_drm_planes_init(drm)) {
    struct vt_drm_plane_t *plane;

    wl_array_for_each(plane, &drm->planes) {
      vt_drm_format_array_free(&plane->formats);
      free(plane->cursor_sizes);
    }
    wl_array_release(&drm->planes);
    wl_array_init(&drm->planes);

    if (drm->impl && drm->impl->atomic) {
      VT_WARN(comp->log,
              "Failed to initialize DRM plane metadata, using legacy KMS.");
      drm->impl = &drm_kms_legacy_impl;
      _drm_update_tearing_cap(drm);
    }
  } else {
    _drm_assign_crtc_planes(drm);

    if (drm->impl->atomic && !_drm_liftoff_init(drm)) {
      VT_WARN(comp->log, "Failed to initialize libliftoff, using legacy KMS.");
      drm->impl = &drm_kms_legacy_impl;
      _drm_update_tearing_cap(drm);
    }
  }

  drmModeFreeResources(res);
  return true;

fail_crtc:
  wl_array_release(&drm->crtcs);
  wl_array_init(&drm->crtcs);

fail_resources:
  drmModeFreeResources(res);
  return false;
}

static struct vt_output_mode_t *
_drm_create_output_mode(struct wl_list *list, drmModeModeInfo *mode_info) {
  if (!list || !mode_info)
    return NULL;

  struct vt_output_mode_t *mode = calloc(1, sizeof(*mode));

  if (!mode)
    return NULL;

  mode->width = mode_info->hdisplay;
  mode->height = mode_info->vdisplay;

  mode->refresh = mode_info->vrefresh * 1000;

  mode->flags = 0;

  if (mode_info->type & DRM_MODE_TYPE_PREFERRED)
    mode->flags |= WL_OUTPUT_MODE_PREFERRED;

  switch (mode_info->flags & DRM_MODE_FLAG_PIC_AR_MASK) {
  case DRM_MODE_FLAG_PIC_AR_4_3:
    mode->aspect_ratio = VT_MODE_PIC_AR_4_3;
    break;

  case DRM_MODE_FLAG_PIC_AR_16_9:
    mode->aspect_ratio = VT_MODE_PIC_AR_16_9;
    break;

  case DRM_MODE_FLAG_PIC_AR_64_27:
    mode->aspect_ratio = VT_MODE_PIC_AR_64_27;
    break;

  case DRM_MODE_FLAG_PIC_AR_256_135:
    mode->aspect_ratio = VT_MODE_PIC_AR_256_135;
    break;

  case DRM_MODE_FLAG_PIC_AR_NONE:
  default:
    mode->aspect_ratio = VT_MODE_PIC_AR_NONE;
    break;
  }

  wl_list_insert(list, &mode->link);

  return mode;
}

static uint32_t _drm_subpixel_to_wl(drmModeSubPixel subpixel) {
  switch (subpixel) {
  case DRM_MODE_SUBPIXEL_HORIZONTAL_RGB:
    return WL_OUTPUT_SUBPIXEL_HORIZONTAL_RGB;
  case DRM_MODE_SUBPIXEL_HORIZONTAL_BGR:
    return WL_OUTPUT_SUBPIXEL_HORIZONTAL_BGR;
  case DRM_MODE_SUBPIXEL_VERTICAL_RGB:
    return WL_OUTPUT_SUBPIXEL_VERTICAL_RGB;
  case DRM_MODE_SUBPIXEL_VERTICAL_BGR:
    return WL_OUTPUT_SUBPIXEL_VERTICAL_BGR;
  case DRM_MODE_SUBPIXEL_NONE:
    return WL_OUTPUT_SUBPIXEL_NONE;
  case DRM_MODE_SUBPIXEL_UNKNOWN:
  default:
    return WL_OUTPUT_SUBPIXEL_UNKNOWN;
  }
}

static const char *_drm_connector_type_name(uint32_t type) {
  switch (type) {
  case DRM_MODE_CONNECTOR_VGA:
    return "VGA";
  case DRM_MODE_CONNECTOR_DVII:
    return "DVI-I";
  case DRM_MODE_CONNECTOR_DVID:
    return "DVI-D";
  case DRM_MODE_CONNECTOR_DVIA:
    return "DVI-A";
  case DRM_MODE_CONNECTOR_Composite:
    return "Composite";
  case DRM_MODE_CONNECTOR_SVIDEO:
    return "SVIDEO";
  case DRM_MODE_CONNECTOR_LVDS:
    return "LVDS";
  case DRM_MODE_CONNECTOR_Component:
    return "Component";
  case DRM_MODE_CONNECTOR_9PinDIN:
    return "DIN";
  case DRM_MODE_CONNECTOR_DisplayPort:
    return "DP";
  case DRM_MODE_CONNECTOR_HDMIA:
    return "HDMI-A";
  case DRM_MODE_CONNECTOR_HDMIB:
    return "HDMI-B";
  case DRM_MODE_CONNECTOR_TV:
    return "TV";
  case DRM_MODE_CONNECTOR_eDP:
    return "eDP";
  case DRM_MODE_CONNECTOR_VIRTUAL:
    return "Virtual";
  case DRM_MODE_CONNECTOR_DSI:
    return "DSI";
#ifdef DRM_MODE_CONNECTOR_DPI
  case DRM_MODE_CONNECTOR_DPI:
    return "DPI";
#endif
  default:
    return "Unknown";
  }
}

static bool _drm_plane_is_assigned(struct vt_drm_backend_state_t *drm,
                                   struct vt_drm_plane_t         *plane) {
  struct vt_drm_crtc_t *crtc;

  wl_array_for_each(crtc, &drm->crtcs) {
    if (crtc->plane_primary == plane || crtc->plane_cursor == plane)
      return true;
  }

  return false;
}

static struct vt_drm_plane_t *
_drm_pick_plane(struct vt_drm_backend_state_t *drm, struct vt_drm_crtc_t *crtc,
                uint32_t type) {
  struct vt_drm_plane_t *fallback = NULL;
  struct vt_drm_plane_t *plane;

  wl_array_for_each(plane, &drm->planes) {
    if (plane->type != type || !(plane->possible_crtcs & (1u << crtc->index)) ||
        _drm_plane_is_assigned(drm, plane)) {
      continue;
    }

    if (plane->id_crtc_init == crtc->id)
      return plane;

    if (!fallback)
      fallback = plane;
  }

  return fallback;
}

static void _drm_assign_crtc_planes(struct vt_drm_backend_state_t *drm) {
  struct vt_drm_crtc_t *crtc;

  wl_array_for_each(crtc, &drm->crtcs) {
    crtc->plane_primary = _drm_pick_plane(drm, crtc, DRM_PLANE_TYPE_PRIMARY);
    crtc->plane_cursor = _drm_pick_plane(drm, crtc, DRM_PLANE_TYPE_CURSOR);
  }
}

static struct vt_drm_crtc_t *_drm_find_crtc(struct vt_drm_backend_state_t *drm,
                                            uint32_t                       id) {
  struct vt_drm_crtc_t *crtc;

  wl_array_for_each(crtc, &drm->crtcs) {
    if (crtc->id == id)
      return crtc;
  }

  return NULL;
}

static struct vt_drm_crtc_t *_drm_pick_crtc(struct vt_drm_backend_state_t *drm,
                                            drmModeConnector *conn) {
  if (!drm || !conn)
    return NULL;

  if (conn->encoder_id) {
    drmModeEncoder *encoder = drmModeGetEncoder(drm->drm_fd, conn->encoder_id);

    if (encoder) {
      struct vt_drm_crtc_t *crtc = _drm_find_crtc(drm, encoder->crtc_id);

      if (crtc && !crtc->in_use &&
          (encoder->possible_crtcs & (1u << crtc->index))) {
        VT_TRACE(
            drm->comp->log,
            "Picked CRTC %" PRIu32 " (index=%" PRIu32 ") for connector %" PRIu32
            " using current encoder %" PRIu32 ".",
            crtc->id, crtc->index, conn->connector_id, encoder->encoder_id);

        drmModeFreeEncoder(encoder);
        return crtc;
      }

      drmModeFreeEncoder(encoder);
    }
  }

  for (int i = 0; i < conn->count_encoders; i++) {
    drmModeEncoder *encoder = drmModeGetEncoder(drm->drm_fd, conn->encoders[i]);

    if (!encoder)
      continue;

    struct vt_drm_crtc_t *crtc;

    wl_array_for_each(crtc, &drm->crtcs) {
      if (!crtc->in_use && (encoder->possible_crtcs & (1u << crtc->index))) {
        VT_TRACE(
            drm->comp->log,
            "Picked CRTC %" PRIu32 " (index=%" PRIu32 ") for connector %" PRIu32
            " using compatible encoder %" PRIu32 ".",
            crtc->id, crtc->index, conn->connector_id, encoder->encoder_id);

        drmModeFreeEncoder(encoder);
        return crtc;
      }
    }

    drmModeFreeEncoder(encoder);
  }

  return NULL;
}

static bool _drm_atomic_output_supported(struct vt_drm_output_state_t *output) {
  if (!output || !output->crtc || !output->crtc->plane_primary)
    return false;

  struct vt_drm_crtc_t  *crtc = output->crtc;
  struct vt_drm_plane_t *plane = crtc->plane_primary;

  return output->conn_props[VT_DRM_CONNECTOR_CRTC_ID] != 0 &&
         crtc->props[VT_DRM_CRTC_ACTIVE] != 0 &&
         crtc->props[VT_DRM_CRTC_MODE_ID] != 0 &&
         plane->props[VT_DRM_PLANE_FB_ID] != 0 &&
         plane->props[VT_DRM_PLANE_CRTC_ID] != 0 &&
         plane->props[VT_DRM_PLANE_CRTC_X] != 0 &&
         plane->props[VT_DRM_PLANE_CRTC_Y] != 0 &&
         plane->props[VT_DRM_PLANE_CRTC_W] != 0 &&
         plane->props[VT_DRM_PLANE_CRTC_H] != 0 &&
         plane->props[VT_DRM_PLANE_SRC_X] != 0 &&
         plane->props[VT_DRM_PLANE_SRC_Y] != 0 &&
         plane->props[VT_DRM_PLANE_SRC_W] != 0 &&
         plane->props[VT_DRM_PLANE_SRC_H] != 0;
}

static bool _drm_keep_scanout(struct vt_drm_output_state_t *state,
                              uint32_t                      fb_id) {
  struct wl_array *frames[] = {&state->current_layers, &state->pending_layers};
  struct vt_drm_layer_state_t *layer, *last = NULL;

  /* a direct shell frame and a server frame both borrow the pool fb.
   * the pending flip can keep the same fb on screen for another frame. */
  for (unsigned i = 0; i < 2; i++) {
    wl_array_for_each(layer, frames[i]) {
      if (!layer->has_fb || layer->fb.id != fb_id)
        continue;

      layer->pool_buffer = NULL;
      layer->fb.cached = true;
      last = layer;
    }
  }

  if (!last)
    return false;

  last->fb.cached = false;
  last->retired = true;
  return true;
}

static void _drm_render_buffer_finish(struct vt_drm_output_state_t *state,
                                      unsigned                      i) {
  struct vt_output_render_buffer_t *buffer = &state->render_buffers[i];

  if (!state->render_bos[i])
    return;

  if (buffer->shell) {
    buffer->shell->buf->target = NULL;
    buffer->shell->buf->retired_target = true;
  }

  if (buffer->unregister)
    buffer->unregister(state->drm_backend->comp->renderer, buffer);

  if (buffer->render_fence_fd >= 0)
    close(buffer->render_fence_fd);

  for (int p = 0; p < buffer->attr.num_planes; p++)
    close(buffer->attr.fds[p]);

  struct vt_drm_framebuffer_t *fb = &state->render_fbs[i];

  if (fb->id && _drm_keep_scanout(state, fb->id)) {
    *fb = (struct vt_drm_framebuffer_t){0};
  } else {
    drm_fb_finish(state->drm_backend, fb);
    gbm_bo_destroy(state->render_bos[i]);
  }

  state->render_bos[i] = NULL;
  *buffer = (struct vt_output_render_buffer_t){.render_fence_fd = -1};
}

static bool _drm_render_buffer_create(struct vt_drm_output_state_t *state,
                                      unsigned i, uint32_t format,
                                      const uint64_t *mods, size_t count) {
  struct vt_drm_backend_state_t *drm = state->drm_backend;
  struct gbm_bo                 *bo = gbm_bo_create_with_modifiers2(
      drm->gbm_dev, state->mode.hdisplay, state->mode.vdisplay, format, mods,
      count, GBM_BO_USE_RENDERING | GBM_BO_USE_SCANOUT);

  if (!bo)
    return false;

  state->render_bos[i] = bo;
  struct vt_output_render_buffer_t *buffer = &state->render_buffers[i];
  buffer->output = state->base;
  buffer->render_fence_fd = -1;
  buffer->single_fd = true;
  struct vt_dmabuf_attr_t *attr = &buffer->attr;
  *attr = (struct vt_dmabuf_attr_t){
      .width = gbm_bo_get_width(bo),
      .height = gbm_bo_get_height(bo),
      .format = gbm_bo_get_format(bo),
      .mod = gbm_bo_get_modifier(bo),
  };
  int planes = gbm_bo_get_plane_count(bo);

  if (planes < 1 || planes > VT_DMABUF_PLANES_CAP ||
      attr->mod == DRM_FORMAT_MOD_INVALID)
    goto fail;

  for (int p = 0; p < planes; p++) {
    if (p && gbm_bo_get_handle_for_plane(bo, p).u32 !=
                 gbm_bo_get_handle_for_plane(bo, 0).u32)
      buffer->single_fd = false;

    attr->fds[p] = gbm_bo_get_fd_for_plane(bo, p);

    if (attr->fds[p] < 0)
      goto fail;

    attr->num_planes++;
    attr->offsets[p] = gbm_bo_get_offset(bo, p);
    attr->strides[p] = gbm_bo_get_stride_for_plane(bo, p);
  }

  if (drm_fb_init_from_gbm(drm, &state->render_fbs[i], bo, NULL))
    return true;

fail:
  _drm_render_buffer_finish(state, i);
  return false;
}

static bool _drm_replace_render_buffer(struct vt_drm_output_state_t *state,
                                       unsigned                      i) {
  struct vt_output_render_buffer_t *buffer = &state->render_buffers[i];
  uint64_t                          mod = buffer->attr.mod;
  uint32_t                          format = buffer->attr.format;

  _drm_render_buffer_finish(state, i);

  if (_drm_render_buffer_create(state, i, format, &mod, 1))
    return true;

  /* a failed allocation leaves an empty slot. keep its layout for retries
   * and for allocating the private lock targets. */
  buffer->attr.format = format;
  buffer->attr.mod = mod;
  return false;
}

static void _drm_retire_render_buffers(struct vt_output_t *output) {
  struct vt_drm_output_state_t *state = output->user_data;

  _drm_layers_finish(state, &state->frame_layers, -1);
  state->layer_plan_valid = false;
  output->scene_cache_valid = false;
  vt_output_invalidate_layer_plan(output);

  /* only the desktop slots were exported. leave private lock targets alone. */
  for (unsigned i = 0; i < VT_OUTPUT_POOL_SIZE; i++) {
    if (output->render_buffer == &state->render_buffers[i])
      output->render_buffer = NULL;

    if (!_drm_replace_render_buffer(state, i))
      VT_WARN(state->drm_backend->comp->log,
              "Failed to replace output buffer %u.", i);
  }

  vt_output_damage_whole(output);
}

static void _drm_repaint_failed(struct vt_output_t *output) {
  struct vt_drm_output_state_t  *state = output->user_data;
  struct vt_drm_backend_state_t *drm = state->drm_backend;
  struct vt_drm_layer_state_t   *layer;

  if (state->pending_valid || state->flip_inflight || drm->comp->suspended)
    return;

  /* don't leave a former shell's writable frame on screen if repaint fails */
  wl_array_for_each(layer, &state->current_layers) {
    if (!layer->retired)
      continue;

    if (!drm->impl->disable(drm, state)) {
      VT_ERROR(drm->comp->log, "Failed to disable retired scanout.");
      return;
    }

    _drm_release_all_layers(output);
    state->needs_modeset = true;
    return;
  }
}

static struct vt_output_render_buffer_t *
_drm_acquire_render_buffer(struct vt_output_t *output, bool shell) {
  struct vt_drm_output_state_t *state = output->user_data;
  bool locked = state->drm_backend->comp->session_lock.active;

  if (output->n_render_buffers < VT_OUTPUT_POOL_SIZE || (shell && locked) ||
      (!shell && (state->flip_inflight || state->pending_valid)))
    return NULL;

  /* a shell can keep its DMA-BUF fds across session locks. never put lock
   * screen pixels in a buffer we share with it. */
  unsigned start = locked ? VT_OUTPUT_POOL_SIZE : 0;
  unsigned count = locked ? 2 : VT_OUTPUT_POOL_SIZE;

  for (unsigned i = 0; i < count; i++) {
    unsigned index = start + (locked ? i : (state->render_next + i) % count);
    struct vt_output_render_buffer_t *buffer = &output->render_buffers[index];

    if (buffer->busy || buffer->lent ||
        (buffer->shell && buffer->shell->buf->uses))
      continue;

    if (index < VT_OUTPUT_POOL_SIZE && !state->render_bos[index] &&
        !_drm_replace_render_buffer(state, index))
      continue;

    if (index == output->n_render_buffers) {
      const struct vt_dmabuf_attr_t *layout = &output->render_buffers[0].attr;

      if (!_drm_render_buffer_create(state, index, layout->format, &layout->mod,
                                     1))
        return NULL;

      output->n_render_buffers++;
    }

    if (buffer->render_fence_fd >= 0) {
      struct pollfd fence = {.fd = buffer->render_fence_fd, .events = POLLIN};

      /* a dropped frame can still be rendering */
      if (poll(&fence, 1, 0) <= 0 || !(fence.revents & POLLIN))
        continue;

      close(buffer->render_fence_fd);
      buffer->render_fence_fd = -1;
    }

    if (!locked)
      state->render_next = (index + 1) % count;

    buffer->ready = false;
    return buffer;
  }

  return NULL;
}

static void _drm_render_pool_finish(struct vt_drm_output_state_t *state) {
  vt_output_invalidate_layer_plan(state->base);

  for (unsigned i = 0; i < VT_OUTPUT_POOL_SIZE + 2; i++)
    _drm_render_buffer_finish(state, i);

  state->base->render_buffers = NULL;
  state->base->render_buffer = NULL;
  state->base->n_render_buffers = 0;
}

static bool _drm_render_pool_create(struct vt_drm_output_state_t *state) {
  struct vt_drm_backend_state_t *drm = state->drm_backend;
  struct vt_output_t            *output = state->base;
  struct vt_renderer_t          *renderer = drm->comp->renderer;
  struct wl_array                formats;
  wl_array_init(&formats);

  /* let GBM choose among layouts both Vulkan and the primary plane support */
  if (!renderer->impl.query_render_formats(renderer, &formats))
    goto fail;

  struct vt_drm_format_t *fmt;

  wl_array_for_each(fmt, &formats) {
    size_t    count = vt_drm_format_mod_count(fmt);
    uint64_t *mods = calloc(count, sizeof(*mods));

    if (!mods)
      goto fail;

    size_t                           n = 0;
    struct vt_drm_format_modifier_t *mod;

    wl_array_for_each(mod, &fmt->mods) {
      if (!drm->caps[VT_DRM_CAP_ADDFB2_MODIFIERS] &&
          mod->mod != DRM_FORMAT_MOD_LINEAR)
        continue;

      if (_drm_plane_has_format(state->crtc->plane_primary, fmt->format,
                                mod->mod) ||
          (mod->mod == DRM_FORMAT_MOD_LINEAR &&
           _drm_plane_has_format(state->crtc->plane_primary, fmt->format,
                                 DRM_FORMAT_MOD_INVALID)))
        mods[n++] = mod->mod;
    }

    bool complete = n > 0;

    for (unsigned i = 0; complete && i < VT_OUTPUT_POOL_SIZE; i++)
      complete = _drm_render_buffer_create(state, i, fmt->format, mods, n);

    free(mods);

    if (complete) {
      output->render_buffers = state->render_buffers;
      output->n_render_buffers = VT_OUTPUT_POOL_SIZE;
      output->format = fmt->format;
      VT_TRACE(drm->comp->log,
               "allocated 3 output buffers: format=0x%08" PRIx32
               " modifier=0x%016" PRIx64 ".",
               fmt->format, state->render_buffers[0].attr.mod);
      vt_drm_format_array_free(&formats);
      return true;
    }

    _drm_render_pool_finish(state);
  }

fail:
  vt_drm_format_array_free(&formats);
  _drm_render_pool_finish(state);
  VT_ERROR(drm->comp->log,
           "no shared render/scanout buffer layout for connector %u.",
           state->conn_id);
  return false;
}

static bool _drm_create_output_for_device(struct vt_drm_backend_state_t *drm,
                                          struct vt_output_t            *output,
                                          void                          *data) {
  if (!drm || !drm->comp || !drm->res || !output || !data)
    return false;

  struct vt_compositor_t *comp = drm->comp;
  drmModeConnector       *conn = data;

  VT_TRACE(comp->log, "Creating DRM internal output.");

  if (!(output->user_data =
            VT_ALLOC(drm->comp, sizeof(struct vt_drm_output_state_t)))) {
    return false;
  }
  memset(output->user_data, 0, sizeof(struct vt_drm_output_state_t));

  struct vt_drm_output_state_t *drm_output =
      BACKEND_DATA(output, struct vt_drm_output_state_t);
  drm_output->base = output;
  drm_output->drm_backend = drm;
  wl_array_init(&drm_output->current_layers);
  wl_array_init(&drm_output->pending_layers);
  wl_array_init(&drm_output->frame_layers);
  wl_array_init(&drm_output->layer_plan);
  wl_array_init(&drm_output->scanout_formats);
  wl_array_init(&drm_output->scanout_eligibility);
  wl_array_init(&drm_output->liftoff_layers);
  drm_output->pending_out_fence_fd = -1;
  drm_output->flip_probe_writer_fd = -1;

  wl_list_init(&output->physical.modes);
  wl_list_init(&output->presented_surfaces);

  const drmModeModeInfo *selected_drm = _drm_pick_output_mode(conn);

  if (!selected_drm) {
    VT_ERROR(comp->log, "Connector %u has no modes", conn->connector_id);
    return false;
  }

  struct vt_output_mode_t *selected = NULL;

  for (int j = 0; j < conn->count_modes; j++) {
    drmModeModeInfo         *drm_mode = &conn->modes[j];
    struct vt_output_mode_t *mode =
        _drm_create_output_mode(&output->physical.modes, drm_mode);

    if (!mode)
      return false;

    if (drm_mode == selected_drm)
      selected = mode;
  }

  selected->flags |= WL_OUTPUT_MODE_CURRENT;

  drm_output->conn_id = conn->connector_id;
  drm_output->mode = *selected_drm;
  output->presentation_refresh_ns = _drm_mode_refresh_ns(&drm_output->mode);
  drm_output->needs_modeset = true;
  drm_output->connector_seen = true;

  drm_output->crtc = _drm_pick_crtc(drm, conn);

  if (!drm_output->crtc) {
    VT_ERROR(comp->log, "Failed to find CRTC for connector %u",
             drm_output->conn_id);
    return false;
  }
  drm_output->crtc->in_use = true;

  if (drm->impl->atomic) {
    if (!drm_kms_props_get_connector(drm->drm_fd, drm_output->conn_id,
                                     drm_output->conn_props) ||
        !_drm_atomic_output_supported(drm_output)) {
      VT_WARN(comp->log,
              "Atomic properties are incomplete for connector %u, using legacy "
              "KMS.",
              drm_output->conn_id);
      drm->impl = &drm_kms_legacy_impl;
      _drm_update_tearing_cap(drm);
    }
  }

  if (!drm_output->crtc->plane_cursor) {
    VT_WARN(comp->log,
            "CRTC %" PRIu32
            " does not have a cursor plane. Using software cursor on output %p",
            drm_output->crtc->id, (void *)output);
    output->cursor_mode = VT_CURSOR_MODE_SOFTWARE;
  } else if (getenv("VT_DRM_NO_HARDWARE_CURSOR")) {
    VT_TRACE(comp->log,
             "Hardware cursor was disabled by the environment. Using software "
             "cursor on output %p",
             (void *)output);
    output->cursor_mode = VT_CURSOR_MODE_SOFTWARE;
  } else {
    VT_TRACE(comp->log,
             "CRTC %" PRIu32
             " has a cursor plane. Using hardware cursor on output %p",
             drm_output->crtc->id, (void *)output);
    output->cursor_mode = VT_CURSOR_MODE_HARDWARE;
  }

  struct vt_drm_backend_master_state_t *drm_master =
      BACKEND_DATA(output->backend, struct vt_drm_backend_master_state_t);

  if (!drm_master || !drm_master->main_drm || !drm_master->main_drm->gbm_dev)
    return false;

  uint32_t usage = GBM_BO_USE_RENDERING;

  if (drm_master->main_drm == drm)
    usage |= GBM_BO_USE_SCANOUT;
  else
    usage |= GBM_BO_USE_LINEAR;

  const uint32_t desired_format = comp->renderer->_desired_render_buffer_format;

  /* We create all GBM surfaces with the main DRM device, we do not support
   * setups where multiple GPUs render to separate outputs */
  if (comp->renderer->impl.query_render_formats) {
    if (drm != drm_master->main_drm || !_drm_render_pool_create(drm_output))
      return false;
  } else {
    drm_output->gbm_surf = gbm_surface_create(
        drm_master->main_drm->native_handle, drm_output->mode.hdisplay,
        drm_output->mode.vdisplay, desired_format, usage);

    if (!drm_output->gbm_surf) {
      VT_ERROR(
          comp->log,
          "cannot create GBM surface (%ux%u@%u) for output on connector %i "
          "for rendering.",
          drm_output->mode.hdisplay, drm_output->mode.vdisplay,
          drm_output->mode.vrefresh, drm_output->conn_id);
      return false;
    }
  }

  VT_TRACE(comp->log, "Acknowledged connector: %u, CRTC %u, mode %ux%u@%u (%p)",
           drm_output->conn_id, drm_output->crtc->id, drm_output->mode.hdisplay,
           drm_output->mode.vdisplay, drm_output->mode.vrefresh,
           (void *)output);

  output->needs_repaint = true;
  output->refresh_rate = selected->refresh;
  output->native_window = drm_output->gbm_surf;

  if (!output->n_render_buffers)
    output->format = desired_format;
  output->id = drm_output->conn_id;

  output->physical.mm_width = conn->mmWidth;
  output->physical.mm_height = conn->mmHeight;
  output->physical.subpixel = _drm_subpixel_to_wl(conn->subpixel);
  output->physical.transform = WL_OUTPUT_TRANSFORM_NORMAL;
  output->current_scale = 1;

  output->physical.make = strdup("Unknown");
  output->physical.model = strdup("Unknown");
  output->physical.serial_number = NULL;

  /* manually set the output's dimensions to temporarily store them for the
   * later vt_output_init_geom() */
  output->width = selected->width;
  output->height = selected->height;

  const char *type_name = _drm_connector_type_name(conn->connector_type);
  char        name[64];
  snprintf(name, sizeof(name), "%s-%u", type_name, conn->connector_type_id);
  output->physical.name = strdup(name);

  if (!output->physical.make || !output->physical.model ||
      !output->physical.name) {
    VT_ERROR(comp->log, "Failed to allocate DRM output metadata.");
    return false;
  }

  wl_list_insert(&drm->outputs, &output->link_local);
  wl_list_insert(&drm->comp->outputs, &output->link_global);

  if (!vt_proto_wl_output_init(output)) {
    VT_ERROR(comp->log, "Failed to create wl_output global for output.");
    return false;
  }

  if (drm->impl->atomic) {
    if (!(drm_output->liftoff_output = liftoff_output_create(
              drm_output->crtc->liftoff_dev, drm_output->crtc->id))) {
      VT_ERROR(comp->log, "Failed to create liftoff output for output.");
      return false;
    }

    if (!(drm_output->liftoff_composition_layer =
              liftoff_layer_create(drm_output->liftoff_output))) {
      VT_ERROR(comp->log,
               "Failed to create liftoff composition layer for output.");
      return false;
    }
    liftoff_output_set_composition_layer(drm_output->liftoff_output,
                                         drm_output->liftoff_composition_layer);
  }

  if (drm_output->gbm_surf && getenv("VT_GL_DRM_FLIP_PROBE")) {
    drm_output->flip_probe_timer = wl_event_loop_add_timer(
        comp->wl.evloop, _drm_probe_pending_flip, drm_output);

    if (!drm_output->flip_probe_timer)
      VT_WARN(comp->log, "Failed to create GL/DRM flip probe for CRTC %u.",
              drm_output->crtc->id);
  }

  return true;
}

static bool _drm_resources_init(struct vt_drm_backend_state_t *drm) {
  if (!drm || !drm->comp || drm->drm_fd < 0)
    return false;

  struct vt_compositor_t *comp = drm->comp;

  drm->res = drmModeGetResources(drm->drm_fd);

  if (!drm->res) {
    VT_ERROR(comp->log, "Failed to get DRM resources: %s", strerror(errno));
    return false;
  }

  if (!_drm_init_crtcs_and_planes(drm)) {
    if (drm->impl->atomic) {
      VT_WARN(comp->log,
              "Failed to initialize atomic plane metadata, using legacy KMS.");
      drm->impl = &drm_kms_legacy_impl;
      _drm_update_tearing_cap(drm);
    }

    struct vt_drm_plane_t *plane;

    wl_array_for_each(plane, &drm->planes) {
      vt_drm_format_array_free(&plane->formats);
      free(plane->cursor_sizes);
    }
    wl_array_release(&drm->planes);
    wl_array_init(&drm->planes);

    if (drm->crtcs.size == 0)
      return false;
  }

  return _drm_scan_connectors(drm);
}

static struct vt_output_t *_drm_find_output(struct vt_drm_backend_state_t *drm,
                                            uint32_t conn_id) {
  struct vt_output_t *output;

  wl_list_for_each(output, &drm->outputs, link_local) {
    if (!output->user_data)
      continue;

    struct vt_drm_output_state_t *drm_output =
        BACKEND_DATA(output, struct vt_drm_output_state_t);

    if (drm_output->conn_id == conn_id)
      return output;
  }

  return NULL;
}

static bool _drm_scan_connectors(struct vt_drm_backend_state_t *drm) {
  if (!drm || !drm->comp)
    return false;

  drmModeRes *res = drmModeGetResources(drm->drm_fd);

  if (!res) {
    VT_ERROR(drm->comp->log, "Failed to get DRM resources: %s",
             strerror(errno));
    return false;
  }

  if (drm->res)
    drmModeFreeResources(drm->res);
  drm->res = res;

  struct vt_output_t *output;

  wl_list_for_each(output, &drm->outputs, link_local) {
    if (!output->user_data)
      continue;
    BACKEND_DATA(output, struct vt_drm_output_state_t)->connector_seen = false;
  }

  for (int i = 0; i < drm->res->count_connectors; i++) {
    uint32_t          connector_id = drm->res->connectors[i];
    drmModeConnector *conn = drmModeGetConnector(drm->drm_fd, connector_id);

    if (!conn)
      continue;

    if (conn->connection != DRM_MODE_CONNECTED || conn->count_modes == 0) {
      drmModeFreeConnector(conn);
      continue;
    }

    output = _drm_find_output(drm, connector_id);

    if (output) {
      BACKEND_DATA(output, struct vt_drm_output_state_t)->connector_seen = true;
      drmModeFreeConnector(conn);
      continue;
    }

    output = vt_output_init(drm->backend, &drm_output_impl);

    if (!output) {
      drmModeFreeConnector(conn);
      continue;
    }

    pixman_region32_init(&output->damage);

    if (!_drm_create_output_for_device(drm, output, conn)) {
      VT_ERROR(drm->comp->log, "Failed to initialize connector %u.",
               connector_id);
      drmModeFreeConnector(conn);

      if (output->user_data)
        _drm_destroy_output_for_device(drm, output);

      continue;
    }

    struct vt_drm_output_state_t *drm_output =
        BACKEND_DATA(output, struct vt_drm_output_state_t);

    if (!drm->comp->renderer->impl.setup_renderable_output ||
        !drm->comp->renderer->impl.setup_renderable_output(drm->comp->renderer,
                                                           output)) {
      VT_ERROR(drm->comp->log, "Failed to setup renderable DRM output %p.",
               (void *)output);
      drmModeFreeConnector(conn);
      _drm_destroy_output_for_device(drm, output);
      continue;
    }

    drm_output->renderable_setup = true;

    if (!vt_output_init_geom(output, (uint32_t)output->width,
                             (uint32_t)output->height)) {
      drmModeFreeConnector(conn);
      _drm_destroy_output_for_device(drm, output);
      continue;
    }

    if (output->scale_120 != 120)
      output->cursor_mode = VT_CURSOR_MODE_SOFTWARE;

    if (output->backend->on_output_change)
      output->backend->on_output_change(output->backend, output);

    drmModeFreeConnector(conn);
  }

  struct vt_output_t *tmp;

  wl_list_for_each_safe(output, tmp, &drm->outputs, link_local) {
    if (!output->user_data)
      continue;

    struct vt_drm_output_state_t *drm_output =
        BACKEND_DATA(output, struct vt_drm_output_state_t);

    if (drm_output->connector_seen)
      continue;

    output->needs_repaint = false;

    if (drm_output->flip_inflight)
      continue;

    _drm_destroy_output_for_device(drm, output);
  }

  return true;
}

static void _drm_on_drm_change(struct wl_listener *listener, void *data) {
  if (!listener || !data)
    return;

  struct vt_drm_backend_master_state_t *master =
      wl_container_of(listener, master, drm_change_listener);
  struct vt_session_drm_event_t *event = data;

  struct vt_drm_backend_state_t *drm;

  wl_list_for_each(drm, &master->backends, link) {
    if (!drm->dev || !drm->dev->path[0] || !event->device_node_name)
      continue;

    const char *node = strrchr(drm->dev->path, '/');
    node = node ? node + 1 : drm->dev->path;

    if (strcmp(node, event->device_node_name) != 0)
      continue;

    _drm_invalidate_device_scanout_formats(drm);
    VT_TRACE(master->comp->log, "Rescanning DRM connectors on %s.",
             drm->dev->path);

    if (_drm_scan_connectors(drm) && master->comp->have_proto_dmabuf) {
      /* Connector changes need re-evaluation of per-output and per-surface
       * feedback*/
      struct vt_output_t *output;

      wl_list_for_each(output, &drm->outputs, link_local) {
        vt_proto_linux_dmabuf_v1_invalidate_output_feedback(output);
      }
      struct vt_surface_t *surface;

      wl_list_for_each(surface, &master->comp->surfaces, link) {
        vt_proto_linux_dmabuf_v1_update_surface_feedback(surface);
      }
      /* schedule fucking repaint */
      struct vt_output_t *output_global;

      wl_list_for_each(output_global, &drm->outputs, link_global) {
        vt_comp_schedule_repaint(master->comp, output_global);
      }
    }
    break;
  }
}

static void _drm_output_move_cursor(struct vt_output_t *output, int32_t x,
                                    int32_t y) {
  VT_PROFILE_SCOPE();
  assert(output);

  if (output->cursor_mode != VT_CURSOR_MODE_HARDWARE)
    return;

  struct vt_drm_output_state_t *drm_output =
      BACKEND_DATA(output, struct vt_drm_output_state_t);

  assert(drm_output && drm_output->base && drm_output->drm_backend);

  struct vt_drm_cursor_state_t *cursor = &drm_output->cursor;

  int32_t old_x = cursor->x;
  int32_t old_y = cursor->y;
  bool    old_visible = cursor->visible;

  cursor->x = x;
  cursor->y = y;

  _drm_output_cursor_update_visibility(output, cursor);

  if (!old_visible && !cursor->visible)
    return;

  bool changed = old_x != cursor->x || old_y != cursor->y ||
                 old_visible != cursor->visible;

  if (!changed)
    return;

  VT_TRACE(drm_output->drm_backend->comp->log,
           "DRM cursor moved on output=%p CRTC=%" PRIu32
           " from [x: %d, y: %d, visible: %d] "
           "to [x: %d, y: %d, visible: %d].",
           (void *)output, drm_output->crtc->id, old_x, old_y, old_visible,
           cursor->x, cursor->y, cursor->visible);

  vt_comp_schedule_cursor_commit(output->backend->comp, output);
}

static bool _drm_output_update_cursor_image(struct vt_output_t     *output,
                                            struct vt_buffer_use_t *use) {
  VT_PROFILE_SCOPE();
  assert(output);

  if (output->cursor_mode != VT_CURSOR_MODE_HARDWARE)
    return true;

  struct vt_drm_output_state_t *drm_output =
      BACKEND_DATA(output, struct vt_drm_output_state_t);

  assert(drm_output && drm_output->drm_backend);

  struct vt_drm_backend_state_t *drm = drm_output->drm_backend;
  struct vt_drm_cursor_state_t  *cursor = &drm_output->cursor;

  if (!use || !use->buf) {
    VT_TRACE(drm->comp->log,
             "DRM cursor image cleared on output=%p CRTC=%" PRIu32
             "; disabling hardware cursor.",
             (void *)drm_output->base, drm_output->crtc->id);

    if (cursor->image)
      drm_cursor_image_unref(&cursor->image);

    cursor->visible = false;

    vt_comp_schedule_cursor_commit(output->backend->comp, output);

    return true;
  }

  struct vt_drm_cursor_image_t *next_image = calloc(1, sizeof(*next_image));

  if (!next_image)
    return false;

  next_image->drm = drm;
  /* allocation owns the initial reference */
  next_image->refcount = 1;

  struct vt_surface_t *surf = vt_seat_get_cursor_image(drm->comp->seat).surf;

  if ((surf && (vt_surface_has_buffer_mapping(surf) ||
                surf->applied.alpha_factor != UINT32_MAX)) ||
      !_drm_import_cursor_image(drm_output, use, next_image)) {
    /* clean up every partially created resource */
    drm_cursor_image_unref(&next_image);

    if (cursor->image)
      drm_cursor_image_unref(&cursor->image);

    VT_TRACE(drm->comp->log,
             "Failed to import cursor image for output=%p CRTC=%" PRIu32
             "; falling back to software cursor.",
             (void *)output, drm_output->crtc->id);

    cursor->visible = false;

    output->cursor_mode = VT_CURSOR_MODE_SOFTWARE;
    vt_output_damage_whole(output);

    return false;
  }

  if (cursor->image)
    drm_cursor_image_unref(&cursor->image);

  /* move reference */
  cursor->image = next_image;

  _drm_output_cursor_update_visibility(output, cursor);

  output->cursor_mode = VT_CURSOR_MODE_HARDWARE;
  vt_comp_schedule_cursor_commit(output->backend->comp, output);

  return true;
}

static bool _drm_import_cursor_image(struct vt_drm_output_state_t *drm_output,
                                     struct vt_buffer_use_t       *use,
                                     struct vt_drm_cursor_image_t *next) {
  VT_PROFILE_SCOPE();
  assert(drm_output && drm_output->drm_backend && drm_output->crtc);

  assert(use && use->buf);

  struct vt_drm_backend_state_t *drm = drm_output->drm_backend;
  struct vt_drm_plane_t         *plane = drm_output->crtc->plane_cursor;

  if (!plane || plane->type != DRM_PLANE_TYPE_CURSOR)
    return false;

  struct vt_buffer_t *buf = use->buf;

  /* DMABUF path. In principle, clients could have dmabuf cursors, which would
   * be the fastest import. However, the overwhelming majority of clients use
   * SHM */
  struct vt_dmabuf_attr_t dmabuf = {0};

  if (vt_buffer_get_dmabuf(buf, &dmabuf) &&
      dmabuf.format == DRM_FORMAT_ARGB8888 &&
      dmabuf.mod == DRM_FORMAT_MOD_LINEAR &&
      _drm_plane_has_format(plane, DRM_FORMAT_ARGB8888,
                            DRM_FORMAT_MOD_LINEAR)) {
    /* We force ARGB and LINEAR for DMABUF cursors */

    bool size_supported = false;

    for (size_t i = 0; i < plane->n_cursor_sizes; i++) {
      if (plane->cursor_sizes[i].width == dmabuf.width &&
          plane->cursor_sizes[i].height == dmabuf.height) {
        size_supported = true;
        break;
      }
    }

    if (size_supported && drm_fb_init_from_buffer(drm, &next->fb, buf)) {
      next->has_fb = true;
      next->use = vt_buffer_use_ref(use);

      if (!next->use) {
        drm_fb_finish(drm, &next->fb);
        return false;
      }

      next->width = dmabuf.width;
      next->height = dmabuf.height;

      VT_TRACE(drm->comp->log,
               "cursor image direct: buffer=%p fb=%" PRIu32
               " size=%ux%u AR24 LINEAR",
               (void *)buf, next->fb.id, next->width, next->height);

      return true;
    }
  }
  /* SHM path. Copy the client pixels into the GBM bo */
  struct vt_shm_attr_t shm = {0};

  if (!vt_buffer_get_shm(buf, &shm)) {
    VT_TRACE(drm->comp->log,
             "cursor image buffer=%p is neither directly scanout-capable "
             "DMABUF nor CPU-readable SHM",
             (void *)buf);
    return false;
  }

  if (!shm.data || shm.width <= 0 || shm.height <= 0 || shm.stride <= 0)
    return false;

  /* Pick viable supported hardware cursor size */
  uint32_t bo_width = 0;
  uint32_t bo_height = 0;

  for (size_t i = 0; i < plane->n_cursor_sizes; i++) {
    uint32_t w = plane->cursor_sizes[i].width;
    uint32_t h = plane->cursor_sizes[i].height;

    // shm dims checked positive above
    if (w < (uint32_t)shm.width || h < (uint32_t)shm.height)
      continue;

    if (bo_width == 0 || (uint64_t)w * h < (uint64_t)bo_width * bo_height) {
      bo_width = w;
      bo_height = h;
    }
  }

  if (bo_width == 0 || bo_height == 0) {
    VT_TRACE(drm->comp->log, "cursor %ux%u exceeds hardware cursor size",
             shm.width, shm.height);
    return false;
  }

  next->bo =
      gbm_bo_create(drm->gbm_dev, bo_width, bo_height, GBM_FORMAT_ARGB8888,
                    GBM_BO_USE_CURSOR | GBM_BO_USE_WRITE);

  if (!next->bo) {
    VT_WARN(drm->comp->log, "failed to allocate %ux%u cursor GBM BO", bo_width,
            bo_height);
    return false;
  }

  uint32_t dst_stride = 0;
  void    *map_data = NULL;

  uint8_t *dst = gbm_bo_map(next->bo, 0, 0, bo_width, bo_height,
                            GBM_BO_TRANSFER_WRITE, &dst_stride, &map_data);

  if (!dst) {
    VT_WARN(drm->comp->log, "failed to map cursor GBM BO");
    gbm_bo_destroy(next->bo);
    return false;
  }

  /* The entire hardware cursor BO must be transparent outside the actual
   * cursor image */
  for (uint32_t y = 0; y < bo_height; y++)
    memset(dst + (size_t)y * dst_stride, 0, dst_stride);

  const uint8_t *src = shm.data;

  switch (shm.format) {

  case WL_SHM_FORMAT_ARGB8888:
    for (int32_t y = 0; y < shm.height; y++) {
      memcpy(dst + (size_t)y * dst_stride, src + (size_t)y * shm.stride,
             (size_t)shm.width * 4);
    }
    break;
  case WL_SHM_FORMAT_XRGB8888:
    /* XRGB -> ARGB. Cursor planes require meaningful alpha, so we force
     * fully opaque alpha */
    for (int32_t y = 0; y < shm.height; y++) {
      const uint32_t *src_row =
          (const uint32_t *)(src + (size_t)y * shm.stride);

      uint32_t *dst_row = (uint32_t *)(dst + (size_t)y * dst_stride);

      for (int32_t x = 0; x < shm.width; x++)
        dst_row[x] = src_row[x] | 0xff000000u;
    }
    break;
  default:
    VT_TRACE(drm->comp->log, "unsupported SHM cursor format=0x%08" PRIx32,
             shm.format);
    break;
  }

  gbm_bo_unmap(next->bo, map_data);

  /* The created vt_drm_framebuffer_t will not cleanup this GBM bo at
   * drm_fb_finish() as it is standalone and not owned by a GBM surface.
   * _drm_cursor_image_finish() thus manually destroys the GBO bo */
  if (!drm_fb_init_from_gbm(drm, &next->fb, next->bo, NULL)) {
    VT_WARN(drm->comp->log, "failed to create KMS FB for cursor BO");

    gbm_bo_destroy(next->bo);
    return false;
  }

  next->has_fb = true;

  /* size is full hardware cursor size (not image size)*/
  next->width = bo_width;
  next->height = bo_height;

  VT_TRACE(drm->comp->log,
           "cursor image copied: surface=%p %ux%u -> "
           "BO=%ux%u fb=%" PRIu32 " AR24",
           (void *)buf, shm.width, shm.height, bo_width, bo_height,
           next->fb.id);

  return true;
}

static void
_drm_take_commited_cursor_image(struct vt_drm_output_state_t *drm_output,
                                struct vt_drm_kms_commit_t   *commit) {
  VT_PROFILE_SCOPE();
  assert(drm_output && commit);
  assert(!drm_output->pending_valid);
  assert(commit->cursor_submitted);

  if (drm_output->pending_cursor_image)
    drm_cursor_image_unref(&drm_output->pending_cursor_image);

  drm_output->pending_cursor_image = commit->cursor_image;
  drm_output->have_pending_cursor_image = true;

  commit->cursor_image = NULL;
  commit->cursor_submitted = false;
}

static void
_drm_output_cursor_update_visibility(struct vt_output_t           *output,
                                     struct vt_drm_cursor_state_t *cursor) {
  VT_PROFILE_SCOPE();
  const struct vt_drm_cursor_image_t *image = cursor->image;

  cursor->visible =
      image && image->has_fb && cursor->x + (int32_t)image->width > 0 &&
      cursor->y + (int32_t)image->height > 0 &&
      cursor->x < (int32_t)output->width && cursor->y < (int32_t)output->height;
}

static bool _drm_destroy_output_for_device(struct vt_drm_backend_state_t *drm,
                                           struct vt_output_t *output) {
  if (!drm || !drm->comp)
    return false;

  if (!output || !output->user_data)
    return false;

  VT_TRACE(drm->comp->log, "Destroying output %p.\n", (void *)output);

  struct vt_drm_output_state_t *drm_output =
      BACKEND_DATA(output, struct vt_drm_output_state_t);

  if (!drm->comp->suspended && drm->impl && drm_output->crtc)
    drm->impl->disable(drm, drm_output);

  _drm_release_all_layers(output);

  if (drm_output->flip_probe_timer) {
    wl_event_source_remove(drm_output->flip_probe_timer);
    drm_output->flip_probe_timer = NULL;
  }

  vt_drm_format_array_free(&drm_output->scanout_formats);
  wl_array_release(&drm_output->scanout_eligibility);

  if (drm_output->composition_test_fb.id) {
    struct gbm_bo *bo = drm_output->composition_test_fb._gbm_bo;
    drm_fb_finish(drm, &drm_output->composition_test_fb);
    gbm_bo_destroy(bo);
  }

  if (drm_output->cursor.image)
    drm_cursor_image_unref(&drm_output->cursor.image);

  if (drm->impl->atomic) {
    _drm_output_finish_liftoff_layers(drm_output);

    if (drm_output->liftoff_composition_layer) {
      liftoff_layer_destroy(drm_output->liftoff_composition_layer);
      drm_output->liftoff_composition_layer = NULL;
    }

    if (drm_output->liftoff_output) {
      liftoff_output_destroy(drm_output->liftoff_output);
      drm_output->liftoff_output = NULL;
    }
  }

  if (drm_output->crtc)
    drm_output->crtc->in_use = false;

  if (drm_output->gbm_surf || output->n_render_buffers) {
    if (drm_output->renderable_setup && drm->comp->renderer &&
        drm->comp->renderer->impl.destroy_renderable_output &&
        !drm->comp->renderer->impl.destroy_renderable_output(
            drm->comp->renderer, output)) {
      VT_WARN(drm->comp->log, "Failed to destroy renderable DRM output %p.",
              (void *)output);
    }
    drm_output->renderable_setup = false;

    _drm_render_pool_finish(drm_output);

    if (drm_output->gbm_surf)
      gbm_surface_destroy(drm_output->gbm_surf);
    drm_output->gbm_surf = NULL;
  }

  vt_output_fini(output);

  if (output->backend->on_output_change)
    output->backend->on_output_change(output->backend, output);

  vt_proto_linux_dmabuf_v1_forget_output_feedback(output);

  return true;
}

static bool _drm_terminate_for_device(struct vt_drm_backend_state_t *drm) {
  if (!drm || !drm->comp)
    return false;
  struct vt_compositor_t *comp = drm->comp;

  // teardown goes on regardless, the warning is the only signal
  if (!comp->suspended && drm->drm_fd >= 0)
    _drm_drain_flips(drm);

  if (drm->res)
    drmModeFreeResources(drm->res);
  drm->res = NULL;

  struct vt_output_t *output, *tmp;

  wl_list_for_each_safe(output, tmp, &drm->outputs, link_local) {
    if (output->user_data)
      _drm_frame_stats_log(BACKEND_DATA(output, struct vt_drm_output_state_t));
    _drm_destroy_output_for_device(drm, output);
  }

  // main thread load next to the vblank stats tells CPU from GPU stalls
  struct rusage ru;

  if (getrusage(RUSAGE_SELF, &ru) == 0)
    VT_INFO(comp->log, "CPU time: user %.2fs, sys %.2fs.",
            ru.ru_utime.tv_sec + ru.ru_utime.tv_usec / 1e6,
            ru.ru_stime.tv_sec + ru.ru_stime.tv_usec / 1e6);
  vt_proto_linux_drm_syncobj_v1_log_stats();

  _drm_liftoff_finish(drm);

  struct vt_drm_plane_t *plane;

  wl_array_for_each(plane, &drm->planes) {
    vt_drm_format_array_free(&plane->formats);
    free(plane->cursor_sizes);
  }
  wl_array_release(&drm->planes);
  wl_array_release(&drm->crtcs);

  struct vt_drm_backend_master_state_t *drm_master = NULL;

  if (drm->backend)
    drm_master =
        BACKEND_DATA(drm->backend, struct vt_drm_backend_master_state_t);

  if (drm_master && drm_master->main_drm == drm && comp->renderer &&
      comp->renderer->impl.destroy) {
    comp->renderer->impl.destroy(comp->renderer);
    drm_master->main_drm = NULL;
  }

  if (drm->event_source) {
    wl_event_source_remove(drm->event_source);
    drm->event_source = NULL;
  }

  drm_fb_cache_finish(drm);

  if (drm->render_fd >= 0) {
    gbm_device_destroy(drm->native_handle);
    close(drm->render_fd);
    drm->render_fd = -1;
  }

  drm->native_handle = NULL;

  if (drm->gbm_dev) {
    gbm_device_destroy(drm->gbm_dev);
    drm->gbm_dev = NULL;
  }

  if (drm->drm_fd >= 0)
    drmDropMaster(drm->drm_fd);

  if (drm->drm_fd >= 0) {
    close(drm->drm_fd);
    drm->drm_fd = -1;
  }

  return true;
}

static void _drm_on_session_terminate(struct wl_listener *listener,
                                      void               *data) {
  if (!listener || !data)
    return;
  struct vt_session_t     *session = (struct vt_session_t *)data;
  struct vt_session_drm_t *session_drm =
      BACKEND_DATA(session, struct vt_session_drm_t);

  if (!session_drm)
    return;

  struct vt_device_t *dev, *tmp_dev;

  wl_list_for_each_safe(dev, tmp_dev, &session_drm->devices, link) {
    vt_session_close_device_drm(session, dev);
  }

  // Stop listening
  wl_list_remove(&listener->link);
  wl_list_init(&listener->link);
}

static void _drm_on_seat_disable(struct wl_listener *listener, void *data) {
  (void)listener;

  if (!data)
    return;

  struct vt_session_t *session = (struct vt_session_t *)data;

  if (!session->comp || !session->comp->backend)
    return;

  struct vt_drm_backend_master_state_t *drm_master = BACKEND_DATA(
      session->comp->backend, struct vt_drm_backend_master_state_t);

  if (!drm_master || session->comp->suspended)
    return;

  VT_TRACE(session->comp->log, "Seat disable event (VT switch away)");

  session->comp->suspended = true;
  vt_seat_handle_pointer_leave(session->comp->seat);

  struct vt_drm_backend_state_t *drm;

  wl_list_for_each(drm, &drm_master->backends, link) { _drm_suspend(drm); }

  struct vt_input_backend_t *input = session->comp->input_backend;

  if (input && input->impl.suspend)
    input->impl.suspend(input);

  VT_TRACE(session->comp->log,
           "Seat disable complete (devices paused, not closed).");
}

static void _drm_keybind_switch_vt(struct vt_compositor_t *comp,
                                   void                   *user_data) {
  if (!comp || !comp->session || !user_data)
    return;
  uint32_t vt = *(uint32_t *)user_data;
  vt_session_switch_vt_drm(comp->session, vt);
}

static void _drm_on_seat_enable(struct wl_listener *listener, void *data) {
  (void)listener;

  if (!data)
    return;

  struct vt_session_t *session = (struct vt_session_t *)data;

  if (!session->comp || !session->comp->backend)
    return;
  struct vt_drm_backend_master_state_t *drm_master = BACKEND_DATA(
      session->comp->backend, struct vt_drm_backend_master_state_t);

  if (!drm_master || !session->comp->suspended)
    return;

  VT_TRACE(session->comp->log, "Seat enable event (VT switch back)");

  session->comp->suspended = false;

  struct vt_drm_backend_state_t *drm;

  wl_list_for_each(drm, &drm_master->backends, link) { _drm_resume(drm); }

  struct vt_input_backend_t *input = session->comp->input_backend;

  if (input && input->impl.resume)
    input->impl.resume(input);

  VT_TRACE(session->comp->log, "Seat enable complete (devices resumed).");
}

static bool _drm_output_sync_refresh(struct vt_drm_output_state_t *drm_output) {
  VT_PROFILE_SCOPE();

  if (!drm_output || !drm_output->base || !drm_output->drm_backend)
    return false;

  struct vt_output_t *output = drm_output->base;
  uint32_t            refresh = output->refresh_rate;

  if (drm_output->mode.hdisplay != output->width ||
      drm_output->mode.vdisplay != output->height)
    return false;

  if (drm_output->mode.vrefresh * 1000 == refresh)
    return true;

  drmModeConnector *conn =
      drmModeGetConnector(drm_output->drm_backend->drm_fd, drm_output->conn_id);

  if (!conn)
    return false;

  drmModeModeInfo *match = NULL;

  for (int i = 0; i < conn->count_modes; i++) {
    drmModeModeInfo *mode = &conn->modes[i];

    if (mode->hdisplay == output->width && mode->vdisplay == output->height &&
        mode->vrefresh * 1000 == refresh) {
      match = mode;
      break;
    }
  }

  if (!match) {
    drmModeFreeConnector(conn);
    return false;
  }

  _drm_invalidate_device_layer_plans(drm_output->drm_backend);
  drm_output->mode = *match;
  output->presentation_refresh_ns = _drm_mode_refresh_ns(&drm_output->mode);
  drm_output->needs_modeset = true;

  struct vt_output_mode_t *mode;

  wl_list_for_each(mode, &output->physical.modes, link) {
    mode->flags &= ~WL_OUTPUT_MODE_CURRENT;

    if ((uint32_t)mode->width == output->width &&
        (uint32_t)mode->height == output->height && mode->refresh == refresh) {
      mode->flags |= WL_OUTPUT_MODE_CURRENT;
    }
  }

  drmModeFreeConnector(conn);
  return true;
}

static bool _drm_plane_has_format(struct vt_drm_plane_t *plane, uint32_t format,
                                  uint64_t modifier) {
  VT_PROFILE_SCOPE();

  if (!plane)
    return false;

  struct vt_drm_format_t *fmt;

  wl_array_for_each(fmt, &plane->formats) {
    if (fmt->format != format)
      continue;

    if (vt_drm_format_get_mod(fmt, modifier))
      return true;
  }

  return false;
}

static bool
_drm_output_add_composition_layer(struct vt_drm_backend_state_t *drm,
                                  struct vt_drm_output_state_t  *drm_output,
                                  struct vt_output_t            *output) {
  VT_PROFILE_SCOPE();

  if (!drm || !drm_output || !output)
    return false;

  if (output->n_render_buffers) {
    struct vt_output_render_buffer_t *buffer = output->render_buffer;

    if (!buffer || !buffer->ready || buffer->busy)
      return false;

    int fence_fd = buffer->render_fence_fd;

    if (fence_fd >= 0 &&
        (!drm->impl->atomic ||
         !drm_output->crtc->plane_primary->props[VT_DRM_PLANE_IN_FENCE_FD])) {
      /* we publish the render fence for kms paths using implicit
       * synchronization when there is no hardware/implementation support for
       * IN_FENCE_FD. */
      const struct dma_buf_import_sync_file sync = {
          .flags = DMA_BUF_SYNC_WRITE,
          .fd = fence_fd,
      };

      for (int p = 0; p < buffer->attr.num_planes; ++p) {
        if (ioctl(buffer->attr.fds[p], DMA_BUF_IOCTL_IMPORT_SYNC_FILE, &sync) <
            0) {
          VT_ERROR(drm->comp->log, "cannot attach output render fence: %s.",
                   strerror(errno));
          return false;
        }
      }

      fence_fd = -1;
    }

    struct vt_drm_layer_state_t *layer =
        wl_array_add(&drm_output->frame_layers, sizeof(*layer));

    if (!layer)
      return false;

    /* when using the render buffer pool, we simply submit the currently
     * rendered output buffer as a layer, instead of locking the front buffer
     * and initializing a drm FB from the GBM buffer that the renderer rendered
     * to.
     */
    *layer = (struct vt_drm_layer_state_t){
        .fb = drm_output->render_fbs[buffer - output->render_buffers],
        .has_fb = true,
        .pool_buffer = buffer,
        .role = VT_DRM_LAYER_COMPOSITED_SCENE,
        .acquire_fence_fd = fence_fd,
        .src = {.width = output->width, .height = output->height},
        .dst = {.width = output->width, .height = output->height},
    };
    buffer->busy = true;
    buffer->ready = false;
    output->render_buffer = NULL;
    return true;
  }

  if (!drm_output->gbm_surf)
    return false;

  struct gbm_bo *bo = gbm_surface_lock_front_buffer(drm_output->gbm_surf);

  if (!bo) {
    VT_WARN(drm->comp->log,
            "Failed to lock compositor GBM front buffer for output %p.",
            (void *)output);
    return false;
  }

  struct vt_drm_layer_state_t *layer =
      wl_array_add(&drm_output->frame_layers, sizeof(*layer));

  if (!layer) {
    gbm_surface_release_buffer(drm_output->gbm_surf, bo);
    return false;
  }

  memset(layer, 0, sizeof(*layer));

  layer->role = VT_DRM_LAYER_COMPOSITED_SCENE;
  layer->acquire_fence_fd = -1;
  layer->use = NULL;

  layer->src = (struct vt_box_t){
      .x = 0,
      .y = 0,
      .width = gbm_bo_get_width(bo),
      .height = gbm_bo_get_height(bo),
  };

  layer->dst = (struct vt_box_t){
      .x = 0,
      .y = 0,
      .width = output->width,
      .height = output->height,
  };

  if (!drm_fb_init_from_gbm(drm, &layer->fb, bo, drm_output->gbm_surf)) {
    /*
     * drm_fb_init_from_gbm() did not take ownership,
     * so release our locked front buffer ourselves.
     */
    gbm_surface_release_buffer(drm_output->gbm_surf, bo);

    drm_output->frame_layers.size -= sizeof(*layer);

    VT_ERROR(drm->comp->log,
             "Failed to import compositor GBM buffer for connector %u.",
             drm_output->conn_id);

    return false;
  }

  layer->has_fb = true;

  return true;
}
static bool _drm_handle_frame_for_device(struct vt_drm_backend_state_t *drm,
                                         struct vt_output_t *output) {
  VT_PROFILE_SCOPE();

  if (!drm || !drm->comp || !output || !output->user_data || !drm->impl)
    return false;

  struct vt_compositor_t *comp = drm->comp;

  if (!comp->renderer) {
    VT_ERROR(comp->log,
             "Renderer backend not initialized before handling frame.");
    return false;
  }

  struct vt_drm_output_state_t *drm_output =
      BACKEND_DATA(output, struct vt_drm_output_state_t);

  if (!drm_output || drm_output->drm_backend != drm ||
      (!drm_output->gbm_surf && !output->n_render_buffers) ||
      drm_output->flip_inflight || drm_output->pending_valid) {
    return false;
  }

  VT_TRACE(comp->log, "Handling frame...");

  if (drm_output->needs_compositing) {
    if (!output->frame_rendered ||
        !_drm_output_add_composition_layer(drm, drm_output, output)) {
      _drm_layers_finish(drm_output, &drm_output->frame_layers, -1);

      output->needs_repaint = true;
      return false;
    }
  }

  drm_output->pending_layers = drm_output->frame_layers;
  wl_array_init(&drm_output->frame_layers);

  struct vt_drm_kms_commit_t commit = {
      .output = drm_output,
      .layers = drm_output->pending_layers,
      .active = true,
      .modeset = drm_output->needs_modeset,
      .test_only = false,
      .cursor_only = false,
      .async = _drm_frame_allows_tearing(drm_output),
      .out_fence_fd = -1,
  };

  if (drm->impl->atomic &&
      drm_output->conn_props[VT_DRM_CONNECTOR_CONTENT_TYPE] &&
      !drm_output->content_type_unsupported) {
    commit.content_type = _drm_frame_content_type(drm_output);
    commit.content_type_set =
        commit.modeset || commit.content_type != drm_output->content_type;

    if (commit.content_type_set)
      commit.async = false;
  }

  bool was_bootstrapped = drm_output->modeset_bootstrapped;
  drm_output->force_composition = false;

  if (!drm->impl->commit(drm, &commit)) {
    drm_output->layer_plan_valid = false;
    _drm_invalidate_device_layer_plans(drm);
    _drm_layers_finish(drm_output, &drm_output->pending_layers, -1);
    drm_output->pending_valid = false;
    output->needs_repaint = true;

    if (commit.plane_plan_rejected) {
      /* the rendered buffer may be missing the layers we tried to scan out */
      drm_output->force_composition = true;
      vt_output_damage_whole(output);
    }

    return false;
  }

  bool cursor_submitted = commit.cursor_submitted;

  if (cursor_submitted)
    _drm_take_commited_cursor_image(drm_output, &commit);

  bool                         have_direct = false;
  struct vt_drm_layer_state_t *layer;

  wl_array_for_each(layer, &drm_output->pending_layers) {
    if (layer->role != VT_DRM_LAYER_DIRECT)
      continue;

    have_direct = true;

    if (!layer->surface || !layer->use)
      continue;

    if (!vt_output_track_presented_surface(output, layer->surface)) {
      VT_ERROR(comp->log, "Failed to track directly scanned-out surface %p.",
               (void *)layer->surface);
      continue;
    }

    VT_TRACE(comp->log, "OUTPUT: tracking presented surface=%p output=%p",
             (void *)layer->surface, (void *)output);
  }

  if (have_direct && drm_output->needs_compositing)
    drm_output->frame_stats.mixed_frames++;

  VT_TRACE(
      comp->log, "real commit succeeded output=%p event_pending=%d layers=%zu",
      (void *)output, commit.event_pending,
      drm_output->pending_layers.size / sizeof(struct vt_drm_layer_state_t));

  drm_output->pending_valid = true;
  drm_output->needs_modeset = false;
  drm_output->pending_out_fence_fd = commit.out_fence_fd;
  drm_output->presentation_vsync = !commit.async;
  output->presentation_fixed_rate =
      drm->impl->atomic || !drm_output->crtc->props[VT_DRM_CRTC_VRR_ENABLED];
  vt_proto_presentation_submit(output);
  vt_proto_session_lock_output_submitted(output);

  if (!commit.async)
    vt_proto_fifo_output_latch(output);

  if (cursor_submitted)
    output->cursor_dirty = false;

  if (commit.event_pending) {
    drm_output->flip_inflight = true;

    if (drm_output->flip_probe_timer && drm_output->needs_compositing) {
      drm_output->flip_probe_start_ms = (uint32_t)vt_util_get_time_msec();
      wl_event_source_timer_update(drm_output->flip_probe_timer,
                                   VT_DRM_FLIP_PROBE_DELAY_MS);
    }
  } else {
    _drm_complete_pending(drm_output);

    if (!wl_list_empty(&output->presentation_feedbacks)) {
      uint64_t        sequence = 0, ns = 0;
      struct timespec shown;

      if (drm->caps[VT_DRM_CAP_MONOTONIC_TIMESTAMP] &&
          drmCrtcGetSequence(drm->drm_fd, drm_output->crtc->id, &sequence,
                             &ns) == 0) {
        shown = (struct timespec){.tv_sec = ns / 1000000000,
                                  .tv_nsec = ns % 1000000000};
        drm_output->presentation_sequence = sequence;
      } else {
        clock_gettime(CLOCK_MONOTONIC, &shown);
      }

      vt_proto_presentation_presented(output, shown.tv_sec, shown.tv_nsec,
                                      sequence, false, false);
    }

    uint32_t t = vt_util_get_time_msec();

    if (!was_bootstrapped) {
      vt_comp_frame_done_all(comp, t);
      wl_display_flush_clients(comp->wl.dsp);
    } else {
      vt_comp_frame_done(comp, output, t);
    }

    output->needs_repaint = false;
    vt_proto_fifo_output_presented(output);
    vt_proto_session_lock_output_presented(output);
    return true;
  }

  output->needs_repaint = false;
  return true;
}
static bool
_drm_handle_cursor_commit_for_device(struct vt_drm_backend_state_t *drm,
                                     struct vt_output_t            *output) {
  VT_PROFILE_SCOPE();

  if (!drm || !output || !output->user_data || !drm->impl)
    return false;

  struct vt_drm_output_state_t *drm_output =
      BACKEND_DATA(output, struct vt_drm_output_state_t);

  if (!drm_output || drm_output->drm_backend != drm || !drm_output->crtc ||
      !drm_output->crtc->plane_cursor || !drm_output->modeset_bootstrapped ||
      drm_output->needs_modeset || drm_output->flip_inflight ||
      drm_output->pending_valid)
    return false;

  if (!output->cursor_dirty)
    return true;

  if (vt_proto_vt_shell_defer_cursor(output))
    return false;

  struct vt_drm_kms_commit_t commit = {
      .output = drm_output,
      .active = true,
      .modeset = false,
      .test_only = false,
      .cursor_only = true,
      .async = false,
      .out_fence_fd = -1,
  };

  wl_array_init(&commit.layers);

  /* populates the commit's cursor state with the desired state from
   * drm_output->cursor */
  if (!drm->impl->commit(drm, &commit)) {
    wl_array_release(&commit.layers);
    return false;
  }

  /* takes the desired state and promotes it to KMS pending state while
   * replacing the old KMS pending state */

  bool cursor_submitted = commit.cursor_submitted;

  if (cursor_submitted)
    _drm_take_commited_cursor_image(drm_output, &commit);

  drm_output->pending_valid = true;
  drm_output->pending_out_fence_fd = commit.out_fence_fd;

  if (cursor_submitted)
    output->cursor_dirty = false;

  if (commit.event_pending) {
    drm_output->flip_inflight = true;
  } else {
    _drm_complete_pending(drm_output);
  }

  wl_array_release(&commit.layers);

  return true;
}

static void _drm_update_tearing_cap(struct vt_drm_backend_state_t *drm) {
  VT_PROFILE_SCOPE();

  if (!drm || !drm->impl)
    return;

  uint64_t cap = 0;
  drm->caps[VT_DRM_CAP_TEARING_PAGE_FLIPS] = false;

  if (drm->impl->atomic) {
#ifdef DRM_CAP_ATOMIC_ASYNC_PAGE_FLIP
    if (drmGetCap(drm->drm_fd, DRM_CAP_ATOMIC_ASYNC_PAGE_FLIP, &cap) == 0 &&
        cap != 0) {
      drm->caps[VT_DRM_CAP_TEARING_PAGE_FLIPS] = true;
    }
#endif
  } else {
#ifdef DRM_CAP_ASYNC_PAGE_FLIP
    if (drmGetCap(drm->drm_fd, DRM_CAP_ASYNC_PAGE_FLIP, &cap) == 0 && cap != 0)
      drm->caps[VT_DRM_CAP_TEARING_PAGE_FLIPS] = true;
#endif
  }

  VT_TRACE(drm->comp->log, "Tearing page flips %s",
           drm->caps[VT_DRM_CAP_TEARING_PAGE_FLIPS] ? "supported"
                                                    : "unsupported");
}

static bool _drm_verify_caps(struct vt_drm_backend_state_t *drm) {
  if (!drm || !drm->comp)
    return false;

  if (drmGetCap(drm->drm_fd, DRM_CAP_CURSOR_WIDTH, &drm->cursor_w))
    drm->cursor_w = 64;

  if (drmGetCap(drm->drm_fd, DRM_CAP_CURSOR_HEIGHT, &drm->cursor_h))
    drm->cursor_h = 64;

  uint64_t cap = 0;

  if (drmGetCap(drm->drm_fd, DRM_CAP_PRIME, &cap) != 0 ||
      !(cap & DRM_PRIME_CAP_IMPORT)) {
    VT_WARN(drm->comp->log,
            "PRIME buffer import is unsupported on DRM device %s.",
            drm->dev ? drm->dev->path : "unknown");
  }

  if (drmSetClientCap(drm->drm_fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1) != 0)
    VT_WARN(drm->comp->log, "DRM universal planes unsupported");

  drm->caps[VT_DRM_CAP_ATOMIC_MODESET] =
      drmSetClientCap(drm->drm_fd, DRM_CLIENT_CAP_ATOMIC, 1) == 0;

  if (!drm->caps[VT_DRM_CAP_ATOMIC_MODESET])
    VT_WARN(drm->comp->log, "Atomic modesetting unsupported, using legacy KMS");

  int ret = drmGetCap(drm->drm_fd, DRM_CAP_ADDFB2_MODIFIERS, &cap);
  drm->caps[VT_DRM_CAP_ADDFB2_MODIFIERS] = ret == 0 && cap == 1;

  if (drmGetCap(drm->drm_fd, DRM_CAP_CRTC_IN_VBLANK_EVENT, &cap) != 0 || !cap)
    VT_WARN(drm->comp->log, "DRM_CRTC_IN_VBLANK_EVENT unsupported");

  drm->caps[VT_DRM_CAP_MONOTONIC_TIMESTAMP] =
      drmGetCap(drm->drm_fd, DRM_CAP_TIMESTAMP_MONOTONIC, &cap) == 0 && cap;

  if (!drm->caps[VT_DRM_CAP_MONOTONIC_TIMESTAMP])
    VT_WARN(drm->comp->log, "DRM_CAP_TIMESTAMP_MONOTONIC unsupported");

  VT_TRACE(drm->comp->log, "ADDFB2 modifiers %s",
           drm->caps[VT_DRM_CAP_ADDFB2_MODIFIERS] ? "supported"
                                                  : "unsupported");
  return true;
}

// ===================================================
// =================== PUBLIC API ====================
// ===================================================
bool backend_init_drm(struct vt_backend_t *backend) {
  if (!backend || !backend->comp || !backend->comp->session)
    return false;

  if (!(backend->user_data = VT_ALLOC(
            backend->comp, sizeof(struct vt_drm_backend_master_state_t)))) {
    return false;
  }
  memset(backend->user_data, 0, sizeof(struct vt_drm_backend_master_state_t));

  struct vt_drm_backend_master_state_t *drm_master =
      BACKEND_DATA(backend, struct vt_drm_backend_master_state_t);

  assert(drm_master);

  drm_master->comp = backend->comp;

  if (!getenv("VT_DRM_NO_ATOMIC"))
    drm_liftoff_log_init(backend);

  wl_list_init(&drm_master->backends);
  wl_list_init(&drm_master->session_terminate_listener.link);
  wl_list_init(&drm_master->seat_enable_listener.link);
  wl_list_init(&drm_master->seat_disable_listener.link);
  wl_list_init(&drm_master->drm_change_listener.link);

  drm_master->session_terminate_listener.notify = _drm_on_session_terminate;
  wl_signal_add(&backend->comp->session->ev_session_terminate,
                &drm_master->session_terminate_listener);

  struct vt_session_drm_t *session_drm =
      BACKEND_DATA(backend->comp->session, struct vt_session_drm_t);

  if (!session_drm) {
    VT_ERROR(backend->comp->log, "DRM session is not initialized.");
    goto fail;
  }

  drm_master->seat_enable_listener.notify = _drm_on_seat_enable;
  wl_signal_add(&session_drm->ev_seat_enable,
                &drm_master->seat_enable_listener);

  drm_master->seat_disable_listener.notify = _drm_on_seat_disable;
  wl_signal_add(&session_drm->ev_seat_disable,
                &drm_master->seat_disable_listener);

  drm_master->drm_change_listener.notify = _drm_on_drm_change;
  wl_signal_add(&session_drm->ev_drm_change_card,
                &drm_master->drm_change_listener);

  enum { max_gpus = 16 };
  struct vt_device_t *gpus[max_gpus];
  drm_master->n_drm =
      vt_session_enumerate_cards_drm(backend->comp->session, gpus, max_gpus);

  if (drm_master->n_drm == 0) {
    VT_ERROR(backend->comp->log, "No DRM devices were found.");
    goto fail;
  }

  for (uint32_t i = 0; i < drm_master->n_drm; i++) {
    if (!gpus[i]) {
      VT_ERROR(backend->comp->log, "DRM device %u is invalid.", i);
      goto fail;
    }

    struct vt_drm_backend_state_t *drm_backend =
        VT_ALLOC(backend->comp, sizeof(struct vt_drm_backend_state_t));

    if (!drm_backend) {
      VT_ERROR(backend->comp->log,
               "Failed to allocate DRM backend for GPU (%i).", gpus[i]->fd);
      goto fail;
    }

    memset(drm_backend, 0, sizeof(*drm_backend));
    drm_backend->backend = backend;

    if (!_drm_init_for_device(backend->comp, drm_backend, gpus[i])) {
      VT_ERROR(backend->comp->log,
               "Failed to initialize DRM backend for GPU (%i).", gpus[i]->fd);
      goto fail;
    }

    wl_list_insert(&drm_master->backends, &drm_backend->link);
  }

  if (!drm_master->main_drm) {
    VT_ERROR(drm_master->comp->log, "Failed to find renderable DRM device.");
    goto fail;
  }

  struct vt_drm_backend_state_t *drm;

  wl_list_for_each(drm, &drm_master->backends, link) {
    drm->main_drm = drm == drm_master->main_drm ? NULL : drm_master->main_drm;

    if (!_drm_resources_init(drm)) {
      VT_WARN(backend->comp->log,
              "Resource initialization failed for GPU %s (FD: %i)",
              drm->dev->path, drm->drm_fd);
    }
  }

  if (wl_list_empty(&backend->comp->outputs)) {
    VT_ERROR(backend->comp->log, "No active DRM outputs were initialized.");
    goto fail;
  }

  if (backend->comp->have_proto_dmabuf) {
    struct vt_dmabuf_feedback_t *default_feedback =
        vt_dmabuf_feedback_create(drm_master->comp, drm_master->main_drm->dev);

    if (!default_feedback) {
      VT_ERROR(backend->comp->log, "Failed to create default DMABUF feedback.");
      goto fail;
    }

    default_feedback->comp = drm_master->comp;

    if (!_drm_build_dmabuf_feedback(drm_master, default_feedback)) {
      VT_ERROR(backend->comp->log, "Failed to build default DMABUF feedback.");
    } else {
      const uint32_t dmabuf_ver = 4;

      if (!vt_proto_linux_dmabuf_v1_init(backend->comp, default_feedback,
                                         dmabuf_ver)) {
        VT_ERROR(backend->comp->log,
                 "Failed to initialize DMABUF protocol version %i.",
                 dmabuf_ver);
      } else {
        VT_TRACE(backend->comp->log,
                 "Successfully initialized DMABUF protocol version %i.",
                 dmabuf_ver);
      }
    }

    vt_dmabuf_feedback_fini(default_feedback);
  }

  // timelines import into the main device, the one the renderer waits on
  struct vt_renderer_t *r = backend->comp->renderer;

  if (drm_master->main_drm && r && r->impl.supports_explicit_sync &&
      r->impl.supports_explicit_sync(r)) {
    vt_proto_linux_drm_syncobj_v1_init(backend->comp,
                                       drm_master->main_drm->drm_fd);
  }

  if (backend->comp->have_proto_dmabuf_explicit_sync) {
    const uint32_t dmabuf_explicit_sync_ver = 2;

    if (!vt_proto_linux_explicit_sync_v1_init(backend->comp,
                                              dmabuf_explicit_sync_ver)) {
      VT_ERROR(backend->comp->log,
               "Failed to initialize DMABUF explicit sync protocol version %i.",
               dmabuf_explicit_sync_ver);
    } else {
      VT_TRACE(
          backend->comp->log,
          "Successfully initialized DMABUF explicit sync protocol version %i.",
          dmabuf_explicit_sync_ver);
    }
  }

  VT_TRACE(backend->comp->log, "Successfully initialized DRM backend.");

  return true;

fail:
  backend_terminate_drm(backend);
  return false;
}

bool backend_handle_frame_drm(struct vt_backend_t *backend,
                              struct vt_output_t  *output) {
  VT_PROFILE_SCOPE();

  if (!backend || !backend->comp || !backend->user_data || !output ||
      !output->user_data)
    return false;

  if (!_added_global_keybinds && backend->comp->input_backend &&
      backend->comp->seat) {
    // Keybinds for VT switching
    struct vt_kb_modifiers_t mods = backend->comp->input_backend->mods;

    for (uint32_t i = 0; i < 12; i++) {
      uint32_t *vt = VT_ALLOC(backend->comp, sizeof(*vt));

      if (!vt)
        return false;
      *vt = i + 1;
      vt_seat_add_global_keybind(
          backend->comp->seat, XKB_KEY_XF86Switch_VT_1 + i,
          mods.ctrl | mods.alt, _drm_keybind_switch_vt, vt);
    }
    _added_global_keybinds = true;
  }

  struct vt_drm_output_state_t *drm_output =
      BACKEND_DATA(output, struct vt_drm_output_state_t);

  if (!drm_output || !drm_output->drm_backend) {
    VT_ERROR(backend->comp->log, "No DRM device available for frame handling.");
    return false;
  }
  return _drm_handle_frame_for_device(drm_output->drm_backend, output);
}

bool backend_commit_cursor_only_drm(struct vt_backend_t *backend,
                                    struct vt_output_t  *output) {
  VT_PROFILE_SCOPE();

  if (!backend || !backend->comp || !backend->user_data || !output ||
      !output->user_data)
    return false;

  struct vt_drm_output_state_t *drm_output =
      BACKEND_DATA(output, struct vt_drm_output_state_t);
  return _drm_handle_cursor_commit_for_device(drm_output->drm_backend, output);
}

bool backend_terminate_drm(struct vt_backend_t *backend) {
  if (!backend || !backend->comp || !backend->user_data)
    return false;

  struct vt_drm_backend_master_state_t *drm_master =
      BACKEND_DATA(backend, struct vt_drm_backend_master_state_t);

  if (!drm_master) {
    VT_PARAM_CHECK_FAIL(backend->comp);
    return false;
  }
  struct vt_drm_backend_state_t *main_drm = drm_master->main_drm;
  struct vt_drm_backend_state_t *drm, *tmp;

  wl_list_for_each_safe(drm, tmp, &drm_master->backends, link) {
    if (drm == main_drm)
      continue;
    _drm_terminate_for_device(drm);
    wl_list_remove(&drm->link);
  }

  if (main_drm) {
    _drm_terminate_for_device(main_drm);
    wl_list_remove(&main_drm->link);
  }

  if (!wl_list_empty(&drm_master->seat_enable_listener.link))
    wl_list_remove(&drm_master->seat_enable_listener.link);

  if (!wl_list_empty(&drm_master->seat_disable_listener.link))
    wl_list_remove(&drm_master->seat_disable_listener.link);

  if (!wl_list_empty(&drm_master->session_terminate_listener.link))
    wl_list_remove(&drm_master->session_terminate_listener.link);

  if (!wl_list_empty(&drm_master->drm_change_listener.link))
    wl_list_remove(&drm_master->drm_change_listener.link);

  if (backend->user_data) {
    backend->user_data = NULL;
  }

  _added_global_keybinds = false;

  return true;
}

bool backend_is_dmabuf_importable_drm(struct vt_backend_t     *backend,
                                      struct vt_dmabuf_attr_t *attr,
                                      int32_t                  device_fd) {
  VT_PROFILE_SCOPE();

  if (!backend || !backend->comp || !attr)
    return false;

  if (attr->num_planes == 0 || attr->num_planes > 4)
    return false;

  if (device_fd >= 0)
    return drm_prime_test_import(device_fd, attr);

  struct vt_drm_backend_master_state_t *master =
      BACKEND_DATA(backend, struct vt_drm_backend_master_state_t);

  if (!master || !master->main_drm)
    return false;

  return drm_prime_test_import(master->main_drm->drm_fd, attr);
}

struct vt_buffer_t *backend_allocate_buffer_drm(struct vt_backend_t *backend,
                                                uint32_t width, uint32_t height,
                                                uint32_t format,
                                                uint64_t modifier) {
  VT_PROFILE_SCOPE();
  assert(backend);

  struct vt_drm_backend_master_state_t *master =
      BACKEND_DATA(backend, struct vt_drm_backend_master_state_t);

  if (!master || !master->main_drm || !master->main_drm->gbm_dev)
    return NULL;

  if (!width || !height)
    return NULL;

  return drm_gbm_buffer_allocator_alloc(backend->comp,
                                        master->main_drm->gbm_dev, width,
                                        height, format, modifier);
}

bool backend_get_ideal_format_for_output_drm(struct vt_backend_t *backend,
                                             struct vt_output_t  *output,
                                             uint32_t            *format,
                                             uint64_t            *modifier) {
  VT_PROFILE_SCOPE();

  if (!backend || !output || output->backend != backend || !format || !modifier)
    return false;

  struct vt_drm_output_state_t *state = output->user_data;
  struct vt_renderer_t         *renderer = backend->comp->renderer;

  if (!state || !state->crtc ||
      !renderer->impl.query_dmabuf_formats_with_renderer)
    return false;

  struct wl_array sampling, planes, shared;
  wl_array_init(&sampling);
  wl_array_init(&planes);
  wl_array_init(&shared);

  bool found = false;

  if (!renderer->impl.query_dmabuf_formats_with_renderer(renderer, &sampling) ||
      !_drm_output_scanout_formats(state->drm_backend, state, &planes) ||
      !vt_drm_format_array_intersect(&shared, &sampling, &planes))
    goto done;

  /* prefer the primary plane, opaque pixels, and a layout we can fill cheaply
   */
  const uint32_t preferred[] = {DRM_FORMAT_XRGB8888, DRM_FORMAT_ARGB8888};
  unsigned       best_score = 0;

  for (size_t i = 0; i < sizeof(preferred) / sizeof(preferred[0]); i++) {
    struct vt_drm_format_t  key = {.format = preferred[i]};
    struct vt_drm_format_t *fmt = vt_drm_format_array_get_format(&shared, &key);

    if (!fmt)
      continue;

    struct vt_drm_format_modifier_t *mod;

    wl_array_for_each(mod, &fmt->mods) {
      if (mod->mod == DRM_FORMAT_MOD_INVALID || mod->_egl_ext_only ||
          (!state->drm_backend->caps[VT_DRM_CAP_ADDFB2_MODIFIERS] &&
           mod->mod != DRM_FORMAT_MOD_LINEAR))
        continue;

      unsigned score = 1;

      if (_drm_plane_has_format(state->crtc->plane_primary, fmt->format,
                                mod->mod))
        score += 8;

      if (fmt->format == DRM_FORMAT_XRGB8888)
        score += 4;

      if (mod->mod == DRM_FORMAT_MOD_LINEAR)
        score += 2;

      if (score <= best_score)
        continue;

      best_score = score;
      *format = fmt->format;
      *modifier = mod->mod;
      found = true;
    }
  }

  if (found)
    VT_TRACE(backend->comp->log,
             "selected background layout for output %s: format=0x%08" PRIx32
             " modifier=0x%016" PRIx64 ".",
             output->physical.name, *format, *modifier);

done:
  vt_drm_format_array_free(&sampling);
  vt_drm_format_array_free(&planes);
  vt_drm_format_array_free(&shared);
  return found;
}

bool backend_clear_buffer_drm(struct vt_backend_t *backend,
                              struct vt_buffer_t *buf, uint32_t col) {
  VT_PROFILE_SCOPE();

  assert(backend);

  if (!buf)
    return NULL;

  struct vt_drm_backend_master_state_t *master =
      BACKEND_DATA(backend, struct vt_drm_backend_master_state_t);

  if (!master || !master->main_drm || !master->main_drm->gbm_dev)
    return NULL;

  return drm_gbm_buffer_allocator_clear(buf, col);
}

static const struct vt_drm_framebuffer_t *
_drm_prepare_test_composition_layer(struct vt_drm_backend_state_t *drm,
                                    struct vt_drm_output_state_t  *drm_output,
                                    struct vt_output_t            *output) {
  VT_PROFILE_SCOPE();
  struct vt_drm_framebuffer_t *fb = &drm_output->composition_test_fb;
  uint32_t                     format = output->format;

  if (output->n_render_buffers)
    return drm_output->render_fbs[0].id ? &drm_output->render_fbs[0] : NULL;

  /* prefer the real swapchain layout once a composed frame exists. */
  struct vt_drm_layer_state_t *current;

  wl_array_for_each(current, &drm_output->current_layers) {
    if (current->role == VT_DRM_LAYER_COMPOSITED_SCENE && current->has_fb &&
        current->fb.layout.width == output->width &&
        current->fb.layout.height == output->height &&
        current->fb.layout.format == format)
      return &current->fb;
  }

  if (fb->id &&
      (fb->layout.width != output->width ||
       fb->layout.height != output->height || fb->layout.format != format)) {
    struct gbm_bo *bo = fb->_gbm_bo;
    /* throw away the old incompatible composition test fb */
    drm_fb_finish(drm, fb);
    gbm_bo_destroy(bo);
  }

  if (!fb->id) {
    struct vt_drm_backend_master_state_t *master =
        BACKEND_DATA(output->backend, struct vt_drm_backend_master_state_t);

    uint32_t usage = GBM_BO_USE_RENDERING;
    usage |= master->main_drm == drm ? GBM_BO_USE_SCANOUT : GBM_BO_USE_LINEAR;

    /* match the render surface allocation */
    struct gbm_bo *bo =
        gbm_bo_create(master->main_drm->native_handle, output->width,
                      output->height, format, usage);

    if (!bo)
      return NULL;

    if (!drm_fb_init_from_gbm(drm, fb, bo, NULL)) {
      gbm_bo_destroy(bo);
      return NULL;
    }
  }

  return fb;
}

static bool _drm_test_output_layers(struct vt_backend_t            *backend,
                                    struct vt_output_t             *output,
                                    struct vt_output_layer_state_t *layers,
                                    size_t layer_count) {
  VT_PROFILE_SCOPE();

  if (!backend || !backend->comp || !output || !output->user_data ||
      (layer_count > 0 && !layers)) {
    return false;
  }

  for (size_t i = 0; i < layer_count; i++)
    layers[i].accepted = false;

  struct vt_drm_output_state_t *drm_output =
      BACKEND_DATA(output, struct vt_drm_output_state_t);

  if (!drm_output || !drm_output->drm_backend)
    return false;

  drm_output->needs_compositing = true;
  drm_output->layer_plan.size = 0;

  if (!drm_output->crtc)
    return false;

  struct vt_drm_backend_state_t *drm = drm_output->drm_backend;

  /* No atomic/liftoff pipeline means we cannot prove if the scene
   * needs composition or not -> fallback to compositing */
  if (!drm->impl->atomic || !drm_output->liftoff_output)
    return true;

  if (layer_count == 0 || backend->comp->session_lock.active) {
    _drm_output_disable_unused_liftoff_layers(drm_output, 0);
    return true;
  }

  struct vt_drm_liftoff_test_layer_t *test_layers =
      VT_ALLOC_FRAME(drm->comp, layer_count * sizeof(*test_layers));

  if (!test_layers)
    return false;

  memset(test_layers, 0, layer_count * sizeof(*test_layers));

  /*
   * Remember where this test's additions to frame_layers begin so that a
   * failure while promoting accepted layers can roll back only the layers
   * created by this invocation.
   */
  const size_t frame_layers_start = drm_output->frame_layers.size;

  bool ok = false;
  bool have_scanout_candidate = false;

  uint32_t                           mode_blob = 0;
  uint32_t                           flags = 0;
  drmModeAtomicReq                  *req = NULL;
  const struct vt_drm_framebuffer_t *composition_fb = NULL;

  size_t liftoff_layer_count = 0;

  if (!_drm_ensure_scanout_formats(backend, drm_output))
    goto done;

  for (size_t i = 0; i < layer_count; i++) {
    struct vt_output_layer_state_t     *layer = &layers[i];
    struct vt_drm_liftoff_test_layer_t *test = &test_layers[i];

    struct liftoff_layer *liftoff_layer =
        _drm_output_get_liftoff_layer(drm_output, liftoff_layer_count++);

    if (!liftoff_layer) {
      VT_ERROR(backend->comp->log,
               "Failed to get persistent libliftoff layer "
               "for layer %zu surface=%p.",
               i, (void *)layer->surface);
      goto done;
    }

    if (vt_surface_has_role(layer->surface, VT_SURFACE_ROLE_CURSOR)) {
      liftoff_layer_set_property(liftoff_layer, "FB_ID", 0);
      liftoff_layer_unset_property(liftoff_layer, "IN_FENCE_FD");
      continue;
    }

    struct vt_buffer_use_t *use = layer->use;
    struct vt_buffer_t     *buf = use ? use->buf : NULL;

    if (!buf) {
      VT_TRACE(backend->comp->log,
               "layer %zu rejected from liftoff test: "
               "surface/buffer state unavailable.",
               i);
      liftoff_layer_set_property(liftoff_layer, "FB_ID", 0);
      liftoff_layer_unset_property(liftoff_layer, "IN_FENCE_FD");
      continue;
    }

    test->liftoff_layer = liftoff_layer;

    if (_drm_layer_scanout_blocked(drm_output, layer))
      goto composited;

    /* test (cached) if the layer's format/modifier pair is elibable for direct
     * scanout on the output. */
    bool format_changed = false;

    if (!_drm_layer_format_eligible(drm_output, buf, i, &format_changed)) {
      if (format_changed && buf->impl->get_dmabuf) {
        struct vt_dmabuf_attr_t dmabuf;
        assert(vt_buffer_get_dmabuf(buf, &dmabuf));
        const char *format_name = drmGetFormatName(dmabuf.format);
        char        mod_str[256];
        _modifier_to_str(dmabuf.mod, mod_str, sizeof(mod_str));

        VT_TRACE(backend->comp->log,
                 "layer %zu surface=%p rejected from liftoff test: "
                 "buffer format/modifier (format: %s, modifier: %s) is not in "
                 "the output scanout tranche.",
                 i, (void *)layer->surface, format_name, mod_str);
      }
      goto composited;
    }

    /* A KMS flip holds on IN_FENCE_FD, so an unfinished client frame would
     * stall the whole output. Compositing waits on the GPU instead. Back off
     * for a while so a client that is late half the time does not flap
     * between plane and composition every frame. */
    if (!_drm_scanout_fence_ready(layer->surface, use))
      goto composited;

    /* This reuses the buffer attachment after its first successful import. */
    if (!drm_fb_init_from_buffer(drm, &test->fb, buf)) {
      struct vt_dmabuf_attr_t attr;

      if (vt_buffer_get_dmabuf(buf, &attr))
        drm_output->layer_plan_retry = true;

      VT_TRACE(backend->comp->log,
               "layer %zu surface=%p rejected from liftoff test: "
               "failed to import buffer as KMS framebuffer.",
               i, (void *)layer->surface);
      goto composited;
    }

    test->has_fb = true;

    test->use = use ? vt_buffer_use_ref(use) : NULL;

    if (use && !test->use) {
      VT_ERROR(backend->comp->log,
               "failed to reference buffer use for layer %zu "
               "surface=%p.",
               i, (void *)layer->surface);
      goto done;
    }

    if (!drm_liftoff_set_layer_props(test->liftoff_layer, layer, test->fb.id,
                                     vt_buffer_use_acquire_fence(use), i,
                                     false)) {
      VT_TRACE(backend->comp->log,
               "layer %zu surface=%p rejected from liftoff test: "
               "failed to set liftoff layer properties.",
               i, (void *)layer->surface);

      liftoff_layer_set_fb_composited(test->liftoff_layer);
      drm_output->layer_plan_retry = true;

      continue;
    }

    have_scanout_candidate = true;
    continue;

  composited:
    if (!drm_liftoff_set_layer_props_composited(test->liftoff_layer, layer,
                                                i)) {
      goto done;
    }
  }

  _drm_output_disable_unused_liftoff_layers(drm_output, liftoff_layer_count);

  if (have_scanout_candidate) {
    req = drm_atomic_create_test_req(drm, drm_output, &mode_blob, &flags);

    if (!req)
      goto done_req;

    composition_fb =
        _drm_prepare_test_composition_layer(drm, drm_output, output);
    struct vt_output_layer_state_t composition = {
        .src = {.width = output->width, .height = output->height},
        .dst = {.width = output->width, .height = output->height},
    };
    bool keep_fence =
        drm_output->crtc->plane_primary->props[VT_DRM_PLANE_IN_FENCE_FD] != 0;

    if (!composition_fb ||
        !drm_liftoff_set_layer_props(drm_output->liftoff_composition_layer,
                                     &composition, composition_fb->id, -1, 0,
                                     keep_fence)) {
      VT_TRACE(backend->comp->log,
               "Failed to prepare base framebuffer for layer test.");
      goto done_req;
    }

    liftoff_output_set_composition_layer(drm_output->liftoff_output,
                                         drm_output->liftoff_composition_layer);
    int ret;
    {
      VT_PROFILE_SCOPE_NAMED("DRM: test scene planes");
      ret = liftoff_output_apply(drm_output->liftoff_output, req, flags, NULL);
    }

    if (ret < 0) {
      VT_TRACE(backend->comp->log,
               "libliftoff test allocation failed for output %p: %s",
               (void *)output, strerror(-ret));

      goto done_req;
    }
  }

  bool all_accepted = true;

  for (size_t i = 0; i < layer_count; i++) {
    struct vt_output_layer_state_t     *layer = &layers[i];
    struct vt_drm_liftoff_test_layer_t *test = &test_layers[i];

    if (!test->liftoff_layer) {
      layers[i].accepted = false;
      all_accepted = false;

      VT_TRACE(backend->comp->log,
               "layer %zu surface=%p rejected after liftoff test: "
               "no valid liftoff layer or framebuffer.",
               i, (void *)layer->surface);

      continue;
    }

    bool layer_needs_composition =
        !have_scanout_candidate ||
        liftoff_layer_needs_composition(test->liftoff_layer);

    /* Each accepted layer must pass liftoff plane allocation to be accepted
     * */
    layers[i].accepted = !layer_needs_composition;

    VT_TRACE(backend->comp->log,
             "layer test surface=%p accepted=%d "
             "src=[%d,%d %ux%u] dst=[%d,%d %ux%u]",
             (void *)layer->surface, layers[i].accepted, layer->src.x,
             layer->src.y, layer->src.width, layer->src.height, layer->dst.x,
             layer->dst.y, layer->dst.width, layer->dst.height);

    if (!layers[i].accepted) {
      all_accepted = false;
    }

    struct vt_drm_layer_state_t *planned =
        wl_array_add(&drm_output->frame_layers, sizeof(*planned));

    if (!planned)
      goto fail_plan;

    *planned = (struct vt_drm_layer_state_t){
        .role = layer_needs_composition ? VT_DRM_LAYER_COMPOSITED
                                        : VT_DRM_LAYER_DIRECT,
        .is_background = i == 0 && output->background.node &&
                         layer->use == output->background.node->use,
        .surface = layer->surface,
        .src = layer->src,
        .dst = layer->dst,
        .zpos = i,
        .liftoff_layer = test->liftoff_layer,
    };

    if (test->has_fb) {
      planned->fb = test->fb;
      planned->has_fb = true;
      memset(&test->fb, 0, sizeof(test->fb));
      test->has_fb = false;
    }

    if (planned->role == VT_DRM_LAYER_DIRECT) {
      if (!planned->has_fb || planned->fb.id == 0)
        goto fail_plan;

      /* surface layers retain their client buffer use. Buffer-only layers
       * are kept alive by the framebuffer reference. */
      planned->use = test->use ? vt_buffer_use_ref(test->use) : NULL;

      if (test->use && !planned->use)
        goto fail_plan;

      planned->acquire_fence_fd = vt_buffer_use_acquire_fence(test->use);

      drm_output->frame_stats.direct_layers++;

      if (planned->acquire_fence_fd >= 0)
        drm_output->frame_stats.direct_fenced++;
    } else {
      /* retain candidate FBs so final allocation sees the same inputs. */
      planned->acquire_fence_fd = -1;

      layers[i].accepted = false;
    }
  }

  if (!drm->no_layer_plan_cache &&
      !_drm_save_layer_plan(drm_output, &drm_output->frame_layers))
    goto fail_plan;

  if (all_accepted)
    drm_output->needs_compositing = false;

  /* a normal test request contains just the plane properties */
  if (req && !drm_output->needs_modeset && !drm->no_layer_plan_cache &&
      (liftoff_layer_get_plane(drm_output->liftoff_composition_layer) !=
       NULL) == drm_output->needs_compositing) {
    drm_output->layer_plan_req = req;
    drm_output->layer_plan_req_flags =
        DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT;
    drm_output->layer_plan_composition_layout =
        drm_output->needs_compositing ? composition_fb->layout
                                      : (struct vt_drm_fb_layout_t){0};
    req = NULL;
  }

  ok = true;
  goto done_req;

fail_plan:
  /* Roll back only the vt_drm_layer_state_t entries appended by this
   * invocation. Some of them own FBs moved out of test_layers, so they
   * must be fully finished here with _drm_layer_finish()
   */
  {
    uint8_t *base = drm_output->frame_layers.data;

    for (size_t offset = frame_layers_start;
         offset < drm_output->frame_layers.size;
         offset += sizeof(struct vt_drm_layer_state_t)) {
      struct vt_drm_layer_state_t *planned =
          (struct vt_drm_layer_state_t *)(base + offset);

      _drm_layer_finish(drm_output, planned, -1);
    }

    drm_output->frame_layers.size = frame_layers_start;
  }

  for (size_t i = 0; i < layer_count; i++) {
    layers[i].accepted = false;
  }
  drm_output->needs_compositing = true;

  ok = false;

done_req:
  if (mode_blob != 0)
    drmModeDestroyPropertyBlob(drm->drm_fd, mode_blob);

  if (req)
    drmModeAtomicFree(req);

done:
  if (!ok) {
    drm_output->layer_plan.size = 0;
    _drm_output_disable_unused_liftoff_layers(drm_output, 0);
  }

  drm_liftoff_testing_finish(drm, test_layers, layer_count);

  return ok;
}

bool backend_test_output_layers_drm(struct vt_backend_t            *backend,
                                    struct vt_output_t             *output,
                                    struct vt_output_layer_state_t *layers,
                                    size_t layer_count) {
  VT_PROFILE_SCOPE();

  if (!backend || !backend->comp || !output || !output->user_data ||
      (layer_count && !layers))
    return false;

  struct vt_drm_output_state_t *drm_output =
      BACKEND_DATA(output, struct vt_drm_output_state_t);
  drmModeAtomicFree(drm_output->layer_plan_req);
  drm_output->layer_plan_req = NULL;
  drm_output->layer_plan_valid = false;
  drm_output->layer_plan_retry = false;
  drm_output->layer_plan_reused = false;

  if (drm_output->frame_layers.size)
    _drm_layers_finish(drm_output, &drm_output->frame_layers, -1);

  _drm_update_layer_plan_output(drm_output);
  bool ok = _drm_test_output_layers(backend, output, layers, layer_count);
  drm_output->layer_plan_valid =
      ok && !drm_output->drm_backend->no_layer_plan_cache &&
      !drm_output->layer_plan_retry && !drm_output->force_composition &&
      drm_output->frame_layers.size != 0;
  drm_output->tested_layer_plan_generation = output->layer_plan_generation;
  return ok;
}

bool backend_build_surface_feedback(struct vt_backend_t         *backend,
                                    struct vt_surface_t         *surface,
                                    struct vt_output_t          *output,
                                    struct vt_dmabuf_feedback_t *feedback) {
  VT_PROFILE_SCOPE();

  assert(backend && surface && output && feedback);

  struct vt_drm_backend_master_state_t *drm_master =
      BACKEND_DATA(backend, struct vt_drm_backend_master_state_t);

  struct vt_drm_output_state_t *drm_output =
      BACKEND_DATA(output, struct vt_drm_output_state_t);

  assert(drm_master && drm_output && drm_master->main_drm &&
         drm_master->main_drm->dev);

  if (!drm_output->crtc || !drm_output->crtc->plane_primary) {
    VT_ERROR(drm_master->comp->log,
             "Cannot build surface feedback for surface %p, output %p; CRTC or"
             "primary plane is not available",
             (void *)surface, (void *)output);
    return false;
  }

  feedback->dev_main = drm_master->main_drm->dev;

  struct vt_dmabuf_tranche_t *scanout_tranche =
      vt_dmabuf_feedback_add_tranche(feedback, drm_master->main_drm->dev,
                                     VT_DMABUF_TRANCHE_FLAG_DIRECT_SCANOUT);

  if (!scanout_tranche) {
    VT_ERROR(drm_master->comp->log,
             "Failed to create direct-scanout tranche for surface feedback of "
             "surface %p, output %p",
             (void *)surface, (void *)output);
    return false;
  }

  vt_drm_format_array_intersect(&scanout_tranche->formats,
                                &drm_master->main_drm->sampling_formats,
                                &drm_output->crtc->plane_primary->formats);

  VT_TRACE(drm_master->comp->log,
           "Surface feedback for surface=%p output=%p: direct scanout tranche",
           (void *)surface, (void *)output);

  _log_dmabuf_tranche(drm_master->comp, scanout_tranche,
                      drm_master->main_drm->dev->path);

  struct vt_dmabuf_tranche_t *fallback_tranche = vt_dmabuf_feedback_add_tranche(
      feedback, drm_master->main_drm->dev, VT_DMABUF_TRANCHE_FLAG_COMPOSITE);

  if (!fallback_tranche) {
    VT_ERROR(drm_master->comp->log,
             "Failed to create fallback tranche for surface feedback of "
             "surface %p, output %p",
             (void *)surface, (void *)output);
    return false;
  }

  if (!vt_drm_format_array_copy(&fallback_tranche->formats,
                                &drm_master->main_drm->sampling_formats)) {
    VT_ERROR(drm_master->comp->log,
             "Failed to copy renderer formats into fallback tranche");
    return false;
  }

  VT_TRACE(drm_master->comp->log,
           "Surface feedback for surface=%p output=%p: composite tranche",
           (void *)surface, (void *)output);

  _log_dmabuf_tranche(drm_master->comp, fallback_tranche,
                      drm_master->main_drm->dev->path);

  return true;
}

static bool _drm_ensure_scanout_formats(struct vt_backend_t          *backend,
                                        struct vt_drm_output_state_t *output) {
  /* formats still valid, return. */
  if (output->scanout_formats_valid &&
      output->scanout_formats_crtc == output->crtc)
    return true;

  _drm_invalidate_scanout_formats(output);

  if (!output->crtc)
    return false;

  struct vt_drm_backend_master_state_t *master =
      BACKEND_DATA(backend, struct vt_drm_backend_master_state_t);

  /* initalize new formats: get scanout formats of output and intersect with
   * sampling formats */
  struct wl_array plane_formats, formats;
  wl_array_init(&plane_formats);
  wl_array_init(&formats);

  bool ok = _drm_output_scanout_formats(output->drm_backend, output,
                                        &plane_formats) &&
            vt_drm_format_array_intersect(
                &formats, &master->main_drm->sampling_formats, &plane_formats);

  vt_drm_format_array_free(&plane_formats);

  if (!ok) {
    vt_drm_format_array_free(&formats);
    return false;
  }

  vt_drm_format_array_free(&output->scanout_formats);
  output->scanout_formats = formats;
  output->scanout_formats_crtc = output->crtc;
  output->scanout_formats_valid = true;
  return true;
}

static bool _drm_layer_format_eligible(struct vt_drm_output_state_t *output,
                                       struct vt_buffer_t *buf, size_t index,
                                       bool *changed) {
  struct vt_dmabuf_attr_t attr = {0};
  bool                    has_dmabuf = buf && vt_buffer_get_dmabuf(buf, &attr);
  struct wl_array        *cache = &output->scanout_eligibility;
  size_t count = cache->size / sizeof(struct vt_drm_scanout_eligibility_t);

  /* ensure capacity */
  while (count <= index) {
    struct vt_drm_scanout_eligibility_t *entry =
        wl_array_add(cache, sizeof(*entry));

    if (!entry) {
      *changed = true;
      return false;
    }
    memset(entry, 0, sizeof(*entry));
    count++;
  }

  /* try cache hit */
  struct vt_drm_scanout_eligibility_t *entry =
      &((struct vt_drm_scanout_eligibility_t *)cache->data)[index];

  *changed = !entry->valid || entry->has_dmabuf != has_dmabuf ||
             (has_dmabuf &&
              (entry->format != attr.format || entry->modifier != attr.mod));

  if (!*changed)
    return entry->eligible;

  /* no cache hit, re-evaluate eligibility */
  *entry = (struct vt_drm_scanout_eligibility_t){
      .valid = true,
      .has_dmabuf = has_dmabuf,
      .format = attr.format,
      .modifier = attr.mod,
  };

  if (has_dmabuf) {
    /* if the layer has a dmabuf, test if the scanout formats of the output
     * still include the layer's format */
    struct vt_drm_format_t  key = {.format = attr.format};
    struct vt_drm_format_t *format =
        vt_drm_format_array_get_format(&output->scanout_formats, &key);
    entry->eligible = format && vt_drm_format_get_mod(format, attr.mod);
  }
  return entry->eligible;
}

static bool
_drm_output_scanout_formats(struct vt_drm_backend_state_t *drm,
                            struct vt_drm_output_state_t  *drm_output,
                            struct wl_array               *formats) {
  VT_PROFILE_SCOPE();
  assert(drm && drm_output && drm_output->crtc && formats);
  assert(drm_output->crtc->index < 32);

  struct wl_array out;
  wl_array_init(&out);

  uint32_t crtc_mask = 1u << drm_output->crtc->index;

  struct vt_drm_plane_t *plane;

  wl_array_for_each(plane, &drm->planes) {
    if (!(plane->possible_crtcs & crtc_mask))
      continue;

    /* Normal surfaces shouldn't use cursor-plane capabilities. */
    if (plane->type == DRM_PLANE_TYPE_CURSOR)
      continue;

    if (!vt_drm_format_array_union(&out, &out, &plane->formats)) {
      vt_drm_format_array_free(&out);
      return false;
    }
  }

  if (vt_drm_format_array_count(&out) == 0) {
    vt_drm_format_array_free(&out);
    return false;
  }

  vt_drm_format_array_free(formats);
  *formats = out;

  return true;
}

bool backend_build_surface_feedback_drm(struct vt_backend_t         *backend,
                                        struct vt_surface_t         *surface,
                                        struct vt_output_t          *output,
                                        struct vt_dmabuf_feedback_t *feedback) {
  VT_PROFILE_SCOPE();

  assert(backend && surface && output && feedback);

  struct vt_drm_backend_master_state_t *drm_master =
      BACKEND_DATA(backend, struct vt_drm_backend_master_state_t);

  struct vt_drm_output_state_t *drm_output =
      BACKEND_DATA(output, struct vt_drm_output_state_t);

  assert(drm_master && drm_output && drm_master->main_drm &&
         drm_master->main_drm->dev);

  if (!drm_output->crtc || !drm_output->crtc->plane_primary) {
    VT_ERROR(drm_master->comp->log,
             "Cannot build surface feedback for surface %p, output %p; CRTC or"
             "primary plane is not available",
             (void *)surface, (void *)output);
    return false;
  }

  feedback->dev_main = drm_master->main_drm->dev;

  struct vt_dmabuf_tranche_t *scanout_tranche =
      vt_dmabuf_feedback_add_tranche(feedback, drm_master->main_drm->dev,
                                     VT_DMABUF_TRANCHE_FLAG_DIRECT_SCANOUT);

  if (!scanout_tranche) {
    VT_ERROR(drm_master->comp->log,
             "Failed to create direct-scanout tranche for surface feedback of "
             "surface %p, output %p",
             (void *)surface, (void *)output);
    return false;
  }

  if (!_drm_ensure_scanout_formats(backend, drm_output))
    return false;

  bool ok = vt_drm_format_array_copy(&scanout_tranche->formats,
                                     &drm_output->scanout_formats);

  if (!ok)
    return false;

  VT_TRACE(drm_master->comp->log,
           "Surface feedback for surface=%p output=%p: direct scanout tranche",
           (void *)surface, (void *)output);

  _log_dmabuf_tranche(drm_master->comp, scanout_tranche,
                      drm_master->main_drm->dev->path);

  struct vt_dmabuf_tranche_t *fallback_tranche = vt_dmabuf_feedback_add_tranche(
      feedback, drm_master->main_drm->dev, VT_DMABUF_TRANCHE_FLAG_COMPOSITE);

  if (!fallback_tranche) {
    VT_ERROR(drm_master->comp->log,
             "Failed to create fallback tranche for surface feedback of "
             "surface %p, output %p",
             (void *)surface, (void *)output);
    return false;
  }

  if (!vt_drm_format_array_copy(&fallback_tranche->formats,
                                &drm_master->main_drm->sampling_formats)) {
    VT_ERROR(drm_master->comp->log,
             "Failed to copy renderer formats into fallback tranche");
    return false;
  }

  VT_TRACE(drm_master->comp->log,
           "Surface feedback for surface=%p output=%p: composite tranche",
           (void *)surface, (void *)output);

  _log_dmabuf_tranche(drm_master->comp, fallback_tranche,
                      drm_master->main_drm->dev->path);

  return true;
}

bool backend_prepare_output_frame_drm(struct vt_backend_t *backend,
                                      struct vt_output_t  *output) {
  VT_PROFILE_SCOPE();

  if (!backend || !backend->comp || backend->comp->suspended || !output ||
      !output->user_data)
    return false;

  struct vt_drm_output_state_t *drm_output =
      BACKEND_DATA(output, struct vt_drm_output_state_t);

  if (!drm_output)
    return false;

  if (drm_output->flip_inflight || drm_output->pending_valid)
    return false;

  if (!output->needs_repaint && drm_output->modeset_bootstrapped)
    return false;

  if (!_drm_output_sync_refresh(drm_output)) {
    VT_WARN(
        backend->comp->log,
        "Requested DRM output refresh rate is not available on connector %u.",
        drm_output->conn_id);
  }

  return true;
}

bool backend_implement_drm(struct vt_compositor_t *comp) {
  if (!comp || !comp->backend || !comp->session)
    return false;

  VT_TRACE(comp->log, "Implementing backend...");

  comp->backend->platform = VT_BACKEND_DRM_GBM;

  comp->backend->impl = (struct vt_backend_interface_t){
      .init = backend_init_drm,
      .is_dmabuf_importable = backend_is_dmabuf_importable_drm,
      .allocate_buffer = backend_allocate_buffer_drm,
      .get_ideal_format_for_output = backend_get_ideal_format_for_output_drm,
      .clear_buffer = backend_clear_buffer_drm,
      .handle_frame = backend_handle_frame_drm,
      .commit_cursor_only = backend_commit_cursor_only_drm,
      .terminate = backend_terminate_drm,
      .prepare_output_frame = backend_prepare_output_frame_drm,
      .reuse_output_layers = _drm_reuse_output_layers,
      .test_output_layers = backend_test_output_layers_drm,
      .build_surface_feedback = backend_build_surface_feedback_drm,
  };

  comp->session->impl = (struct vt_session_interface_t){
      .init = vt_session_init_drm,
      .close_device = vt_session_close_device_drm,
      .open_device = vt_session_open_device_drm,
      .manage_device = vt_session_manage_device_drm,
      .unmanage_device = vt_session_unmanage_device_drm,
      .device_from_fd = vt_session_device_from_fd_drm,
      .get_native_handle = vt_session_get_native_handle_drm,
      .finish_native_handle = vt_session_finish_native_handle_drm,
      .get_native_handle_render_node = vt_session_get_native_handle_render_node,
      .terminate = vt_session_terminate_drm,
  };

  return true;
}

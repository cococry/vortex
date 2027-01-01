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
#include "vt_shell.h"
#include "core/compositor.h"
#include "core/content_update.h"
#include "core/core_types.h"
#include "core/output.h"
#include "core/scene.h"
#include "core/surface.h"
#include "foreign_toplevel_list.h"
#include "input/wl_seat.h"
#include "linux_dmabuf.h"
#include "protocols/keyboard_shortcuts_inhibit.h"
#include "vt-shell-v2-server-protocol.h"
#include "vt_keybinds.h"
#include "vt_surface.h"
#include "vt_window_list.h"
#include "wl_surface.h"
#include "xdg_shell.h"
#include <fcntl.h>
#include <linux/sync_file.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

struct vt_shell_t {
  struct wl_resource         *res;
  struct vt_window_manager_t *wm;
  struct wl_list              pending, bindings;
  struct vt_window_t         *focus, *pointer;
  bool                        focus_pending, custom_pointer;
  double                      pointer_x, pointer_y;
};

struct vt_shell_output_t {
  struct wl_resource     *res;
  struct vt_output_t     *output;
  struct vt_surface_t    *surface;
  struct wl_listener      destroy;
  bool                    frame_pending, tracking, awaiting_frame, exported;
  pixman_region32_t       pending_damage, sent_damage;
  struct wl_event_source *damage_idle, *cursor_timer, *buffer_retry;
  bool                    cursor_waiting, cursor_expired;
  uint32_t                serial, outstanding, ack;
  int                     render_fence;
};

struct vt_shell_pointer_binding_t {
  struct wl_resource *res;
  struct wl_list      link;
  struct vt_window_t *target;
  uint32_t            button, modifiers, serial;
  bool                enabled, pending_enabled, pressed;
};

struct vt_shell_window_t {
  struct wl_resource       *res;
  struct vt_xdg_toplevel_t *top;
  struct wl_list            link;
  struct wl_listener        output_destroy;
  struct wl_resource       *output;
  struct vt_box_t           geometry;
  struct {
    int32_t                       x, y, width, height;
    uint32_t                      mode, serial, edges;
    struct vt_window_visibility_t visibility;
    bool                          visibility_set;
    pixman_region32_t            *opaque_region;
    bool                          opaque_set;
    bool position, mode_set, minimize, minimized, raise, close, interact;
  } pending;
};

static void _shell_destroy(struct wl_client *client, struct wl_resource *res);
static int  _cursor_timeout(void *data);
static void _send_damage(void *data);
static void _track_damage(struct wl_client *client, struct wl_resource *res);
static void _damage(struct wl_client *client, struct wl_resource *res,
                    int32_t x, int32_t y, int32_t width, int32_t height);
static void _ack_damage(struct wl_client *client, struct wl_resource *res,
                        uint32_t serial);
static int      _retry_buffer(void *data);
static bool     _lend_buffer(struct vt_shell_output_t *handle);
static bool     _share_buffer(struct wl_client *client, struct wl_resource *set,
                              struct vt_output_render_buffer_t *slot);
static void _get_buffers(struct wl_client *client, struct wl_resource *res,
                         uint32_t id, uint32_t width, uint32_t height);
static void _set_render_fence(struct wl_client *client, struct wl_resource *res,
                              int fd);
static void _finish_batch(struct vt_shell_output_t *handle);
static void _present(struct wl_client *client, struct wl_resource *res,
                     uint32_t serial, struct wl_resource *buffer, int fd);
static void _output_detach(struct vt_shell_output_t *handle);
static void _output_surface_destroy(struct wl_listener *listener, void *data);
static void _output_unbind(struct wl_resource *res);
static bool _output_commit(struct vt_surface_t        *surf,
                           struct vt_content_update_t *cu);
static bool _output_apply(struct vt_surface_t        *surf,
                          struct vt_content_update_t *cu);
static void _output_set_surface(struct wl_client   *client,
                                struct wl_resource *res,
                                struct wl_resource *surface);
static void _output_request_frame(struct wl_client   *client,
                                  struct wl_resource *res);
static void _shell_unbind(struct wl_resource *res);
static void _shell_binding_unbind(struct wl_resource *res);
static void _shell_binding_enable(struct wl_client   *client,
                                  struct wl_resource *res, uint32_t enabled);
static void _shell_get_pointer_binding(struct wl_client   *client,
                                       struct wl_resource *res, uint32_t id,
                                       uint32_t button, uint32_t modifiers);
static uint32_t _shell_modifiers(struct vt_input_backend_t *input);
static void     _shell_window_unbind(struct wl_resource *res);
static void     _shell_output_destroy(struct wl_listener *listener, void *data);
static struct vt_shell_window_t *_shell_stage(struct wl_resource *res);
static void                      _free_region(pixman_region32_t *region);
static void                      _shell_opaque_region(struct wl_client   *client,
                                                      struct wl_resource *res,
                                                      struct wl_resource *region);
static void _shell_occlusion(struct wl_client *client, struct wl_resource *res,
                             uint32_t flags);
static void _shell_projection(struct wl_client *client, struct wl_resource *res,
                              int32_t x, int32_t y, int32_t width,
                              int32_t height);
static void _shell_raise(struct wl_client *client, struct wl_resource *res);
static void _shell_close(struct wl_client *client, struct wl_resource *res);
static void _shell_position(struct wl_client *client, struct wl_resource *res,
                            int32_t x, int32_t y);
static void _shell_size(struct wl_client *client, struct wl_resource *res,
                        int32_t width, int32_t height);
static void _shell_mode(struct wl_client *client, struct wl_resource *res,
                        uint32_t mode, struct wl_resource *output);
static void _shell_minimize(struct wl_client *client, struct wl_resource *res,
                            uint32_t minimized);
static void _shell_interact(struct wl_client *client, struct wl_resource *res,
                            uint32_t serial, uint32_t edges);
static void _shell_focus(struct wl_client *client, struct wl_resource *res,
                         struct wl_resource *window);
static void _shell_send_state(struct vt_shell_window_t *handle);
static void _shell_send_mode_request(struct vt_shell_window_t *handle,
                                     uint32_t mode, struct vt_output_t *output);
static void _shell_apply(struct vt_shell_window_t *handle);
static void _shell_commit(struct wl_client *client, struct wl_resource *res,
                          uint32_t serial);
static void _shell_bind(struct wl_client *client, void *data, uint32_t version,
                        uint32_t id);

static const struct vt_shell_output_v2_interface output_impl = {
    .destroy = _shell_destroy,
    .set_surface = _output_set_surface,
    .request_frame = _output_request_frame,
    .track_damage = _track_damage,
    .damage = _damage,
    .ack_damage = _ack_damage,
    .get_buffers = _get_buffers,
    .set_render_fence = _set_render_fence,
    .present = _present,
};

static const struct vt_surface_role_impl_t output_role = {
    .type = VT_SURFACE_ROLE_VT_SHELL_OUTPUT,
    .commit = _output_commit,
    .apply = _output_apply,
};

static const struct vt_shell_v2_interface shell_impl = {
    .destroy = _shell_destroy,
    .focus = _shell_focus,
    .get_pointer_binding = _shell_get_pointer_binding,
    .commit = _shell_commit,
};

static const struct vt_shell_pointer_binding_v2_interface binding_impl = {
    .destroy = _shell_destroy,
    .set_enabled = _shell_binding_enable,
};

static void _get_surfaces(struct wl_client *client, struct wl_resource *res,
                          uint32_t id);

static const struct vt_shell_window_v2_interface window_impl = {
    .get_surfaces = _get_surfaces,
    .set_occlusion = _shell_occlusion,
    .set_opaque_region = _shell_opaque_region,
    .set_projection = _shell_projection,
    .destroy = _shell_destroy,
    .raise = _shell_raise,
    .close = _shell_close,
    .set_position = _shell_position,
    .set_size = _shell_size,
    .set_mode = _shell_mode,
    .set_minimized = _shell_minimize,
    .begin_interaction = _shell_interact,
};

static void _shell_destroy(struct wl_client *client, struct wl_resource *res) {
  (void)client;
  wl_resource_destroy(res);
}

static int _cursor_timeout(void *data) {
  struct vt_shell_output_t *handle = data;
  struct vt_output_t       *output = handle->output;

  handle->cursor_waiting = false;
  handle->cursor_expired = true;

  if (output->cursor_dirty)
    vt_comp_schedule_cursor_commit(output->backend->comp, output);

  return 0;
}

static void _send_damage(void *data) {
  struct vt_shell_output_t *handle = data;
  struct vt_output_t       *output = handle->output;
  handle->damage_idle = NULL;

  if (!output->shell_surface || output->backend->comp->suspended ||
      output->backend->comp->session_lock.active || handle->awaiting_frame ||
      handle->outstanding ||
      !pixman_region32_not_empty(&handle->pending_damage))
    return;

  if (!_lend_buffer(handle))
    return;

  /* a newly exposed buffer must arrive before the shell draws this batch */
  if (!vt_proto_vt_surface_flush(output, &handle->pending_damage))
    return;

  int             count;
  pixman_box32_t *boxes =
      pixman_region32_rectangles(&handle->pending_damage, &count);

  if (count > VT_OUTPUT_MAX_DAMAGE_RECTS) {
    boxes = pixman_region32_extents(&handle->pending_damage);
    count = 1;
  }

  struct vt_box_t rects[VT_OUTPUT_MAX_DAMAGE_RECTS];

  for (int i = 0; i < count; i++) {
    rects[i] =
        (struct vt_box_t){boxes[i].x1, boxes[i].y1, boxes[i].x2 - boxes[i].x1,
                          boxes[i].y2 - boxes[i].y1};
  }

  struct wl_array batch = {.data = rects, .size = count * sizeof(*rects)};

  if (!++handle->serial)
    handle->serial++;

  pixman_region32_t previous = handle->sent_damage;
  handle->sent_damage = handle->pending_damage;
  handle->pending_damage = previous;
  handle->outstanding = handle->serial;
  vt_shell_output_v2_send_damage(handle->res, handle->serial, &batch);
  pixman_region32_clear(&handle->pending_damage);
}

static void _track_damage(struct wl_client *client, struct wl_resource *res) {
  (void)client;
  struct vt_shell_output_t *handle = wl_resource_get_user_data(res);

  if (!handle || handle->tracking)
    return;

  handle->tracking = true;
  handle->output->scene_cache_valid = false;
  vt_proto_vt_shell_damage_whole(handle->output);
}

static void _damage(struct wl_client *client, struct wl_resource *res,
                    int32_t x, int32_t y, int32_t width, int32_t height) {
  (void)client;
  struct vt_shell_output_t *handle = wl_resource_get_user_data(res);

  if (!handle || !handle->tracking || width <= 0 || height <= 0)
    return;

  struct vt_output_t *output = handle->output;
  int32_t             right = VT_MIN((int64_t)x + width, output->width);
  int32_t             bottom = VT_MIN((int64_t)y + height, output->height);
  x = VT_MAX(x, 0);
  y = VT_MAX(y, 0);

  if (right <= x || bottom <= y)
    return;

  pixman_region32_union_rect(&handle->pending_damage, &handle->pending_damage,
                             x, y, right - x, bottom - y);
  vt_proto_vt_shell_schedule_damage(output);
}

static void _ack_damage(struct wl_client *client, struct wl_resource *res,
                        uint32_t serial) {
  (void)client;
  struct vt_shell_output_t *handle = wl_resource_get_user_data(res);

  if (handle && serial == handle->outstanding)
    handle->ack = serial;
}

static int _retry_buffer(void *data) {
  struct vt_shell_output_t *handle = data;
  struct vt_compositor_t   *comp = handle->output->backend->comp;

  if (!comp->suspended && !comp->session_lock.active && _lend_buffer(handle))
    vt_proto_vt_shell_schedule_damage(handle->output);

  return 0;
}

static bool _lend_buffer(struct vt_shell_output_t *handle) {
  struct vt_output_t *output = handle->output;

  if (output->n_render_buffers < VT_OUTPUT_POOL_SIZE ||
      !output->render_buffers[0].shell)
    return true;

  for (uint32_t i = 0; i < VT_OUTPUT_POOL_SIZE; i++) {
    struct vt_output_render_buffer_t *slot = &output->render_buffers[i];

    if (slot->lent || !slot->shell || !slot->shell->res)
      return true;
  }

  /* leave the other slots available for scanout and server composition */
  struct vt_output_render_buffer_t *slot =
      output->impl->acquire_render_buffer(output, true);

  if (!slot) {
    /* a dropped frame's fence can signal without another page flip */
    if (!handle->buffer_retry)
      handle->buffer_retry = wl_event_loop_add_timer(
          output->backend->comp->wl.evloop, _retry_buffer, handle);

    if (!handle->buffer_retry ||
        wl_event_source_timer_update(handle->buffer_retry, 1) < 0)
      wl_resource_post_no_memory(handle->res);

    return false;
  }

  if (handle->buffer_retry)
    wl_event_source_timer_update(handle->buffer_retry, 0);

  if (wl_resource_get_client(slot->shell->res) !=
      wl_resource_get_client(handle->res))
    return true;

  if (!slot->shell_drawn && handle->tracking && output->shell_surface)
    pixman_region32_union_rect(&handle->pending_damage, &handle->pending_damage,
                               0, 0, output->width, output->height);

  slot->lent = slot->shell_drawn = true;
  wl_buffer_send_release(slot->shell->res);
  return true;
}

static bool _share_buffer(struct wl_client *client, struct wl_resource *set,
                          struct vt_output_render_buffer_t *slot) {
  struct vt_dmabuf_attr_t attr = slot->attr;
  uint32_t                planes[VT_DMABUF_PLANES_CAP][2];
  int                     p = 0;

  /* the wl_buffer owns its descriptors even if the output goes away */
  for (; p < attr.num_planes; p++) {
    attr.fds[p] = fcntl(slot->attr.fds[p], F_DUPFD_CLOEXEC, 0);

    if (attr.fds[p] < 0)
      break;

    planes[p][0] = attr.offsets[p];
    planes[p][1] = attr.strides[p];
  }

  struct wl_resource *buffer =
      p == attr.num_planes ? vt_dmabuf_create_resource(client, 0, &attr) : NULL;

  if (!buffer) {
    while (p)
      close(attr.fds[--p]);

    return false;
  }

  struct vt_buffer_t *buf = vt_proto_linux_dmabuf_v1_get_buffer(buffer);

  if (!buf) {
    wl_resource_destroy(buffer);
    return false;
  }

  buf->target = slot;
  slot->shell = wl_resource_get_user_data(buffer);
  struct wl_array layout = {.data = planes, .size = p * sizeof(planes[0])};
  vt_shell_buffers_v2_send_buffer(set, buffer, attr.fds[0], attr.format,
                                  attr.mod >> 32, attr.mod, &layout);
  return true;
}

static void _get_buffers(struct wl_client *client, struct wl_resource *res,
                         uint32_t id, uint32_t width, uint32_t height) {
  struct vt_shell_output_t *handle = wl_resource_get_user_data(res);
  struct vt_output_t       *output = handle ? handle->output : NULL;
  struct wl_resource       *set =
      wl_resource_create(client, &vt_shell_buffers_v2_interface, 1, id);

  if (!set) {
    wl_client_post_no_memory(client);
    return;
  }

  if (!output || output->n_render_buffers < VT_OUTPUT_POOL_SIZE ||
      width != output->width || height != output->height ||
      output->backend->comp->session_lock.active || !output->impl ||
      !output->impl->retire_render_buffers ||
      !vt_proto_vt_shell_owns_client(&output->backend->comp->wm, client))
    goto done;

  for (unsigned i = 0; i < VT_OUTPUT_POOL_SIZE; i++) {
    struct vt_output_render_buffer_t *slot = &output->render_buffers[i];

    if (slot->shell || !slot->single_fd)
      goto done;
  }

  struct vt_output_render_buffer_t *first =
      output->impl->acquire_render_buffer(output, true);

  if (!first)
    goto done;

  /* the first buffer is writable as soon as the roundtrip completes */
  unsigned start = first - output->render_buffers;

  for (unsigned i = 0; i < VT_OUTPUT_POOL_SIZE; i++) {
    if (!_share_buffer(
            client, set,
            &output->render_buffers[(start + i) % VT_OUTPUT_POOL_SIZE]))
      goto done;

    /* even a partial export outlives wl_buffer.destroy */
    handle->exported = true;
  }

  first->lent = first->shell_drawn = true;

done:
  vt_shell_buffers_v2_send_done(set);
  wl_resource_destroy(set);
}

static void _set_render_fence(struct wl_client *client, struct wl_resource *res,
                              int fd) {
  (void)client;
  struct vt_shell_output_t *handle = wl_resource_get_user_data(res);
  struct sync_file_info     info = {0};

  if (!handle || !handle->surface || handle->render_fence >= 0 ||
      ioctl(fd, SYNC_IOC_FILE_INFO, &info) < 0) {
    close(fd);

    if (handle)
      wl_resource_post_error(res, 0, "invalid output fence");

    return;
  }

  handle->render_fence = fd;
}

static void _finish_batch(struct vt_shell_output_t *handle) {
  if (handle->cursor_waiting) {
    /* disarm cursor timer to skip _cursor_timeout and merge the cursor into
     * the full output commit. */
    wl_event_source_timer_update(handle->cursor_timer, 0);
    handle->cursor_waiting = false;
  }

  handle->outstanding = 0;
  /* keep accumulating desktop damage until the backend can present again. */
  handle->awaiting_frame = true;
}

static void _present(struct wl_client *client, struct wl_resource *res,
                     uint32_t serial, struct wl_resource *buffer, int fd) {
  struct vt_shell_output_t *handle = wl_resource_get_user_data(res);
  struct vt_output_t       *output = handle ? handle->output : NULL;
  struct vt_surface_t      *surf = handle ? handle->surface : NULL;
  struct sync_file_info     info = {0};

  struct vt_linux_dmabuf_v1_buffer_t *dma =
      vt_proto_linux_dmabuf_v1_from_buffer_res(buffer);
  struct vt_output_render_buffer_t *slot =
      dma && dma->buf ? dma->buf->target : NULL;

  if ((dma && dma->buf && dma->buf->retired_target) ||
      (slot && (!slot->lent || slot->output != output))) {
    close(fd);
    wl_resource_post_error(res, 0, "invalid output buffer");
    return;
  }

  if (!surf || output->shell_surface != surf || !serial ||
      handle->outstanding != serial) {
    close(fd);
    wl_buffer_send_release(buffer);
    return;
  }

  if (!dma || dma->w != output->width || dma->h != output->height ||
      handle->render_fence >= 0 || !wl_list_empty(&surf->content_updates) ||
      ioctl(fd, SYNC_IOC_FILE_INFO, &info) < 0) {
    close(fd);
    wl_resource_post_error(res, 0, "invalid output presentation");
    return;
  }

  struct vt_buffer_t     *buf = vt_wl_buffer_ref(buffer);
  struct vt_buffer_use_t *use =
      buf ? vt_buffer_use_create_take(surf->comp, surf->comp->renderer, &buf,
                                      NULL, &fd)
          : NULL;

  if (!use) {
    if (buf)
      vt_buffer_unref(&buf);

    close(fd);
    wl_client_post_no_memory(client);
    return;
  }

  if (slot)
    slot->lent = false;

  vt_surface_apply_buffer_use(surf, use);
  _finish_batch(handle);
  pixman_region32_union(&output->damage, &output->damage, &handle->sent_damage);
  vt_comp_schedule_repaint(surf->comp, output);
}

static void _output_detach(struct vt_shell_output_t *handle) {
  struct vt_output_t *output = handle->output;

  if (handle->exported) {
    handle->exported = false;

    if (output->n_render_buffers >= VT_OUTPUT_POOL_SIZE)
      output->impl->retire_render_buffers(output);
  }

  if (!handle->surface)
    return;

  if (handle->render_fence >= 0) {
    close(handle->render_fence);
    handle->render_fence = -1;
  }

  wl_list_remove(&handle->destroy.link);
  handle->surface->role.data = NULL;
  handle->surface = NULL;

  if (output->shell_surface) {
    output->shell_surface = NULL;
    handle->awaiting_frame = false;
    handle->outstanding = handle->ack = 0;
    pixman_region32_clear(&handle->pending_damage);

    if (handle->tracking)
      vt_proto_vt_surface_flush(output, NULL);

    output->scene_cache_valid = false;
    vt_output_invalidate_layer_plan(output);
    vt_output_damage_whole(output);
    vt_window_manager_repick_pointer(&output->backend->comp->wm);
  }
}

static void _output_surface_destroy(struct wl_listener *listener, void *data) {
  (void)data;
  struct vt_shell_output_t *handle = wl_container_of(listener, handle, destroy);
  _output_detach(handle);
}

static void _output_unbind(struct wl_resource *res) {
  struct vt_shell_output_t *handle = wl_resource_get_user_data(res);

  if (!handle)
    return;

  _output_detach(handle);

  if (handle->damage_idle)
    wl_event_source_remove(handle->damage_idle);

  if (handle->cursor_timer)
    wl_event_source_remove(handle->cursor_timer);

  if (handle->buffer_retry)
    wl_event_source_remove(handle->buffer_retry);

  pixman_region32_fini(&handle->pending_damage);
  pixman_region32_fini(&handle->sent_damage);
  handle->output->shell_output = NULL;
  wl_resource_set_user_data(res, NULL);
  free(handle);
}

static bool _output_commit(struct vt_surface_t        *surf,
                           struct vt_content_update_t *cu) {
  /* a later commit can arrive while this one is waiting for its fence */
  struct vt_shell_output_t *handle = surf->role.data;
  if (handle->render_fence >= 0) {
    struct vt_dmabuf_attr_t attr;

    if (cu->acquire_source || cu->acquire_fence_fd >= 0 ||
        !cu->state.buffer_attached || !cu->state.buf ||
        !vt_buffer_get_dmabuf(cu->state.buf, &attr)) {
      wl_resource_post_error(handle->res, 0,
                             "expected a DMA-BUF with one render fence");
      return false;
    }

    cu->acquire_fence_fd = handle->render_fence;
    handle->render_fence = -1;
  }

  if (cu->state.buf && cu->state.buf->target) {
    struct vt_output_render_buffer_t *slot = cu->state.buf->target;

    if (!slot->lent || slot->output != handle->output) {
      wl_resource_post_error(handle->res, 0, "invalid output buffer");
      return false;
    }

    slot->lent = false;
  }

  cu->shell_damage_ack = handle->ack;
  handle->ack = 0;
  return true;
}

static bool _output_apply(struct vt_surface_t        *surf,
                          struct vt_content_update_t *cu) {
  struct vt_shell_output_t *handle = surf->role.data;
  struct vt_output_t       *output = handle->output;
  struct vt_buffer_t       *buf = vt_surface_get_buffer(surf);
  bool active = buf && !buf->retired_target && buf->width == output->width &&
                buf->height == output->height;

  if (cu->state.buffer_attached && cu->shell_damage_ack && active &&
      cu->shell_damage_ack == handle->outstanding) {
    _finish_batch(handle);
  }

  if (active != (output->shell_surface != NULL)) {
    handle->awaiting_frame = false;
    handle->outstanding = 0;
    pixman_region32_clear(&handle->pending_damage);
    output->shell_surface = active ? surf : NULL;

    if (active)
      vt_scene_node_set_position(surf->scene_node, output->x, output->y);
    else if (handle->tracking)
      vt_proto_vt_surface_flush(output, NULL);

    output->scene_cache_valid = false;
    vt_output_invalidate_layer_plan(output);
    vt_output_damage_whole(output);
    vt_proto_vt_shell_damage_whole(output);
    vt_window_manager_repick_pointer(&surf->comp->wm);
  } else if (active) {
    /* the shell supplies pixel damage even on a scaled output */
    pixman_region32_union(&output->damage, &output->damage,
                          &surf->applied.damage);

    if (cu->state.buffer_attached &&
        !pixman_region32_not_empty(&output->damage))
      vt_output_damage_whole(output);

    if (pixman_region32_not_empty(&output->damage) ||
        !wl_list_empty(&surf->frame_callbacks))
      vt_comp_schedule_repaint(surf->comp, output);
  }

  /* let the first flip retire the previous image before lending another */
  if (active && cu->state.buffer_attached && buf->target)
    handle->awaiting_frame = true;

  /* this surface's damage belongs to the submitted frame only */
  pixman_region32_clear(&surf->applied.damage);
  return true;
}

static void _output_set_surface(struct wl_client   *client,
                                struct wl_resource *res,
                                struct wl_resource *surface) {
  struct vt_shell_output_t *handle = wl_resource_get_user_data(res);

  if (!handle)
    return;

  struct vt_surface_t *surf = wl_resource_get_user_data(surface);

  if (!vt_proto_vt_shell_owns_client(&surf->comp->wm, client) ||
      handle->surface || surf->role.data || surf->current_buf_use ||
      !vt_surface_set_role(surf, &output_role, handle)) {
    wl_resource_post_error(res, 0, "expected an unused shell surface");
    return;
  }

  handle->surface = surf;
  handle->destroy.notify = _output_surface_destroy;
  wl_resource_add_destroy_listener(surface, &handle->destroy);
}

static void _output_request_frame(struct wl_client   *client,
                                  struct wl_resource *res) {
  (void)client;
  struct vt_shell_output_t *handle = wl_resource_get_user_data(res);

  if (!handle || handle->frame_pending)
    return;

  handle->frame_pending = true;
  vt_comp_schedule_repaint(handle->output->backend->comp, handle->output);
}

static void _shell_unbind(struct wl_resource *res) {
  struct vt_shell_t          *shell = wl_resource_get_user_data(res);
  struct vt_window_manager_t *wm = shell->wm;
  wm->shell = NULL;
  struct vt_output_t *output;

  wl_list_for_each(output, &wm->comp->outputs, link_global) {
    if (output->shell_output)
      _output_unbind(output->shell_output->res);
  }

  vt_proto_vt_keybinds_clear(wm->comp->seat);

  if (wm->interaction.window)
    vt_window_manager_cancel_window_interaction(wm->interaction.window);

  struct vt_shell_pointer_binding_t *binding, *tmp;

  wl_list_for_each_safe(binding, tmp, &shell->bindings, link) {
    _shell_binding_unbind(binding->res);
  }

  struct vt_window_t *win;

  wl_list_for_each(win, &wm->windows, link) {
    if (win->shell)
      _shell_window_unbind(win->shell->res);
  }

  free(shell);
}

static void _shell_binding_unbind(struct wl_resource *res) {
  struct vt_shell_pointer_binding_t *binding = wl_resource_get_user_data(res);

  if (!binding)
    return;

  wl_list_remove(&binding->link);
  wl_resource_set_user_data(res, NULL);
  free(binding);
}

static void _shell_binding_enable(struct wl_client   *client,
                                  struct wl_resource *res, uint32_t enabled) {
  (void)client;
  struct vt_shell_pointer_binding_t *binding = wl_resource_get_user_data(res);

  if (binding)
    binding->pending_enabled = enabled != 0;
}

static void _shell_get_pointer_binding(struct wl_client   *client,
                                       struct wl_resource *res, uint32_t id,
                                       uint32_t button, uint32_t modifiers) {
  struct vt_shell_t *shell = wl_resource_get_user_data(res);
  const uint32_t     supported =
      VT_SHELL_V2_MODIFIER_SHIFT | VT_SHELL_V2_MODIFIER_CTRL |
      VT_SHELL_V2_MODIFIER_ALT | VT_SHELL_V2_MODIFIER_SUPER;

  if (button < BTN_MISC || button >= KEY_CNT || (modifiers & ~supported)) {
    wl_resource_post_error(res, VT_SHELL_V2_ERROR_INVALID_BINDING,
                           "invalid pointer button or modifiers");
    return;
  }

  struct vt_shell_pointer_binding_t *binding;

  wl_list_for_each(binding, &shell->bindings, link) {
    if (binding->button == button && binding->modifiers == modifiers) {
      wl_resource_post_error(res, VT_SHELL_V2_ERROR_DUPLICATE_BINDING,
                             "pointer binding already registered");
      return;
    }
  }

  binding = calloc(1, sizeof(*binding));

  if (!binding) {
    wl_client_post_no_memory(client);
    return;
  }

  binding->res =
      wl_resource_create(client, &vt_shell_pointer_binding_v2_interface, 1, id);

  if (!binding->res) {
    free(binding);
    wl_client_post_no_memory(client);
    return;
  }

  binding->button = button;
  binding->modifiers = modifiers;
  binding->pending_enabled = true;
  wl_list_insert(&shell->bindings, &binding->link);
  wl_resource_set_implementation(binding->res, &binding_impl, binding,
                                 _shell_binding_unbind);
}

static uint32_t _shell_modifiers(struct vt_input_backend_t *input) {
  if (!input || !input->kb_state)
    return 0;

  uint32_t mask =
      xkb_state_serialize_mods(input->kb_state, XKB_STATE_MODS_DEPRESSED);
  return vt_input_modifiers(&input->mods, mask);
}

static void _shell_window_unbind(struct wl_resource *res) {
  struct vt_shell_window_t *handle = wl_resource_get_user_data(res);

  if (!handle)
    return;

  struct vt_window_t *win = handle->top->window;
  struct vt_shell_t  *shell = win->wm->shell;

  if (shell) {
    struct vt_shell_pointer_binding_t *binding;

    wl_list_for_each(binding, &shell->bindings, link) {
      if (binding->target == win)
        binding->target = NULL;
    }
  }

  if (shell && shell->focus == win) {
    shell->focus = NULL;
    shell->focus_pending = false;
  }

  if (shell && shell->pointer == win) {
    shell->pointer = NULL;
    vt_shell_v2_send_pointer_focus(shell->res, NULL);
  }

  if (win->opaque_region && win->node) {
    vt_scene_node_damage_whole(win->wm->comp, win->node);
    vt_scene_invalidate_visibility(win->wm->comp);
  }

  _free_region(win->opaque_region);
  win->opaque_region = NULL;
  _free_region(handle->pending.opaque_region);
  vt_proto_vt_surface_close(win, res);
  win->visibility = (struct vt_window_visibility_t){0};
  win->shell = NULL;
  wl_list_remove(&handle->link);
  wl_list_remove(&handle->output_destroy.link);
  wl_resource_set_user_data(res, NULL);
  free(handle);
}

static void _shell_output_destroy(struct wl_listener *listener, void *data) {
  (void)data;
  struct vt_shell_window_t *handle =
      wl_container_of(listener, handle, output_destroy);
  handle->output = NULL;
  wl_list_remove(&listener->link);
  wl_list_init(&listener->link);
}

static struct vt_shell_window_t *_shell_stage(struct wl_resource *res) {
  struct vt_shell_window_t *handle = wl_resource_get_user_data(res);

  if (handle && wl_list_empty(&handle->link)) {
    struct vt_shell_t *shell = handle->top->window->wm->shell;
    wl_list_insert(shell->pending.prev, &handle->link);
  }

  return handle;
}

static void _free_region(pixman_region32_t *region) {
  if (!region)
    return;

  pixman_region32_fini(region);
  free(region);
}

static void _shell_opaque_region(struct wl_client   *client,
                                 struct wl_resource *res,
                                 struct wl_resource *region) {
  struct vt_shell_window_t *handle = _shell_stage(res);

  if (!handle)
    return;

  pixman_region32_t *copy = NULL;

  if (region) {
    struct vt_region_t *source = wl_resource_get_user_data(region);
    copy = malloc(sizeof(*copy));

    if (!copy) {
      wl_client_post_no_memory(client);
      return;
    }

    pixman_region32_init(copy);

    if (!pixman_region32_copy(copy, &source->region)) {
      _free_region(copy);
      wl_client_post_no_memory(client);
      return;
    }
  }

  _free_region(handle->pending.opaque_region);
  handle->pending.opaque_region = copy;
  handle->pending.opaque_set = true;
}

static void _shell_occlusion(struct wl_client *client, struct wl_resource *res,
                             uint32_t flags) {
  (void)client;
  struct vt_shell_window_t *handle = _shell_stage(res);

  if (!handle)
    return;

  if (!handle->pending.visibility_set)
    handle->pending.visibility = handle->top->window->visibility;

  handle->pending.visibility_set = true;
  handle->pending.visibility.flags =
      flags & (VT_OCCLUSION_NO_COVERAGE | VT_OCCLUSION_UNFILTERED);
}

static void _shell_projection(struct wl_client *client, struct wl_resource *res,
                              int32_t x, int32_t y, int32_t width,
                              int32_t height) {
  (void)client;
  struct vt_shell_window_t *handle = _shell_stage(res);

  if (!handle)
    return;

  if (!handle->pending.visibility_set)
    handle->pending.visibility = handle->top->window->visibility;

  handle->pending.visibility_set = true;
  handle->pending.visibility.projection =
      width > 0 && height > 0 ? (struct vt_box_t){x, y, width, height}
                              : (struct vt_box_t){0};
}

static void _shell_raise(struct wl_client *client, struct wl_resource *res) {
  (void)client;
  struct vt_shell_window_t *handle = _shell_stage(res);

  if (!handle)
    return;

  handle->pending.raise = true;
  wl_list_remove(&handle->link);
  wl_list_insert(handle->top->window->wm->shell->pending.prev, &handle->link);
}

static void _shell_close(struct wl_client *client, struct wl_resource *res) {
  (void)client;
  struct vt_shell_window_t *handle = _shell_stage(res);

  if (handle)
    handle->pending.close = true;
}

static void _shell_position(struct wl_client *client, struct wl_resource *res,
                            int32_t x, int32_t y) {
  (void)client;
  struct vt_shell_window_t *handle = _shell_stage(res);

  if (!handle)
    return;

  handle->pending.position = true;
  handle->pending.x = x;
  handle->pending.y = y;
}

static void _shell_size(struct wl_client *client, struct wl_resource *res,
                        int32_t width, int32_t height) {
  (void)client;
  struct vt_shell_window_t *handle = _shell_stage(res);

  if (!handle)
    return;

  if (width <= 0 || height <= 0) {
    wl_resource_post_error(handle->top->window->wm->shell->res,
                           VT_SHELL_V2_ERROR_INVALID_SIZE,
                           "invalid window size");
    return;
  }

  handle->pending.width = width;
  handle->pending.height = height;
}

static void _shell_mode(struct wl_client *client, struct wl_resource *res,
                        uint32_t mode, struct wl_resource *output) {
  (void)client;
  struct vt_shell_window_t *handle = _shell_stage(res);

  if (!handle)
    return;

  if (mode > VT_SHELL_WINDOW_V2_MODE_FULLSCREEN) {
    wl_resource_post_error(handle->top->window->wm->shell->res,
                           VT_SHELL_V2_ERROR_INVALID_MODE, "invalid mode");
    return;
  }

  handle->pending.mode_set = true;
  handle->pending.mode = mode;
  wl_list_remove(&handle->output_destroy.link);
  wl_list_init(&handle->output_destroy.link);
  handle->output = output;

  if (output)
    wl_resource_add_destroy_listener(output, &handle->output_destroy);
}

static void _shell_minimize(struct wl_client *client, struct wl_resource *res,
                            uint32_t minimized) {
  (void)client;
  struct vt_shell_window_t *handle = _shell_stage(res);

  if (!handle)
    return;

  handle->pending.minimize = true;
  handle->pending.minimized = minimized != 0;
}

static void _shell_interact(struct wl_client *client, struct wl_resource *res,
                            uint32_t serial, uint32_t edges) {
  (void)client;
  struct vt_shell_window_t *handle = _shell_stage(res);

  if (!handle)
    return;

  if (edges > 15 || (edges & 3) == 3 || (edges & 12) == 12) {
    wl_resource_post_error(handle->top->window->wm->shell->res,
                           VT_SHELL_V2_ERROR_INVALID_EDGES,
                           "invalid resize edges");
    return;
  }

  handle->pending.interact = true;
  handle->pending.serial = serial;
  handle->pending.edges = edges;
}

static void _shell_focus(struct wl_client *client, struct wl_resource *res,
                         struct wl_resource *window) {
  (void)client;
  struct vt_shell_t        *shell = wl_resource_get_user_data(res);
  struct vt_shell_window_t *handle =
      window ? wl_resource_get_user_data(window) : NULL;

  if (window && !handle)
    return;

  shell->focus_pending = true;
  shell->focus = handle ? handle->top->window : NULL;
}

static void _shell_send_state(struct vt_shell_window_t *handle) {
  struct vt_xdg_toplevel_t *top = handle->top;
  uint32_t                  mode = VT_SHELL_WINDOW_V2_MODE_NORMAL;

  if (top->fullscreen)
    mode = VT_SHELL_WINDOW_V2_MODE_FULLSCREEN;
  else if (top->maximized)
    mode = VT_SHELL_WINDOW_V2_MODE_MAXIMIZED;

  vt_shell_window_v2_send_state(handle->res, mode, top->window->node->hidden);
}

static void _shell_send_mode_request(struct vt_shell_window_t *handle,
                                     uint32_t                  mode,
                                     struct vt_output_t       *target) {
  struct wl_resource *res = handle->res;
  struct wl_resource *match = NULL;

  if (target) {
    struct wl_resource *candidate;
    wl_resource_for_each(candidate, &target->proto.resources) {
      if (wl_resource_get_client(candidate) == wl_resource_get_client(res)) {
        match = candidate;
        break;
      }
    }
  }

  vt_shell_window_v2_send_mode_requested(res, mode, match);
}

static void _shell_apply(struct vt_shell_window_t *handle) {
  struct vt_xdg_toplevel_t   *top = handle->top;
  struct vt_window_t         *win = top->window;
  struct vt_window_manager_t *wm = win->wm;
  struct vt_scene_node_t     *node = win->node;

  if (handle->pending.opaque_set &&
      ((!win->opaque_region && !handle->pending.opaque_region) ||
       (win->opaque_region && handle->pending.opaque_region &&
        pixman_region32_equal(win->opaque_region,
                              handle->pending.opaque_region))))
    handle->pending.opaque_set = false;

  if (handle->pending.visibility_set || handle->pending.opaque_set) {
    vt_scene_node_damage_whole(wm->comp, node);

    if (handle->pending.visibility_set)
      win->visibility = handle->pending.visibility;

    if (handle->pending.opaque_set) {
      _free_region(win->opaque_region);
      win->opaque_region = handle->pending.opaque_region;
      handle->pending.opaque_region = NULL;
    }

    vt_scene_invalidate_visibility(wm->comp);
    vt_scene_node_damage_whole(wm->comp, node);
  }

  if (handle->pending.minimize && node->hidden != handle->pending.minimized) {
    vt_scene_node_damage_whole(wm->comp, node);
    node->hidden = handle->pending.minimized;
    vt_scene_invalidate_visibility(wm->comp);
    vt_scene_node_schedule_surface_outputs(node);

    if (node->hidden)
      vt_window_manager_surface_unavailable(wm, node->surf);

    vt_window_manager_repick_pointer(wm);
  }

  if (handle->pending.mode_set) {
    struct vt_output_t *output =
        handle->output ? wl_resource_get_user_data(handle->output) : NULL;
    uint32_t mode = handle->pending.mode;

    if (mode == VT_SHELL_WINDOW_V2_MODE_FULLSCREEN) {
      top->fullscreen_output = output;
      vt_proto_xdg_toplevel_set_state_fullscreen(top, true);
    } else if (mode == VT_SHELL_WINDOW_V2_MODE_MAXIMIZED) {
      top->maximized_output = output;
      vt_proto_xdg_toplevel_set_state_maximized(top, true);
    } else if (top->fullscreen) {
      vt_proto_xdg_toplevel_set_state_fullscreen(top, false);
    } else if (top->maximized) {
      vt_proto_xdg_toplevel_set_state_maximized(top, false);
    }
  }

  if (handle->pending.mode_set || handle->pending.minimize)
    vt_proto_vt_shell_state(top);

  if (!top->fullscreen && !top->maximized) {
    if (handle->pending.position && wm->interaction.window != win) {
      const struct vt_xdg_window_geom_t *geom = &top->xdg_surf->geom;
      int64_t x = handle->pending.x, y = handle->pending.y;

      if (top->have_restore_geom) {
        top->restore_geom.x = x;
        top->restore_geom.y = y;

        if (!handle->pending.width)
          vt_proto_xdg_toplevel_configure(top);
      }

      vt_window_manager_position_window(win, x - geom->x, y - geom->y);
    }

    if (handle->pending.width)
      vt_window_manager_set_size(top, handle->pending.width,
                                 handle->pending.height);
  }

  if (handle->pending.raise)
    vt_window_manager_raise_window(wm, win);

  if (handle->pending.interact)
    vt_window_manager_begin_interaction(
        wm, top, wm->comp->seat, handle->pending.serial, handle->pending.edges);

  if (handle->pending.close)
    vt_window_manager_close_window(wm, win);
}

static void _shell_commit(struct wl_client *client, struct wl_resource *res,
                          uint32_t serial) {
  (void)client;
  struct vt_shell_t                 *shell = wl_resource_get_user_data(res);
  struct vt_shell_pointer_binding_t *binding;

  wl_list_for_each(binding, &shell->bindings, link) {
    binding->enabled = binding->pending_enabled;
  }

  struct vt_shell_window_t *handle, *tmp;

  wl_list_for_each_safe(handle, tmp, &shell->pending, link) {
    if (!shell->wm->comp->session_lock.active)
      _shell_apply(handle);

    wl_list_remove(&handle->link);
    wl_list_init(&handle->link);
    wl_list_remove(&handle->output_destroy.link);
    wl_list_init(&handle->output_destroy.link);
    handle->output = NULL;
    _free_region(handle->pending.opaque_region);
    memset(&handle->pending, 0, sizeof(handle->pending));
  }

  if (shell->focus_pending && !shell->wm->comp->session_lock.active)
    vt_window_manager_focus_window(shell->wm, shell->focus);

  shell->focus_pending = false;
  shell->focus = NULL;
  vt_shell_v2_send_done(res, serial);
}

static void _shell_bind(struct wl_client *client, void *data, uint32_t version,
                        uint32_t id) {
  struct vt_compositor_t     *comp = data;
  struct vt_window_manager_t *wm = &comp->wm;
  struct wl_resource         *res =
      wl_resource_create(client, &vt_shell_v2_interface, version, id);

  if (!res) {
    wl_client_post_no_memory(client);
    return;
  }

  if (wm->shell) {
    wl_resource_post_error(res, VT_SHELL_V2_ERROR_BUSY,
                           "a shell is already active");
    return;
  }

  struct vt_shell_t *shell = calloc(1, sizeof(*shell));

  if (!shell) {
    wl_client_post_no_memory(client);
    return;
  }

  shell->wm = wm;
  shell->res = res;
  wl_list_init(&shell->pending);
  wl_list_init(&shell->bindings);
  wm->shell = shell;
  wl_resource_set_implementation(res, &shell_impl, shell, _shell_unbind);

  struct vt_window_t *win;

  wl_list_for_each_reverse(win, &wm->windows, link) {
    if (!win->node || !win->node->surf || !win->node->surf->mapped)
      continue;

    struct vt_xdg_surface_t *xdg = win->node->surf->role.data;
    vt_proto_vt_shell_map(xdg->toplevel, true);
  }

  struct vt_output_t *output;

  wl_list_for_each(output, &comp->outputs, link_global) {
    vt_proto_vt_shell_output_changed(output, false);
  }

  vt_proto_vt_shell_focus(wm);
  vt_window_manager_repick_pointer(wm);
  vt_shell_v2_send_done(res, 0);
}

bool vt_proto_vt_shell_owns_client(struct vt_window_manager_t *wm,
                                   struct wl_client           *client) {
  return wm->shell && wl_resource_get_client(wm->shell->res) == client;
}

bool vt_proto_vt_shell_init(struct vt_compositor_t *comp) {
  return wl_global_create(comp->wl.dsp, &vt_shell_v2_interface, 2, comp,
                          _shell_bind) != NULL;
}

void vt_proto_vt_shell_map(struct vt_xdg_toplevel_t *top, bool mapped) {
  if (!top || !top->window)
    return;

  struct vt_window_t *win = top->window;
  struct vt_shell_t  *shell = win->wm->shell;

  if (!mapped) {
    if (win->node)
      win->node->hidden = false;

    if (win->shell) {
      vt_shell_window_v2_send_closed(win->shell->res);
      _shell_window_unbind(win->shell->res);
    }

    return;
  }

  if (!shell || win->shell)
    return;

  struct wl_client         *client = wl_resource_get_client(shell->res);
  struct vt_shell_window_t *handle = calloc(1, sizeof(*handle));

  if (!handle) {
    wl_client_post_no_memory(client);
    return;
  }

  handle->res = wl_resource_create(client, &vt_shell_window_v2_interface,
                                   wl_resource_get_version(shell->res), 0);

  if (!handle->res) {
    free(handle);
    wl_client_post_no_memory(client);
    return;
  }

  handle->top = top;
  win->shell = handle;
  wl_list_init(&handle->link);
  wl_list_init(&handle->output_destroy.link);
  handle->output_destroy.notify = _shell_output_destroy;
  wl_resource_set_implementation(handle->res, &window_impl, handle,
                                 _shell_window_unbind);
  vt_shell_v2_send_window(shell->res, handle->res);

  char identifier[33];
  vt_proto_foreign_toplevel_identifier(top, identifier);
  vt_shell_window_v2_send_identifier(handle->res, identifier);
  vt_proto_vt_shell_metadata(top);

  vt_proto_vt_shell_geometry(top);
  _shell_send_state(handle);

  /* clients can request fullscreen before their first buffer */
  if (top->requested_mode) {
    _shell_send_mode_request(handle, top->requested_mode,
                             top->requested_output);
    top->requested_mode = 0;
    top->requested_output = NULL;
  }

  if (top->requested_minimize) {
    vt_shell_window_v2_send_minimize_requested(handle->res);
    top->requested_minimize = false;
  }
}

void vt_proto_vt_shell_state(struct vt_xdg_toplevel_t *top) {
  if (!top || !top->window)
    return;

  if (top->window->shell)
    _shell_send_state(top->window->shell);

  vt_proto_vt_window_list_state(top);
}

void vt_proto_vt_shell_metadata(struct vt_xdg_toplevel_t *top) {
  if (!top || !top->window || !top->window->shell)
    return;

  struct wl_resource *res = top->window->shell->res;

  vt_shell_window_v2_send_metadata(res, top->app_id ? top->app_id : "",
                                   top->title ? top->title : "");
}

void vt_proto_vt_shell_geometry(struct vt_xdg_toplevel_t *top) {
  if (!top || !top->window)
    return;

  struct vt_shell_window_t *handle = top->window->shell;

  if (!handle && wl_list_empty(&top->window->observers))
    return;

  struct vt_box_t box = vt_window_manager_get_geometry(top);
  vt_proto_vt_window_list_geometry(top->window, &box);

  if (!handle)
    return;

  if (handle->geometry.width && handle->geometry.x == box.x &&
      handle->geometry.y == box.y && handle->geometry.width == box.width &&
      handle->geometry.height == box.height)
    return;

  handle->geometry = box;
  vt_shell_window_v2_send_geometry(handle->res, box.x, box.y, box.width,
                                   box.height);
}

void vt_proto_vt_shell_focus(struct vt_window_manager_t *wm) {
  if (!wm->shell)
    return;

  struct vt_window_t *win = wm->focused_window;
  vt_shell_v2_send_focused(wm->shell->res,
                           win && win->shell ? win->shell->res : NULL);
}

void vt_proto_vt_shell_pointer(struct vt_window_manager_t *wm,
                               struct vt_window_t         *win) {
  if (!wm->shell)
    return;

  if (win && !win->shell)
    win = NULL;

  if (win == wm->shell->pointer)
    return;

  wm->shell->pointer = win;
  vt_shell_v2_send_pointer_focus(wm->shell->res, win ? win->shell->res : NULL);
}

bool vt_proto_vt_shell_binding(struct vt_window_manager_t            *wm,
                               struct vt_seat_pointer_button_event_t *event) {
  struct vt_shell_t *shell = wm->shell;

  if (!shell || wl_list_empty(&shell->bindings) ||
      wm->comp->session_lock.active)
    return false;

  struct vt_seat_t *seat = wm->comp->seat;

  if (event->pressed && (event->handled || wm->interaction.window ||
                         vt_proto_keyboard_shortcuts_inhibit_active(seat)))
    return false;

  uint32_t modifiers = _shell_modifiers(wm->comp->input_backend);
  struct vt_shell_pointer_binding_t *binding;

  wl_list_for_each(binding, &shell->bindings, link) {
    if (binding->button != event->button)
      continue;

    if (event->pressed) {
      if (!binding->enabled || binding->modifiers != modifiers)
        continue;
    } else if (!binding->pressed) {
      continue;
    }

    struct vt_window_t *win = vt_window_manager_pointer_window(wm);
    struct wl_resource *window = win && win->shell ? win->shell->res : NULL;
    uint32_t            serial = wl_display_next_serial(wm->comp->wl.dsp);
    wl_fixed_t          x = wl_fixed_from_double(seat->pointer_x);
    wl_fixed_t          y = wl_fixed_from_double(seat->pointer_y);
    binding->pressed = event->pressed;

    if (event->pressed) {
      binding->serial = serial;
      binding->target = window ? win : NULL;
      vt_shell_pointer_binding_v2_send_pressed(
          binding->res, serial, event->time, window, x, y, modifiers);
    } else {
      binding->target = NULL;
      vt_shell_pointer_binding_v2_send_released(
          binding->res, serial, event->time, window, x, y, modifiers);
    }

    return true;
  }

  return false;
}

bool vt_proto_vt_shell_binding_button(struct vt_window_t *win, uint32_t serial,
                                      uint32_t *button) {
  struct vt_shell_t *shell = win->wm->shell;

  if (!shell)
    return false;

  struct vt_shell_pointer_binding_t *binding;

  wl_list_for_each(binding, &shell->bindings, link) {
    if (binding->pressed && binding->target == win &&
        binding->serial == serial) {
      *button = binding->button;
      return true;
    }
  }

  return false;
}

void vt_proto_vt_shell_cancel_bindings(struct vt_window_manager_t *wm) {
  if (!wm->shell)
    return;

  struct vt_shell_pointer_binding_t *binding;

  wl_list_for_each(binding, &wm->shell->bindings, link) {
    if (!binding->pressed)
      continue;

    binding->pressed = false;
    binding->target = NULL;
    vt_shell_pointer_binding_v2_send_cancelled(binding->res);
  }
}

void vt_proto_vt_shell_button(struct vt_window_t *win, uint32_t serial,
                              uint32_t button, bool pressed) {
  if (win && win->shell)
    vt_shell_window_v2_send_button(win->shell->res, serial, button, pressed);
}

void vt_proto_vt_shell_interaction(struct vt_xdg_toplevel_t *top,
                                   struct wl_resource *seat, uint32_t serial,
                                   uint32_t edges) {
  if (!top || !top->window || !top->window->shell)
    return;

  struct vt_seat_t *s = wl_resource_get_user_data(seat);

  if (s && s == top->window->wm->comp->seat && s->implicit_grab.origin &&
      s->implicit_grab.serial == serial)
    vt_shell_window_v2_send_interaction_requested(top->window->shell->res,
                                                  serial, edges);
}

void vt_proto_vt_shell_interaction_finished(struct vt_window_t *win) {
  if (win->shell)
    vt_shell_window_v2_send_interaction_finished(win->shell->res);
}

void vt_proto_vt_shell_mode(struct vt_xdg_toplevel_t *top, uint32_t mode,
                            struct wl_resource *output) {
  if (!top || !top->window)
    return;

  struct vt_output_t *target =
      output ? wl_resource_get_user_data(output) : NULL;

  if (!top->window->shell) {
    top->requested_mode = mode;
    top->requested_output = target;
    return;
  }

  _shell_send_mode_request(top->window->shell, mode, target);
}

void vt_proto_vt_shell_minimize(struct vt_xdg_toplevel_t *top) {
  if (!top || !top->window)
    return;

  if (top->window->shell)
    vt_shell_window_v2_send_minimize_requested(top->window->shell->res);
  else
    top->requested_minimize = true;
}

void vt_proto_vt_shell_activate(struct vt_xdg_toplevel_t *top) {
  if (top && top->window && top->window->shell)
    vt_shell_window_v2_send_activate_requested(top->window->shell->res);
}

void vt_proto_vt_shell_output_changed(struct vt_output_t *output,
                                      bool                removed) {
  struct vt_shell_output_t *handle = output->shell_output;

  if (removed) {
    if (handle) {
      vt_shell_output_v2_send_removed(handle->res);
      _output_unbind(handle->res);
    }

    return;
  }

  struct vt_shell_t *shell = output->backend->comp->wm.shell;

  if (!shell)
    return;

  if (!handle) {
    struct wl_client *client = wl_resource_get_client(shell->res);
    handle = calloc(1, sizeof(*handle));

    if (handle)
      handle->res =
          wl_resource_create(client, &vt_shell_output_v2_interface, 1, 0);

    if (!handle || !handle->res) {
      free(handle);
      wl_client_post_no_memory(client);
      return;
    }

    pixman_region32_init(&handle->pending_damage);
    pixman_region32_init(&handle->sent_damage);
    handle->render_fence = -1;
    handle->output = output;
    output->shell_output = handle;
    wl_resource_set_implementation(handle->res, &output_impl, handle,
                                   _output_unbind);
    vt_shell_v2_send_output(shell->res, handle->res);
  }

  if (handle->surface)
    vt_scene_node_set_position(handle->surface->scene_node, output->x,
                               output->y);

  handle->outstanding = handle->ack = 0;
  handle->awaiting_frame = false;
  vt_proto_vt_shell_damage_whole(output);
  vt_shell_output_v2_send_configure(
      handle->res, output->x, output->y, output->logical_width,
      output->logical_height, output->width, output->height);
}

void vt_proto_vt_shell_frame(struct vt_output_t *output, uint32_t time) {
  struct vt_shell_output_t *handle = output->shell_output;

  if (!handle)
    return;

  if (!handle->outstanding) {
    if (handle->cursor_waiting) {
      /* disarm them cursor timer if is still armed. prevents a late timeout
       * from firing after the frame has already been presented. */
      wl_event_source_timer_update(handle->cursor_timer, 0);
      handle->cursor_waiting = false;
    }

    handle->cursor_expired = false;
  }

  handle->awaiting_frame = false;

  if (output->backend->comp->suspended ||
      output->backend->comp->session_lock.active)
    return;

  if (!handle->tracking || !output->shell_surface || handle->frame_pending)
    _lend_buffer(handle);

  /* Flush visible updates before checking which views can get callbacks. */
  if (handle->damage_idle)
    wl_event_source_remove(handle->damage_idle);
  _send_damage(handle);

  if (handle->frame_pending) {
    handle->frame_pending = false;
    vt_shell_output_v2_send_frame(handle->res, time);
  }
}

void vt_proto_vt_shell_motion(struct vt_window_manager_t *wm, uint32_t time,
                              bool moved) {
  struct vt_shell_t *shell = wm->shell;

  if (!shell)
    return;

  struct vt_seat_t    *seat = wm->comp->seat;
  struct vt_surface_t *surf = seat->ptr_focus.surf;
  bool custom = seat->pointer_inside && !wm->comp->session_lock.active &&
                vt_surface_has_role(surf, VT_SURFACE_ROLE_VT_SHELL_OUTPUT);

  if (custom && (!shell->custom_pointer ||
                 (moved && (shell->pointer_x != seat->pointer_x ||
                            shell->pointer_y != seat->pointer_y)))) {
    shell->pointer_x = seat->pointer_x;
    shell->pointer_y = seat->pointer_y;
    vt_shell_v2_send_pointer_motion(
        shell->res, wl_fixed_from_double(seat->pointer_x),
        wl_fixed_from_double(seat->pointer_y), time);
  } else if (!custom && shell->custom_pointer)
    vt_shell_v2_send_pointer_leave(shell->res);

  shell->custom_pointer = custom;
}

static void _get_surfaces(struct wl_client *client, struct wl_resource *res,
                          uint32_t id) {
  (void)client;
  struct vt_shell_window_t *handle = wl_resource_get_user_data(res);
  vt_proto_vt_surface_subscribe(res, id, handle ? handle->top->window : NULL);
}

pixman_region32_t *vt_proto_vt_shell_damage(struct vt_output_t *output) {
  struct vt_shell_output_t *handle = output->shell_output;

  if (!output->shell_surface || !handle || !handle->tracking)
    return NULL;

  return &handle->pending_damage;
}

bool vt_proto_vt_shell_defer_cursor(struct vt_output_t *output) {
  struct vt_shell_output_t *handle = output->shell_output;

  struct vt_compositor_t *comp = output->backend->comp;

  if (!handle || handle->cursor_expired || comp->session_lock.active)
    return false;

  /* a resize configure can be in flight before there's any shell damage */
  if (!output->shell_surface ||
      (!handle->damage_idle && !handle->outstanding)) {
    const struct vt_window_interaction_t *grab = &comp->wm.interaction;
    const struct vt_seat_t               *seat = comp->seat;

    /* let the cursor-only commit proceed when there is no active resize */
    if (!grab->resize.edges ||
        grab->resize.revision == grab->applied_resize_revision ||
        seat->pointer_x < output->x || seat->pointer_y < output->y ||
        seat->pointer_x >= (double)output->x + output->logical_width ||
        seat->pointer_y >= (double)output->y + output->logical_height)
      return false;
  }

  if (handle->cursor_waiting)
    return true;

  /* give the new buffer one refresh to pick up the latest cursor position */
  if (!handle->cursor_timer)
    handle->cursor_timer = wl_event_loop_add_timer(
        output->backend->comp->wl.evloop, _cursor_timeout, handle);

  uint32_t delay = (output->presentation_refresh_ns + 999999ULL) / 1000000;

  /* defers the cursor-only to commit to be merged into the next compositing
   * shell buffer commit, so that the server cannot schedule cursor-only commits
   * while disregarding the compositing shell's buffers. */
  handle->cursor_waiting = handle->cursor_timer &&
                           wl_event_source_timer_update(handle->cursor_timer,
                                                        delay ? delay : 1) == 0;
  return handle->cursor_waiting;
}

void vt_proto_vt_shell_schedule_damage(struct vt_output_t *output) {
  struct vt_shell_output_t *handle = output->shell_output;

  if (!handle || !output->shell_surface || !handle->tracking ||
      output->backend->comp->suspended || handle->awaiting_frame ||
      handle->outstanding || handle->damage_idle ||
      !pixman_region32_not_empty(&handle->pending_damage))
    return;

  handle->cursor_expired = false;

  struct vt_compositor_t *comp = output->backend->comp;
  handle->damage_idle =
      wl_event_loop_add_idle(comp->wl.evloop, _send_damage, handle);

  if (!handle->damage_idle)
    wl_client_post_no_memory(wl_resource_get_client(handle->res));
}

void vt_proto_vt_shell_damage_whole(struct vt_output_t *output) {
  pixman_region32_t *damage = vt_proto_vt_shell_damage(output);

  if (!damage)
    return;

  pixman_region32_clear(damage);
  pixman_region32_union_rect(damage, damage, 0, 0, output->width,
                             output->height);
  vt_proto_vt_shell_schedule_damage(output);
}

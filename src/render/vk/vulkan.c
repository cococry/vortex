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

#define _POSIX_C_SOURCE 200809L
#include "vulkan.h"
#include "config.h"
#include "src/core/output.h"
#include "src/core/profiling.h"
#include "src/core/scene.h"
#include "src/core/surface_addon.h"
#include "src/input/wl_seat.h"
#include "src/render/drm_format.h"
#include <assert.h>
#include <drm/drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <runara/vulkan.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#if VT_HAS_X11_INPUT
#include <X11/Xlib.h>
#include <vulkan/vulkan_xlib.h>
#endif
#if VT_HAS_WAYLAND_INPUT
#include <vulkan/vulkan_wayland.h>
#include <wayland-client.h>
#endif

#define _SUBSYS_NAME "VULKAN"
#define VK_DAMAGE_HISTORY 8u

struct vk_texture_t {
  struct vt_renderer_t *renderer;
  struct rn_image_t     rn;
  bool                  registered, dmabuf, needs_upload;
  bool                  shm_opaque;
};

struct vk_surface_texture_t {
  struct vt_surface_addon_t addon;
  struct wl_list            link;
  struct vk_texture_t       texture;
  bool                      valid;
};

struct vk_frame_use_t {
  struct vt_buffer_use_t *use;
  struct vk_texture_t    *texture;
};

struct vk_pending_frame_t {
  uint64_t               submission;
  struct vk_frame_use_t *uses;
  size_t                 count, capacity;
};

struct vk_render_target_t {
  VkImage               image;
  VkDeviceMemory        memory;
  rn_vk_target_handle_t handle;
  bool                  registered;
};

struct vk_damage_entry_t {
  pixman_region32_t region;
  uint64_t          submission;
};

struct vk_output_t {
  rn_color_t                 clear_color;
  struct vk_render_target_t *targets;
  struct vk_damage_entry_t    damage[VK_DAMAGE_HISTORY];
  unsigned                    damage_count, damage_next;
};

struct vt_vk_backend_state_t {
  struct wl_array               formats;
  struct wl_list                surface_textures;
  struct rn_state_t            *runara;
  struct rn_vk_native_handles_t native;
  bool                          external;
  void                         *native_display;
  bool                          vsync, active, failed;
  struct vt_output_t           *output;
  VkClearRect                   repair_rects[VT_OUTPUT_MAX_DAMAGE_RECTS];
  struct vk_frame_use_t        *uses;
  size_t                        use_count, use_capacity;
  struct vk_pending_frame_t     pending[RN_VK_FRAMES_IN_FLIGHT];
  struct wl_event_source       *completion_timer;
  uint64_t                      submission;
};

static struct rn_vk_frame_damage_t
_vk_repair_damage(struct vt_vk_backend_state_t *vk, VkExtent2D extent,
                   uint64_t submission);
static void _vk_save_damage(struct vt_output_t *output, uint64_t submission);
static struct rn_vk_frame_damage_t _vk_prepare_frame(void *data,
                                                      VkExtent2D extent,
                                                      uint64_t submission);

static struct rn_vk_frame_damage_t
_vk_repair_damage(struct vt_vk_backend_state_t *vk, VkExtent2D extent,
                   uint64_t submission) {
  VT_PROFILE_SCOPE();
  struct vt_output_t *output = vk->output;
  struct vk_output_t *state = output->user_data_render;
  pixman_box32_t full = {0, 0, output->width, output->height};
  pixman_box32_t bounds = *pixman_region32_extents(&output->damage);

  if (!submission || extent.width != output->width ||
      extent.height != output->height ||
      (output->n_damage_boxes == 1 && bounds.x1 == 0 && bounds.y1 == 0 &&
       bounds.x2 == full.x2 && bounds.y2 == full.y2))
    goto full_redraw;

  unsigned latest = state->damage_next + VK_DAMAGE_HISTORY - 1;
  unsigned missed = 0;
  for (; missed < state->damage_count; missed++) {
    if (state->damage[(latest - missed) % VK_DAMAGE_HISTORY].submission ==
        submission)
      break;
  }

  if (missed == state->damage_count)
    goto full_redraw;

  if (missed) {
    /* the image needs the damage from every frame since it was last drawn */
    pixman_region32_t repair;
    bool valid = pixman_region32_init_rects(&repair, output->cached_damage,
                                           output->n_damage_boxes);
    for (unsigned i = 0; valid && i < missed; i++) {
      struct vk_damage_entry_t *entry =
          &state->damage[(latest - i) % VK_DAMAGE_HISTORY];
      valid = pixman_region32_union(&repair, &repair, &entry->region);
    }

    if (valid) {
      int count;
      const pixman_box32_t *boxes = pixman_region32_rectangles(&repair, &count);
      bounds = *pixman_region32_extents(&repair);
      if (count > VT_OUTPUT_MAX_DAMAGE_RECTS) {
        output->cached_damage[0] = bounds;
        count = 1;
      } else {
        memcpy(output->cached_damage, boxes, count * sizeof(*boxes));
      }

      output->n_damage_boxes = count;
    }

    pixman_region32_fini(&repair);
    if (!valid ||
        (output->n_damage_boxes == 1 && bounds.x1 == 0 && bounds.y1 == 0 &&
         bounds.x2 == full.x2 && bounds.y2 == full.y2))
      goto full_redraw;
  }

  for (int i = 0; i < output->n_damage_boxes; i++) {
    const pixman_box32_t *box = &output->cached_damage[i];
    vk->repair_rects[i] = (VkClearRect){
        .rect = {{box->x1, box->y1}, {box->x2 - box->x1, box->y2 - box->y1}},
        .layerCount = 1,
    };
  }

  return (struct rn_vk_frame_damage_t){
      .rects = vk->repair_rects,
      .count = output->n_damage_boxes,
      .bounds = {{bounds.x1, bounds.y1},
                 {bounds.x2 - bounds.x1, bounds.y2 - bounds.y1}},
  };

full_redraw:
  output->cached_damage[0] = full;
  output->n_damage_boxes = 1;
  return (struct rn_vk_frame_damage_t){0};
}

static void _vk_save_damage(struct vt_output_t *output, uint64_t submission) {
  VT_PROFILE_SCOPE();
  struct vk_output_t *state = output->user_data_render;
  struct vk_damage_entry_t *entry = &state->damage[state->damage_next];

  /* keep the scene damage, since repairs do not change the scene */
  if (pixman_region32_n_rects(&output->damage) > VT_OUTPUT_MAX_DAMAGE_RECTS) {
    pixman_region32_reset(&entry->region, pixman_region32_extents(&output->damage));
  } else if (!pixman_region32_copy(&entry->region, &output->damage)) {
    state->damage_count = 0;
    return;
  }

  entry->submission = submission;
  state->damage_next = (state->damage_next + 1) % VK_DAMAGE_HISTORY;
  if (state->damage_count < VK_DAMAGE_HISTORY)
    state->damage_count++;
}

static bool _vk_runara_check(struct vt_renderer_t *r, rn_result_t result,
                             const char *operation) {
  VT_PROFILE_SCOPE();
  if (result == RN_OK)
    return true;

  VT_ERROR(r->comp->log, "%s failed: %s", operation, rn_result_to_str(result));
  return false;
}

static rn_color_t _vk_color(uint32_t col) {
  VT_PROFILE_SCOPE();
  return (rn_color_t){((col >> 16) & 255) / 255.0f,
                      ((col >> 24) & 255) / 255.0f, ((col >> 8) & 255) / 255.0f,
                      (col & 255) / 255.0f};
}

static void _vk_texture_finish(struct vk_texture_t *texture) {
  VT_PROFILE_SCOPE();
  struct vt_vk_backend_state_t *vk = texture->renderer->user_data;

  if (texture->registered)
    rn_texture_release(vk->runara, &texture->rn);

  struct vt_renderer_t *r = texture->renderer;
  *texture = (struct vk_texture_t){.renderer = r};
}

static void _vk_buffer_destroy(struct vt_buffer_t *buf, const void *owner,
                               void *data) {
  VT_PROFILE_SCOPE();
  (void)buf;
  (void)owner;
  struct vk_texture_t *texture = data;
  _vk_texture_finish(texture);
  free(texture);
}

static void _vk_buffer_end_use(struct vt_buffer_t *buf, const void *owner,
                               void *data) {
  VT_PROFILE_SCOPE();
  (void)buf;
  (void)owner;
  struct vk_texture_t *texture = data;
  texture->needs_upload = true;
}

static const struct vt_buffer_attachment_implementation_t vk_buffer_impl = {
    .destroy = _vk_buffer_destroy,
    .end_use = _vk_buffer_end_use,
};

static struct vk_texture_t *
_vk_buffer_texture_get_or_create(struct vt_renderer_t *r,
                                 struct vt_buffer_t *buf, bool create) {
  VT_PROFILE_SCOPE();
  struct vt_buffer_attachment_t *attachment =
      vt_buffer_find_attachment(buf, r, &vk_buffer_impl);

  if (attachment)
    return attachment->data;

  if (!create)
    return NULL;

  struct vk_texture_t *texture = calloc(1, sizeof(*texture));

  if (!texture)
    return NULL;

  texture->renderer = r;
  attachment = vt_buffer_add_attachment(buf, r, texture, &vk_buffer_impl);

  if (!attachment) {
    free(texture);
    return NULL;
  }

  wl_list_insert(&r->buffer_attachments, &attachment->link_owner);
  return texture;
}

static void _vk_surface_texture_destroy(struct vt_surface_addon_t *addon) {
  VT_PROFILE_SCOPE();
  struct vk_surface_texture_t *texture = wl_container_of(addon, texture, addon);
  _vk_texture_finish(&texture->texture);
  wl_list_remove(&texture->link);
  free(texture);
}

static struct vk_surface_texture_t *
_vk_surface_texture(struct vt_renderer_t *r, struct vt_surface_t *surface,
                    bool create) {
  VT_PROFILE_SCOPE();
  struct vt_surface_addon_t *addon;

  wl_list_for_each(addon, &surface->addons, link) {
    if (addon->impl.destroy == _vk_surface_texture_destroy) {
      struct vk_surface_texture_t *texture =
          wl_container_of(addon, texture, addon);

      if (texture->texture.renderer == r)
        return texture;
    }
  }

  if (!create)
    return NULL;

  struct vk_surface_texture_t *texture = calloc(1, sizeof(*texture));

  if (!texture)
    return NULL;

  texture->addon.impl.name = "vulkan-surface-texture";
  texture->addon.impl.destroy = _vk_surface_texture_destroy;
  texture->texture.renderer = r;
  struct vt_vk_backend_state_t *vk = r->user_data;
  wl_list_insert(&surface->addons, &texture->addon.link);
  wl_list_insert(&vk->surface_textures, &texture->link);
  return texture;
}

static bool _vk_import_shm(struct vt_renderer_t       *r,
                           struct vk_texture_t        *texture,
                           const struct vt_shm_attr_t *shm,
                           const pixman_region32_t    *damage) {
  VT_PROFILE_SCOPE();
  struct vt_vk_backend_state_t *vk = r->user_data;

  if (!shm->data || shm->width <= 0 || shm->height <= 0 || shm->stride <= 0 ||
      (uint64_t)shm->stride < (uint64_t)shm->width * 4 ||
      (uint64_t)(shm->height - 1) * shm->stride + (uint64_t)shm->width * 4 >
          shm->size ||
      (shm->format != WL_SHM_FORMAT_ARGB8888 &&
       shm->format != WL_SHM_FORMAT_XRGB8888))
    return false;

  bool opaque = shm->format == WL_SHM_FORMAT_XRGB8888;
  bool recreate = !texture->registered || texture->dmabuf ||
                  texture->rn.width != (uint32_t)shm->width ||
                  texture->rn.height != (uint32_t)shm->height ||
                  texture->shm_opaque != opaque;
  const struct rn_vk_shm_desc_t desc = {
      .width = shm->width,
      .height = shm->height,
      .stride = shm->stride,
      .data = shm->data,
      .size = shm->size,
      .opaque = opaque,
  };
  rn_result_t result;

  if (recreate) {
    _vk_texture_finish(texture);
    result = rn_vk_image_upload_shm(vk->runara, &desc, NULL, 0, &texture->rn);

    /* we need to keep ownership if the texture got created, even when the upload
     * failed (to get correct lifetime for the image)  */
    texture->registered = texture->rn.width != 0;
    texture->shm_opaque = opaque;
  } else if (damage) {
    int count;
    const pixman_box32_t *boxes = pixman_region32_rectangles(damage, &count);
    struct rn_box_u32_t regions[64];
    size_t used = 0;
    result = RN_OK;

    for (int i = 0; i < count; i++) {
      int x1 = VT_MAX(0, boxes[i].x1);
      int y1 = VT_MAX(0, boxes[i].y1);
      int x2 = VT_MIN(shm->width, boxes[i].x2);
      int y2 = VT_MIN(shm->height, boxes[i].y2);

      if (x2 <= x1 || y2 <= y1)
        continue;

      regions[used++] = (struct rn_box_u32_t){x1, y1, x2 - x1, y2 - y1};

      /* only upload after all regions were populated */
      if (used == (sizeof(regions) / sizeof(regions[0])) || i == count - 1) {
        result = rn_vk_image_upload_shm(vk->runara, &desc, regions, used,
                                        &texture->rn);
        used = 0;

        if (result != RN_OK)
          break;
      }
    }

    /* if we did not upload yet but there are still populated regions, we need
     * to upload now */
    if (result == RN_OK && used)
      result = rn_vk_image_upload_shm(vk->runara, &desc, regions, used,
                                      &texture->rn);
  } else {
    result = rn_vk_image_upload_shm(vk->runara, &desc, NULL, 0, &texture->rn);
  }

  if (!_vk_runara_check(r, result, "rn_vk_image_upload_shm"))
    return false;

  texture->registered = true;
  texture->rn.premultiplied = true;
  return true;
}

static bool _vk_query_formats(struct vt_renderer_t *r) {
  VT_PROFILE_SCOPE();
  struct vt_vk_backend_state_t       *vk = r->user_data;
  const struct rn_vk_dmabuf_format_t *formats;
  size_t                              count;

  if (!_vk_runara_check(r, rn_vk_dmabuf_formats(vk->runara, &formats, &count),
                        "rn_vk_dmabuf_formats"))
    return false;

  for (size_t i = 0; i < count; ++i) {
    if (!vt_drm_format_array_push_pair(&vk->formats, formats[i].format,
                                       formats[i].modifier))
      return false;
  }

  return true;
}

static bool _vk_import_dmabuf(struct vt_renderer_t          *r,
                              struct vk_texture_t           *texture,
                              const struct vt_dmabuf_attr_t *attr,
                              int                            acquire_fd) {
  VT_PROFILE_SCOPE();
  if (attr->width <= 0 || attr->height <= 0 || attr->num_planes <= 0 ||
      attr->num_planes > RN_VK_DMABUF_MAX_PLANES)
    return false;

  struct vt_vk_backend_state_t *vk = r->user_data;

  /* already registered textures just acquire the new dmabuf and update the
   * texture instead of creating a new rn_image_t. */
  if (texture->registered)
    return texture->dmabuf &&
           _vk_runara_check(
               r,
               rn_vk_image_acquire_dmabuf(vk->runara, &texture->rn, acquire_fd),
               "rn_vk_image_acquire_dmabuf");

  struct rn_vk_dmabuf_desc_t desc = {
      .width = attr->width,
      .height = attr->height,
      .format = attr->format,
      .modifier = attr->mod,
      .plane_count = attr->num_planes,
      .acquire_fence_fd = acquire_fd,
      .premultiplied = true,
  };

  for (int i = 0; i < attr->num_planes; ++i)
    desc.planes[i] = (struct rn_vk_dmabuf_plane_t){
        attr->fds[i], attr->offsets[i], attr->strides[i]};

  if (!_vk_runara_check(
          r, rn_vk_image_from_dmabuf(vk->runara, &desc, &texture->rn),
          "rn_vk_image_from_dmabuf"))
    return false;

  texture->registered = true;
  texture->dmabuf = true;
  return true;
}

static bool _vk_wait_fd(struct vt_renderer_t *r, int fd) {
  VT_PROFILE_SCOPE();
  struct pollfd wait = {.fd = fd, .events = POLLIN};
  int           result;

  do {
    result = poll(&wait, 1, -1);
  } while (result < 0 && errno == EINTR);

  if (result > 0 && (wait.revents & POLLIN))
    return true;

  VT_ERROR(r->comp->log, "Failed to wait for buffer acquire fence.");
  return false;
}

static void _vk_frame_uses_finish(struct vt_vk_backend_state_t *vk) {
  VT_PROFILE_SCOPE();
  for (size_t i = 0; i < vk->use_count; ++i)
    vt_buffer_use_unref(&vk->uses[i].use);

  vk->use_count = 0;
}

static int _vk_retire_submissions(void *data) {
  VT_PROFILE_SCOPE();
  struct vt_renderer_t         *r = data;
  struct vt_vk_backend_state_t *vk = r->user_data;
  uint64_t                      completed;
  rn_result_t                   result =
      rn_vk_submission_status(vk->runara, &vk->submission, &completed);
  if (!_vk_runara_check(r, result, "rn_vk_submission_status")) {
    vk->failed = true;
    r->comp->running = false;
    return 0;
  }

  bool pending = false;
  for (size_t i = 0; i < RN_VK_FRAMES_IN_FLIGHT; ++i) {
    struct vk_pending_frame_t *frame = &vk->pending[i];
    if (!frame->submission)
      continue;
    /* if the submission exceeds the last completed submission of runara, gpu
     * work is still pending */
    if (frame->submission > completed) {
      pending = true;
      continue;
    }
    for (size_t j = 0; j < frame->count; ++j)
      vt_buffer_use_unref(&frame->uses[j].use);
    frame->count = 0;
    frame->submission = 0;
  }
  /* if GPU work is still pending, keep the timer polling at 1ms */
  if (pending && wl_event_source_timer_update(vk->completion_timer, 1) < 0) {
    vk->failed = true;
    r->comp->running = false;
  }
  return 0;
}

static bool _vk_prepare_use(struct vt_renderer_t   *r,
                            struct vt_buffer_use_t *use,
                            struct vt_surface_t    *surface) {
  VT_PROFILE_SCOPE();
  struct vt_vk_backend_state_t *vk = r->user_data;

  if (!use || !use->buf)
    return false;

  for (size_t i = 0; i < vk->use_count; ++i) {
    if (vk->uses[i].use == use)
      return true;
  }

  if (vk->use_count == vk->use_capacity) {
    size_t capacity = vk->use_capacity ? vk->use_capacity * 2 : 32;
    struct vk_frame_use_t *uses = realloc(vk->uses, capacity * sizeof(*uses));

    if (!uses)
      return false;

    vk->uses = uses;
    vk->use_capacity = capacity;
  }

  int                     fd = vt_buffer_use_acquire_fence(use);
  struct vk_texture_t    *texture;
  struct vt_dmabuf_attr_t dmabuf;
  struct vt_shm_attr_t    shm;

  if (vt_buffer_get_dmabuf(use->buf, &dmabuf)) {
    texture = _vk_buffer_texture_get_or_create(r, use->buf, true);

    if (!texture || !_vk_import_dmabuf(r, texture, &dmabuf, fd))
      return false;

    if (surface) {
      struct vk_surface_texture_t *cached =
          _vk_surface_texture(r, surface, false);

      if (cached)
        cached->valid = false;
    }
  } else if (vt_buffer_get_shm(use->buf, &shm)) {
    if (fd >= 0 && !_vk_wait_fd(r, fd))
      return false;

    if (surface) {
      struct vk_surface_texture_t *cached =
          _vk_surface_texture(r, surface, true);

      if (!cached ||
          !_vk_import_shm(r, &cached->texture, &shm,
                          cached->valid ? &surface->applied.damage : NULL))
        return false;

      cached->valid = true;
      texture = &cached->texture;
    } else {
      texture = _vk_buffer_texture_get_or_create(r, use->buf, true);

      if (!texture)
        return false;

      /* unchanged buffers stay uploaded for the duration of their use */
      if ((!texture->registered || texture->needs_upload) &&
          !_vk_import_shm(r, texture, &shm, NULL))
        return false;

      texture->needs_upload = false;
    }
  } else {
    return false;
  }

  vk->uses[vk->use_count++] =
      (struct vk_frame_use_t){vt_buffer_use_ref(use), texture};

  if (surface)
    pixman_region32_clear(&surface->applied.damage);

  return true;
}

static struct rn_vk_frame_damage_t _vk_prepare_frame(void *data,
                                                      VkExtent2D extent,
                                                      uint64_t submission) {
  VT_PROFILE_SCOPE();
  struct vt_renderer_t         *r = data;
  struct vt_vk_backend_state_t *vk = r->user_data;
  struct vt_output_t           *output = vk->output;
  struct rn_vk_frame_damage_t   damage = _vk_repair_damage(vk, extent, submission);

  if (!output->n_damage_boxes)
    return damage;

  struct vt_scene_t *scene = r->comp->scene;
  for (size_t i = 0; scene && i < scene->n_layers; i++) {
    struct vt_output_layer_state_t *layer = &scene->layers[i];
    if (layer->accepted || !vt_output_damage_intersects(output, &layer->dst))
      continue;

    struct vt_surface_t *surface =
        layer->type == VT_OUTPUT_LAYER_SURFACE ? layer->surface : NULL;
    struct vt_buffer_use_t *use =
        surface ? surface->current_buf_use : layer->use;
    if (!_vk_prepare_use(r, use, surface))
      VT_ERROR(r->comp->log, "Failed to prepare Vulkan scene buffer.");
  }

  if (output->cursor_mode != VT_CURSOR_MODE_HARDWARE) {
    struct vt_seat_t *seat = r->comp->seat;
    struct vt_seat_cursor_image_t cursor = vt_seat_get_cursor_image(seat);
    if (cursor.surf && cursor.surf->mapped) {
      struct vt_box_t box = {
          (int32_t)(seat->pointer_x - cursor.hotspot_x) - output->x,
          (int32_t)(seat->pointer_y - cursor.hotspot_y) - output->y,
          cursor.surf->applied.width,
          cursor.surf->applied.height,
      };
      if (vt_output_damage_intersects(output, &box))
        _vk_prepare_use(r, cursor.surf->current_buf_use, cursor.surf);
    }
  }

  return damage;
}

static const char *const *_vk_instance_extensions(void *user, uint32_t *count) {
  VT_PROFILE_SCOPE();
  struct vt_renderer_t    *r = user;
  static const char *const x11[] = {VK_KHR_SURFACE_EXTENSION_NAME,
                                    "VK_KHR_xlib_surface"};
  static const char *const wayland[] = {VK_KHR_SURFACE_EXTENSION_NAME,
                                        "VK_KHR_wayland_surface"};
  *count = 2;
  return r->backend->platform == VT_BACKEND_X11 ? x11 : wayland;
}

static VkResult _vk_create_surface(void *user, VkInstance instance,
                                   VkSurfaceKHR *surface) {
  VT_PROFILE_SCOPE();
  struct vt_output_t   *output = user;
  struct vt_renderer_t *r = output->backend->comp->renderer;

  struct vt_vk_backend_state_t *vk = r->user_data;

  switch (r->backend->platform) {
#if VT_HAS_X11_INPUT

  case VT_BACKEND_X11: {
    VkXlibSurfaceCreateInfoKHR info = {
        .sType = VK_STRUCTURE_TYPE_XLIB_SURFACE_CREATE_INFO_KHR,
        .dpy = vk->native_display,
        .window = (Window)(uintptr_t)output->native_window,
    };

    return vkCreateXlibSurfaceKHR(instance, &info, NULL, surface);
  }
#endif
#if VT_HAS_WAYLAND_INPUT

  case VT_BACKEND_WAYLAND: {
    VkWaylandSurfaceCreateInfoKHR info = {
        .sType = VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR,
        .display = vk->native_display,
        .surface = output->native_window,
    };

    return vkCreateWaylandSurfaceKHR(instance, &info, NULL, surface);
  }
#endif
  default:
    return VK_ERROR_INITIALIZATION_FAILED;
  }
}

static void _vk_framebuffer_size(void *user, uint32_t *width,
                                 uint32_t *height) {
  VT_PROFILE_SCOPE();
  struct vt_output_t *output = user;
  *width = output->width;
  *height = output->height;
}

static bool _vk_accept_device(void *user, VkInstance instance,
                              VkPhysicalDevice physical) {
  VT_PROFILE_SCOPE();
  struct vt_renderer_t                 *r = user;
  PFN_vkGetPhysicalDeviceProperties2KHR properties =
      (PFN_vkGetPhysicalDeviceProperties2KHR)vkGetInstanceProcAddr(
          instance, "vkGetPhysicalDeviceProperties2KHR");
  uint32_t count = 0;

  if (!properties || vkEnumerateDeviceExtensionProperties(
                         physical, NULL, &count, NULL) != VK_SUCCESS)
    return false;

  VkExtensionProperties *extensions = calloc(count, sizeof(*extensions));

  if (!extensions)
    return false;

  bool supported = false;

  if (vkEnumerateDeviceExtensionProperties(physical, NULL, &count,
                                           extensions) == VK_SUCCESS) {
    for (uint32_t i = 0; i < count; ++i) {
      if (!strcmp(extensions[i].extensionName,
                  VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME))
        supported = true;
    }
  }

  free(extensions);

  if (!supported)
    return false;

  VkPhysicalDeviceDrmPropertiesEXT drm = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT,
  };
  VkPhysicalDeviceProperties2 props = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
      .pNext = &drm,
  };
  properties(physical, &props);
  return (drm.hasPrimary &&
          makedev(drm.primaryMajor, drm.primaryMinor) == r->device) ||
         (drm.hasRender &&
          makedev(drm.renderMajor, drm.renderMinor) == r->device);
}

bool renderer_query_render_formats_vk(struct vt_renderer_t *r,
                                      struct wl_array      *formats) {
  VT_PROFILE_SCOPE();
  struct vt_vk_backend_state_t               *vk = r->user_data;
  PFN_vkGetPhysicalDeviceFormatProperties2KHR format_properties =
      (PFN_vkGetPhysicalDeviceFormatProperties2KHR)vkGetInstanceProcAddr(
          vk->native.instance, "vkGetPhysicalDeviceFormatProperties2KHR");
  PFN_vkGetPhysicalDeviceImageFormatProperties2KHR image_properties =
      (PFN_vkGetPhysicalDeviceImageFormatProperties2KHR)vkGetInstanceProcAddr(
          vk->native.instance, "vkGetPhysicalDeviceImageFormatProperties2KHR");

  if (!format_properties || !image_properties ||
      !vkGetDeviceProcAddr(vk->native.device, "vkGetMemoryFdPropertiesKHR"))
    return false;

  VkDrmFormatModifierPropertiesListEXT list = {
      .sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT,
  };
  VkFormatProperties2 props = {
      .sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2,
      .pNext = &list,
  };
  format_properties(vk->native.physical_device, VK_FORMAT_B8G8R8A8_UNORM,
                    &props);

  if (!list.drmFormatModifierCount)
    return false;

  VkDrmFormatModifierPropertiesEXT *mods =
      calloc(list.drmFormatModifierCount, sizeof(*mods));

  if (!mods)
    return false;

  list.pDrmFormatModifierProperties = mods;
  format_properties(vk->native.physical_device, VK_FORMAT_B8G8R8A8_UNORM,
                    &props);
  bool ok = true;

  for (uint32_t i = 0; ok && i < list.drmFormatModifierCount; ++i) {
    if (!mods[i].drmFormatModifierPlaneCount ||
        mods[i].drmFormatModifierPlaneCount > VT_DMABUF_PLANES_CAP ||
        !(mods[i].drmFormatModifierTilingFeatures &
          VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT))
      continue;

    VkPhysicalDeviceImageDrmFormatModifierInfoEXT modifier = {
        .sType =
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT,
        .drmFormatModifier = mods[i].drmFormatModifier,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    VkPhysicalDeviceExternalImageFormatInfo external = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO,
        .pNext = &modifier,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
    };
    VkPhysicalDeviceImageFormatInfo2 info = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
        .pNext = &external,
        .format = VK_FORMAT_B8G8R8A8_UNORM,
        .type = VK_IMAGE_TYPE_2D,
        .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
    };
    VkExternalImageFormatProperties external_props = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES,
    };
    VkImageFormatProperties2 result = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2,
        .pNext = &external_props,
    };

    if (image_properties(vk->native.physical_device, &info, &result) !=
            VK_SUCCESS ||
        !(external_props.externalMemoryProperties.externalMemoryFeatures &
          VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT))
      continue;

    ok = vt_drm_format_array_push_pair(formats, DRM_FORMAT_XRGB8888,
                                       mods[i].drmFormatModifier) &&
         vt_drm_format_array_push_pair(formats, DRM_FORMAT_ARGB8888,
                                       mods[i].drmFormatModifier);
  }

  free(mods);
  return ok && vt_drm_format_array_count(formats) > 0;
}

static void _vk_target_finish(struct vt_renderer_t      *r,
                              struct vk_render_target_t *target) {
  VT_PROFILE_SCOPE();
  struct vt_vk_backend_state_t *vk = r->user_data;

  if (target->registered)
    rn_vk_target_unregister(vk->runara, target->handle);

  if (target->image)
    vkDestroyImage(vk->native.device, target->image, NULL);

  if (target->memory)
    vkFreeMemory(vk->native.device, target->memory, NULL);

  memset(target, 0, sizeof(*target));
}

static bool _vk_target_import(struct vt_renderer_t          *r,
                              const struct vt_dmabuf_attr_t *attr,
                              struct vk_render_target_t     *target) {
  VT_PROFILE_SCOPE();
  struct vt_vk_backend_state_t *vk = r->user_data;
  VkDevice                      device = vk->native.device;
  struct stat                   backing;

  if (attr->num_planes < 1 || attr->num_planes > VT_DMABUF_PLANES_CAP ||
      (attr->format != DRM_FORMAT_XRGB8888 &&
       attr->format != DRM_FORMAT_ARGB8888) ||
      attr->mod == DRM_FORMAT_MOD_INVALID || fstat(attr->fds[0], &backing) < 0)
    return false;

  VkSubresourceLayout layouts[VT_DMABUF_PLANES_CAP] = {0};

  for (int p = 0; p < attr->num_planes; ++p) {
    struct stat plane;

    if (fstat(attr->fds[p], &plane) < 0 || plane.st_ino != backing.st_ino ||
        plane.st_dev != backing.st_dev)
      return false;

    layouts[p].offset = attr->offsets[p];
    layouts[p].rowPitch = attr->strides[p];
  }

  VkImageDrmFormatModifierExplicitCreateInfoEXT modifier = {
      .sType =
          VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT,
      .drmFormatModifier = attr->mod,
      .drmFormatModifierPlaneCount = attr->num_planes,
      .pPlaneLayouts = layouts,
  };
  VkExternalMemoryImageCreateInfo external = {
      .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
      .pNext = &modifier,
      .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
  };
  VkImageCreateInfo info = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
      .pNext = &external,
      .imageType = VK_IMAGE_TYPE_2D,
      .format = VK_FORMAT_B8G8R8A8_UNORM,
      .extent = {attr->width, attr->height, 1},
      .mipLevels = 1,
      .arrayLayers = 1,
      .samples = VK_SAMPLE_COUNT_1_BIT,
      .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
      .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
      .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
  };
  VkResult result = vkCreateImage(device, &info, NULL, &target->image);

  if (result != VK_SUCCESS)
    goto fail;

  VkMemoryRequirements requirements;
  vkGetImageMemoryRequirements(device, target->image, &requirements);
  PFN_vkGetMemoryFdPropertiesKHR fd_properties =
      (PFN_vkGetMemoryFdPropertiesKHR)vkGetDeviceProcAddr(
          device, "vkGetMemoryFdPropertiesKHR");
  VkMemoryFdPropertiesKHR properties = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR};

  if (!fd_properties) {
    result = VK_ERROR_EXTENSION_NOT_PRESENT;
    goto fail;
  }

  result = fd_properties(device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
                         attr->fds[0], &properties);

  if (result != VK_SUCCESS)
    goto fail;

  uint32_t bits = requirements.memoryTypeBits & properties.memoryTypeBits;

  if (!bits || backing.st_size <= 0 ||
      (uint64_t)backing.st_size < requirements.size) {
    result = VK_ERROR_INVALID_EXTERNAL_HANDLE;
    goto fail;
  }

  int fd = fcntl(attr->fds[0], F_DUPFD_CLOEXEC, 0);

  if (fd < 0) {
    result = VK_ERROR_OUT_OF_HOST_MEMORY;
    goto fail;
  }

  VkMemoryDedicatedAllocateInfo dedicated = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
      .image = target->image,
  };
  VkImportMemoryFdInfoKHR import = {
      .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,
      .pNext = &dedicated,
      .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
      .fd = fd,
  };
  VkMemoryAllocateInfo allocation = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .pNext = &import,
      .allocationSize = backing.st_size,
      .memoryTypeIndex = __builtin_ctz(bits),
  };
  result = vkAllocateMemory(device, &allocation, NULL, &target->memory);

  if (result != VK_SUCCESS) {
    close(fd);
    goto fail;
  }

  result = vkBindImageMemory(device, target->image, target->memory, 0);

  if (result != VK_SUCCESS)
    goto fail;

  struct rn_vk_external_target_desc_t desc = {
      .image = target->image,
      .format = VK_FORMAT_B8G8R8A8_UNORM,
      .width = attr->width,
      .height = attr->height,
      .foreign = true,
  };

  if (!_vk_runara_check(
          r, rn_vk_target_register(vk->runara, &desc, &target->handle),
          "rn_vk_target_register")) {
    result = VK_ERROR_INITIALIZATION_FAILED;
    goto fail;
  }

  target->registered = true;
  VT_TRACE(r->comp->log,
           "imported output target: %dx%d format=0x%08x modifier=0x%016" PRIx64
           ".",
           attr->width, attr->height, attr->format, attr->mod);
  return true;

fail:
  VT_ERROR(r->comp->log, "output target import failed: VkResult=%d.", result);
  _vk_target_finish(r, target);
  return false;
}

static bool _vk_create_renderer(struct vt_renderer_t      *r,
                                enum vt_backend_platform_t platform,
                                void                      *native_handle) {
  VT_PROFILE_SCOPE();
  if (platform != VT_BACKEND_X11 && platform != VT_BACKEND_WAYLAND &&
      platform != VT_BACKEND_DRM_GBM) {
    VT_ERROR(r->comp->log,
             "Vulkan presentation currently requires X11 or Wayland.");
    return false;
  }

  struct vt_vk_backend_state_t *vk = calloc(1, sizeof(*vk));

  if (!vk)
    return false;

  r->user_data = vk;
  vk->native_display = native_handle;
  vk->external = platform == VT_BACKEND_DRM_GBM;
  vk->vsync = platform == VT_BACKEND_WAYLAND;
  wl_array_init(&vk->formats);
  wl_list_init(&vk->surface_textures);
  struct rn_vk_init_options_t options = {
      .mode = vk->external ? RN_VK_TARGET_EXTERNAL : RN_VK_TARGET_MANAGED,
      .accept_device = vk->external ? _vk_accept_device : NULL,
      .external_format = VK_FORMAT_B8G8R8A8_UNORM,
      .user = r,
      .instance_extensions = vk->external ? NULL : _vk_instance_extensions,
      .enable_dmabuf_import = true,
      .enable_render_fence_export = vk->external,
      .prepare_damage = _vk_prepare_frame,
  };

  struct rn_init_options_t init = {
      .render_backend = RN_RENDER_BACKEND_VULKAN,
      .vk_options = &options,
      .log = {.verbose = r->comp->log.verbose,
              .quiet = r->comp->log.quiet,
              .log_stream = r->comp->log.stream},
  };

  vk->runara = rn_state_init(&init);

  if (!vk->runara) {
    free(vk);
    r->user_data = NULL;
    return false;
  }

  if (!_vk_runara_check(r, rn_vk_get_native_handles(vk->runara, &vk->native),
                        "rn_vk_get_native_handles"))
    goto fail;

  if (!_vk_query_formats(r))
    goto fail;

  vk->completion_timer =
      wl_event_loop_add_timer(r->comp->wl.evloop, _vk_retire_submissions, r);
  if (!vk->completion_timer)
    goto fail;

  VT_INFO(r->comp->log, "Initialized Runara Vulkan renderer.");
  return true;

fail:
  renderer_destroy_vk(r);
  return false;
}

bool renderer_init_vk(struct vt_backend_t *backend, struct vt_renderer_t *r,
                      void *native_handle) {
  VT_PROFILE_SCOPE();
  if (!backend || !r || !native_handle)
    return false;

  r->backend = backend;
  r->rendering_backend = VT_RENDERING_BACKEND_VULKAN;

  if (!r->user_data &&
      !_vk_create_renderer(r, backend->platform, native_handle))
    return false;

#if VT_HAS_X11_INPUT

  if (backend->platform == VT_BACKEND_X11) {
    Display *display = native_handle;
    r->_desired_render_buffer_format =
        XVisualIDFromVisual(DefaultVisual(display, DefaultScreen(display)));
  }
#endif

  return true;
}

bool renderer_is_handle_renderable_vk(struct vt_renderer_t *r,
                                      void                 *native_handle) {
  VT_PROFILE_SCOPE();
  if (!r || !native_handle)
    return false;

  if (r->comp->backend->platform == VT_BACKEND_DRM_GBM && !r->user_data) {
    r->backend = r->comp->backend;
    return _vk_create_renderer(r, VT_BACKEND_DRM_GBM, native_handle);
  }

  return r->user_data != NULL;
}

bool renderer_query_dmabuf_formats_vk(struct vt_compositor_t *comp,
                                      void                   *native_handle,
                                      struct wl_array        *formats) {
  VT_PROFILE_SCOPE();
  return comp && native_handle &&
         renderer_query_dmabuf_formats_with_renderer_vk(comp->renderer,
                                                        formats);
}

bool renderer_query_dmabuf_formats_with_renderer_vk(struct vt_renderer_t *r,
                                                    struct wl_array *formats) {
  VT_PROFILE_SCOPE();
  if (!r || !r->user_data || !formats)
    return false;

  struct vt_vk_backend_state_t *vk = r->user_data;
  return vt_drm_format_array_copy(formats, &vk->formats);
}

bool renderer_setup_renderable_output_vk(struct vt_renderer_t *r,
                                         struct vt_output_t   *output) {
  VT_PROFILE_SCOPE();
  if (!r || !r->user_data || !output || output->backend != r->backend ||
      (!output->native_window && !output->n_render_buffers))
    return false;

  if (r->backend->platform != VT_BACKEND_X11 &&
      r->backend->platform != VT_BACKEND_WAYLAND &&
      r->backend->platform != VT_BACKEND_DRM_GBM)
    return false;

  if (output->render_surface)
    return true;

  struct vt_vk_backend_state_t *vk = r->user_data;
  struct vk_output_t           *state = calloc(1, sizeof(*state));

  if (!state)
    return false;

  state->clear_color = (rn_color_t){0, 0, 0, 1};
  output->user_data_render = state;
  if (vk->external) {
    /* in external mode, we need to manage render targets (outputs)
     * ourselves. external mode is only used for DRM, where we cannot get a
     * VkSurfaceKHR from a windowing system */
    state->targets = calloc(output->n_render_buffers, sizeof(*state->targets));

    if (!state->targets)
      goto external_fail;

    for (uint32_t i = 0; i < output->n_render_buffers; ++i) {
      if (!_vk_target_import(r, &output->render_buffers[i].attr,
                             &state->targets[i]))
        goto external_fail;
    }

    output->render_surface = state;
    goto ready;

  external_fail:
    if (state->targets) {
      for (uint32_t i = 0; i < output->n_render_buffers; ++i)
        _vk_target_finish(r, &state->targets[i]);
    }

    free(state->targets);
    free(state);
    output->user_data_render = NULL;
    return false;
  }

  struct rn_vk_surface_impl_t impl = {
      .user = output,
      .create_vk_surface = _vk_create_surface,
      .framebuffer_size = _vk_framebuffer_size,
      .disable_vsync = !vk->vsync,
      .allow_vsync_fallback = true,
  };

  struct rn_vk_managed_surface_t *surface = NULL;
  rn_result_t result = rn_vk_surface_create(vk->runara, &impl, &surface);

  if (!_vk_runara_check(r, result, "rn_vk_surface_create")) {
    output->user_data_render = NULL;
    free(state);
    return false;
  }

  output->render_surface = surface;

ready:
  for (unsigned i = 0; i < VK_DAMAGE_HISTORY; i++)
    pixman_region32_init(&state->damage[i].region);

  vt_output_damage_whole(output);
  return true;
}

bool renderer_resize_renderable_output_vk(struct vt_renderer_t *r,
                                          struct vt_output_t *output, int32_t w,
                                          int32_t h) {
  VT_PROFILE_SCOPE();
  if (!r || !r->user_data || !output || !output->render_surface || w <= 0 ||
      h <= 0)
    return false;

  struct vt_vk_backend_state_t *vk = r->user_data;

  if (vk->external &&
      (output->width != (uint32_t)w || output->height != (uint32_t)h))
    return false;

  /* runara observes framebuffer dimensions and recreates the swapchain */
  struct vk_output_t *state = output->user_data_render;
  state->damage_count = 0;
  output->width = w;
  output->height = h;
  output->needs_damage_rebuild = true;
  vt_output_damage_whole(output);
  return true;
}

bool renderer_destroy_renderable_output_vk(struct vt_renderer_t *r,
                                           struct vt_output_t   *output) {
  VT_PROFILE_SCOPE();
  if (!r || !r->user_data || !output)
    return false;

  if (!output->render_surface)
    return true;

  struct vt_vk_backend_state_t *vk = r->user_data;
  struct vk_output_t           *state = output->user_data_render;

  if (vk->external) {
    // TODO: remove
    if (!_vk_runara_check(r, rn_vk_wait_for_render(vk->runara),
                          "rn_vk_wait_for_render(targets)"))
      return false;

    for (uint32_t i = 0; i < output->n_render_buffers; ++i)
      _vk_target_finish(r, &state->targets[i]);

    free(state->targets);
  } else if (!_vk_runara_check(
                 r, rn_vk_surface_destroy(vk->runara, output->render_surface),
                 "rn_vk_surface_destroy"))
    return false;

  output->render_surface = NULL;
  for (unsigned i = 0; i < VK_DAMAGE_HISTORY; i++)
    pixman_region32_fini(&state->damage[i].region);

  free(state);
  output->user_data_render = NULL;
  return true;
}

bool renderer_import_buffer_vk(struct vt_renderer_t *r, struct vt_buffer_t *buf,
                               const pixman_region32_t *damage) {
  VT_PROFILE_SCOPE();
  if (!r || !r->user_data || !buf)
    return false;

  struct vt_vk_backend_state_t *vk = r->user_data;

  if (vk->active)
    return false;

  struct vk_texture_t *texture = _vk_buffer_texture_get_or_create(r, buf, true);

  if (!texture)
    return false;

  struct vt_dmabuf_attr_t dmabuf;
  struct vt_shm_attr_t    shm;

  if (vt_buffer_get_dmabuf(buf, &dmabuf))
    return _vk_import_dmabuf(r, texture, &dmabuf, -1);

  if (vt_buffer_get_shm(buf, &shm)) {
    bool imported = _vk_import_shm(r, texture, &shm, damage);

    if (imported)
      texture->needs_upload = false;

    return imported;
  }

  return false;
}

bool renderer_is_dmabuf_importable_vk(struct vt_renderer_t          *r,
                                      const struct vt_dmabuf_attr_t *attr) {
  VT_PROFILE_SCOPE();
  if (!r || !r->user_data || !attr)
    return false;

  struct vt_vk_backend_state_t *vk = r->user_data;

  if (vk->active)
    return false;

  struct vk_texture_t texture = {.renderer = r};
  bool                imported = _vk_import_dmabuf(r, &texture, attr, -1);
  _vk_texture_finish(&texture);
  return imported;
}

bool renderer_drop_context_vk(struct vt_renderer_t *r) {
  VT_PROFILE_SCOPE();
  if (!r || !r->user_data)
    return false;

  struct vt_vk_backend_state_t *vk = r->user_data;

  if (vk->active)
    return false;

  rn_vk_surface_set_current(vk->runara, NULL);
  return true;
}

bool renderer_supports_explicit_sync_vk(struct vt_renderer_t *r) {
  VT_PROFILE_SCOPE();
  /* acquire fences are waited on before sampling, releases follow gpu
   * completion */
  return r && r->user_data;
}

void renderer_set_vsync_vk(struct vt_renderer_t *r, bool vsync) {
  VT_PROFILE_SCOPE();
  if (!r || !r->user_data)
    return;

  struct vt_vk_backend_state_t *vk = r->user_data;

  if (vk->external || vk->vsync == vsync || vk->active)
    return;

  vk->vsync = vsync;
  struct vt_output_t *output;

  /* runara fixes present mode at surface creation */
  wl_list_for_each(output, &r->comp->outputs, link_global) {
    if (output->backend != r->backend || !output->render_surface)
      continue;

    rn_color_t color = ((struct vk_output_t *)output->user_data_render)->clear_color;

    if (!renderer_destroy_renderable_output_vk(r, output) ||
        !renderer_setup_renderable_output_vk(r, output)) {
      VT_ERROR(r->comp->log, "Failed to change Vulkan presentation mode.");
      continue;
    }

    ((struct vk_output_t *)output->user_data_render)->clear_color = color;
  }
}

void renderer_set_clear_color_vk(struct vt_renderer_t *r,
                                 struct vt_output_t *output, uint32_t col) {
  VT_PROFILE_SCOPE();
  if (!r || !r->user_data || !output || !output->user_data_render)
    return;

  struct vk_output_t *state = output->user_data_render;
  state->clear_color = _vk_color(col);
}

void renderer_clear_color_buffer_vk(struct vt_renderer_t *r,
                                    struct vt_output_t   *output) {
  VT_PROFILE_SCOPE();
  if (!r || !r->user_data)
    return;

  struct vt_vk_backend_state_t *vk = r->user_data;

  if (vk->active && vk->output == output)
    _vk_runara_check(
        r,
        rn_clear_color(
            vk->runara,
            ((struct vk_output_t *)output->user_data_render)->clear_color),
        "rn_clear_color");
}

void renderer_stencil_damage_pass_vk(struct vt_renderer_t *r,
                                     struct vt_output_t   *output) {
  VT_PROFILE_SCOPE();
  (void)r;
  (void)output;
  /* runara sets the scissor or stencil mask after acquiring the image */
}

void renderer_composite_pass_vk(struct vt_renderer_t *r,
                                struct vt_output_t   *output) {
  VT_PROFILE_SCOPE();
  (void)r;
  (void)output;
  /* runara owns the render pass and blending state */
}

void renderer_begin_frame_vk(struct vt_renderer_t *r,
                             struct vt_output_t   *output) {
  VT_PROFILE_SCOPE();
  if (!r || !r->user_data || !output || !output->render_surface ||
      !output->width || !output->height)
    return;

  struct vt_vk_backend_state_t *vk = r->user_data;

  if (vk->active || vk->failed)
    return;

  _vk_retire_submissions(r);
  if (vk->failed)
    return;

  vk->output = NULL;

  if (vk->external) {
    VT_PROFILE_SCOPE_NAMED("Acquire external render buffer");
    struct vk_output_t *state = output->user_data_render;
    /* acquire the new render buffer from DRM in external mode */
    output->render_buffer = output->impl->acquire_render_buffer(output);

    if (!output->render_buffer) {
      state->damage_count = 0;
      return;
    }

    uint32_t index = output->render_buffer - output->render_buffers;

    if (!_vk_runara_check(
            r, rn_vk_target_set(vk->runara, state->targets[index].handle),
            "rn_vk_target_set")) {
      state->damage_count = 0;
      return;
    }
  } else {
    /* in managed mode, we set the current runara surface to render to */
    rn_vk_surface_set_current(vk->runara, output->render_surface);
  }

  vk->output = output;
  const struct rn_box_u32_t canvas = {0, 0, output->width, output->height};
  rn_canvas_set_bounds(vk->runara, &canvas);
}

void renderer_begin_scene_vk(struct vt_renderer_t *r,
                             struct vt_output_t   *output) {
  VT_PROFILE_SCOPE();
  if (!r || !r->user_data)
    return;

  struct vt_vk_backend_state_t *vk = r->user_data;

  if (vk->output != output || vk->active || vk->failed)
    return;

  vk->active = _vk_runara_check(r, rn_begin(vk->runara), "rn_begin");
}

static bool _vk_draw_use(struct vt_renderer_t *r, struct vt_output_t *output,
                         struct vt_buffer_use_t *use, uint32_t width,
                         uint32_t height, struct vt_box_t *src,
                         struct vt_box_t *dst) {
  VT_PROFILE_SCOPE();
  if (!r || !r->user_data || !use || !src || !dst || !width || !height)
    return false;

  struct vt_vk_backend_state_t *vk = r->user_data;

  if (!vk->active || vk->output != output)
    return false;

  struct vk_texture_t *texture = NULL;

  for (size_t i = 0; i < vk->use_count; ++i) {
    if (vk->uses[i].use == use) {
      texture = vk->uses[i].texture;
      break;
    }
  }

  if (!texture || !texture->registered)
    return false;

  struct rn_image_t image = texture->rn;
  image.uv[0] = (float)src->x / width;
  image.uv[1] = (float)src->y / height;
  image.uv[2] = (float)(src->x + src->width) / width;
  image.uv[3] = (float)(src->y + src->height) / height;
  struct rn_rect_t rect = {dst->x, dst->y, dst->width, dst->height};
  rn_color_t       tint = {1, 1, 1, 1};
  return _vk_runara_check(r, rn_draw_texture(vk->runara, &image, rect, tint),
                          "rn_draw_texture");
}

void renderer_draw_buffer_vk(struct vt_renderer_t   *r,
                             struct vt_output_t     *output,
                             struct vt_buffer_use_t *use, struct vt_box_t *src,
                             struct vt_box_t *dst) {
  VT_PROFILE_SCOPE();
  if (use && use->buf)
    _vk_draw_use(r, output, use, use->buf->width, use->buf->height, src, dst);
}

void renderer_draw_surface_vk(struct vt_renderer_t *r,
                              struct vt_output_t   *output,
                              struct vt_surface_t  *surface,
                              struct vt_box_t *src, struct vt_box_t *dst) {
  VT_PROFILE_SCOPE();
  if (!surface ||
      !_vk_draw_use(r, output, surface->current_buf_use, surface->applied.width,
                    surface->applied.height, src, dst))
    return;

  vt_output_track_presented_surface(output, surface);
  surface->damaged = false;
}

void renderer_draw_surface_simple_vk(struct vt_renderer_t *r,
                                     struct vt_output_t   *output,
                                     struct vt_surface_t *surface, float x,
                                     float y) {
  VT_PROFILE_SCOPE();
  if (!surface)
    return;

  struct vt_box_t src = {.width = surface->applied.width,
                         .height = surface->applied.height};
  struct vt_box_t dst = {
      .x = x, .y = y, .width = src.width, .height = src.height};
  renderer_draw_surface_vk(r, output, surface, &src, &dst);
}

void renderer_draw_rect_vk(struct vt_renderer_t *r, float x, float y, float w,
                           float h, uint32_t col) {
  VT_PROFILE_SCOPE();
  if (!r || !r->user_data)
    return;

  struct vt_vk_backend_state_t *vk = r->user_data;

  if (vk->active)
    _vk_runara_check(r,
                     rn_draw_rect(vk->runara, (struct rn_rect_t){x, y, w, h},
                                  _vk_color(col)),
                     "rn_draw_rect");
}

void renderer_end_scene_vk(struct vt_renderer_t *r,
                           struct vt_output_t   *output) {
  VT_PROFILE_SCOPE();
  if (!r || !r->user_data)
    return;

  struct vt_vk_backend_state_t *vk = r->user_data;

  if (!vk->active || vk->output != output)
    return;

  bool ended = _vk_runara_check(r, rn_end(vk->runara), "rn_end");
  vk->active = false;

  if (ended && vk->external) {
    ended = output->render_buffer &&
            _vk_runara_check(
                r,
                rn_vk_export_render_fence(
                    vk->runara, &output->render_buffer->render_fence_fd),
                "rn_vk_export_render_fence");

    if (ended)
      output->render_buffer->ready = true;
  }

  if (!ended) {
    vk->failed = true;
    r->comp->running = false;
  }
}

void renderer_end_frame_vk(struct vt_renderer_t *r, struct vt_output_t *output,
                           const pixman_box32_t *damaged, int32_t n_damaged) {
  VT_PROFILE_SCOPE();
  (void)damaged;
  (void)n_damaged;

  if (!r || !r->user_data)
    return;

  struct vt_vk_backend_state_t *vk = r->user_data;

  if (vk->output != output)
    return;

  uint64_t previous = vk->submission;
  _vk_retire_submissions(r);
  if (vk->failed)
    return;

  if (vk->submission == previous) {
    ((struct vk_output_t *)output->user_data_render)->damage_count = 0;
    /* No rendering was submitted: finish any prepared DMA-BUF acquisitions. */
    if (!_vk_runara_check(r, rn_vk_wait_for_render(vk->runara),
                          "rn_vk_wait_for_render(unsubmitted)")) {
      vk->failed = true;
      r->comp->running = false;
      return;
    }
    _vk_frame_uses_finish(vk);
  } else {
    _vk_save_damage(output, vk->submission);
    struct vk_pending_frame_t *frame =
        &vk->pending[vk->submission % RN_VK_FRAMES_IN_FLIGHT];
    /* Runara waits for a frame slot before recycling its submission fence. */
    assert(!frame->submission);
    struct vk_frame_use_t *spare = frame->uses;
    size_t                 capacity = frame->capacity;
    *frame = (struct vk_pending_frame_t){vk->submission, vk->uses,
                                         vk->use_count, vk->use_capacity};
    vk->uses = spare;
    vk->use_count = 0;
    vk->use_capacity = capacity;

    /* re-arm the completion timer*/
    if (wl_event_source_timer_update(vk->completion_timer, 1) < 0) {
      vk->failed = true;
      r->comp->running = false;
    }
  }
  vk->output = NULL;
}

bool renderer_destroy_vk(struct vt_renderer_t *r) {
  VT_PROFILE_SCOPE();
  if (!r)
    return false;

  struct vt_vk_backend_state_t *vk = r->user_data;

  if (!vk)
    return true;

  if (vk->completion_timer) {
    wl_event_source_remove(vk->completion_timer);
    vk->completion_timer = NULL;
  }
  if (!_vk_runara_check(r, rn_vk_wait_for_render(vk->runara),
                        "rn_vk_wait_for_render(shutdown)"))
    return false;
  _vk_frame_uses_finish(vk);
  for (size_t i = 0; i < RN_VK_FRAMES_IN_FLIGHT; ++i) {
    for (size_t j = 0; j < vk->pending[i].count; ++j)
      vt_buffer_use_unref(&vk->pending[i].uses[j].use);
    free(vk->pending[i].uses);
    vk->pending[i] = (struct vk_pending_frame_t){0};
  }
  struct vt_output_t *output;

  wl_list_for_each(output, &r->comp->outputs, link_global) {
    if (output->backend == r->backend &&
        !renderer_destroy_renderable_output_vk(r, output))
      return false;
  }

  struct vk_surface_texture_t *texture, *tmp;

  wl_list_for_each_safe(texture, tmp, &vk->surface_textures, link)
      vt_surface_addon_destroy(&texture->addon);

  struct vt_buffer_attachment_t *attachment, *next;

  wl_list_for_each_safe(attachment, next, &r->buffer_attachments, link_owner) {
    wl_list_remove(&attachment->link_owner);
    wl_list_remove(&attachment->link_buf);
    _vk_buffer_destroy(attachment->buf, r, attachment->data);
    free(attachment);
  }

  rn_state_fini(vk->runara);
  vt_drm_format_array_free(&vk->formats);
  free(vk->uses);
  free(vk);
  r->user_data = NULL;
  return true;
}

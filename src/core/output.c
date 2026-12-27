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

#include "output.h"
#include "core/util.h"
#include "src/core/profiling.h"
#include "src/protocols/fifo.h"
#include "src/protocols/presentation.h"
#include "src/protocols/session_lock.h"
#include "src/protocols/vt_shell.h"
#include "src/protocols/wl_output.h"
#include "src/protocols/xdg_shell.h"

#include "core/compositor.h"
#include "core/scene.h"
#include "core_types.h"
#include "src/core/buffer.h"
#include "src/render/renderer.h"
#include <drm/drm_fourcc.h>
#include <math.h>
#include <runara/runara.h>
#include <string.h>

struct vt_output_scale_config_t {
  const char    *name;
  size_t         name_len;
  uint32_t       scale_120;
  struct wl_list link;
};

#define _SUBSYS_NAME "OUTPUT"

static struct vt_buffer_t *
_allocate_background_buffer(struct vt_output_t *output);

static struct vt_buffer_t *
_allocate_background_buffer(struct vt_output_t *output) {
  struct vt_backend_t *backend = output->backend;
  uint32_t             format = DRM_FORMAT_XRGB8888;
  uint64_t             modifier = DRM_FORMAT_MOD_LINEAR;

  /* keep a scanout-ready background where the backend can allocate one */
  if (!backend->impl.get_ideal_format_for_output ||
      backend->impl.get_ideal_format_for_output(backend, output, &format,
                                                &modifier)) {
    struct vt_buffer_t *buf = backend->impl.allocate_buffer(
        backend, output->width, output->height, format, modifier);

    if (buf) {
      if (backend->impl.clear_buffer(backend, buf, 0x181818))
        return buf;

      vt_buffer_unref(&buf);
    }
  }

  /* the scene scales this pixel to cover the output */
  return vt_buffer_create_single_pixel(backend->comp, 0xff181818, true);
}

struct vt_output_t *vt_output_init(struct vt_backend_t               *backend,
                                   struct vt_output_implementation_t *impl) {
  assert(backend && backend->comp && impl);

  struct vt_output_t *output = VT_ALLOC(backend->comp, sizeof(*output));

  if (!output)
    return NULL;

  wl_list_init(&output->link_global);
  wl_list_init(&output->link_local);
  wl_list_init(&output->presentation_feedbacks);
  wl_list_init(&output->fifo_pending);
  wl_list_init(&output->fifo_inflight);
  wl_list_init(&output->proto.resources);
  wl_list_init(&output->proto.xdg_outputs);
  wl_list_init(&output->proto.surface_memberships);

  output->backend = backend;
  output->impl = impl;

  return output;
}

void vt_output_fini(struct vt_output_t *output) {
  assert(output && output->backend && output->backend->comp);

  vt_proto_presentation_discard(&output->presentation_feedbacks);
  vt_proto_vt_shell_output_changed(output, true);
  vt_proto_wl_output_fini(output);
  wl_list_remove(&output->link_global);
  wl_list_remove(&output->link_local);
  vt_proto_session_lock_output_changed(output, true);

  if (output->background.owner) {
    output->background.owner->output = NULL;
    wl_resource_destroy(output->background.owner->resource);
    output->background.owner = NULL;
  }

  if (output->background.use_fallback)
    vt_buffer_use_unref(&output->background.use_fallback);

  if (output->background.node) {
    vt_scene_node_destroy(output->backend->comp, output->background.node);
    output->background.node = NULL;
  }

  output->user_data = NULL;

  free(output->physical.make);
  free(output->physical.model);
  free(output->physical.name);
  free(output->physical.serial_number);

  struct vt_output_mode_t *mode, *tmp_mode;

  wl_list_for_each_safe(mode, tmp_mode, &output->physical.modes, link) {
    wl_list_remove(&mode->link);
    free(mode);
  }

  pixman_region32_fini(&output->damage);
  vt_scene_output_finish_cache(output);

  vt_proto_xdg_shell_output_changed(output->backend->comp, output, true);
  vt_proto_fifo_output_removed(output);
}

bool _init_output_bg(struct vt_output_t *output) {
  assert(output && output->backend && output->backend->comp &&
         output->backend->impl.allocate_buffer &&
         output->backend->impl.clear_buffer);

  struct vt_scene_node_t *bg_node = NULL;
  struct vt_buffer_t     *fallback_buf = NULL;
  struct vt_buffer_use_t *fallback_use = NULL;

  /* initial reference owned by the allocation */
  fallback_buf = _allocate_background_buffer(output);

  if (!fallback_buf)
    goto fail;

  fallback_use = vt_buffer_use_create_take(output->backend->comp, output,
                                           &fallback_buf, NULL, NULL);

  if (!fallback_use)
    goto fail;

  bg_node = vt_scene_node_create_buffer(output->backend->comp, fallback_use);

  if (!bg_node)
    goto fail;

  output->background.node = bg_node;
  output->background.use_fallback = fallback_use;

  VT_TRACE(output->backend->comp->log,
           "Initialized output background for output %s (%ix%i)",
           output->physical.name, output->width, output->height);

  return true;
fail:
  VT_ERROR(output->backend->comp->log,
           "Failed to initialize output background for output %s (%ix%i)",
           output->physical.name, output->width, output->height);

  if (fallback_use)
    vt_buffer_use_unref(&fallback_use);

  if (fallback_buf)
    vt_buffer_unref(&fallback_buf);

  return false;
}

bool vt_output_configure_scale(struct vt_compositor_t *comp,
                               const char             *value) {
  const char *separator = strchr(value, '=');
  const char *number = separator ? separator + 1 : value;
  char       *end;
  double      scale = strtod(number, &end);

  if (end == number || *end || !isfinite(scale) || scale < 0.5 || scale > 8.0 ||
      separator == value)
    return false;

  uint32_t scale_120 = lround(scale * 120.0);

  if (!separator) {
    comp->default_output_scale = scale_120;
    return true;
  }

  struct vt_output_scale_config_t *config = VT_ALLOC(comp, sizeof(*config));

  if (!config)
    return false;

  config->name = value;
  config->name_len = separator - value;
  config->scale_120 = scale_120;
  wl_list_insert(&comp->output_scale_configs, &config->link);
  return true;
}

void vt_output_set_dimensions(struct vt_output_t *output, uint32_t width,
                              uint32_t height) {
  struct vt_compositor_t *comp = output->backend->comp;

  if (!output->scale_120) {
    output->scale_120 = comp->default_output_scale;
    struct vt_output_scale_config_t *config;

    wl_list_for_each(config, &comp->output_scale_configs, link) {
      if (output->physical.name &&
          strlen(output->physical.name) == config->name_len &&
          !strncmp(output->physical.name, config->name, config->name_len)) {
        output->scale_120 = config->scale_120;
        break;
      }
    }
  }

  uint32_t scale = output->scale_120;
  output->width = width;
  output->height = height;
  output->current_scale = (scale + 119) / 120;
  output->logical_width =
      VT_MAX(1, ((uint64_t)width * 120 + scale / 2) / scale);
  output->logical_height =
      VT_MAX(1, ((uint64_t)height * 120 + scale / 2) / scale);
  output->pixels_per_logical_x = (double)width / output->logical_width;
  output->pixels_per_logical_y = (double)height / output->logical_height;
  output->scene_cache_valid = false;
}

struct vt_box_t vt_output_to_pixels(const struct vt_output_t *output,
                                    struct vt_box_t           box) {
  if (output->scale_120 == 120)
    return box;

  int32_t x1 = lround(box.x * output->pixels_per_logical_x);
  int32_t y1 = lround(box.y * output->pixels_per_logical_y);
  int32_t x2 =
      lround(((double)box.x + box.width) * output->pixels_per_logical_x);
  int32_t y2 =
      lround(((double)box.y + box.height) * output->pixels_per_logical_y);
  return (struct vt_box_t){x1, y1, x2 - x1, y2 - y1};
}

struct vt_box_t vt_output_damage_to_pixels(const struct vt_output_t *output,
                                           struct vt_box_t           box) {
  if (output->scale_120 == 120)
    return box;

  /* round damage out so a small changed region still covers its edge pixels */
  int32_t x1 = floor(box.x * output->pixels_per_logical_x);
  int32_t y1 = floor(box.y * output->pixels_per_logical_y);
  int32_t x2 = ceil(((double)box.x + box.width) * output->pixels_per_logical_x);
  int32_t y2 =
      ceil(((double)box.y + box.height) * output->pixels_per_logical_y);
  return (struct vt_box_t){x1, y1, x2 - x1, y2 - y1};
}

void vt_output_damage_logical(struct vt_output_t *output, struct vt_box_t box) {
  box = vt_output_damage_to_pixels(output, box);
  pixman_region32_union_rect(&output->damage, &output->damage, box.x, box.y,
                             box.width, box.height);
}

bool vt_output_init_geom(struct vt_output_t *output, uint32_t width,
                         uint32_t height) {
  assert(output && output->backend && output->backend->comp);

  vt_output_set_dimensions(output, width, height);

  output->x = 0;
  output->y = 0;
  struct vt_output_t *other;

  wl_list_for_each(other, &output->backend->comp->outputs, link_global) {
    if (other != output)
      output->x = VT_MAX(output->x, other->x + other->logical_width);
  }

  if (!_init_output_bg(output))
    return false;

  return true;
}

bool vt_output_track_presented_surface(struct vt_output_t  *output,
                                       struct vt_surface_t *surface) {
  VT_PROFILE_SCOPE();
  assert(output && surface);

  if (!surface->res)
    return true;

  struct vt_presented_surface_t *entry = calloc(1, sizeof(*entry));

  if (!entry)
    return false;

  entry->surf = surface;

  wl_list_insert(output->presented_surfaces.prev, &entry->link);

  return true;
}

void vt_output_set_background(struct vt_output_t     *output,
                              struct vt_buffer_use_t *use) {
  VT_PROFILE_SCOPE();
  assert(output && output->background.node && output->background.use_fallback);

  struct vt_buffer_use_t *next =
      vt_buffer_use_ref(use ? use : output->background.use_fallback);
  struct vt_buffer_use_t *old = output->background.node->use;
  /* The backend checks the live buffer layout and fence requirements when
   * matching plane candidates. A composited background needs no plane test. */

  if (!vt_buffer_scanout_layout_equal(old->buf, next->buf))
    output->scene_cache_valid = false;

  output->background.node->use = next;
  vt_scene_node_mark_geometry_dirty(output->background.node);
  vt_buffer_use_unref(&old);

  if (output->shell_surface)
    vt_proto_vt_shell_damage_whole(output);
  else
    vt_output_damage_whole(output);
}

bool vt_output_resize_background(struct vt_output_t *output) {
  struct vt_buffer_use_t *old = output->background.use_fallback;

  if (!old || (old->buf->width == 1 && old->buf->height == 1) ||
      (old->buf->width == output->width && old->buf->height == output->height))
    return true;

  struct vt_backend_t *backend = output->backend;
  struct vt_buffer_t  *buf = _allocate_background_buffer(output);

  if (!buf)
    return false;
  struct vt_buffer_use_t *use =
      vt_buffer_use_create_take(backend->comp, output, &buf, NULL, NULL);

  if (!use) {
    vt_buffer_unref(&buf);
    return false;
  }
  output->background.use_fallback = use;
  output->scene_cache_valid = false;

  if (output->background.node->use == old)
    vt_output_set_background(output, NULL);
  vt_buffer_use_unref(&old);
  return true;
}

void vt_output_damage_whole(struct vt_output_t *output) {
  VT_PROFILE_SCOPE();
  assert(output && output->backend && output->backend->comp);

  pixman_region32_union_rect(&output->damage, &output->damage, 0, 0,
                             output->width, output->height);
  vt_comp_schedule_repaint(output->backend->comp, output);
}

bool vt_output_damage_intersects(const struct vt_output_t *output,
                                 const struct vt_box_t    *box) {
  VT_PROFILE_SCOPE();

  if (box->width <= 0 || box->height <= 0)
    return false;

  return rn_damage_intersects(
      output->backend->comp->renderer->runara,
      (struct rn_rect_t){box->x, box->y, box->width, box->height});
}

void vt_output_invalidate_layer_plan(struct vt_output_t *output) {
  output->layer_plan_generation++;
}

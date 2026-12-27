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

#include "scene.h"
#include "core/buffer.h"
#include "pixman.h"
#include "src/core/compositor.h"
#include "src/core/core_types.h"
#include "src/core/profiling.h"
#include "src/core/surface.h"
#include "src/core/util.h"
#include "src/protocols/idle_notify.h"
#include "src/protocols/pointer_constraints.h"
#include "src/protocols/session_lock.h"
#include "src/protocols/surface_outputs.h"
#include "src/protocols/vt_shell.h"
#include "src/protocols/wl_subcompositor.h"
#include "src/protocols/xdg_shell.h"
#include "src/render/renderer.h"
#include <drm/drm_fourcc.h>
#include <math.h>
#include <runara/runara.h>
#include <stdlib.h>
#include <string.h>
#include <wayland-util.h>

#define _SCENE_CHILD_CAP_INIT 4

#define _SUBSYS_NAME "SCENE"

struct vt_scene_occlusion_t {
  uintptr_t         surface;
  pixman_region32_t covered;
  bool              hidden;
};

static struct vt_output_layer_state_t *
_scene_push_layer(struct vt_scene_t *scene);

static struct vt_window_t *_scene_window(struct vt_scene_node_t *node);
static bool                _scene_window_region(struct vt_output_t *output,
                                                struct vt_window_t *win,
                                                pixman_region32_t *region, bool damage);
static void                _scene_damage_box(struct vt_compositor_t *comp,
                                             const struct vt_box_t  *box,
                                             struct vt_scene_node_t *node, bool shell_only);
static bool _scene_node_is_layer_candidate(struct vt_scene_node_t *node);
static void _scene_node_accumulate_layers(struct vt_scene_t      *scene,
                                          struct vt_output_t     *output,
                                          struct vt_scene_node_t *node,
                                          int32_t parent_x, int32_t parent_y);

static void _scene_accumulate_layers(struct vt_scene_t  *scene,
                                     struct vt_output_t *output);
static bool
_scene_add_opaque_coverage(const struct vt_output_layer_state_t *layer,
                           pixman_region32_t                    *covered,
                           pixman_region32_t                    *opaque);
static int  _scene_compare_occlusion(const void *a, const void *b);
static void _scene_update_occlusion(const struct vt_scene_t *scene,
                                    struct vt_output_t      *output);
static const struct vt_scene_occlusion_t             *
_scene_find_occlusion(const struct vt_output_t  *output,
                                  const struct vt_surface_t *surf);
static void _scene_cull_layers(struct vt_scene_t  *scene,
                               struct vt_output_t *output);
static bool _scene_collect_output_layers(struct vt_scene_t  *scene,
                                         struct vt_output_t *output);
static const struct vt_scene_occlusion_t             *
_scene_get_occlusion(struct vt_output_t        *output,
                                 const struct vt_surface_t *surf);
static bool _scene_load_output_layers(struct vt_scene_t  *scene,
                                      struct vt_output_t *output);
static void _scene_render_layers(struct vt_scene_t  *scene,
                                 struct vt_output_t *output, bool prepare);
static void _composite_pass(struct vt_scene_t  *scene,
                            struct vt_output_t *output, bool draw_cursor);
static void _scene_node_get_size(struct vt_scene_node_t *node, int32_t *o_w,
                                 int32_t *o_h);

static void _scene_node_update_surface_feedback(struct vt_scene_node_t *node);

static struct vt_output_layer_state_t *
_scene_push_layer(struct vt_scene_t *scene) {
  VT_PROFILE_SCOPE();
  assert(scene);

  if (scene->n_layers == scene->layers_cap) {
    size_t new_cap = scene->layers_cap ? scene->layers_cap * 2 : 16;

    struct vt_output_layer_state_t *layers =
        realloc(scene->layers, new_cap * sizeof(*layers));

    if (!layers) {
      scene->layers_failed = true;
      return NULL;
    }

    scene->layers = layers;
    scene->layers_cap = new_cap;
  }

  struct vt_output_layer_state_t *layer = &scene->layers[scene->n_layers++];

  memset(layer, 0, sizeof(*layer));
  return layer;
}

static struct vt_window_t *_scene_window(struct vt_scene_node_t *node) {
  while (node) {
    if (node->type == VT_SCENE_NODE_SURFACE &&
        vt_surface_has_role(node->surf, VT_SURFACE_ROLE_XDG_TOPLEVEL)) {
      struct vt_xdg_surface_t *xdg = node->surf->role.data;
      return xdg && xdg->toplevel ? xdg->toplevel->window : NULL;
    }

    node = node->parent;
  }

  return NULL;
}

static bool _scene_window_region(struct vt_output_t *output,
                                 struct vt_window_t *win,
                                 pixman_region32_t *region, bool damage) {
  struct vt_xdg_surface_t *xdg = win->node->surf->role.data;
  struct vt_box_t bounds = vt_window_manager_get_geometry(xdg->toplevel);
  int64_t         x = (int64_t)bounds.x - output->x;
  int64_t         y = (int64_t)bounds.y - output->y;
  int             count;
  pixman_box32_t *rects =
      pixman_region32_rectangles(win->opaque_region, &count);

  for (int i = 0; i < count; i++) {
    int64_t x1 = VT_MAX(0, x + rects[i].x1);
    int64_t y1 = VT_MAX(0, y + rects[i].y1);
    int64_t x2 = VT_MIN(output->logical_width, x + rects[i].x2);
    int64_t y2 = VT_MIN(output->logical_height, y + rects[i].y2);

    if (x2 <= x1 || y2 <= y1)
      continue;

    /* round coverage inwards and damage outwards at fractional scales */
    double sx = output->pixels_per_logical_x, sy = output->pixels_per_logical_y;
    int32_t left = damage ? floor(x1 * sx) : ceil(x1 * sx);
    int32_t top = damage ? floor(y1 * sy) : ceil(y1 * sy);
    int32_t right = damage ? ceil(x2 * sx) : floor(x2 * sx);
    int32_t bottom = damage ? ceil(y2 * sy) : floor(y2 * sy);

    if (right > left && bottom > top &&
        !pixman_region32_union_rect(region, region, left, top, right - left,
                                    bottom - top))
      return false;
  }

  return true;
}

static bool _scene_node_is_layer_candidate(struct vt_scene_node_t *node) {
  VT_PROFILE_SCOPE();

  if (node->type == VT_SCENE_NODE_INVISIBLE_GEOMETRY)
    return false;

  if (node->type == VT_SCENE_NODE_BUFFER)
    return node->use != NULL;

  if (node->type != VT_SCENE_NODE_SURFACE || !node->surf ||
      !vt_surface_effectively_mapped(node->surf))
    return false;

  if (vt_surface_has_role(node->surf, VT_SURFACE_ROLE_CURSOR) ||
      vt_surface_has_role(node->surf, VT_SURFACE_ROLE_VT_BACKGROUND) ||
      vt_surface_has_role(node->surf, VT_SURFACE_ROLE_VT_SHELL_OUTPUT))
    return false;

  return true;
}

static bool _scene_node_on_output(struct vt_scene_node_t *node,
                                  struct vt_output_t     *output) {
  VT_PROFILE_SCOPE();
  assert(node && output);

  struct vt_box_t *box = vt_scene_node_get_global_bounds(node);

  if (!box) {
    VT_TRACE(output->backend->comp->log,
             "SCENE: node_on_output: node=%p has no global bounds",
             (void *)node);
    return false;
  }

  int32_t node_right = box->x + box->width;
  int32_t node_bottom = box->y + box->height;

  int32_t output_right = output->x + output->logical_width;
  int32_t output_bottom = output->y + output->logical_height;

  if (node_right <= output->x) {
    return false;
  }

  if (box->x >= output_right) {
    return false;
  }

  if (node_bottom <= output->y) {
    return false;
  }

  if (box->y >= output_bottom) {
    return false;
  }

  return true;
}

bool _scene_node_push_surface_layer(struct vt_scene_t      *scene,
                                    struct vt_output_t     *output,
                                    struct vt_scene_node_t *node) {
  VT_PROFILE_SCOPE();
  assert(scene && output && node && node->type == VT_SCENE_NODE_SURFACE);

  struct vt_box_t *rect = vt_scene_node_get_global_bounds(node);

  if (!rect)
    return false;

  int32_t left = rect->x;
  int32_t top = rect->y;
  int32_t right = rect->x + rect->width;
  int32_t bottom = rect->y + rect->height;

  int32_t output_left = output->x;
  int32_t output_top = output->y;
  int32_t output_right = output->x + output->logical_width;
  int32_t output_bottom = output->y + output->logical_height;

  int32_t clipped_left = VT_MAX(left, output_left);
  int32_t clipped_top = VT_MAX(top, output_top);
  int32_t clipped_right = VT_MIN(right, output_right);
  int32_t clipped_bottom = VT_MIN(bottom, output_bottom);

  if (clipped_right <= clipped_left || clipped_bottom <= clipped_top)
    return false;

  struct vt_output_layer_state_t *layer = _scene_push_layer(scene);

  if (!layer)
    return false;

  layer->surface = node->surf;
  layer->use_source = &node->surf->current_buf_use;
  layer->use = *layer->use_source;

  layer->src = (struct vt_box_t){
      .x = clipped_left - left,
      .y = clipped_top - top,
      .width = clipped_right - clipped_left,
      .height = clipped_bottom - clipped_top,
  };

  layer->dst =
      vt_output_to_pixels(output, (struct vt_box_t){
                                      .x = clipped_left - output->x,
                                      .y = clipped_top - output->y,
                                      .width = clipped_right - clipped_left,
                                      .height = clipped_bottom - clipped_top,
                                  });

  return true;
}

bool _scene_node_push_buffer_layer(struct vt_scene_t      *scene,
                                   struct vt_scene_node_t *node) {
  VT_PROFILE_SCOPE();
  assert(scene && node && node->type == VT_SCENE_NODE_BUFFER);

  struct vt_box_t *rect = vt_scene_node_get_global_bounds(node);

  if (!rect)
    return false;

  struct vt_output_layer_state_t *layer = _scene_push_layer(scene);

  if (!layer)
    return false;

  layer->type = VT_OUTPUT_LAYER_BUFFER;
  layer->use_source = &node->use;
  layer->use = *layer->use_source;

  layer->src = (struct vt_box_t){
      .x = 0, .y = 0, .width = rect->width, .height = rect->height};

  layer->dst = (struct vt_box_t){
      .x = rect->x, .y = rect->y, .width = rect->width, .height = rect->height};

  return true;
}

static const struct vt_xdg_window_geom_t *
_scene_node_fullscreen_area(const struct vt_scene_node_t *node) {
  if (node->type != VT_SCENE_NODE_SURFACE || !node->surf ||
      !node->surf->mapped ||
      !vt_surface_has_role(node->surf, VT_SURFACE_ROLE_XDG_TOPLEVEL))
    return NULL;

  const struct vt_xdg_surface_t *xdg = node->surf->role.data;

  if (!xdg || !xdg->toplevel || !xdg->toplevel->applied_fullscreen)
    return NULL;

  return &xdg->toplevel->applied_output_geom;
}

static void _scene_node_accumulate_layers(struct vt_scene_t      *scene,
                                          struct vt_output_t     *output,
                                          struct vt_scene_node_t *node,
                                          int32_t parent_x, int32_t parent_y) {
  VT_PROFILE_SCOPE();

  if (!scene || !output || !node || node->hidden)
    return;

  int32_t x = parent_x + node->x;
  int32_t y = parent_y + node->y;

  const struct vt_xdg_window_geom_t *area = _scene_node_fullscreen_area(node);

  if (area && area->x == output->x && area->y == output->y &&
      output->background.use_fallback) {
    /* Hide unrelated windows and wallpaper below a fullscreen tree. */
    scene->n_layers = 0;
    struct vt_output_layer_state_t *fill = _scene_push_layer(scene);

    if (fill) {
      fill->type = VT_OUTPUT_LAYER_BUFFER;
      fill->use_source = &output->background.use_fallback;
      fill->use = *fill->use_source;
      fill->src = (struct vt_box_t){.width = fill->use->buf->width,
                                    .height = fill->use->buf->height};
      fill->dst =
          (struct vt_box_t){.width = output->width, .height = output->height};
    }
  }

  struct vt_subsurface_t *sub;

  if (node->type == VT_SCENE_NODE_SURFACE && node->surf) {
    wl_list_for_each(sub, &node->surf->subsurface.stacking, stacking_link) {
      if (sub->below_parent)
        _scene_node_accumulate_layers(scene, output, sub->scene_node, x, y);
    }
  }

  if (_scene_node_is_layer_candidate(node)) {
    if (!_scene_node_on_output(node, output)) {
      /* the window can be offscreen while its opaque region crosses the edge */
      if (vt_proto_vt_shell_damage(output) &&
          node->type == VT_SCENE_NODE_SURFACE) {
        struct vt_window_t *win = _scene_window(node);

        if (win && win->node == node && win->opaque_region) {
          struct vt_output_layer_state_t *layer = _scene_push_layer(scene);

          if (layer) {
            layer->surface = node->surf;
            layer->use_source = &node->surf->current_buf_use;
          }
        }
      }

      goto children;
    }

    if (node->type == VT_SCENE_NODE_SURFACE) {
      _scene_node_push_surface_layer(scene, output, node);
    } else if (node->type == VT_SCENE_NODE_BUFFER &&
               !_scene_node_push_buffer_layer(scene, node)) {
      goto children;
    }
  }

children:
  if (node->type == VT_SCENE_NODE_SURFACE && node->surf) {
    wl_list_for_each(sub, &node->surf->subsurface.stacking, stacking_link) {
      if (!sub->below_parent)
        _scene_node_accumulate_layers(scene, output, sub->scene_node, x, y);
    }
  }

  for (uint32_t i = 0; i < node->child_count; i++) {
    struct vt_scene_node_t *child = node->childs[i];

    if (child->type == VT_SCENE_NODE_SURFACE && child->surf &&
        (vt_surface_has_role(child->surf, VT_SURFACE_ROLE_SUBSURFACE) ||
         vt_surface_has_role(child->surf, VT_SURFACE_ROLE_DRAG_ICON)))
      continue;

    _scene_node_accumulate_layers(scene, output, child, x, y);
  }
}

static void _scene_accumulate_layers(struct vt_scene_t  *scene,
                                     struct vt_output_t *output) {
  VT_PROFILE_SCOPE();
  assert(scene && scene->root);

  scene->n_layers = 0;
  scene->layers_failed = false;

  if (output->backend->comp->session_lock.active) {
    struct vt_surface_t *surf = vt_proto_session_lock_output_surface(output);

    if (surf)
      _scene_node_accumulate_layers(scene, output, surf->scene_node, 0, 0);

    return;
  }

  if (output->background.node &&
      _scene_node_push_buffer_layer(scene, output->background.node)) {
    struct vt_output_layer_state_t *bg = &scene->layers[scene->n_layers - 1];
    bg->dst =
        (struct vt_box_t){.width = output->width, .height = output->height};

    if (output->background.owner) {
      /* route client backgrounds through surface rendering */
      bg->type = VT_OUTPUT_LAYER_SURFACE;
      bg->surface = output->background.owner->surface;
      bg->src = (struct vt_box_t){.width = bg->surface->applied.width,
                                  .height = bg->surface->applied.height};
    }
  }

  _scene_node_accumulate_layers(scene, output, scene->root, 0, 0);
  struct vt_seat_t    *seat = scene->root->comp->seat;
  struct vt_surface_t *icon = seat ? seat->drag.icon : NULL;

  if (icon && icon->scene_node && vt_surface_effectively_mapped(icon))
    _scene_node_accumulate_layers(scene, output, icon->scene_node, 0, 0);
}

static bool
_scene_add_opaque_coverage(const struct vt_output_layer_state_t *layer,
                           pixman_region32_t                    *covered,
                           pixman_region32_t                    *opaque) {
  struct vt_surface_t *surf = layer->surface;
  /* a drag icon can move without invalidating the window stacking order */

  if (!surf || !layer->use || surf->applied.alpha_factor != UINT32_MAX ||
      vt_surface_has_role(surf, VT_SURFACE_ROLE_DRAG_ICON))
    return true;

  const struct vt_box_t *src = &layer->src, *dst = &layer->dst;

  if (src->width <= 0 || src->height <= 0 || dst->width <= 0 ||
      dst->height <= 0)
    return true;

  struct vt_shm_attr_t    shm;
  struct vt_dmabuf_attr_t dmabuf;
  bool                    solid;

  if (vt_buffer_get_shm(layer->use->buf, &shm)) {
    if (shm.format != WL_SHM_FORMAT_XRGB8888 &&
        shm.format != WL_SHM_FORMAT_ARGB8888)
      return true;

    solid = shm.format == WL_SHM_FORMAT_XRGB8888;
  } else if (vt_buffer_get_dmabuf(layer->use->buf, &dmabuf)) {
    solid = dmabuf.format == DRM_FORMAT_XRGB8888 ||
            dmabuf.format == DRM_FORMAT_XBGR8888 ||
            dmabuf.format == DRM_FORMAT_RGB565;
  } else {
    return true;
  }

  if (solid)
    return pixman_region32_union_rect(covered, covered, dst->x, dst->y,
                                      dst->width, dst->height);

  if (!pixman_region32_intersect_rect(opaque, &surf->applied.opaque_region,
                                      src->x, src->y, src->width, src->height))
    return false;

  if (src->width == dst->width && src->height == dst->height) {
    pixman_region32_translate(opaque, dst->x - src->x, dst->y - src->y);
    return pixman_region32_union(covered, covered, opaque);
  }

  /* only count pixels fully inside the opaque region on scaled outputs */
  double                scale_x = (double)dst->width / src->width;
  double                scale_y = (double)dst->height / src->height;
  int                   count;
  const pixman_box32_t *rects = pixman_region32_rectangles(opaque, &count);

  for (int i = 0; i < count; i++) {
    int32_t x1 = dst->x + ceil((rects[i].x1 - src->x) * scale_x);
    int32_t y1 = dst->y + ceil((rects[i].y1 - src->y) * scale_y);
    int32_t x2 = dst->x + floor((rects[i].x2 - src->x) * scale_x);
    int32_t y2 = dst->y + floor((rects[i].y2 - src->y) * scale_y);

    if (x2 > x1 && y2 > y1 &&
        !pixman_region32_union_rect(covered, covered, x1, y1, x2 - x1, y2 - y1))
      return false;
  }

  return true;
}

static int _scene_compare_occlusion(const void *a, const void *b) {
  const struct vt_scene_occlusion_t *left = a, *right = b;
  return (left->surface > right->surface) - (left->surface < right->surface);
}

static void _scene_update_occlusion(const struct vt_scene_t *scene,
                                    struct vt_output_t      *output) {
  output->scene_cache_valid = false;

  for (size_t i = 0; i < output->scene_occlusion_count; i++)
    pixman_region32_fini(&output->scene_occlusion[i].covered);

  output->scene_occlusion_count = 0;

  if (scene->n_layers > output->scene_occlusion_capacity) {
    struct vt_scene_occlusion_t *entries =
        realloc(output->scene_occlusion, scene->n_layers * sizeof(*entries));

    if (!entries)
      return;

    output->scene_occlusion = entries;
    output->scene_occlusion_capacity = scene->n_layers;
  }

  pixman_region32_t covered, opaque;
  pixman_region32_init(&covered);
  pixman_region32_init(&opaque);

  for (size_t i = scene->n_layers; i > 0; i--) {
    const struct vt_output_layer_state_t *layer = &scene->layers[i - 1];

    if (!layer->surface)
      continue;

    struct vt_window_t *win = NULL;

    if (vt_proto_vt_shell_damage(output))
      win = _scene_window(layer->surface->scene_node);

    bool override = win && win->node == layer->surface->scene_node &&
                    win->opaque_region && !win->visibility.flags &&
                    !win->visibility.projection.width;
    const struct vt_box_t  *dst = &layer->dst;
    pixman_box32_t          box = {dst->x, dst->y, dst->x + dst->width,
                                   dst->y + dst->height};
    pixman_region_overlap_t overlap =
        pixman_region32_contains_rectangle(&covered, &box);

    if (overlap != PIXMAN_REGION_OUT) {
      struct vt_scene_occlusion_t *entry =
          &output->scene_occlusion[output->scene_occlusion_count++];
      entry->surface = (uintptr_t)layer->surface;
      entry->hidden = overlap == PIXMAN_REGION_IN;
      pixman_region32_init(&entry->covered);

      if (entry->hidden && !override)
        continue;

      if (!pixman_region32_intersect_rect(&entry->covered, &covered, dst->x,
                                          dst->y, dst->width, dst->height))
        goto finish;
    }

    if (win && (win->visibility.flags || win->visibility.projection.width))
      continue;

    if (override) {
      if (!_scene_window_region(output, win, &covered, false))
        goto finish;

      continue;
    }

    if (!_scene_add_opaque_coverage(layer, &covered, &opaque))
      goto finish;
  }

  if (output->scene_occlusion_count > 1)
    qsort(output->scene_occlusion, output->scene_occlusion_count,
          sizeof(*output->scene_occlusion), _scene_compare_occlusion);

  output->scene_cache_valid = true;

finish:
  pixman_region32_fini(&opaque);
  pixman_region32_fini(&covered);
}

static const struct vt_scene_occlusion_t *
_scene_find_occlusion(const struct vt_output_t  *output,
                      const struct vt_surface_t *surf) {
  if (!surf || !output->scene_cache_valid || !output->scene_occlusion_count)
    return NULL;

  struct vt_scene_occlusion_t key = {.surface = (uintptr_t)surf};
  return bsearch(&key, output->scene_occlusion, output->scene_occlusion_count,
                 sizeof(key), _scene_compare_occlusion);
}

static void _scene_cull_layers(struct vt_scene_t  *scene,
                               struct vt_output_t *output) {
  _scene_update_occlusion(scene, output);

  if (!output->scene_cache_valid || !output->scene_occlusion_count)
    return;

  size_t kept = 0;

  for (size_t i = 0; i < scene->n_layers; i++) {
    const struct vt_scene_occlusion_t *entry =
        _scene_find_occlusion(output, scene->layers[i].surface);

    if (entry && entry->hidden)
      continue;

    if (kept != i)
      scene->layers[kept] = scene->layers[i];

    kept++;
  }

  scene->n_layers = kept;
}

static bool _scene_collect_output_layers(struct vt_scene_t  *scene,
                                         struct vt_output_t *output) {
  VT_PROFILE_SCOPE();
  struct vt_scene_t collected = {
      .root = scene->root,
      .renderer = scene->renderer,
      .layers = output->scene_layers,
      .layers_cap = output->scene_layer_capacity,
  };

  output->scene_cache_valid = false;
  _scene_accumulate_layers(&collected, output);

  if (!collected.layers_failed)
    _scene_cull_layers(&collected, output);

  output->scene_layers = collected.layers;
  output->scene_layer_capacity = collected.layers_cap;
  output->scene_layer_count = collected.layers_failed ? 0 : collected.n_layers;

  /* buffer uses can disappear on the next commit, so only keep their slots */
  for (size_t i = 0; i < output->scene_layer_count; i++)
    output->scene_layers[i].use = NULL;

  return !collected.layers_failed;
}

static const struct vt_scene_occlusion_t *
_scene_get_occlusion(struct vt_output_t        *output,
                     const struct vt_surface_t *surf) {
  if (!surf || !surf->comp->scene)
    return NULL;

  if (!output->scene_cache_valid)
    _scene_collect_output_layers(surf->comp->scene, output);

  return _scene_find_occlusion(output, surf);
}

static bool _scene_load_output_layers(struct vt_scene_t  *scene,
                                      struct vt_output_t *output) {
  VT_PROFILE_SCOPE();
  /* keep the desktop layers cached for damage even when we present one frame */

  if (output->shell_surface && !output->backend->comp->session_lock.active) {
    struct vt_output_layer_state_t *layer = _scene_push_layer(scene);

    if (layer) {
      layer->surface = output->shell_surface;
      layer->use_source = &layer->surface->current_buf_use;
      layer->use = *layer->use_source;
      layer->src = layer->dst =
          (struct vt_box_t){.width = output->width, .height = output->height};
    }

    return layer != NULL;
  }

  if (!output->scene_cache_valid &&
      !_scene_collect_output_layers(scene, output))
    return false;

  if (scene->layers_cap < output->scene_layer_count) {
    struct vt_output_layer_state_t *layers =
        realloc(scene->layers, output->scene_layer_count * sizeof(*layers));

    if (!layers)
      return false;

    scene->layers = layers;
    scene->layers_cap = output->scene_layer_count;
  }

  /* the backend can change acceptance on each frame */
  scene->n_layers = output->scene_layer_count;

  for (size_t i = 0; i < scene->n_layers; i++) {
    scene->layers[i] = output->scene_layers[i];
    scene->layers[i].use = *scene->layers[i].use_source;
  }

  return true;
}

static bool _scene_clear_is_fallback(struct vt_scene_t  *scene,
                                     struct vt_output_t *output) {
  return scene->renderer->impl.set_clear_color && scene->n_layers &&
         !output->background.owner && output->background.use_fallback &&
         scene->layers[0].use == output->background.use_fallback &&
         scene->layers[0].type == VT_OUTPUT_LAYER_BUFFER &&
         !scene->layers[0].accepted;
}

static void _scene_render_layers(struct vt_scene_t  *scene,
                                 struct vt_output_t *output, bool prepare) {
  VT_PROFILE_SCOPE();
  assert(scene);
  assert(scene->renderer);

  struct vt_renderer_t *renderer = scene->renderer;

  for (size_t i = 0; i < scene->n_layers; i++) {
    struct vt_output_layer_state_t *layer = &scene->layers[i];

    if (layer->accepted) {
      if (prepare)
        continue;
      VT_TRACE(
          renderer->comp->log,
          "Surface=%p accepted as direct-scanout layer; Will not be rendered.",
          (void *)layer->surface);
      continue;
    }

    /* The compositor's solid fallback is already painted by the clear. */
    if (i == 0 && _scene_clear_is_fallback(scene, output))
      continue;

    if (prepare) {
      struct vt_surface_t *surface =
          layer->type == VT_OUTPUT_LAYER_SURFACE ? layer->surface : NULL;
      layer->prepare_failed =
          !renderer->impl.prepare_layer(renderer, surface, layer->use);
      continue;
    }

    if (!vt_output_damage_intersects(output, &layer->dst)) {
      if (layer->surface &&
          (!wl_list_empty(&layer->surface->frame_callbacks) ||
           !wl_list_empty(&layer->surface->presentation_feedbacks)))
        vt_output_track_presented_surface(output, layer->surface);
      continue;
    }

    if (layer->prepare_failed)
      continue;

    if (layer->type == VT_OUTPUT_LAYER_SURFACE && layer->surface)
      renderer->impl.draw_surface(renderer, output, layer->surface, &layer->src,
                                  &layer->dst);
    else if (layer->use) {
      renderer->impl.draw_buffer(renderer, output, layer->use, &layer->src,
                                 &layer->dst);

      if (layer->surface)
        vt_output_track_presented_surface(output, layer->surface);
    }
  }
}

static bool _scene_render_cursor(struct vt_scene_t  *scene,
                                 struct vt_output_t *output, bool prepare) {
  VT_PROFILE_SCOPE();
  assert(scene && scene->renderer && output);

  struct vt_renderer_t *r = scene->renderer;

  struct vt_seat_t             *seat = r->comp->seat;
  struct vt_seat_cursor_image_t image = vt_seat_get_cursor_image(seat);
  struct vt_surface_t          *cursor = image.surf;

  if (cursor && cursor->mapped) {

    int32_t cursor_x = seat->pointer_x - image.hotspot_x;
    int32_t cursor_y = seat->pointer_y - image.hotspot_y;

    int32_t cursor_right = cursor_x + cursor->applied.width;
    int32_t cursor_bottom = cursor_y + cursor->applied.height;

    int32_t output_right = output->x + output->logical_width;
    int32_t output_bottom = output->y + output->logical_height;

    if (cursor && cursor->mapped && cursor_right > output->x &&
        cursor_x < output_right && cursor_bottom > output->y &&
        cursor_y < output_bottom) {
      struct vt_box_t src = {.width = cursor->applied.width,
                             .height = cursor->applied.height};
      struct vt_box_t box = vt_output_to_pixels(
          output, (struct vt_box_t){cursor_x - output->x, cursor_y - output->y,
                                    src.width, src.height});

      if (prepare)
        return r->impl.prepare_layer(r, cursor, cursor->current_buf_use);

      if (vt_output_damage_intersects(output, &box)) {
        if (output->scale_120 == 120)
          r->impl.draw_surface_simple(r, output, cursor, box.x, box.y);
        else
          r->impl.draw_surface(r, output, cursor, &src, &box);
      } else if (!wl_list_empty(&cursor->frame_callbacks) ||
                 !wl_list_empty(&cursor->presentation_feedbacks)) {
        vt_output_track_presented_surface(output, cursor);
      }
    }
  }
  return true;
}

static void _composite_pass(struct vt_scene_t  *scene,
                            struct vt_output_t *output, bool draw_cursor) {
  VT_PROFILE_SCOPE();
  assert(scene && scene->renderer && output);

  struct vt_renderer_t *r = scene->renderer;

  if (r->impl.set_clear_color && output->backend->comp->session_lock.active)
    r->impl.set_clear_color(r, output, 0x000000ff);
  else if (r->impl.set_clear_color)
    r->impl.set_clear_color(
        r, output,
        _scene_clear_is_fallback(scene, output) ? 0x181818ff : 0x00000000);
  r->impl.clear_color_buffer(r, output);

  _scene_render_layers(scene, output, false);

  if (output->cursor_mode != VT_CURSOR_MODE_HARDWARE) {
    if (draw_cursor)
      _scene_render_cursor(scene, output, false);
  } else {
    struct vt_surface_t *cursor = vt_seat_get_cursor_image(r->comp->seat).surf;

    if (cursor && cursor->mapped &&
        (!wl_list_empty(&cursor->frame_callbacks) ||
         !wl_list_empty(&cursor->presentation_feedbacks)))
      vt_output_track_presented_surface(output, cursor);
  }
}

static void _scene_node_get_size(struct vt_scene_node_t *node, int32_t *o_w,
                                 int32_t *o_h) {
  VT_PROFILE_SCOPE();

  if (!node || !o_w || !o_h)
    return;

  switch (node->type) {
  case VT_SCENE_NODE_SURFACE:
    *o_w = node->surf->applied.width;
    *o_h = node->surf->applied.height;
    return;
  case VT_SCENE_NODE_RECT:
  case VT_SCENE_NODE_INVISIBLE_GEOMETRY:
  case VT_SCENE_NODE_ROOT:
    *o_w = node->rect_w;
    *o_h = node->rect_h;
    return;
  case VT_SCENE_NODE_BUFFER:
    *o_w = node->use->buf->width;
    *o_h = node->use->buf->height;
    return;
  default:
    *o_w = 0;
    *o_h = 0;
    break;
  }
}

static void _scene_node_update_surface_feedback(struct vt_scene_node_t *node) {
  VT_PROFILE_SCOPE();

  if (!node)
    return;

  if (node->surf && node->surf->proto_state.linux_dmabuf_v1)
    vt_proto_linux_dmabuf_v1_update_surface_feedback(node->surf);

  for (uint32_t i = 0; i < node->child_count; i++) {
    _scene_node_update_surface_feedback(node->childs[i]);
  }
}

struct vt_scene_node_t *
_scene_node_create_rect(struct vt_compositor_t *c, float x, float y, float w,
                        float h, uint32_t color,
                        enum vt_scene_node_type_t type) {
  struct vt_scene_node_t *n = VT_ALLOC(c, sizeof(*n));

  if (!n) {
    VT_ERROR(c->log, "Failed to allocate scene node.");
    return NULL;
  }

  n->comp = c;
  n->geom_dirty = true;
  n->surf = NULL;
  n->type = type;

  n->x = x;
  n->y = y;
  n->rect_w = w;
  n->rect_h = h;
  n->color = color;

  return n;
}

struct vt_scene_node_t *vt_scene_node_create(struct vt_compositor_t *c,
                                             struct vt_surface_t    *surf) {
  struct vt_scene_node_t *n = VT_ALLOC(c, sizeof(*n));

  if (!n) {
    VT_ERROR(c->log, "Failed to allocate scene node.");
    return NULL;
  }

  n->comp = c;
  n->surf = surf;
  n->type = VT_SCENE_NODE_SURFACE;

  n->x = 0;
  n->y = 0;

  n->geom_dirty = true;

  if (surf)
    surf->scene_node = n;

  VT_TRACE(c->log, "Created scene node %p for surface %p, geom_dirty=%d",
           (void *)n, (void *)surf, n->geom_dirty);

  return n;
}

struct vt_scene_node_t *
vt_scene_node_create_buffer(struct vt_compositor_t *c,
                            struct vt_buffer_use_t *use) {
  struct vt_scene_node_t *n = VT_ALLOC(c, sizeof(*n));

  if (!n) {
    VT_ERROR(c->log, "Failed to allocate scene node.");
    return NULL;
  }

  n->comp = c;
  n->use = vt_buffer_use_ref(use);
  n->type = VT_SCENE_NODE_BUFFER;

  n->x = 0;
  n->y = 0;

  n->geom_dirty = true;

  VT_TRACE(c->log, "Created scene node %p for buffer %p geom_dirty=%d",
           (void *)n, (void *)use->buf, n->geom_dirty);

  return n;
}

bool vt_scene_node_destroy(struct vt_compositor_t *c,
                           struct vt_scene_node_t *node) {
  vt_scene_invalidate_visibility(c);

  if (node->type == VT_SCENE_NODE_BUFFER && node->use) {
    vt_buffer_use_unref(&node->use);
  }

  if (node->parent) {
    return vt_scene_node_remove_child(node->parent, node);
  }
  return true;
}

static void _scene_damage_box(struct vt_compositor_t *comp,
                              const struct vt_box_t  *box,
                              struct vt_scene_node_t *node, bool shell_only) {
  VT_PROFILE_SCOPE();

  if (!comp || !box || box->width <= 0 || box->height <= 0)
    return;
  struct vt_output_t *output;

  wl_list_for_each(output, &comp->outputs, link_global) {
    bool               cursor = comp->seat && box == &comp->seat->cursor_box;
    pixman_region32_t *shell = cursor ? NULL : vt_proto_vt_shell_damage(output);

    if (!shell && (shell_only || (output->shell_surface && !cursor)))
      continue;

    const struct vt_box_t *bounds = box;

    if (shell && node) {
      struct vt_window_t *win = _scene_window(node);

      if (win && win->visibility.projection.width)
        bounds = &win->visibility.projection;
      else if (win && (win->visibility.flags & VT_OCCLUSION_UNFILTERED)) {
        vt_proto_vt_shell_damage_whole(output);
        continue;
      }
    }

    int32_t x1 = VT_MAX((int64_t)bounds->x, output->x);
    int32_t y1 = VT_MAX((int64_t)bounds->y, output->y);
    int32_t x2 = VT_MIN((int64_t)bounds->x + bounds->width,
                        (int64_t)output->x + output->logical_width);
    int32_t y2 = VT_MIN((int64_t)bounds->y + bounds->height,
                        (int64_t)output->y + output->logical_height);

    if (x2 <= x1 || y2 <= y1)
      continue;
    struct vt_box_t local = {x1 - output->x, y1 - output->y, x2 - x1, y2 - y1};

    if (shell) {
      struct vt_box_t pixels = vt_output_damage_to_pixels(output, local);
      pixman_region32_union_rect(shell, shell, pixels.x, pixels.y, pixels.width,
                                 pixels.height);
      vt_proto_vt_shell_schedule_damage(output);
    } else {
      vt_output_damage_logical(output, local);
      vt_comp_schedule_repaint(comp, output);
    }
  }
}

void vt_scene_damage_box(struct vt_compositor_t *comp,
                         const struct vt_box_t  *box) {
  _scene_damage_box(comp, box, NULL, false);
}

void vt_scene_node_damage_region(struct vt_compositor_t  *comp,
                                 struct vt_scene_node_t  *node,
                                 const pixman_region32_t *damage) {
  VT_PROFILE_SCOPE();

  if (!node || !damage)
    return;
  const struct vt_box_t *bounds = vt_scene_node_get_global_bounds(node);
  pixman_region32_t      clipped, pixels;
  pixman_region32_init(&clipped);
  pixman_region32_init(&pixels);

  if (!pixman_region32_intersect_rect(&clipped, damage, 0, 0, bounds->width,
                                      bounds->height)) {
    vt_scene_damage_box(comp, bounds);
    goto finish;
  }

  int             count;
  pixman_box32_t *rects = pixman_region32_rectangles(&clipped, &count);

  if (!count)
    goto finish;

  bool                projected = false;
  struct vt_output_t *output;

  wl_list_for_each(output, &comp->outputs, link_global) {
    pixman_region32_t *shell = vt_proto_vt_shell_damage(output);

    if (output->shell_surface && !shell)
      continue;

    if (shell) {
      struct vt_window_t *win = _scene_window(node);

      if (win && ((win->visibility.flags & VT_OCCLUSION_UNFILTERED) ||
                  win->visibility.projection.width)) {
        if (!projected)
          _scene_damage_box(comp, bounds, node, true);

        projected = true;
        continue;
      }
    }

    int64_t x = (int64_t)bounds->x - output->x;
    int64_t y = (int64_t)bounds->y - output->y;

    if (x >= output->logical_width || x + bounds->width <= 0 ||
        y >= output->logical_height || y + bounds->height <= 0)
      continue;

    const struct vt_scene_occlusion_t *entry =
        node->type == VT_SCENE_NODE_SURFACE
            ? _scene_get_occlusion(output, node->surf)
            : NULL;

    if (entry && entry->hidden)
      continue;

    pixman_region32_clear(&pixels);
    bool ok = true;

    for (int i = 0; i < count; i++) {
      int64_t x1 = VT_MAX(0, x + rects[i].x1);
      int64_t y1 = VT_MAX(0, y + rects[i].y1);
      int64_t x2 = VT_MIN(output->logical_width, x + rects[i].x2);
      int64_t y2 = VT_MIN(output->logical_height, y + rects[i].y2);

      if (x2 <= x1 || y2 <= y1)
        continue;

      struct vt_box_t box = vt_output_damage_to_pixels(
          output, (struct vt_box_t){x1, y1, x2 - x1, y2 - y1});

      if (!pixman_region32_union_rect(&pixels, &pixels, box.x, box.y, box.width,
                                      box.height)) {
        ok = false;
        break;
      }
    }

    if (!ok || (entry &&
                !pixman_region32_subtract(&pixels, &pixels, &entry->covered))) {
      if (shell)
        vt_proto_vt_shell_damage_whole(output);
      else
        vt_output_damage_whole(output);

      continue;
    }

    if (shell && pixman_region32_not_empty(&pixels)) {
      if (!pixman_region32_union(shell, shell, &pixels))
        vt_proto_vt_shell_damage_whole(output);

      vt_proto_vt_shell_schedule_damage(output);
      continue;
    }

    if (pixman_region32_not_empty(&pixels)) {
      if (!pixman_region32_union(&output->damage, &output->damage, &pixels))
        vt_output_damage_whole(output);
      else
        vt_comp_schedule_repaint(comp, output);
    }
  }

finish:
  pixman_region32_fini(&pixels);
  pixman_region32_fini(&clipped);
}

void vt_scene_node_damage_buffer(struct vt_compositor_t  *comp,
                                 struct vt_scene_node_t  *node,
                                 const pixman_region32_t *damage) {
  VT_PROFILE_SCOPE();

  if (!node || node->type != VT_SCENE_NODE_SURFACE || !node->surf)
    return;
  struct vt_surface_t *surf = node->surf;
  struct vt_buffer_t  *buf = vt_surface_get_buffer(surf);

  if (!buf)
    return;
  uint32_t transform = surf->applied.buffer_transform;
  int32_t  scale = surf->applied.buffer_scale;
  bool     cropped =
      surf->applied.viewport.width || surf->applied.viewport.dst_width;
  double source_x = 0, source_y = 0, ratio_x = 1, ratio_y = 1;

  if (cropped) {
    double source_width, source_height;
    vt_surface_source_pixels(surf, &source_x, &source_y, &source_width,
                             &source_height);
    ratio_x = surf->applied.width / source_width;
    ratio_y = surf->applied.height / source_height;
  }

  pixman_region32_t local;
  pixman_region32_init(&local);
  int             count;
  pixman_box32_t *rects = pixman_region32_rectangles(damage, &count);

  for (int i = 0; i < count; i++) {
    struct vt_box_t box = {rects[i].x1, rects[i].y1, rects[i].x2 - rects[i].x1,
                           rects[i].y2 - rects[i].y1};
    box = vt_util_transform_box(box, transform, buf->width, buf->height);

    if (cropped) {
      /* linear sampling can reach the texels just outside a damaged edge */
      double x1 = VT_MAX(0.0, floor((box.x - source_x - 1) * ratio_x));
      double y1 = VT_MAX(0.0, floor((box.y - source_y - 1) * ratio_y));
      double x2 = VT_MIN(surf->applied.width,
                         ceil((box.x + box.width - source_x + 1) * ratio_x));
      double y2 = VT_MIN(surf->applied.height,
                         ceil((box.y + box.height - source_y + 1) * ratio_y));

      if (x2 > x1 && y2 > y1)
        pixman_region32_union_rect(&local, &local, x1, y1, x2 - x1, y2 - y1);

      continue;
    }

    int32_t x2 = (box.x + box.width + scale - 1) / scale;
    int32_t y2 = (box.y + box.height + scale - 1) / scale;
    box.x /= scale;
    box.y /= scale;
    pixman_region32_union_rect(&local, &local, box.x, box.y, x2 - box.x,
                               y2 - box.y);
  }
  vt_scene_node_damage_region(comp, node, &local);
  pixman_region32_fini(&local);
}

bool vt_scene_node_damage_whole(struct vt_compositor_t *comp,
                                struct vt_scene_node_t *node) {
  VT_PROFILE_SCOPE();

  if (!node || !comp)
    return false;

  if (node->type == VT_SCENE_NODE_SURFACE &&
      vt_surface_has_role(node->surf, VT_SURFACE_ROLE_VT_SHELL_OUTPUT))
    return true;

  if (node->type != VT_SCENE_NODE_INVISIBLE_GEOMETRY &&
      node->type != VT_SCENE_NODE_ROOT)
    _scene_damage_box(comp, vt_scene_node_get_global_bounds(node), node, false);

  if (node->type == VT_SCENE_NODE_SURFACE && comp->wm.shell) {
    struct vt_window_t *win = _scene_window(node);

    if (win && win->node == node && win->opaque_region &&
        !win->visibility.flags && !win->visibility.projection.width) {
      struct vt_output_t *output;

      wl_list_for_each(output, &comp->outputs, link_global) {
        pixman_region32_t *damage = vt_proto_vt_shell_damage(output);

        if (!damage)
          continue;

        if (!_scene_window_region(output, win, damage, true))
          vt_proto_vt_shell_damage_whole(output);

        vt_proto_vt_shell_schedule_damage(output);
      }
    }
  }

  for (uint32_t i = 0; i < node->child_count; i++)
    vt_scene_node_damage_whole(comp, node->childs[i]);
  return true;
}

struct vt_scene_node_t *vt_scene_node_create_rect(struct vt_compositor_t *c,
                                                  float x, float y, float w,
                                                  float h, uint32_t color) {
  return _scene_node_create_rect(c, x, y, w, h, color, VT_SCENE_NODE_RECT);
}

struct vt_scene_node_t *
vt_scene_node_create_rect_invisible(struct vt_compositor_t *c, float x, float y,
                                    float w, float h) {
  return _scene_node_create_rect(c, x, y, w, h, 0x0,
                                 VT_SCENE_NODE_INVISIBLE_GEOMETRY);
}

struct vt_scene_node_t *
vt_scene_node_create_container(struct vt_compositor_t *c) {
  return vt_scene_node_create_rect_invisible(c, 0, 0, 0, 0);
}

bool vt_scene_node_reparent(struct vt_compositor_t *c,
                            struct vt_scene_node_t *node,
                            struct vt_scene_node_t *new_parent) {
  VT_PROFILE_SCOPE();

  if (!c || !node) {
    VT_ERROR(c->log, "One or more parameters of vt_scene_node_reparent() are "
                     "invalid, cannot add child.");
    return false;
  }

  if (node->parent == new_parent)
    return true;

  vt_scene_node_damage_whole(c, node);

  if (node->parent) {
    vt_scene_node_remove_child(node->parent, node);
  }

  if (!vt_scene_node_add_child(c, new_parent, node))
    return false;

  vt_scene_node_damage_whole(c, node);
  _scene_node_update_surface_feedback(node);
  vt_scene_node_schedule_surface_outputs(node);

  return true;
}

bool vt_scene_node_add_child(struct vt_compositor_t *c,
                             struct vt_scene_node_t *node,
                             struct vt_scene_node_t *child) {
  VT_PROFILE_SCOPE();

  if (!c || !node || !child) {
    VT_ERROR(c->log, "One or more parameters of vt_scene_node_add_child() are "
                     "invalid, cannot add child.");
    return false;
  }

  if (node->child_count >= node->_child_cap) {
    node->_child_cap =
        !node->_child_cap ? _SCENE_CHILD_CAP_INIT : node->_child_cap * 2;
    node->childs = realloc(node->childs,
                           sizeof(struct vt_scene_node_t *) * node->_child_cap);
  }

  node->childs[node->child_count++] = child;
  child->parent = node;
  vt_scene_node_mark_geometry_dirty(child);
  vt_scene_invalidate_visibility(c);

  return true;
}

bool vt_scene_node_remove_child(struct vt_scene_node_t *parent,
                                struct vt_scene_node_t *child)

{
  VT_PROFILE_SCOPE();

  if (!parent || !child)
    return false;

  for (size_t i = 0; i < parent->child_count; i++) {
    if (parent->childs[i] != child)
      continue;

    for (size_t j = i; j + 1 < parent->child_count; j++)
      parent->childs[j] = parent->childs[j + 1];

    parent->child_count--;

    if (parent->child_count == 0) {
      free(parent->childs);
      parent->_child_cap = 0;
      parent->childs = NULL;
    }

    if (child->parent == parent) {
      child->parent = NULL;
      vt_scene_node_mark_geometry_dirty(child);
    }

    vt_scene_invalidate_visibility(parent->comp);
    return true;
  }

  return false;
}

void vt_scene_node_raise_to_top(struct vt_scene_node_t *node) {
  VT_PROFILE_SCOPE();

  if (!node || !node->parent)
    return;

  struct vt_scene_node_t *parent = node->parent;

  for (uint32_t i = 0; i + 1 < parent->child_count; i++) {
    if (parent->childs[i] != node)
      continue;

    /* move the scene node to the top of the parent's subtree tree */
    memmove(&parent->childs[i], &parent->childs[i + 1],
            (parent->child_count - i - 1) * sizeof(*parent->childs));
    parent->childs[parent->child_count - 1] = node;

    vt_scene_invalidate_visibility(node->comp);
    /* damage the whole scene node that just moved to the top */
    vt_scene_node_damage_whole(node->comp, node);

    /* fullscreen can cover siblings beyond the client buffer's bounds */
    const struct vt_xdg_window_geom_t *area = _scene_node_fullscreen_area(node);

    if (area) {
      struct vt_output_t *output;

      wl_list_for_each(output, &node->comp->outputs, link_global) {
        if (area->x == output->x && area->y == output->y &&
            output->background.use_fallback)
          vt_output_damage_whole(output);
      }
    }
    return;
  }
}

struct vt_scene_t *vt_scene_create(struct vt_renderer_t   *renderer,
                                   struct vt_scene_node_t *root) {
  assert(renderer && renderer->comp && root);

  struct vt_scene_t *scene = VT_ALLOC(renderer->comp, sizeof(*scene));

  if (!scene)
    return NULL;

  scene->renderer = renderer;
  scene->root = root;

  return scene;
}

bool vt_scene_render(struct vt_scene_t *scene, struct vt_output_t *output) {
  VT_PROFILE_SCOPE();
  assert(scene && scene->renderer && output);
  scene->n_layers = 0;
  output->frame_rendered = false;

  if (!_scene_load_output_layers(scene, output))
    return false;

  bool reused = output->backend->impl.reuse_output_layers &&
                output->backend->impl.reuse_output_layers(
                    output->backend, output, scene->layers, scene->n_layers);

  if (!reused && output->backend->impl.test_output_layers)
    output->backend->impl.test_output_layers(output->backend, output,
                                             scene->layers, scene->n_layers);

  struct vt_renderer_t *r = scene->renderer;
  bool                  need_compositing = false;
  bool                  has_scanout = false;

  for (size_t i = 0; i < scene->n_layers; i++) {
    if (scene->layers[i].accepted)
      has_scanout = true;
    else
      need_compositing = true;
  }

  if (!need_compositing && scene->n_layers == 0)
    need_compositing = true;

  if (need_compositing) {
    struct vt_compositor_t *comp = output->backend->comp;

    if (comp->session_lock.active &&
        output->lock_presented_epoch != comp->session_lock.epoch)
      pixman_region32_union_rect(&output->damage, &output->damage, 0, 0,
                                 output->width, output->height);

    if (has_scanout || output->had_scanout_layers) {
      /* when switching from hardware scanout to composition, the layers that
       * were on hardware planes are gone from the composition buffer. we need
       * to damage the whole output and rebuild them. */
      pixman_region32_union_rect(&output->damage, &output->damage, 0, 0,
                                 output->width, output->height);
    }

    pixman_region32_intersect_rect(&output->damage, &output->damage, 0, 0,
                                   output->width, output->height);
    int                   count;
    const pixman_box32_t *rects =
        pixman_region32_rectangles(&output->damage, &count);

    /* collapse damage into one rect if the disjoint rectangles exceed
     * VT_OUTPUT_MAX_DAMAGE_RECTS */
    if (count > VT_OUTPUT_MAX_DAMAGE_RECTS) {
      rects = pixman_region32_extents(&output->damage);
      count = 1;
    }

    struct rn_damage_rect_t regions[VT_OUTPUT_MAX_DAMAGE_RECTS];

    for (int i = 0; i < count; i++) {
      regions[i] = (struct rn_damage_rect_t){rects[i].x1, rects[i].y1,
                                             rects[i].x2 - rects[i].x1,
                                             rects[i].y2 - rects[i].y1};
    }

    const struct rn_damage_t damage = {.rects = regions, .count = count};
    /* OpenGL imports require an idle renderer. The repair region is only
     * known after begin_frame, when Runara has checked the buffer age. */
    bool draw_cursor = true;

    if (r->impl.prepare_layer) {
      _scene_render_layers(scene, output, true);

      if (output->cursor_mode != VT_CURSOR_MODE_HARDWARE)
        draw_cursor = _scene_render_cursor(scene, output, true);
    }

    /* the backend still handles a prepared frame if rendering fails */
    if (!r->impl.begin_frame(r, output, &damage))
      return true;

    _composite_pass(scene, output, draw_cursor);

    if (!r->impl.end_frame(r, output))
      return true;
  }

  output->had_scanout_layers = has_scanout;

  pixman_region32_clear(&output->damage);
  output->needs_repaint = false;
  return true;
}

static bool _surface_accepts_input(struct vt_surface_t *surf, double sx,
                                   double sy) {
  VT_PROFILE_SCOPE();

  if (!surf || !isfinite(sx) || !isfinite(sy) || sx < INT32_MIN ||
      sx > INT32_MAX || sy < INT32_MIN || sy > INT32_MAX ||
      !vt_surface_get_buffer(surf))
    return false;

  if (surf->applied.input_region_infinite) {
    return sx >= 0 && sy >= 0 && sx < surf->applied.width &&
           sy < surf->applied.height;
  }

  return pixman_region32_contains_point(&surf->applied.input_region,
                                        (int32_t)sx, (int32_t)sy, NULL);
}

static struct vt_surface_t *
_scene_pick_surface(struct vt_scene_node_t *node, double parent_x,
                    double parent_y, double px, double py,
                    struct vt_scene_node_t *excluded) {
  VT_PROFILE_SCOPE();

  if (!node || node == excluded || node->hidden)
    return NULL;

  double x = parent_x + node->x;
  double y = parent_y + node->y;

  for (int i = (int)node->child_count - 1; i >= 0; i--) {
    struct vt_scene_node_t *child = node->childs[i];

    if (!child ||
        (child->type == VT_SCENE_NODE_SURFACE && child->surf &&
         vt_surface_has_role(child->surf, VT_SURFACE_ROLE_SUBSURFACE)))
      continue;

    if (child->type == VT_SCENE_NODE_SURFACE && child->surf &&
        (vt_surface_has_role(child->surf, VT_SURFACE_ROLE_CURSOR) ||
         vt_surface_has_role(child->surf, VT_SURFACE_ROLE_DRAG_ICON) ||
         vt_surface_has_role(child->surf, VT_SURFACE_ROLE_VT_SHELL_OUTPUT))) {
      continue;
    }

    struct vt_surface_t *surf =
        _scene_pick_surface(child, x, y, px, py, excluded);

    if (surf)
      return surf;
  }

  struct vt_subsurface_t *sub;

  if (node->type == VT_SCENE_NODE_SURFACE && node->surf) {
    wl_list_for_each_reverse(sub, &node->surf->subsurface.stacking,
                             stacking_link) {
      if (sub->below_parent)
        continue;
      struct vt_surface_t *picked =
          _scene_pick_surface(sub->scene_node, x, y, px, py, excluded);

      if (picked)
        return picked;
    }
  }

  if (node->type != VT_SCENE_NODE_SURFACE || !node->surf)
    return NULL;

  struct vt_surface_t *surf = node->surf;

  if (!vt_surface_effectively_mapped(surf))
    goto below;

  if (!vt_surface_get_buffer(surf))
    goto below;

  double w = (double)surf->applied.width;
  double h = (double)surf->applied.height;

  if (px < x || py < y || px >= x + w || py >= y + h)
    goto below;

  if (!_surface_accepts_input(surf, px - x, py - y))
    goto below;

  return surf;

below:
  wl_list_for_each_reverse(sub, &surf->subsurface.stacking, stacking_link) {
    if (!sub->below_parent)
      continue;
    struct vt_surface_t *picked =
        _scene_pick_surface(sub->scene_node, x, y, px, py, excluded);

    if (picked)
      return picked;
  }
  return NULL;
}

struct vt_surface_t *vt_scene_surface_at(struct vt_scene_t *scene, double x,
                                         double y) {
  return vt_scene_surface_at_except(scene, x, y, NULL);
}

struct vt_surface_t *
vt_scene_surface_at_except(struct vt_scene_t *scene, double x, double y,
                           struct vt_scene_node_t *excluded) {
  VT_PROFILE_SCOPE();

  if (!scene || !scene->root || !isfinite(x) || !isfinite(y))
    return NULL;

  struct vt_compositor_t *comp = scene->root->comp;

  if (comp->session_lock.active) {
    struct vt_output_t *output;

    wl_list_for_each(output, &comp->outputs, link_global) {
      if (x < output->x || y < output->y ||
          x >= (double)output->x + output->logical_width ||
          y >= (double)output->y + output->logical_height)
        continue;

      struct vt_surface_t *surf = vt_proto_session_lock_output_surface(output);
      return surf ? _scene_pick_surface(surf->scene_node, 0, 0, x, y, excluded)
                  : NULL;
    }

    return NULL;
  }

  struct vt_output_t *output;

  wl_list_for_each(output, &comp->outputs, link_global) {
    if (output->shell_surface && x >= output->x && y >= output->y &&
        x < (double)output->x + output->logical_width &&
        y < (double)output->y + output->logical_height &&
        _surface_accepts_input(output->shell_surface, x - output->x,
                               y - output->y))
      return output->shell_surface;
  }

  return _scene_pick_surface(scene->root, 0, 0, x, y, excluded);
}

void vt_scene_node_set_position(struct vt_scene_node_t *node, int32_t x,
                                int32_t y) {
  VT_PROFILE_SCOPE();

  if (!node)
    return;

  if (node->x == x && node->y == y)
    return;

  vt_scene_node_damage_whole(node->comp, node);
  node->x = x;
  node->y = y;

  vt_scene_node_mark_geometry_dirty(node);
  vt_scene_invalidate_visibility(node->comp);
  vt_scene_node_damage_whole(node->comp, node);
  _scene_node_update_surface_feedback(node);
  vt_scene_node_schedule_surface_outputs(node);

  if (node->type == VT_SCENE_NODE_SURFACE) {
    vt_proto_xdg_surface_position_changed(node->surf);
    vt_seat_pointer_geometry_changed(node->comp->seat);
  }
}

void vt_scene_node_schedule_surface_outputs(struct vt_scene_node_t *node) {
  if (!node)
    return;

  if (node->type == VT_SCENE_NODE_SURFACE) {
    vt_proto_surface_outputs_schedule(node->surf);

    if (node->surf && node->surf->pointer_constraint && node->comp->seat)
      vt_proto_pointer_constraints_update(node->comp->seat);
  }

  for (uint32_t i = 0; i < node->child_count; i++) {
    vt_scene_node_schedule_surface_outputs(node->childs[i]);
  }
}

void vt_scene_node_mark_geometry_dirty(struct vt_scene_node_t *node) {
  VT_PROFILE_SCOPE();

  if (!node)
    return;

  node->geom_dirty = true;

  for (uint32_t i = 0; i < node->child_count; i++) {
    vt_scene_node_mark_geometry_dirty(node->childs[i]);
  }
}

void vt_scene_node_update_global_bounds(struct vt_scene_node_t *node) {
  VT_PROFILE_SCOPE();

  if (!node || !node->geom_dirty)
    return;

  float global_x = node->x;
  float global_y = node->y;

  if (node->parent) {
    vt_scene_node_update_global_bounds(node->parent);

    global_x += node->parent->cached_bounds.x;
    global_y += node->parent->cached_bounds.y;
  }

  node->cached_bounds.x = global_x;
  node->cached_bounds.y = global_y;
  _scene_node_get_size(node, &node->cached_bounds.width,
                       &node->cached_bounds.height);

  node->geom_dirty = false;
}

struct vt_box_t *vt_scene_node_get_global_bounds(struct vt_scene_node_t *node) {
  VT_PROFILE_SCOPE();

  if (!node)
    return NULL;

  vt_scene_node_update_global_bounds(node);

  return &node->cached_bounds;
}

struct vt_output_t *vt_scene_node_primary_output(struct vt_compositor_t *comp,
                                                 struct vt_scene_node_t *node) {
  VT_PROFILE_SCOPE();

  if (!node) {
    VT_PARAM_CHECK_FAIL(comp);
    VT_ERROR(comp->log, "Cannot pick primary output for NULL node");
    return NULL;
  }

  const struct vt_box_t *rect = vt_scene_node_get_global_bounds(node);

  if (rect->width <= 0 || rect->height <= 0)
    return NULL;

  struct vt_output_t *best = NULL;
  uint64_t            best_area = 0;

  struct vt_output_t *output;

  wl_list_for_each(output, &comp->outputs, link_global) {

    int32_t x1 = VT_MAX(rect->x, output->x);
    int32_t y1 = VT_MAX(rect->y, output->y);

    // signed math: rects may start left/above an output
    int32_t x2 =
        VT_MIN(rect->x + rect->width, output->x + output->logical_width);

    int32_t y2 =
        VT_MIN(rect->y + rect->height, output->y + output->logical_height);

    if (x2 <= x1 || y2 <= y1)
      continue;

    uint64_t area = (uint64_t)(x2 - x1) * (uint64_t)(y2 - y1);

    if (area > best_area) {
      best_area = area;
      best = output;
    }
  }

  return best;
}

void vt_scene_invalidate_visibility(struct vt_compositor_t *comp) {
  /* we cover both old and new subtree visibility, including unmapped children.
   */
  struct vt_output_t *output;

  wl_list_for_each(output, &comp->outputs, link_global)
      output->scene_cache_valid = false;

  vt_proto_idle_notify_visibility_changed(comp->seat);
}

void vt_scene_output_finish_cache(struct vt_output_t *output) {
  for (size_t i = 0; i < output->scene_occlusion_count; i++)
    pixman_region32_fini(&output->scene_occlusion[i].covered);

  free(output->scene_occlusion);
  output->scene_occlusion = NULL;
  output->scene_occlusion_count = 0;
  output->scene_occlusion_capacity = 0;
  free(output->scene_layers);
  output->scene_layers = NULL;
  output->scene_layer_count = 0;
  output->scene_layer_capacity = 0;
  output->scene_cache_valid = false;
}

bool vt_scene_surface_intersects_damage(struct vt_surface_t *surf,
                                        struct vt_output_t  *output,
                                        pixman_region32_t   *damage) {
  const struct vt_scene_occlusion_t *entry = _scene_get_occlusion(output, surf);

  if (entry && entry->hidden)
    return false;

  for (size_t i = 0; i < output->scene_layer_count; i++) {
    struct vt_output_layer_state_t *layer = &output->scene_layers[i];

    if (layer->surface != surf)
      continue;

    const struct vt_box_t *box = &layer->dst;
    pixman_region32_t      visible;
    pixman_region32_init(&visible);
    bool ok = pixman_region32_intersect_rect(&visible, damage, box->x, box->y,
                                             box->width, box->height);

    if (ok && entry)
      ok = pixman_region32_subtract(&visible, &visible, &entry->covered);

    bool intersects = !ok || pixman_region32_not_empty(&visible);
    pixman_region32_fini(&visible);
    return intersects;
  }

  return !output->scene_cache_valid;
}

bool vt_scene_surface_occluded_on_output(struct vt_surface_t *surf,
                                         struct vt_output_t  *output) {
  const struct vt_scene_occlusion_t *entry = _scene_get_occlusion(output, surf);
  return entry && entry->hidden;
}

bool vt_scene_frame_surface_visible(struct vt_scene_t   *scene,
                                    struct vt_surface_t *surf) {
  pixman_region32_t covered, opaque;
  pixman_region32_init(&covered);
  pixman_region32_init(&opaque);

  bool visible = false;

  for (size_t i = scene->n_layers; i > 0; i--) {
    struct vt_output_layer_state_t *layer = &scene->layers[i - 1];
    struct vt_surface_t            *above = layer->surface;

    if (!above)
      continue;

    const struct vt_box_t *dst = &layer->dst;
    pixman_box32_t         rect = {dst->x, dst->y, dst->x + dst->width,
                                   dst->y + dst->height};

    if (above == surf) {
      visible = surf->applied.alpha_factor != 0 &&
                pixman_region32_contains_rectangle(&covered, &rect) !=
                    PIXMAN_REGION_IN;
      break;
    }

    if (!_scene_add_opaque_coverage(layer, &covered, &opaque)) {
      visible = surf->applied.alpha_factor != 0;
      break;
    }
  }

  pixman_region32_fini(&opaque);
  pixman_region32_fini(&covered);
  return visible;
}

bool vt_scene_surface_visible(struct vt_surface_t *surf) {
  if (!surf->scene_node || !vt_surface_effectively_mapped(surf))
    return false;

  struct vt_compositor_t *comp = surf->comp;
  struct vt_box_t   bounds = *vt_scene_node_get_global_bounds(surf->scene_node);
  struct vt_scene_t scene = {.root = comp->scene->root,
                             .renderer = comp->renderer};

  bool                visible = false;
  struct vt_output_t *output;

  wl_list_for_each(output, &comp->outputs, link_global) {
    if (!vt_util_box_intersects_output(&bounds, output))
      continue;

    _scene_accumulate_layers(&scene, output);

    if (vt_scene_frame_surface_visible(&scene, surf)) {
      visible = true;
      break;
    }
  }

  free(scene.layers);

  return visible;
}

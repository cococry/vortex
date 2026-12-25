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

#pragma once

#include "core_types.h"
#include "output.h"
#include "util.h"

struct vt_renderer_t;
struct vt_output_t;

enum vt_scene_node_type_t {
  VT_SCENE_NODE_ROOT = 0,
  VT_SCENE_NODE_SURFACE,
  VT_SCENE_NODE_RECT,
  VT_SCENE_NODE_BUFFER,
  VT_SCENE_NODE_INVISIBLE_GEOMETRY
};

struct vt_scene_node_t {
  struct vt_compositor_t  *comp;
  struct vt_scene_node_t  *parent;
  struct vt_scene_node_t **childs;
  uint32_t                 child_count;
  uint32_t                 _child_cap;

  uint32_t color;

  /* position relative to parent */
  int32_t  x, y;
  uint32_t rect_w, rect_h;

  /* resolved global bounds */
  struct vt_box_t cached_bounds;

  bool geom_dirty, hidden;

  union {
    struct vt_surface_t    *surf;
    struct vt_buffer_use_t *use;
  };

  enum vt_scene_node_type_t type;
};

struct vt_scene_t {
  struct vt_output_layer_state_t *layers;
  size_t                          n_layers;
  size_t                          layers_cap;
  bool                            layers_failed;

  struct vt_scene_node_t *root;
  struct vt_renderer_t   *renderer;
};

struct vt_scene_node_t *vt_scene_node_create(struct vt_compositor_t *c,
                                             struct vt_surface_t    *surf);

struct vt_scene_node_t *
vt_scene_node_create_buffer(struct vt_compositor_t *c,
                            struct vt_buffer_use_t *use);

bool vt_scene_node_destroy(struct vt_compositor_t *c,
                           struct vt_scene_node_t *node);

bool vt_scene_node_damage_whole(struct vt_compositor_t *comp,
                                struct vt_scene_node_t *node);

void vt_scene_damage_box(struct vt_compositor_t *comp,
                         const struct vt_box_t  *box);
void vt_scene_node_damage_region(struct vt_compositor_t  *comp,
                                 struct vt_scene_node_t  *node,
                                 const pixman_region32_t *damage);
void vt_scene_node_damage_buffer(struct vt_compositor_t  *comp,
                                 struct vt_scene_node_t  *node,
                                 const pixman_region32_t *damage);

struct vt_scene_node_t *vt_scene_node_create_rect(struct vt_compositor_t *c,
                                                  float x, float y, float w,
                                                  float h, uint32_t color);

struct vt_scene_node_t *
vt_scene_node_create_rect_invisible(struct vt_compositor_t *c, float x, float y,
                                    float w, float h);
struct vt_scene_node_t *
vt_scene_node_create_container(struct vt_compositor_t *c);

bool vt_scene_node_reparent(struct vt_compositor_t *c,
                            struct vt_scene_node_t *node,
                            struct vt_scene_node_t *new_parent);

bool vt_scene_node_add_child(struct vt_compositor_t *c,
                             struct vt_scene_node_t *node,
                             struct vt_scene_node_t *child);

bool vt_scene_node_remove_child(struct vt_scene_node_t *parent,
                                struct vt_scene_node_t *child);

void vt_scene_node_raise_to_top(struct vt_scene_node_t *node);

struct vt_scene_t *vt_scene_create(struct vt_renderer_t   *renderer,
                                   struct vt_scene_node_t *root);

/* Returns whether the layer list was prepared for the backend. */
bool vt_scene_render(struct vt_scene_t *scene, struct vt_output_t *output);

struct vt_surface_t *vt_scene_surface_at(struct vt_scene_t *scene, double x,
                                         double y);

struct vt_surface_t *vt_scene_surface_at_except(struct vt_scene_t *scene, double x,
                                                double y, struct vt_scene_node_t *excluded);

void vt_scene_node_set_position(struct vt_scene_node_t *node, int32_t x,
                                int32_t y);

void vt_scene_node_schedule_surface_outputs(struct vt_scene_node_t *node);

void vt_scene_node_mark_geometry_dirty(struct vt_scene_node_t *node);

void vt_scene_node_update_global_bounds(struct vt_scene_node_t *node);

struct vt_box_t *vt_scene_node_get_global_bounds(struct vt_scene_node_t *node);

/* Returns the output with the greatest overlap, or NULL if there is none. */
struct vt_output_t *vt_scene_node_primary_output(struct vt_compositor_t *comp,
                                                 struct vt_scene_node_t *node);

void vt_scene_invalidate_visibility(struct vt_compositor_t *comp);
void vt_scene_output_finish_cache(struct vt_output_t *output);
bool vt_scene_surface_intersects_damage(struct vt_surface_t *surf,
                                        struct vt_output_t *output,
                                        pixman_region32_t *damage);
bool vt_scene_surface_occluded_on_output(struct vt_surface_t *surf,
                                         struct vt_output_t *output);

bool vt_scene_surface_visible(struct vt_surface_t *surf);

bool vt_scene_frame_surface_visible(struct vt_scene_t *scene,
                                    struct vt_surface_t *surf);

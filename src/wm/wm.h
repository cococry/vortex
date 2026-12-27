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

#include "core/util.h"
#include <pixman.h>
#include <stdbool.h>
#include <stdint.h>
#include <wayland-server-core.h>

struct vt_compositor_t;
struct vt_scene_node_t;
struct vt_seat_t;
struct vt_xdg_toplevel_t;
struct vt_surface_t;

enum vt_window_resize_edge_t {
  VT_WINDOW_RESIZE_TOP = 1 << 0,
  VT_WINDOW_RESIZE_BOTTOM = 1 << 1,
  VT_WINDOW_RESIZE_LEFT = 1 << 2,
  VT_WINDOW_RESIZE_RIGHT = 1 << 3,
};

/* Geometry carried by each configure and its corresponding commit. */
struct vt_window_resize_t {
  uint64_t generation;
  uint32_t revision, edges;
  int32_t  width, height;
  int64_t  anchor_x, anchor_y;
  bool     resizing;
};

enum vt_occlusion_t {
  VT_OCCLUSION_NO_COVERAGE = 1 << 0,
  VT_OCCLUSION_UNFILTERED = 1 << 1,
};

struct vt_window_visibility_t {
  uint32_t        flags;
  struct vt_box_t projection;
};

struct vt_window_t {
  struct vt_window_visibility_t visibility;
  pixman_region32_t            *opaque_region;
  /* root of the window's scene subtree */
  struct vt_scene_node_t *node;

  /* link at vt_window_manager_t->windows */
  struct wl_list link;
  struct wl_list observers;

  struct vt_window_manager_t *wm;
  uint64_t                    geometry_generation;
  struct vt_shell_window_t   *shell;
  int32_t                     queued_width, queued_height;
};

struct vt_window_interaction_t {
  struct vt_window_t       *window;
  struct vt_box_t           start;
  double                    pointer_x, pointer_y;
  uint32_t                  button;
  struct vt_window_resize_t resize;
  int32_t                   sent_width, sent_height;
  uint32_t                  applied_resize_revision;
  uint32_t                  last_resize_msec, resize_interval_msec;
  bool                      resize_scheduled;
};

struct vt_window_manager_t {
  /* list of struct vt_window_t */
  struct wl_list       windows, window_lists, streams;
  struct vt_shell_t   *shell;
  struct vt_window_t  *focused_window;
  struct vt_surface_t *keyboard_focus;

  /* compositor reference */
  struct vt_compositor_t *comp;

  struct wl_listener pointer_button;
  struct wl_listener pointer_position;

  struct vt_window_interaction_t interaction;
  struct wl_event_source        *resize_timer;
};

/* initializes the window manager */
void vt_window_manager_init(struct vt_window_manager_t *wm,
                            struct vt_compositor_t     *comp);

void vt_window_manager_finish(struct vt_window_manager_t *wm);

/* create a window with a given scene node as its scene subtree*/
struct vt_window_t *
vt_window_manager_create_window(struct vt_window_manager_t *wm,
                                struct vt_scene_node_t     *node);

/* destroys a window and unlinks it from the window manager's list of windows */
void vt_window_manager_destroy_window(struct vt_window_t *win);

/* Focus a mapped window, or pass NULL to clear keyboard focus. */
bool vt_window_manager_focus_window(struct vt_window_manager_t *wm,
                                    struct vt_window_t         *win);

/* Request that a client close its window. */
bool vt_window_manager_close_window(struct vt_window_manager_t *wm,
                                    struct vt_window_t         *win);

void vt_window_manager_surface_unavailable(struct vt_window_manager_t *wm,
                                           struct vt_surface_t        *surf);

void vt_window_manager_focus_grabbed_popup(struct vt_window_manager_t *wm,
                                           struct vt_surface_t        *surf);

struct vt_window_t *
vt_window_manager_pointer_window(struct vt_window_manager_t *wm);

void vt_window_manager_repick_pointer(struct vt_window_manager_t *wm);

/* raises a window */
void vt_window_manager_raise_window(struct vt_window_manager_t *wm,
                                    struct vt_window_t         *win);

struct vt_box_t vt_window_manager_get_geometry(struct vt_xdg_toplevel_t *top);

void vt_window_manager_position_window(struct vt_window_t *win, int64_t x,
                                       int64_t y);

void vt_window_manager_set_size(struct vt_xdg_toplevel_t *top, int32_t width,
                                int32_t height);

void vt_window_manager_begin_interaction(struct vt_window_manager_t *wm,
                                         struct vt_xdg_toplevel_t   *top,
                                         struct vt_seat_t           *seat,
                                         uint32_t serial, uint32_t edges);

bool vt_window_manager_apply_resize(struct vt_window_t              *win,
                                    const struct vt_window_resize_t *resize,
                                    const struct vt_box_t           *geometry);

void vt_window_manager_cancel_window_interaction(struct vt_window_t *win);

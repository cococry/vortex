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

#include <stdbool.h>
#include <wayland-server-core.h>

struct vt_compositor_t;
struct vt_scene_node_t;
struct vt_surface_t;

struct vt_window_t {
  /* root of the window's scene subtree */
  struct vt_scene_node_t *node;

  /* link at vt_window_manager_t->windows */
  struct wl_list link;
  struct wl_list focus_link;

  struct vt_window_manager_t *wm;
};

struct vt_window_manager_t {
  /* list of struct vt_window_t */
  struct wl_list       windows;
  struct wl_list       focus_history;
  struct vt_window_t  *focused_window;
  struct vt_surface_t *keyboard_focus;

  /* compositor reference */
  struct vt_compositor_t *comp;

  struct wl_listener pointer_button;
  struct wl_listener pointer_position;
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

void vt_window_manager_surface_mapped(struct vt_window_manager_t *wm,
                                      struct vt_surface_t        *surf);
void vt_window_manager_surface_unavailable(struct vt_window_manager_t *wm,
                                           struct vt_surface_t        *surf);
void vt_window_manager_focus_grabbed_popup(struct vt_window_manager_t *wm,
                                           struct vt_surface_t        *surf);
void vt_window_manager_repick_pointer(struct vt_window_manager_t *wm);

/* raises a window */
void vt_window_manager_raise_window(struct vt_window_manager_t *wm,
                                    struct vt_window_t         *win);

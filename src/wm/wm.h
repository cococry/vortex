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

#include <wayland-server-core.h>

struct vt_compositor_t;
struct vt_scene_node_t;

struct vt_window_t {
  /* root of the window's scene subtree */
  struct vt_scene_node_t *node;

  /* link at vt_window_manager_t->windows */
  struct wl_list link;

  struct vt_window_manager_t* wm;
};

struct vt_window_manager_t {
  /* list of struct vt_window_t */
  struct wl_list windows;

  /* compositor reference */
  struct vt_compositor_t *comp;

  struct wl_listener pointer_button;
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

/* raises a window */  
void vt_window_manager_raise_window(struct vt_window_manager_t *wm,
                                    struct vt_window_t         *win);

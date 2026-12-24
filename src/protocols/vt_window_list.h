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

struct vt_box_t;
struct vt_compositor_t;
struct vt_window_manager_t;
struct vt_window_t;
struct vt_xdg_toplevel_t;

bool vt_proto_vt_window_list_init(struct vt_compositor_t *comp);
void vt_proto_vt_window_list_map(struct vt_xdg_toplevel_t *top, bool mapped);
void vt_proto_vt_window_list_close(struct vt_window_t *win);
void vt_proto_vt_window_list_metadata(struct vt_xdg_toplevel_t *top);
void vt_proto_vt_window_list_geometry(struct vt_window_t    *win,
                                      const struct vt_box_t *box);
void vt_proto_vt_window_list_state(struct vt_xdg_toplevel_t *top);
void vt_proto_vt_window_list_focus(struct vt_window_manager_t *wm);

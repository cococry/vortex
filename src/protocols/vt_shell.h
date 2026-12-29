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

#include <pixman.h>
#include <stdbool.h>
#include <stdint.h>

struct vt_compositor_t;
struct vt_window_manager_t;
struct vt_output_t;
void vt_proto_vt_shell_motion(struct vt_window_manager_t *wm, uint32_t time,
                              bool moved);
void vt_proto_vt_shell_output_changed(struct vt_output_t *output, bool removed);
void vt_proto_vt_shell_frame(struct vt_output_t *output, uint32_t time);
pixman_region32_t *vt_proto_vt_shell_damage(struct vt_output_t *output);
bool               vt_proto_vt_shell_defer_cursor(struct vt_output_t *output);
void vt_proto_vt_shell_schedule_damage(struct vt_output_t *output);
void vt_proto_vt_shell_damage_whole(struct vt_output_t *output);
struct vt_seat_pointer_button_event_t;
struct vt_window_t;
struct vt_xdg_toplevel_t;
struct wl_client;
struct wl_resource;

bool vt_proto_vt_shell_init(struct vt_compositor_t *comp);
bool vt_proto_vt_shell_owns_client(struct vt_window_manager_t *wm,
                                   struct wl_client           *client);

void vt_proto_vt_shell_map(struct vt_xdg_toplevel_t *top, bool mapped);
void vt_proto_vt_shell_state(struct vt_xdg_toplevel_t *top);
void vt_proto_vt_shell_metadata(struct vt_xdg_toplevel_t *top);
void vt_proto_vt_shell_geometry(struct vt_xdg_toplevel_t *top);
void vt_proto_vt_shell_focus(struct vt_window_manager_t *wm);
void vt_proto_vt_shell_pointer(struct vt_window_manager_t *wm,
                               struct vt_window_t         *win);
bool vt_proto_vt_shell_binding(struct vt_window_manager_t            *wm,
                               struct vt_seat_pointer_button_event_t *event);
bool vt_proto_vt_shell_binding_button(struct vt_window_t *win, uint32_t serial,
                                      uint32_t *button);
void vt_proto_vt_shell_cancel_bindings(struct vt_window_manager_t *wm);
void vt_proto_vt_shell_button(struct vt_window_t *win, uint32_t serial,
                              uint32_t button, bool pressed);
void vt_proto_vt_shell_interaction(struct vt_xdg_toplevel_t *top,
                                   struct wl_resource *seat, uint32_t serial,
                                   uint32_t edges);
void vt_proto_vt_shell_interaction_finished(struct vt_window_t *win);
void vt_proto_vt_shell_mode(struct vt_xdg_toplevel_t *top, uint32_t mode,
                            struct wl_resource *output);
void vt_proto_vt_shell_minimize(struct vt_xdg_toplevel_t *top);
void vt_proto_vt_shell_activate(struct vt_xdg_toplevel_t *top);

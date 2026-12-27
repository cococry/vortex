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

#include "../core/core_types.h"
#include <stdbool.h>
#include <wayland-server.h>
#include <wayland-util.h>

enum vt_xdg_surface_role_t {
  VT_XDG_SURFACE_TOPLEVEL = 0,
  VT_XDG_SURFACE_POPUP,
};

struct vt_xdg_window_geom_t {
  int32_t  x, y;
  uint32_t w, h;
};

struct vt_xdg_positioner_t;
struct vt_xdg_toplevel_drag_t;
struct vt_window_t;

struct vt_xdg_configure_state_t {
  struct vt_xdg_window_geom_t geom;
  struct vt_xdg_window_geom_t output_geom;
  struct vt_window_resize_t   resize;
  bool                        positioned, fullscreen, maximized;
};

struct vt_xdg_commit_t {
  uint64_t                        generation;
  struct vt_xdg_configure_state_t configure;
  struct vt_xdg_window_geom_t     geom;
  bool                            have_configure, have_geom, unmap;
};

struct vt_xdg_toplevel_t {
  struct wl_resource            *xdg_toplevel_res;
  struct vt_window_t            *window;
  struct wl_resource            *dialog;
  struct vt_xdg_toplevel_drag_t *drag;
  bool                           modal;

  struct {
    struct wl_resource *res;
    uint32_t            preference;
    bool                configure_pending;
    bool                configured;
  } decoration;
  char *app_id, *title;

  struct vt_xdg_toplevel_t *parent;
  struct wl_list            childs;
  struct wl_list            link;
  struct wl_list            foreign_exports, list_handles;
  uint64_t                  list_id;
  struct wl_list            foreign_parent_link;

  uint32_t                  requested_mode;
  struct vt_output_t       *requested_output;
  bool                      requested_minimize;
  bool                      activated;
  bool                      fullscreen;
  bool                      maximized;
  struct vt_window_resize_t resize;

  struct vt_output_t         *fullscreen_output;
  struct vt_output_t         *maximized_output;
  struct vt_xdg_window_geom_t restore_geom;
  bool                        have_restore_geom;
  bool                        applied_fullscreen, applied_maximized;
  struct vt_xdg_window_geom_t applied_output_geom;
  int32_t                     min_width, min_height, max_width, max_height;
  int32_t                     pending_min_width, pending_min_height;
  int32_t                     pending_max_width, pending_max_height;

  struct vt_xdg_surface_t *xdg_surf;
};

struct vt_xdg_popup_t {
  struct wl_resource *xdg_popup_res;
  struct wl_resource *parent_xdg_surface_res;

  struct vt_xdg_surface_t *xdg_surf, *parent_xdg_surf;

  struct vt_xdg_window_geom_t configured_geom;

  struct vt_xdg_window_geom_t pending_ack_geom;

  bool                mapped, reactive;
  bool                has_grab;
  struct wl_resource *grab_seat;
  uint32_t            grab_serial;

  struct vt_xdg_positioner_t *positioner;
  struct wl_list              parent_link;

  struct vt_xdg_popup_t *child_popup;
  struct vt_xdg_popup_t *parent_popup;
};

struct vt_xdg_surface_t {
  uint64_t                        generation;
  bool                            unmap_applied;
  struct wl_resource             *xdg_surf_res;
  uint32_t                        last_configure_serial;
  uint32_t                        last_acked_serial;
  struct wl_resource             *wm_base_res;
  struct wl_list                  link, configures, popups;
  struct wl_listener              surface_destroy;
  bool                            initial_configure_sent, configured;
  bool                            have_acked_configure;
  struct vt_xdg_configure_state_t acked_configure;

  struct vt_surface_t *surf;

  struct vt_xdg_toplevel_t *toplevel;
  struct vt_xdg_popup_t    *popup;

  struct vt_xdg_window_geom_t geom;
  struct vt_scene_node_t     *geom_node;

  struct vt_scene_node_t *popup_layer;
  struct vt_scene_node_t *subsurface_layer;

  bool                        have_window_geom;
  bool                        have_pending_geom;
  struct vt_xdg_window_geom_t pending_geom;

  uint32_t                ping_serial;
  struct wl_event_source *ping_timer;
};

bool vt_proto_xdg_shell_init(struct vt_compositor_t *c, uint32_t version);

bool vt_proto_xdg_toplevel_set_state_maximized(struct vt_xdg_toplevel_t *top,
                                               bool activated);

bool vt_proto_xdg_toplevel_set_state_fullscreen(struct vt_xdg_toplevel_t *top,
                                                bool activated);

bool vt_proto_xdg_toplevel_set_parent(struct vt_xdg_toplevel_t *top,
                                      struct vt_xdg_toplevel_t *parent);

bool vt_proto_xdg_toplevel_configure(struct vt_xdg_toplevel_t *top);

bool vt_proto_xdg_toplevel_configure_resize(
    struct vt_xdg_toplevel_t *top, const struct vt_window_resize_t *resize);

bool vt_proto_xdg_toplevel_set_state_activated(struct vt_xdg_toplevel_t *top,
                                               bool activated);

void vt_proto_xdg_shell_output_changed(struct vt_compositor_t *comp,
                                       struct vt_output_t     *output,
                                       bool                    removed);

void vt_proto_xdg_surface_position_changed(struct vt_surface_t *surf);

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

#include "vt_wm.h"
#include "src/core/core_types.h"
#include "src/protocols/xdg_shell.h"
#include "src/wm/wm.h"
#include "vt-wm-v1-server-protocol.h"
#include "xdg-shell-protocol.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <wayland-server.h>

/* Single-compositor process: shell/window registries live here
 * rather than on vt_compositor_t to keep the diff self-contained. */
static struct wl_list shells;
static struct wl_list windows;
static uint32_t next_window_id = 1;
static uint64_t resize_generation;

struct vt_wm_shell_t {
  struct wl_resource *res;
  char layout[64];
  int32_t gaps_px;
  int32_t master_ratio_permille;
  int32_t active_workspace;
  struct wl_list link;
};

struct vt_wm_window_entry_t {
  uint32_t id;
  struct vt_xdg_toplevel_t *top;
  int32_t pending_x, pending_y; /* recorded; scene owns placement */
  bool floating;
  int32_t workspace;
  struct wl_list link;
};

static void shell_destroy(struct wl_client *client,
                          struct wl_resource *res);
static void manager_create_shell(struct wl_client *client,
                                 struct wl_resource *res, uint32_t id);

static const struct vt_wm_manager_interface manager_impl = {
    .destroy = shell_destroy,
    .create_shell = manager_create_shell,
};

static struct vt_wm_window_entry_t *find_window(uint32_t id) {
  struct vt_wm_window_entry_t *e;
  wl_list_for_each(e, &windows, link)
    if (e->id == id)
      return e;
  return NULL;
}

static void broadcast_layout_changed(const char *layout) {
  struct vt_wm_shell_t *s;
  wl_list_for_each(s, &shells, link)
    vt_wm_shell_send_layout_changed(s->res, layout);
}

static void broadcast_workspace_changed(int32_t workspace) {
  struct vt_wm_shell_t *s;
  wl_list_for_each(s, &shells, link)
    vt_wm_shell_send_workspace_changed(s->res, workspace);
}

static void shell_unbind(struct wl_resource *res) {
  struct vt_wm_shell_t *s = wl_resource_get_user_data(res);
  if (s) {
    wl_list_remove(&s->link);
    free(s);
  }
}

static void shell_destroy(struct wl_client *client,
                          struct wl_resource *res) {
  (void)client;
  wl_resource_destroy(res);
}

static void shell_focus_window(struct wl_client *client,
                               struct wl_resource *res, uint32_t window_id) {
  (void)client;
  struct vt_wm_window_entry_t *e = find_window(window_id);
  if (!e)
    return;
  vt_proto_xdg_toplevel_set_state_activated(e->top, true);
  vt_wm_shell_send_window_focused(res, window_id);
}

static void shell_close_window(struct wl_client *client,
                               struct wl_resource *res, uint32_t window_id) {
  (void)client; (void)res;
  struct vt_wm_window_entry_t *e = find_window(window_id);
  if (e && e->top->xdg_toplevel_res)
    xdg_toplevel_send_close(e->top->xdg_toplevel_res);
}

static void shell_move_window(struct wl_client *client,
                              struct wl_resource *res, uint32_t window_id,
                              int32_t x, int32_t y) {
  (void)client; (void)res;
  struct vt_wm_window_entry_t *e = find_window(window_id);
  if (e) { /* Placement is owned by the scene graph; record intent. */
    e->pending_x = x;
    e->pending_y = y;
  }
}

static void shell_resize_window(struct wl_client *client,
                                struct wl_resource *res, uint32_t window_id,
                                int32_t w, int32_t h) {
  (void)client; (void)res;
  struct vt_wm_window_entry_t *e = find_window(window_id);
  if (!e || w <= 0 || h <= 0)
    return;
  struct vt_window_resize_t resize = {0};
  resize.generation = ++resize_generation;
  resize.width = (uint32_t)w;
  resize.height = (uint32_t)h;
  vt_proto_xdg_toplevel_configure_resize(e->top, &resize);
}

static void shell_set_layout(struct wl_client *client,
                             struct wl_resource *res, const char *layout) {
  (void)client; (void)res;
  struct vt_wm_shell_t *s = wl_resource_get_user_data(res);
  if (!s || !layout)
    return;
  strncpy(s->layout, layout, sizeof s->layout - 1);
  s->layout[sizeof s->layout - 1] = '\0';
  broadcast_layout_changed(s->layout);
}

static void shell_set_gaps(struct wl_client *client,
                           struct wl_resource *res, int32_t gaps_px) {
  (void)client;
  struct vt_wm_shell_t *s = wl_resource_get_user_data(res);
  if (s)
    s->gaps_px = gaps_px;
}

static void shell_set_master_ratio(struct wl_client *client,
                                   struct wl_resource *res,
                                   int32_t ratio_permille) {
  (void)client;
  struct vt_wm_shell_t *s = wl_resource_get_user_data(res);
  if (s && ratio_permille >= 0 && ratio_permille <= 1000)
    s->master_ratio_permille = ratio_permille;
}

static void shell_toggle_floating(struct wl_client *client,
                                  struct wl_resource *res, uint32_t window_id) {
  (void)client; (void)res;
  struct vt_wm_window_entry_t *e = find_window(window_id);
  if (e)
    e->floating = !e->floating;
}

static void shell_set_workspace(struct wl_client *client,
                                struct wl_resource *res, uint32_t window_id,
                                int32_t workspace) {
  (void)client; (void)res;
  struct vt_wm_window_entry_t *e = find_window(window_id);
  if (e)
    e->workspace = workspace;
}

static void shell_activate_workspace(struct wl_client *client,
                                     struct wl_resource *res,
                                     int32_t workspace) {
  (void)client;
  struct vt_wm_shell_t *s = wl_resource_get_user_data(res);
  if (!s)
    return;
  s->active_workspace = workspace;
  broadcast_workspace_changed(workspace);
}

static const struct vt_wm_shell_interface shell_impl = {
    .destroy = shell_destroy,
    .focus_window = shell_focus_window,
    .close_window = shell_close_window,
    .move_window = shell_move_window,
    .resize_window = shell_resize_window,
    .set_layout = shell_set_layout,
    .set_gaps = shell_set_gaps,
    .set_master_ratio = shell_set_master_ratio,
    .toggle_floating = shell_toggle_floating,
    .set_workspace = shell_set_workspace,
    .activate_workspace = shell_activate_workspace,
};

static void manager_create_shell(struct wl_client *client,
                                 struct wl_resource *res, uint32_t id) {
  (void)res;
  struct vt_wm_shell_t *s = calloc(1, sizeof *s);
  if (!s) {
    wl_client_post_no_memory(client);
    return;
  }
  strcpy(s->layout, "master-stack");
  s->gaps_px = 8;
  s->master_ratio_permille = 600;
  s->res = wl_resource_create(client, &vt_wm_shell_interface, 1, id);
  if (!s->res) {
    free(s);
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(s->res, &shell_impl, s, shell_unbind);
  wl_list_insert(&shells, &s->link);
}

static void bind_manager(struct wl_client *client, void *data,
                         uint32_t version, uint32_t id) {
  (void)data;
  struct wl_resource *res =
      wl_resource_create(client, &vt_wm_manager_interface, version, id);
  if (!res) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(res, &manager_impl, NULL, NULL);
}

bool vt_proto_vt_wm_init(struct vt_compositor_t *comp) {
  if (!comp)
    return false;
  wl_list_init(&shells);
  wl_list_init(&windows);
  return wl_global_create(comp->wl.dsp, &vt_wm_manager_interface, 1, comp,
                          bind_manager) != NULL;
}

void vt_proto_vt_wm_map(struct vt_xdg_toplevel_t *top, bool mapped) {
  if (!top)
    return;
  struct vt_wm_window_entry_t *e = NULL;
  wl_list_for_each(e, &windows, link)
    if (e->top == top)
      break;
  if (!mapped) {
    if (!e)
      return;
    struct vt_wm_shell_t *s;
    wl_list_for_each(s, &shells, link)
      vt_wm_shell_send_window_removed(s->res, e->id);
    wl_list_remove(&e->link);
    free(e);
    return;
  }
  if (e)
    return;
  e = calloc(1, sizeof *e);
  if (!e)
    return;
  e->id = next_window_id++;
  e->top = top;
  wl_list_insert(&windows, &e->link);
  struct vt_wm_shell_t *s;
  wl_list_for_each(s, &shells, link)
    vt_wm_shell_send_window_added(s->res, e->id, top->app_id ? top->app_id : "");
}

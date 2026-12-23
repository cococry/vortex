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

#define _GNU_SOURCE
#include "src/core/profiling.h"
#include <sys/mman.h>

#include "input.h"
#include "root_cursor.h"
#include "wl_seat.h"
#include "src/protocols/idle_notify.h"
#include "src/protocols/keyboard_shortcuts_inhibit.h"
#include "src/protocols/pointer_constraints.h"
#include "src/protocols/pointer_gestures.h"
#include "src/protocols/primary_selection.h"
#include "src/protocols/session_lock.h"
#include "src/protocols/surface_outputs.h"
#include "src/protocols/text_input.h"
#include "src/protocols/wl_data_device.h"

#include <float.h>
#include <math.h>
#include <string.h>
#include <unistd.h>
#include <wayland-client-core.h>
#include <wayland-server-core.h>
#include <wayland-server-protocol.h>

#include "src/core/compositor.h"
#include "src/core/content_update.h"
#include "src/core/scene.h"
#include "src/core/surface.h"
#include "src/core/util.h"

#define _SUBSYS_NAME "SEAT"

static void _seat_record_input_serial(struct vt_seat_t *seat, uint32_t serial);

static void _wl_seat_bind(struct wl_client *client, void *data,
                          uint32_t version, uint32_t id);
static int  _wl_create_keymap_fd(struct vt_keyboard_t *kbd);
static void _wl_keyboard_send_initial_state(struct vt_keyboard_t *kbd);
static bool _wl_handle_global_keybind(struct vt_seat_t *seat, uint32_t keycode,
                                      uint32_t state, uint32_t mods_mask);

static void _wl_handle_keybind_exit(struct vt_compositor_t *comp,
                                    void                   *user_data);
static void _wl_handle_keybind_term(struct vt_compositor_t *comp,
                                    void                   *user_data);

static void _wl_seat_get_pointer(struct wl_client   *client,
                                 struct wl_resource *seat_res, uint32_t id);
static void _wl_seat_get_keyboard(struct wl_client   *client,
                                  struct wl_resource *seat_res, uint32_t id);
static void _wl_seat_get_touch(struct wl_client   *client,
                               struct wl_resource *seat_res, uint32_t id);

static void _wl_seat_pointer_set_cursor(struct wl_client   *client,
                                        struct wl_resource *resource,
                                        uint32_t            serial,
                                        struct wl_resource *surface,
                                        int32_t hotspot_x, int32_t hotspot_y);

static void _wl_seat_release_kb(struct wl_client   *client,
                                struct wl_resource *resource);
static void _wl_seat_release_pointer(struct wl_client   *client,
                                     struct wl_resource *resource);

static void _wl_keyboard_handle_resource_destroy(struct wl_resource *res);
static void _wl_pointer_handle_resource_destroy(struct wl_resource *res);

static bool _surface_role_cursor_apply(struct vt_surface_t        *surf,
                                       struct vt_content_update_t *cu);

static void _surface_role_cursor_mapping_changed(struct vt_surface_t *surf,
                                                 bool                 mapped);

static void _send_pointer_enter(struct vt_pointer_t *ptr,
                                struct vt_surface_t *surf, double sx,
                                double sy);

static void _send_pointer_position(struct vt_seat_t *seat, uint32_t time,
                                   double sx, double sy, bool warp);

static void _seat_update_cursor_image(struct vt_seat_t *seat);

static void _seat_update_cursor_position(struct vt_seat_t *seat);

static bool _seat_constrain_pointer(struct vt_seat_t *seat, double *x,
                                    double *y);

static void _seat_damage_software_cursor_box(struct vt_seat_t      *seat,
                                             const struct vt_box_t *box);
static void _seat_refresh_cursor(struct vt_seat_t *seat);
static void _seat_damage_cursor_change(struct vt_seat_t *seat);

static struct vt_kb_modifier_states_t
_wl_kb_get_mod_states(struct xkb_state *state);

static void _wl_seat_release(struct wl_client   *client,
                             struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static const struct wl_seat_interface seat_impl = {
    .get_pointer = _wl_seat_get_pointer,
    .get_keyboard = _wl_seat_get_keyboard,
    .get_touch = _wl_seat_get_touch,
    .release = _wl_seat_release,
};

static const struct wl_keyboard_interface keyboard_impl = {
    .release = _wl_seat_release_kb};

static const struct wl_pointer_interface pointer_impl = {
    .release = _wl_seat_release_pointer,
    .set_cursor = _wl_seat_pointer_set_cursor,
};

static const struct vt_surface_role_impl_t surface_role_cursor_impl = {
    .type = VT_SURFACE_ROLE_CURSOR,
    .no_object = true,
    .validate_commit = NULL,
    .commit = NULL,
    .apply = _surface_role_cursor_apply,
    .mapping_changed = _surface_role_cursor_mapping_changed};

static void _seat_record_input_serial(struct vt_seat_t *seat, uint32_t serial) {
  const size_t capacity =
      sizeof(seat->input_serials) / sizeof(*seat->input_serials);
  seat->input_serials[seat->input_serial_next].value = serial;
  seat->input_serials[seat->input_serial_next].time = vt_util_get_time_msec();
  seat->input_serial_next = (seat->input_serial_next + 1) % capacity;
  if (seat->input_serial_count < capacity)
    seat->input_serial_count++;
}

static void _send_pointer_position(struct vt_seat_t *seat, uint32_t time,
                                   double sx, double sy, bool warp) {
  VT_PROFILE_SCOPE();
  struct wl_client *client = seat->ptr_focus.client;
  if (!client || !seat->ptr_focus.surf || !seat->ptr_focus.surf->res)
    return;

  wl_fixed_t x = wl_fixed_from_double(sx), y = wl_fixed_from_double(sy);
  if (warp && seat->pointer_surface_x == x && seat->pointer_surface_y == y)
    return;

  seat->pointer_surface_x = x;
  seat->pointer_surface_y = y;

  struct vt_pointer_t *ptr;
  wl_list_for_each(ptr, &seat->pointers, link) {
    if (!ptr->res || wl_resource_get_client(ptr->res) != client)
      continue;

#ifdef WL_POINTER_WARP_SINCE_VERSION
    if (warp && wl_resource_get_version(ptr->res) >= WL_POINTER_WARP_SINCE_VERSION)
      wl_pointer_send_warp(ptr->res, x, y);
    else
#endif
      wl_pointer_send_motion(ptr->res, time, x, y);

    if (wl_resource_get_version(ptr->res) >= WL_POINTER_FRAME_SINCE_VERSION)
      wl_pointer_send_frame(ptr->res);
  }
}

void _wl_seat_bind(struct wl_client *client, void *data, uint32_t version,
                   uint32_t id) {
  struct vt_seat_t *seat = data;

  struct wl_resource *resource =
      wl_resource_create(client, &wl_seat_interface, version, id);
  if (!resource) {
    wl_client_post_no_memory(client);
    return;
  }

  wl_resource_set_implementation(resource, &seat_impl, seat, NULL);

  if (version >= WL_SEAT_NAME_SINCE_VERSION)
    wl_seat_send_name(resource, seat->comp->session->name);

  uint32_t caps = WL_SEAT_CAPABILITY_KEYBOARD | WL_SEAT_CAPABILITY_POINTER;
  wl_seat_send_capabilities(resource, caps);
}

int _wl_create_keymap_fd(struct vt_keyboard_t *kbd) {
  struct xkb_keymap *keymap = kbd->seat->comp->input_backend->keymap;

  char *keymap_str =
      xkb_keymap_get_as_string(keymap, XKB_KEYMAP_FORMAT_TEXT_V1);
  size_t size = strlen(keymap_str) + 1;

  int fd = memfd_create("keymap", MFD_CLOEXEC);
  ftruncate(fd, size);
  void *ptr = mmap(NULL, size, PROT_WRITE, MAP_SHARED, fd, 0);
  memcpy(ptr, keymap_str, size);
  munmap(ptr, size);
  free(keymap_str);

  kbd->_keymap_size = size;

  return fd;
}

void _wl_keyboard_send_initial_state(struct vt_keyboard_t *kbd) {
  struct xkb_state *state = kbd->seat->comp->input_backend->kb_state;

  uint32_t depressed =
      xkb_state_serialize_mods(state, XKB_STATE_MODS_DEPRESSED);
  uint32_t latched = xkb_state_serialize_mods(state, XKB_STATE_MODS_LATCHED);
  uint32_t locked = xkb_state_serialize_mods(state, XKB_STATE_MODS_LOCKED);
  uint32_t group =
      xkb_state_serialize_layout(state, XKB_STATE_LAYOUT_EFFECTIVE);

  wl_keyboard_send_modifiers(kbd->res,
                             wl_display_next_serial(kbd->seat->comp->wl.dsp),
                             depressed, latched, locked, group);
}

bool _wl_handle_global_keybind(struct vt_seat_t *seat, uint32_t keycode,
                               uint32_t state, uint32_t mods_mask) {
  VT_PROFILE_SCOPE();
  if (state != VT_KEY_STATE_PRESSED)
    return false;
  xkb_keysym_t sym =
      xkb_state_key_get_one_sym(seat->comp->input_backend->kb_state, keycode);

  struct vt_keybind_t *keybind;
  wl_list_for_each(keybind, &seat->keybinds, link) {
    if (!keybind->callback)
      continue;
    if (keybind->sym == sym && (mods_mask & keybind->mods) == keybind->mods) {
      keybind->callback(seat->comp, keybind->user_data);
      return true;
    }
  }
  return false;
}

void _wl_handle_keybind_exit(struct vt_compositor_t *comp, void *user_data) {
  (void)user_data;
  comp->running = false;
}
void _wl_handle_keybind_term(struct vt_compositor_t *comp, void *user_data) {
  (void)user_data;
  char buf[128];
  // env scoped to the child: our own WAYLAND_DISPLAY may point at a parent
  snprintf(buf, sizeof(buf),
           "WAYLAND_DISPLAY=%s ${TERMINAL:-weston-terminal} &",
           comp->wl.socket_name);
  VT_TRACE(comp->log, "Doing: '%s'", buf);
  system(buf);
}

static void _wl_handle_keybind_close(struct vt_compositor_t *comp,
                                     void *user_data) {
  (void)user_data;
  vt_window_manager_close_window(&comp->wm, comp->wm.focused_window);
}

void _wl_seat_get_pointer(struct wl_client   *client,
                          struct wl_resource *seat_res, uint32_t id) {
  struct vt_seat_t *seat = wl_resource_get_user_data(seat_res);
  if (!seat)
    return;

  struct wl_resource *res = wl_resource_create(
      client, &wl_pointer_interface, wl_resource_get_version(seat_res), id);
  if (!res) {
    wl_client_post_no_memory(client);
    return;
  }

  struct vt_pointer_t *ptr = calloc(1, sizeof(*ptr));
  if (!ptr) {
    wl_client_post_no_memory(client);
    return;
  }
  ptr->seat = seat;
  ptr->res = res;

  wl_list_insert(&seat->pointers, &ptr->link);

  wl_resource_set_implementation(res, &pointer_impl, ptr,
                                 _wl_pointer_handle_resource_destroy);

  if (seat->ptr_focus.client == client && seat->ptr_focus.surf) {

    struct vt_surface_t *surf = seat->ptr_focus.surf;

    struct vt_box_t *bounds = vt_scene_node_get_global_bounds(surf->scene_node);

    if (bounds) {
      _send_pointer_enter(ptr, surf, seat->pointer_x - bounds->x,
                          seat->pointer_y - bounds->y);
    }
  }
}

void _wl_seat_get_touch(struct wl_client *client, struct wl_resource *seat_res,
                        uint32_t id) {
  struct vt_seat_t *seat = wl_resource_get_user_data(seat_res);
  if (!seat)
    return;

  struct wl_resource *res = wl_resource_create(
      client, &wl_touch_interface, wl_resource_get_version(seat_res), id);
  if (!res) {
    wl_client_post_no_memory(client);
    return;
  }

  wl_resource_set_implementation(res, NULL, NULL, NULL);
}

static void _wl_seat_pointer_set_cursor(struct wl_client   *client,
                                        struct wl_resource *resource,
                                        uint32_t            serial,
                                        struct wl_resource *surface,
                                        int32_t hotspot_x, int32_t hotspot_y) {
  VT_PROFILE_SCOPE();
  struct vt_pointer_t *ptr = wl_resource_get_user_data(resource);

  if (!ptr || !vt_seat_pointer_cursor_allowed(ptr, client, serial))
    return;

  struct vt_seat_t *seat = ptr->seat;

  struct vt_surface_t *surf = NULL;

  if (surface) {
    surf = wl_resource_get_user_data(surface);
    if (!surf)
      return;

    if (!vt_surface_set_role(surf, &surface_role_cursor_impl, NULL)) {
      wl_resource_post_error(resource, WL_POINTER_ERROR_ROLE,
                             "wl_surface already has another role");
      VT_ERROR(surf->comp->log, "Failed to set cursor role for surface %p",
               (void *)surf);
      return;
    }
  }

  seat->cursor.surf = surf;
  seat->cursor.owner = ptr;
  seat->cursor.hotspot_x = hotspot_x;
  seat->cursor.hotspot_y = hotspot_y;

  _seat_refresh_cursor(seat);
}

void _wl_seat_get_keyboard(struct wl_client   *client,
                           struct wl_resource *seat_res, uint32_t id) {
  struct vt_seat_t *seat = wl_resource_get_user_data(seat_res);
  if (!seat)
    return;

  struct wl_resource *res = wl_resource_create(
      client, &wl_keyboard_interface, wl_resource_get_version(seat_res), id);
  if (!res) {
    wl_client_post_no_memory(client);
    return;
  }

  struct vt_keyboard_t *kbd = calloc(1, sizeof(*kbd));
  kbd->seat = seat;
  kbd->res = res;
  wl_resource_set_implementation(res, &keyboard_impl, kbd,
                                 _wl_keyboard_handle_resource_destroy);

  wl_list_insert(&seat->keyboards, &kbd->link);

  int fd = _wl_create_keymap_fd(kbd);
  wl_keyboard_send_keymap(res, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd,
                          kbd->_keymap_size);
  close(fd);
  if (wl_resource_get_version(res) >= WL_KEYBOARD_REPEAT_INFO_SINCE_VERSION)
    wl_keyboard_send_repeat_info(res, 25, 600);

  if (seat->kb_focus.client == client && seat->kb_focus.surf) {

    struct vt_surface_t *surf = seat->kb_focus.surf;

    uint32_t serial = wl_display_next_serial(seat->comp->wl.dsp);

    struct wl_array keys;
    wl_array_init(&keys);

    _seat_record_input_serial(seat, serial);
    wl_keyboard_send_enter(kbd->res, serial, surf->res, &keys);

    wl_array_release(&keys);

    // protocol: modifiers must follow enter
    _wl_keyboard_send_initial_state(kbd);
  }
}

void _wl_seat_release_kb(struct wl_client   *client,
                         struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

void _wl_seat_release_pointer(struct wl_client   *client,
                              struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

void _wl_keyboard_handle_resource_destroy(struct wl_resource *res) {
  struct vt_keyboard_t *kbd = wl_resource_get_user_data(res);
  if (!kbd || !kbd->seat)
    return;

  // when a client destroys it's keyboard, we need to update our list to
  // reflect that
  wl_list_remove(&kbd->link);
  free(kbd);
  wl_resource_set_user_data(res, NULL);
  kbd = NULL;
}

void _wl_pointer_handle_resource_destroy(struct wl_resource *res) {
  struct vt_pointer_t *ptr = wl_resource_get_user_data(res);
  if (!ptr || !ptr->seat)
    return;

  struct vt_seat_t *seat = ptr->seat;
  if (seat->cursor.owner == ptr) {
    seat->cursor.surf = NULL;
    seat->cursor.owner = NULL;
    _seat_refresh_cursor(seat);
  }

  wl_list_remove(&ptr->link);
  free(ptr);
  wl_resource_set_user_data(res, NULL);
}

static void _surface_role_cursor_mapping_changed(struct vt_surface_t *surf,
                                                 bool                 mapped) {
  if (!surf || !surf->comp || !surf->comp->seat)
    return;

  struct vt_seat_t *seat = surf->comp->seat;
  if (seat->cursor.surf != surf || !seat->cursor.owner ||
      !seat->cursor.owner->res ||
      seat->ptr_focus.client != wl_resource_get_client(seat->cursor.owner->res))
    return;

  (void)mapped;
  _seat_refresh_cursor(seat);
}

static bool _surface_role_cursor_apply(struct vt_surface_t        *surf,
                                       struct vt_content_update_t *cu) {
  VT_PROFILE_SCOPE();
  if (!surf || !cu || !surf->comp || !surf->comp->seat)
    return false;

  struct vt_seat_t *seat = surf->comp->seat;

  if (surf != seat->cursor.surf)
    return true;

  if (cu->state.offset_set) {
    seat->cursor.hotspot_x -= cu->state.offset_x;
    seat->cursor.hotspot_y -= cu->state.offset_y;

    VT_TRACE(surf->comp->log,
             "Cursor role commit of seat cursor, offsetting pointer by [x: %i, "
             "y: %i]",
             cu->state.offset_x, cu->state.offset_y);
  }

  if (cu->viewport_changed || cu->alpha_changed || cu->state.offset_set ||
      cu->state.buffer_attached ||
      cu->state.buffer_scale_changed || cu->state.buffer_transform_changed ||
      pixman_region32_not_empty(&surf->applied.damage) ||
      !wl_list_empty(&surf->frame_callbacks))
    _seat_refresh_cursor(seat);

  return true;
}

struct vt_kb_modifier_states_t _wl_kb_get_mod_states(struct xkb_state *state) {
  VT_PROFILE_SCOPE();
  uint32_t depressed =
      xkb_state_serialize_mods(state, XKB_STATE_MODS_DEPRESSED);
  uint32_t latched = xkb_state_serialize_mods(state, XKB_STATE_MODS_LATCHED);
  uint32_t locked = xkb_state_serialize_mods(state, XKB_STATE_MODS_LOCKED);
  uint32_t group =
      xkb_state_serialize_layout(state, XKB_STATE_LAYOUT_EFFECTIVE);

  return (struct vt_kb_modifier_states_t){
      .depressed = depressed,
      .latched = latched,
      .locked = locked,
      .group = group,
  };
}

bool vt_seat_init(struct vt_seat_t *seat) {
  if (!seat || !seat->comp)
    return false;

  wl_list_init(&seat->keyboards);
  wl_list_init(&seat->pointers);
  wl_list_init(&seat->relative_pointers);
  wl_list_init(&seat->gesture_objects);
  wl_list_init(&seat->active_gestures);
  wl_list_init(&seat->keybinds);
  wl_signal_init(&seat->pointer_button);
  wl_signal_init(&seat->pointer_position);

  wl_list_init(&seat->drag_resources);
  wl_list_init(&seat->data_control_devices);
  wl_list_init(&seat->selection.offers);
  wl_list_init(&seat->primary_selection.devices);
  wl_list_init(&seat->primary_selection.offers);
  wl_list_init(&seat->idle.waiting);
  wl_list_init(&seat->idle.idled);
  wl_list_init(&seat->idle.inhibited);
  wl_list_init(&seat->text_input.objects);

  seat->serial = 1;

  /* Start on the top-leftmost connected output, not an arbitrary point in
   * the virtual desktop (which could be an empty gap). */
  struct vt_output_t *first = NULL, *output;
  wl_list_for_each(output, &seat->comp->outputs, link_global) {
    if (!output->logical_width || !output->logical_height)
      continue;
    if (!first || output->y < first->y ||
        (output->y == first->y && output->x < first->x))
      first = output;
  }
  seat->pointer_x = first ? first->x : 0;
  seat->pointer_y = first ? first->y : 0;
  seat->pointer_inside = first != NULL;

  seat->ptr_focus.surf = NULL;

  if (!vt_seat_root_cursor_init(seat))
    return false;

  /* Place the initial arrow's upper-left at the scene edge: the pointer
   * position itself refers to the hotspot, not the image's upper-left. */
  if (first) {
    seat->pointer_x += seat->cursor.root_hotspot_x < (int32_t)first->logical_width
                           ? seat->cursor.root_hotspot_x
                           : (int32_t)first->logical_width - 1;
    seat->pointer_y += seat->cursor.root_hotspot_y < (int32_t)first->logical_height
                           ? seat->cursor.root_hotspot_y
                           : (int32_t)first->logical_height - 1;
  }

  /* Outputs already exist when the seat is initialized. */
  _seat_refresh_cursor(seat);

#ifdef WL_POINTER_WARP_SINCE_VERSION
  const int seat_version = WL_POINTER_WARP_SINCE_VERSION;
#else
  const int seat_version = 9;
#endif
  seat->global = wl_global_create(seat->comp->wl.dsp, &wl_seat_interface,
                                  seat_version, seat, _wl_seat_bind);
  if (!seat->global) {
    vt_seat_root_cursor_finish(seat);
    return false;
  }

  // every input backend has its keymap (and mod masks) by now
  vt_seat_bind_global_keybinds(seat);

  return true;
}

void vt_seat_handle_key(struct vt_seat_t *seat, uint32_t keycode,
                        uint32_t state, uint32_t time) {
  VT_PROFILE_SCOPE();
  if (!seat)
    return;

  vt_proto_idle_notify_activity(seat);

  if (keycode == KEY_ESC + 8 &&
      (seat->drag.origin || seat->drag_escape_pressed)) {
    seat->drag_escape_pressed = state == VT_KEY_STATE_PRESSED;
    if (seat->drag.origin && seat->drag_escape_pressed)
      vt_proto_wl_data_device_drag_cancel(seat);

    return;
  }

  struct vt_input_backend_t *backend = seat->comp->input_backend;
  xkb_state_update_key(backend->kb_state, keycode,
                       state == VT_KEY_STATE_PRESSED ? XKB_KEY_DOWN
                                                     : XKB_KEY_UP);
  struct vt_kb_modifier_states_t mod_states =
      _wl_kb_get_mod_states(backend->kb_state);

  VT_TRACE(seat->comp->log,
           "INPUT: Got key event: keycode: %i, state: %i, mods: %08x", keycode,
           state, mod_states.depressed);

  uint32_t key = keycode - 8;
  uint32_t *consumed =
      key < KEY_CNT ? &seat->consumed_keys[key / 32] : NULL;
  uint32_t mask = 1u << (key % 32);
  if (consumed && (*consumed & mask)) {
    if (state == VT_KEY_STATE_RELEASED)
      *consumed &= ~mask;
    return;
  }

  if (keycode == KEY_ESC + 8) {
    if (seat->shortcut_toggle_pressed) {
      seat->shortcut_toggle_pressed = state == VT_KEY_STATE_PRESSED;
      return;
    }

    uint32_t mask = backend->mods.alt | backend->mods.shift;
    if (state == VT_KEY_STATE_PRESSED && backend->mods.alt && backend->mods.shift &&
        (mod_states.depressed & mask) == mask &&
        vt_proto_keyboard_shortcuts_inhibit_toggle(seat)) {
      seat->shortcut_toggle_pressed = true;
      return;
    }
  }

  if (!seat->comp->session_lock.active &&
      !vt_proto_keyboard_shortcuts_inhibit_active(seat) &&
      _wl_handle_global_keybind(seat, keycode, state, mod_states.depressed)) {
    if (consumed)
      *consumed |= mask;
    return;
  }

  if (vt_proto_text_input_key(seat, keycode, state))
    return;

  VT_TRACE(seat->comp->log,
           "INPUT: Handled global keybind: keycode: %i, state: %i, mods: %08x",
           keycode, state, mod_states.depressed);

  struct wl_client *client = seat->kb_focus.client;
  if (!client)
    return;

  bool mods_changed = seat->_last_mods.depressed != mod_states.depressed ||
                      seat->_last_mods.latched != mod_states.latched ||
                      seat->_last_mods.locked != mod_states.locked ||
                      seat->_last_mods.group != mod_states.group;

  uint32_t serial = wl_display_next_serial(seat->comp->wl.dsp);
  uint32_t modifiers_serial =
      mods_changed ? wl_display_next_serial(seat->comp->wl.dsp) : 0;
  bool serial_sent = false;
  struct vt_keyboard_t *kbd;
  wl_list_for_each(kbd, &seat->keyboards, link) {
    if (!kbd->res)
      continue;

    if (wl_resource_get_client(kbd->res) != client)
      continue;

    serial_sent = true;
    wl_keyboard_send_key(
        kbd->res, serial, time, keycode - 8,
        state == VT_KEY_STATE_PRESSED ? WL_KEYBOARD_KEY_STATE_PRESSED
                                      : WL_KEYBOARD_KEY_STATE_RELEASED);

    if (mods_changed) {
      wl_keyboard_send_modifiers(kbd->res, modifiers_serial,
                                 mod_states.depressed, mod_states.latched,
                                 mod_states.locked, mod_states.group);
    }
  }
  if (serial_sent)
    _seat_record_input_serial(seat, serial);

  VT_TRACE(seat->comp->log,
           "INPUT: Sent key data to keyboard clients: keycode: %i, state: %i, "
           "mods: %08x",
           keycode, state, mod_states.depressed);

  seat->_last_mods = mod_states;
}

static void _send_pointer_enter(struct vt_pointer_t *ptr,
                                struct vt_surface_t *surf, double sx,
                                double sy) {
  VT_PROFILE_SCOPE();
  if (!ptr || !ptr->res || !surf || !surf->res)
    return;

  uint32_t serial = wl_display_next_serial(ptr->seat->comp->wl.dsp);

  wl_pointer_send_enter(ptr->res, serial, surf->res, wl_fixed_from_double(sx),
                        wl_fixed_from_double(sy));

  ptr->enter_serial = serial;

  if (wl_resource_get_version(ptr->res) >= WL_POINTER_FRAME_SINCE_VERSION)
    wl_pointer_send_frame(ptr->res);
}

bool vt_seat_pointer_cursor_allowed(struct vt_pointer_t *pointer,
                                    struct wl_client *client, uint32_t serial) {
  return pointer->seat && pointer->seat->ptr_focus.client == client &&
         pointer->enter_serial == serial;
}

void vt_seat_pointer_set_shape(struct vt_pointer_t *pointer, uint32_t shape,
                               const char *name, const char *fallback) {
  struct vt_seat_t *seat = pointer->seat;
  struct vt_seat_cursor_image_t *cursor = &seat->cursor_shapes[shape];
  if (!cursor->surf) {
    vt_seat_load_cursor_shape(seat, name, fallback, cursor);
  }

  if (seat->cursor.owner == pointer && seat->cursor.surf == cursor->surf)
    return;

  seat->cursor.surf = cursor->surf;
  seat->cursor.owner = pointer;
  seat->cursor.hotspot_x = cursor->hotspot_x;
  seat->cursor.hotspot_y = cursor->hotspot_y;

  _seat_refresh_cursor(seat);
}

struct vt_seat_cursor_image_t vt_seat_get_cursor_image(struct vt_seat_t *seat) {
  VT_PROFILE_SCOPE();
  struct vt_seat_cursor_image_t result = {0};
  if (!seat)
    return result;

  result.surf = seat->comp->root_cursor;
  result.hotspot_x = seat->cursor.root_hotspot_x;
  result.hotspot_y = seat->cursor.root_hotspot_y;

  if (seat->cursor.owner && seat->cursor.owner->res && seat->ptr_focus.client &&
      wl_resource_get_client(seat->cursor.owner->res) ==
          seat->ptr_focus.client) {
    result.surf = seat->cursor.surf;
    result.hotspot_x = seat->cursor.hotspot_x;
    result.hotspot_y = seat->cursor.hotspot_y;
  }
  return result;
}

static void _seat_damage_cursor_change(struct vt_seat_t *seat) {
  VT_PROFILE_SCOPE();
  if (seat->cursor_box_valid)
    _seat_damage_software_cursor_box(seat, &seat->cursor_box);

  struct vt_seat_cursor_image_t image = vt_seat_get_cursor_image(seat);
  seat->cursor_box_valid = image.surf && image.surf->mapped &&
                           image.surf->applied.width > 0 &&
                           image.surf->applied.height > 0;
  if (seat->cursor_box_valid) {
    seat->cursor_box = (struct vt_box_t){
        .x = (int32_t)seat->pointer_x - image.hotspot_x,
        .y = (int32_t)seat->pointer_y - image.hotspot_y,
        .width = image.surf->applied.width,
        .height = image.surf->applied.height,
    };
    _seat_damage_software_cursor_box(seat, &seat->cursor_box);
  }

  struct vt_surface_t *cursor = seat->cursor_box_valid && image.surf->res
                                   ? image.surf : NULL;
  if (seat->cursor_output_surface != cursor)
    vt_proto_surface_outputs_schedule(seat->cursor_output_surface);

  seat->cursor_output_surface = cursor;
  vt_proto_surface_outputs_schedule(cursor);
}

static void _seat_refresh_cursor(struct vt_seat_t *seat) {
  VT_PROFILE_SCOPE();
  _seat_damage_cursor_change(seat);
  _seat_update_cursor_image(seat);
  _seat_update_cursor_position(seat);
}

static void _seat_update_cursor_image(struct vt_seat_t *seat) {
  VT_PROFILE_SCOPE();
  if (!seat)
    return;

  struct vt_surface_t    *surf = vt_seat_get_cursor_image(seat).surf;
  struct vt_buffer_use_t *use =
      surf && surf->mapped ? surf->current_buf_use : NULL;

  /* TODO: do not fan out to all outputs */
  struct vt_output_t *output;
  wl_list_for_each(output, &seat->comp->outputs, link_global) {
    if (!output->impl || !output->impl->update_cursor_image)
      continue;

    output->impl->update_cursor_image(output, use);
  }
}

static void _seat_update_cursor_position(struct vt_seat_t *seat) {
  VT_PROFILE_SCOPE();
  struct vt_output_t           *output;
  struct vt_seat_cursor_image_t image = vt_seat_get_cursor_image(seat);

  /* TODO: do not fan out to all outputs */
  wl_list_for_each(output, &seat->comp->outputs, link_global) {
    if (!output->impl || !output->impl->move_cursor) {
      continue;
    }

    int32_t x = seat->pointer_x - image.hotspot_x - output->x;

    int32_t y = seat->pointer_y - image.hotspot_y - output->y;

    output->impl->move_cursor(output, x, y);
  }
}

static void _seat_damage_software_cursor_box(struct vt_seat_t      *seat,
                                             const struct vt_box_t *box) {
  VT_PROFILE_SCOPE();
  struct vt_output_t *output;

  wl_list_for_each(output, &seat->comp->outputs, link_global) {
    if (output->cursor_mode != VT_CURSOR_MODE_SOFTWARE)
      continue;

    if (!vt_util_box_intersects_output(box, output))
      continue;

    int32_t x = box->x - output->x;
    int32_t y = box->y - output->y;

    vt_output_damage_logical(output, (struct vt_box_t){x, y, box->width, box->height});

    output->needs_repaint = true;
    vt_comp_schedule_repaint(seat->comp, output);
  }
}

static bool _seat_constrain_pointer(struct vt_seat_t *seat, double *x,
                                    double *y) {
  VT_PROFILE_SCOPE();
  if (!isfinite(*x) || !isfinite(*y))
    return false;

  bool                have_output = false;
  double              left = 0, top = 0, right = 0, bottom = 0;
  struct vt_output_t *output;
  wl_list_for_each(output, &seat->comp->outputs, link_global) {
    if (!output->logical_width || !output->logical_height)
      continue;

    double ox = output->x, oy = output->y;
    double oright = ox + output->logical_width;
    double obottom = oy + output->logical_height;
    if (!have_output) {
      left = ox;
      top = oy;
      right = oright;
      bottom = obottom;
      have_output = true;
    } else {
      if (ox < left)
        left = ox;
      if (oy < top)
        top = oy;
      if (oright > right)
        right = oright;
      if (obottom > bottom)
        bottom = obottom;
    }
  }
  if (!have_output)
    return false;

  double min_x = left, min_y = top;
  double max_x = right - 1.0 / 256.0;
  double max_y = bottom - 1.0 / 256.0;
  if (seat->cursor.surf) {
    if (min_x > max_x) {
      min_x = left;
      max_x = right - 1.0 / 256.0;
    }
    if (min_y > max_y) {
      min_y = top;
      max_y = bottom - 1.0 / 256.0;
    }
  }

  double best_distance = DBL_MAX;
  double best_x = *x, best_y = *y;
  wl_list_for_each(output, &seat->comp->outputs, link_global) {
    if (!output->logical_width || !output->logical_height)
      continue;

    double lo_x = output->x > min_x ? output->x : min_x;
    double lo_y = output->y > min_y ? output->y : min_y;
    double hi_x = output->x + output->logical_width - 1.0 / 256.0;
    double hi_y = output->y + output->logical_height - 1.0 / 256.0;
    if (hi_x > max_x)
      hi_x = max_x;
    if (hi_y > max_y)
      hi_y = max_y;
    if (lo_x > hi_x || lo_y > hi_y)
      continue;

    double px = *x < lo_x ? lo_x : (*x > hi_x ? hi_x : *x);
    double py = *y < lo_y ? lo_y : (*y > hi_y ? hi_y : *y);
    double dx = *x - px, dy = *y - py;
    double distance = dx * dx + dy * dy;
    if (distance < best_distance) {
      best_distance = distance;
      best_x = px;
      best_y = py;
    }
  }
  if (best_distance == DBL_MAX)
    return false;
  *x = best_x;
  *y = best_y;
  return true;
}

static void _seat_update_pointer_position(struct vt_seat_t *seat, double x,
                                          double y, uint32_t time,
                                          bool from_input) {
  VT_PROFILE_SCOPE();
  if (!seat)
    return;

  if (from_input)
    vt_proto_idle_notify_activity(seat);

  if (!_seat_constrain_pointer(seat, &x, &y))
    return;

  if (seat->pointer_constraint && !vt_proto_pointer_constraints_motion(seat, &x, &y))
    return;

  struct vt_seat_pointer_position_event_t event = {
      .moved = from_input && (!seat->pointer_inside || x != seat->pointer_x ||
                              y != seat->pointer_y),
  };
  seat->pointer_x = x;
  seat->pointer_y = y;
  seat->pointer_inside = true;

  _seat_damage_cursor_change(seat);
  _seat_update_cursor_position(seat);

  if (seat->drag.origin) {
    vt_proto_wl_data_device_drag_motion(seat, time);
    return;
  }

  vt_util_emit_signal(&seat->pointer_position, &event);

  struct vt_surface_t   *surf = seat->ptr_focus.surf;
  const struct vt_box_t *bounds =
      surf ? vt_scene_node_get_global_bounds(surf->scene_node) : NULL;
  if (bounds)
    _send_pointer_position(seat, time, x - bounds->x, y - bounds->y, !from_input);

  if (surf && surf->pointer_constraint)
    vt_proto_pointer_constraints_update(seat);
}

void vt_seat_pointer_warp(struct vt_seat_t *seat, double x, double y) {
  double clamped_x = x, clamped_y = y;
  if (_seat_constrain_pointer(seat, &clamped_x, &clamped_y) &&
      clamped_x == x && clamped_y == y)
    _seat_update_pointer_position(seat, x, y, vt_util_get_time_msec(), false);
}

void vt_seat_pointer_geometry_changed(struct vt_seat_t *seat) {
  if (!seat || !seat->pointer_inside || seat->drag.origin)
    return;

  vt_window_manager_repick_pointer(&seat->comp->wm);
  struct vt_surface_t *surf = seat->ptr_focus.surf;
  if (!surf || !surf->scene_node)
    return;

  const struct vt_box_t *box = vt_scene_node_get_global_bounds(surf->scene_node);
  _send_pointer_position(seat, vt_util_get_time_msec(), seat->pointer_x - box->x,
                           seat->pointer_y - box->y, true);
}

void vt_seat_handle_pointer_motion(struct vt_seat_t *seat, double x, double y,
                                   uint32_t time) {
  _seat_update_pointer_position(seat, x, y, time, true);
}

void vt_seat_refresh_cursor_outputs(struct vt_seat_t *seat) {
  VT_PROFILE_SCOPE();
  if (!seat)
    return;
  _seat_update_cursor_image(seat);
  if (seat->pointer_inside)
    _seat_update_pointer_position(seat, seat->pointer_x, seat->pointer_y, 0,
                                  false);
}

void vt_seat_handle_pointer_leave(struct vt_seat_t *seat) {
  if (!seat)
    return;

  seat->pointer_inside = false;
  if (seat->drag.origin) {
    vt_proto_wl_data_device_drag_motion(seat, vt_util_get_time_msec());
    return;
  }

  struct vt_seat_pointer_position_event_t event = {0};
  vt_util_emit_signal(&seat->pointer_position, &event);
}

void vt_seat_handle_pointer_button(struct vt_seat_t *seat, uint32_t button,
                                   bool pressed, uint32_t time) {
  VT_PROFILE_SCOPE();
  if (!seat)
    return;

  vt_proto_idle_notify_activity(seat);

  if (seat->drag.origin) {
    if (button < KEY_CNT) {
      uint32_t mask = UINT32_C(1) << (button % 32);
      if (pressed)
        seat->consumed_buttons[button / 32] |= mask;
      else
        seat->consumed_buttons[button / 32] &= ~mask;
    }

    if (!pressed && button == seat->drag.button)
      vt_proto_wl_data_device_drag_release(seat);

    return;
  }

  bool ends_grab = !pressed && seat->implicit_grab.origin &&
                   button == seat->implicit_grab.button;
  if (ends_grab)
    seat->implicit_grab.origin = NULL;

  uint32_t *consumed =
      button < KEY_CNT ? &seat->consumed_buttons[button / 32] : NULL;
  uint32_t                              mask = UINT32_C(1) << (button % 32);
  struct vt_seat_pointer_button_event_t event = {
      .surface = seat->ptr_focus.surf,
      .button = button,
      .pressed = pressed,
      .time = time,
      .handled = !pressed && consumed && (*consumed & mask),
  };
  vt_util_emit_signal(&seat->pointer_button, &event);

  if (consumed) {
    *consumed &= ~mask;
    if (pressed && event.handled)
      *consumed |= mask;
  }

  if (event.handled)
    return;

  struct wl_client    *client = seat->ptr_focus.client;
  struct vt_surface_t *surf = seat->ptr_focus.surf;

  if (!client || !surf || !surf->res)
    return;

  uint32_t serial = wl_display_next_serial(seat->comp->wl.dsp);

  VT_TRACE(seat->comp->log, "BUTTON: ptr_focus=%p button=%u", (void *)surf,
           button);

  bool serial_sent = false;
  struct vt_pointer_t *ptr;
  wl_list_for_each(ptr, &seat->pointers, link) {
    if (!ptr->res)
      continue;

    if (wl_resource_get_client(ptr->res) != client)
      continue;

    serial_sent = true;
    wl_pointer_send_button(ptr->res, serial, time, button,
                           pressed ? WL_POINTER_BUTTON_STATE_PRESSED
                                   : WL_POINTER_BUTTON_STATE_RELEASED);

    if (wl_resource_get_version(ptr->res) >= WL_POINTER_FRAME_SINCE_VERSION) {
      wl_pointer_send_frame(ptr->res);
    }
  }

  if (serial_sent && client == seat->kb_focus.client)
    _seat_record_input_serial(seat, serial);

  if (serial_sent && pressed && !seat->implicit_grab.origin) {
    seat->implicit_grab.origin = surf;
    seat->implicit_grab.serial = serial;
    seat->implicit_grab.button = button;
  }

  if (ends_grab)
    vt_window_manager_repick_pointer(&seat->comp->wm);
}

void vt_seat_handle_pointer_axis(struct vt_seat_t                     *seat,
                                 const struct vt_pointer_axis_event_t *event) {
  VT_PROFILE_SCOPE();
  if (!seat || !event)
    return;

  vt_proto_idle_notify_activity(seat);

  if (!seat->ptr_focus.client || !seat->ptr_focus.surf ||
      !seat->ptr_focus.surf->res)
    return;

  bool has_axis = false;
  for (uint32_t axis = 0; axis < 2; axis++) {
    const struct vt_pointer_axis_t *a = &event->axes[axis];
    has_axis |=
        a->has_value || a->has_discrete || a->has_value120 || a->stopped;
  }
  if (!has_axis)
    return;

  struct vt_pointer_t *ptr;
  wl_list_for_each(ptr, &seat->pointers, link) {
    if (!ptr->res || wl_resource_get_client(ptr->res) != seat->ptr_focus.client)
      continue;

    uint32_t version = wl_resource_get_version(ptr->res);
    bool     sent = false;

    if (event->has_source && version >= WL_POINTER_AXIS_SOURCE_SINCE_VERSION) {
      wl_pointer_send_axis_source(ptr->res, event->source);
      sent = true;
    }

    for (uint32_t axis = WL_POINTER_AXIS_VERTICAL_SCROLL;
         axis <= WL_POINTER_AXIS_HORIZONTAL_SCROLL; axis++) {
      const struct vt_pointer_axis_t *a = &event->axes[axis];

      if (a->has_direction && a->has_value && a->value != 0.0 &&
          version >= WL_POINTER_AXIS_RELATIVE_DIRECTION_SINCE_VERSION) {
        wl_pointer_send_axis_relative_direction(ptr->res, axis, a->direction);
        sent = true;
      }

      if (version >= WL_POINTER_AXIS_VALUE120_SINCE_VERSION) {
        int32_t v120 = a->has_value120 ? a->value120 : a->discrete * 120;
        if ((a->has_value120 || a->has_discrete) && v120) {
          wl_pointer_send_axis_value120(ptr->res, axis, v120);
          sent = true;
        }
      } else if (version >= WL_POINTER_AXIS_DISCRETE_SINCE_VERSION) {
        int32_t discrete = 0;
        if (a->has_discrete) {
          discrete = a->discrete;
        } else if (a->has_value120) {
          ptr->scroll_v120_remainder[axis] += a->value120;
          discrete = ptr->scroll_v120_remainder[axis] / 120;
          ptr->scroll_v120_remainder[axis] %= 120;
        }
        if (discrete) {
          wl_pointer_send_axis_discrete(ptr->res, axis, discrete);
          sent = true;
        }
      }

      if (a->has_value && a->value != 0.0) {
        wl_pointer_send_axis(ptr->res, a->time, axis,
                             wl_fixed_from_double(a->value));
        sent = true;
      }
      if (a->stopped && version >= WL_POINTER_AXIS_STOP_SINCE_VERSION) {
        wl_pointer_send_axis_stop(ptr->res, a->time, axis);
        sent = true;
      }
    }

    if (sent && version >= WL_POINTER_FRAME_SINCE_VERSION)
      wl_pointer_send_frame(ptr->res);
  }
}

struct vt_keybind_t *vt_seat_add_global_keybind(
    struct vt_seat_t *seat, xkb_keysym_t sym, uint32_t mods,
    void (*callback)(struct vt_compositor_t *comp, void *user_data),
    void *user_data) {
  if (!seat || !seat->comp)
    return NULL;
  struct vt_keybind_t *keybind = VT_ALLOC(seat->comp, sizeof(*keybind));
  keybind->mods = mods;
  keybind->sym = sym;
  keybind->callback = callback;
  keybind->user_data = user_data;

  wl_list_insert(&seat->keybinds, &keybind->link);

  return keybind;
}

void vt_seat_send_keyboard_leave(struct vt_seat_t *seat) {
  VT_PROFILE_SCOPE();
  if (!seat)
    return;

  struct wl_client    *client = seat->kb_focus.client;
  struct vt_surface_t *surf = seat->kb_focus.surf;

  if (!client || !surf || !surf->res)
    return;

  uint32_t serial = wl_display_next_serial(seat->comp->wl.dsp);

  struct vt_keyboard_t *kbd;
  wl_list_for_each(kbd, &seat->keyboards, link) {
    if (!kbd->res)
      continue;

    if (wl_resource_get_client(kbd->res) != client)
      continue;

    wl_keyboard_send_leave(kbd->res, serial, surf->res);
  }
}

static void _send_kb_enter(struct vt_seat_t *seat, struct vt_surface_t *surf) {
  VT_PROFILE_SCOPE();
  if (!seat || !surf || !surf->res)
    return;

  struct wl_client *client = seat->kb_focus.client;
  if (!client)
    return;

  uint32_t enter_serial = wl_display_next_serial(seat->comp->wl.dsp);
  bool serial_sent = false;

  struct vt_kb_modifier_states_t mods =
      _wl_kb_get_mod_states(seat->comp->input_backend->kb_state);

  struct vt_keyboard_t *kbd;
  wl_list_for_each(kbd, &seat->keyboards, link) {
    if (!kbd->res)
      continue;

    if (wl_resource_get_client(kbd->res) != client)
      continue;

    struct wl_array keys;
    wl_array_init(&keys);

    serial_sent = true;
    wl_keyboard_send_enter(kbd->res, enter_serial, surf->res, &keys);

    wl_array_release(&keys);

    wl_keyboard_send_modifiers(
        kbd->res, wl_display_next_serial(seat->comp->wl.dsp), mods.depressed,
        mods.latched, mods.locked, mods.group);
  }

  if (serial_sent)
    _seat_record_input_serial(seat, enter_serial);
}

bool vt_seat_validate_input_serial(const struct vt_seat_t *seat,
                                   struct wl_client *client, uint32_t serial) {
  return vt_seat_validate_input_serial_age(seat, client, serial, 0, UINT32_MAX);
}

bool vt_seat_validate_input_serial_age(const struct vt_seat_t *seat,
                                       struct wl_client *client,
                                       uint32_t serial, uint32_t now,
                                       uint32_t max_age) {
  if (!client || seat->kb_focus.client != client)
    return false;

  for (uint32_t i = 0; i < seat->input_serial_count; i++) {
    if (seat->input_serials[i].value == serial)
      return now - seat->input_serials[i].time <= max_age;
  }

  return false;
}

void vt_seat_set_keyboard_focus(struct vt_seat_t    *seat,
                                struct vt_surface_t *surf) {
  VT_PROFILE_SCOPE();

  if (!seat)
    return;

  if (surf && seat->comp->session_lock.active && !vt_proto_session_lock_surface_allowed(surf))
    return;

  if (seat->kb_focus.surf == surf)
    return;

  struct vt_surface_t *old = seat->kb_focus.surf;
  struct wl_client    *old_client = seat->kb_focus.client;

  /*
   * Tell the old client it lost focus while the old focus
   * information is still intact.
   */
  if (old)
    vt_seat_send_keyboard_leave(seat);

  seat->kb_focus.surf = surf;
  seat->kb_focus.client =
      surf && surf->res ? wl_resource_get_client(surf->res) : NULL;

  if (old_client != seat->kb_focus.client) {
    seat->input_serial_count = 0;
    seat->input_serial_next = 0;
    vt_proto_wl_data_device_focus_changed(seat);
    vt_proto_primary_selection_focus_changed(seat, old_client);
  }

  if (surf)
    _send_kb_enter(seat, surf);

  vt_proto_keyboard_shortcuts_inhibit_focus(seat, old);
  vt_proto_text_input_focus(seat, surf);
}

void vt_seat_set_pointer_focus(struct vt_seat_t    *seat,
                               struct vt_surface_t *surf, double sx,
                               double sy) {
  VT_PROFILE_SCOPE();
  if (!seat)
    return;
  struct vt_surface_t *old = seat->ptr_focus.surf;

  if (surf && seat->comp->session_lock.active && !vt_proto_session_lock_surface_allowed(surf))
    surf = NULL;

  if ((surf && seat->drag.origin) || seat->implicit_grab.origin)
    return;

  if (old == surf)
    return;

  if (!wl_list_empty(&seat->active_gestures))
    vt_proto_pointer_gestures_end(seat, vt_util_get_time_msec(), true);

  struct wl_client *old_client = seat->ptr_focus.client;

  struct wl_client *new_client =
      surf && surf->res ? wl_resource_get_client(surf->res) : NULL;

  if (old && old->res && old_client) {
    uint32_t serial = wl_display_next_serial(seat->comp->wl.dsp);

    struct vt_pointer_t *ptr;
    wl_list_for_each(ptr, &seat->pointers, link) {
      if (!ptr->res)
        continue;

      if (wl_resource_get_client(ptr->res) != old_client)
        continue;

      ptr->scroll_v120_remainder[0] = 0;
      ptr->scroll_v120_remainder[1] = 0;
      wl_pointer_send_leave(ptr->res, serial, old->res);

      if (wl_resource_get_version(ptr->res) >= WL_POINTER_FRAME_SINCE_VERSION)
        wl_pointer_send_frame(ptr->res);
    }
  }

  seat->ptr_focus.surf = surf;
  seat->ptr_focus.client = new_client;
  seat->pointer_surface_x = wl_fixed_from_double(sx);
  seat->pointer_surface_y = wl_fixed_from_double(sy);

  if (old_client != new_client) {
    seat->cursor.surf = NULL;
    seat->cursor.owner = NULL;
    _seat_refresh_cursor(seat);
  }

  if (surf && surf->res && new_client) {
    struct vt_pointer_t *ptr;
    wl_list_for_each(ptr, &seat->pointers, link) {
      if (!ptr->res)
        continue;

      if (wl_resource_get_client(ptr->res) != new_client)
        continue;

      _send_pointer_enter(ptr, surf, sx, sy);
    }
  }

  if (seat->pointer_constraint || (surf && surf->pointer_constraint))
    vt_proto_pointer_constraints_update(seat);
}

void vt_seat_bind_global_keybinds(struct vt_seat_t *seat) {
  if (!seat)
    return;
  struct vt_kb_modifiers_t mods = seat->comp->input_backend->mods;
  vt_seat_add_global_keybind(seat, XKB_KEY_Escape, mods.alt,
                             _wl_handle_keybind_exit, NULL);
  vt_seat_add_global_keybind(seat, XKB_KEY_e, mods.alt, _wl_handle_keybind_term,
                             NULL);
  vt_seat_add_global_keybind(seat, XKB_KEY_q, mods.alt, _wl_handle_keybind_close,
                             NULL);
}

bool vt_seat_terminate(struct vt_seat_t *seat) {
  if (!seat)
    return false;
  if (seat->global)
    wl_global_destroy(seat->global);
  if (seat->idle.recheck)
    wl_event_source_remove(seat->idle.recheck);

  vt_proto_text_input_finish(seat);
  vt_seat_root_cursor_finish(seat);

  return true;
}

/* Notify existing keyboards when a nested host changes its keymap. */
void vt_seat_refresh_keymap(struct vt_seat_t *seat) {
  struct vt_keyboard_t *kbd;
  wl_list_for_each(kbd, &seat->keyboards, link) {
    int fd = _wl_create_keymap_fd(kbd);
    if (fd < 0)
      continue;
    wl_keyboard_send_keymap(kbd->res, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd,
                            kbd->_keymap_size);
    close(fd);
    _wl_keyboard_send_initial_state(kbd);
  }
}

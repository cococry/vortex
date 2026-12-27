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

#include "relative-pointer-unstable-v1-client-protocol.h"
#include "src/core/output.h"
#include "src/core/profiling.h"
#include "src/input/input.h"
#include "src/input/wl_seat.h"
#include "src/protocols/idle_notify.h"
#include "src/protocols/relative_pointer.h"
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client-protocol.h>
#include <wayland-client.h>
#include <wayland-server-core.h>
#include <xkbcommon/xkbcommon.h>

#define _SUBSYS_NAME "INPUT/WL"

struct vt_input_backend_wl_t {
  struct wl_seat                         *wl_seat;
  struct wl_keyboard                     *wl_keyboard;
  struct wl_pointer                      *wl_pointer;
  struct wl_touch                        *wl_touch;
  struct wl_registry                     *registry;
  struct zwp_relative_pointer_manager_v1 *relative_manager;
  struct zwp_relative_pointer_v1         *relative_pointer;
  struct xkb_context                     *kb_context;
  struct vt_compositor_t                 *comp;

  struct vt_pointer_axis_event_t pending_axis;
  bool                           axis_pending;
  struct vt_output_t            *pointer_output;
};

static void _wl_relative_motion(void                           *data,
                                struct zwp_relative_pointer_v1 *relative,
                                uint32_t time_hi, uint32_t time_lo,
                                wl_fixed_t dx, wl_fixed_t dy, wl_fixed_t raw_dx,
                                wl_fixed_t raw_dy);

static void _wl_relative_registry_global(void               *data,
                                         struct wl_registry *registry,
                                         uint32_t name, const char *interface,
                                         uint32_t version);

static void _wl_relative_registry_remove(void               *data,
                                         struct wl_registry *registry,
                                         uint32_t            name);

static void _wl_keyboard_keymap(void *data, struct wl_keyboard *wl_keyboard,
                                uint32_t format, int fd, uint32_t size);
static void _wl_keyboard_enter(void *data, struct wl_keyboard *wl_keyboard,
                               uint32_t serial, struct wl_surface *surface,
                               struct wl_array *keys);
static void _wl_keyboard_leave(void *data, struct wl_keyboard *wl_keyboard,
                               uint32_t serial, struct wl_surface *surface);
static void _wl_keyboard_key(void *data, struct wl_keyboard *wl_keyboard,
                             uint32_t serial, uint32_t time, uint32_t key,
                             uint32_t state);
static void _wl_keyboard_modifiers(void *data, struct wl_keyboard *wl_keyboard,
                                   uint32_t serial, uint32_t mods_depressed,
                                   uint32_t mods_latched, uint32_t mods_locked,
                                   uint32_t group);

static void _wl_keyboard_repeat_info(void               *data,
                                     struct wl_keyboard *wl_keyboard,
                                     int32_t rate, int32_t delay);

static void _wl_pointer_motion(void *data, struct wl_pointer *wl_pointer,
                               uint32_t time, wl_fixed_t surface_x,
                               wl_fixed_t surface_y);

static void _wl_pointer_button(void *data, struct wl_pointer *wl_pointer,
                               uint32_t serial, uint32_t time, uint32_t button,
                               uint32_t state);

static void _wl_pointer_enter(void *data, struct wl_pointer *wl_pointer,
                              uint32_t serial, struct wl_surface *surface,
                              wl_fixed_t surface_x, wl_fixed_t surface_y);

static void _wl_pointer_leave(void *data, struct wl_pointer *wl_pointer,
                              uint32_t serial, struct wl_surface *surface);

static void _wl_pointer_axis(void *data, struct wl_pointer *wl_pointer,
                             uint32_t time, uint32_t axis, wl_fixed_t value);

static void _wl_pointer_frame(void *data, struct wl_pointer *wl_pointer);

static void _wl_pointer_axis_source(void *data, struct wl_pointer *wl_pointer,
                                    uint32_t axis_source);

static void _wl_pointer_axis_stop(void *data, struct wl_pointer *wl_pointer,
                                  uint32_t time, uint32_t axis);

static void _wl_pointer_axis_discrete(void *data, struct wl_pointer *wl_pointer,
                                      uint32_t axis, int32_t discrete);

static void _wl_pointer_axis_value120(void *data, struct wl_pointer *wl_pointer,
                                      uint32_t axis, int32_t value120);

static void _wl_pointer_axis_relative_direction(void              *data,
                                                struct wl_pointer *wl_pointer,
                                                uint32_t           axis,
                                                uint32_t           direction);

static void _wl_relative_motion(void                           *data,
                                struct zwp_relative_pointer_v1 *relative,
                                uint32_t time_hi, uint32_t time_lo,
                                wl_fixed_t dx, wl_fixed_t dy, wl_fixed_t raw_dx,
                                wl_fixed_t raw_dy) {
  (void)relative;
  struct vt_input_backend_wl_t *wl = data;
  vt_proto_idle_notify_activity(wl->comp->seat);
  vt_proto_relative_pointer_motion(wl->comp->seat,
                                   ((uint64_t)time_hi << 32) | time_lo, dx, dy,
                                   raw_dx, raw_dy);
}

static void _wl_relative_registry_global(void               *data,
                                         struct wl_registry *registry,
                                         uint32_t name, const char *interface,
                                         uint32_t version) {
  (void)version;
  struct vt_input_backend_wl_t *wl = data;

  if (!wl->relative_manager &&
      !strcmp(interface, zwp_relative_pointer_manager_v1_interface.name))
    wl->relative_manager = wl_registry_bind(
        registry, name, &zwp_relative_pointer_manager_v1_interface, 1);
}

static void _wl_relative_registry_remove(void               *data,
                                         struct wl_registry *registry,
                                         uint32_t            name) {
  (void)data;
  (void)registry;
  (void)name;
}

static const struct wl_registry_listener relative_registry_listener = {
    .global = _wl_relative_registry_global,
    .global_remove = _wl_relative_registry_remove,
};

static const struct zwp_relative_pointer_v1_listener relative_pointer_listener =
    {
        .relative_motion = _wl_relative_motion,
};

void _wl_keyboard_keymap(void *data, struct wl_keyboard *wl_keyboard,
                         uint32_t format, int fd, uint32_t size) {
  (void)wl_keyboard;
  struct vt_input_backend_wl_t *wl = data;

  if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) {
    close(fd);
    return;
  }

  char *map_str = mmap(NULL, size, PROT_READ, MAP_SHARED, fd, 0);

  if (map_str == MAP_FAILED) {
    close(fd);
    return;
  }

  struct xkb_keymap *keymap = xkb_keymap_new_from_string(
      wl->kb_context, map_str, XKB_KEYMAP_FORMAT_TEXT_V1,
      XKB_KEYMAP_COMPILE_NO_FLAGS);
  munmap(map_str, size);
  close(fd);

  if (!keymap)
    return;

  struct xkb_state *state = xkb_state_new(keymap);

  if (!state) {
    xkb_keymap_unref(keymap);
    return;
  }

  struct vt_input_backend_t *ibackend = wl->comp->input_backend;

  if (ibackend->keymap)
    xkb_keymap_unref(ibackend->keymap);

  if (ibackend->kb_state)
    xkb_state_unref(ibackend->kb_state);

  ibackend->keymap = keymap;
  ibackend->kb_state = state;

  ibackend->mods.shift =
      vt_input_xkb_mod_mask(ibackend->keymap, XKB_MOD_NAME_SHIFT);
  ibackend->mods.ctrl =
      vt_input_xkb_mod_mask(ibackend->keymap, XKB_MOD_NAME_CTRL);
  ibackend->mods.alt =
      vt_input_xkb_mod_mask(ibackend->keymap, XKB_MOD_NAME_ALT);
  ibackend->mods.super =
      vt_input_xkb_mod_mask(ibackend->keymap, XKB_MOD_NAME_LOGO);
  ibackend->mods.caps =
      vt_input_xkb_mod_mask(ibackend->keymap, XKB_MOD_NAME_CAPS);
}

void _wl_keyboard_enter(void *data, struct wl_keyboard *wl_keyboard,
                        uint32_t serial, struct wl_surface *surface,
                        struct wl_array *keys) {
  VT_PROFILE_SCOPE();
  (void)data;
  (void)wl_keyboard;
  (void)serial;
  (void)surface;
  (void)keys;
}

void _wl_keyboard_leave(void *data, struct wl_keyboard *wl_keyboard,
                        uint32_t serial, struct wl_surface *surface) {
  VT_PROFILE_SCOPE();
  (void)data;
  (void)wl_keyboard;
  (void)serial;
  (void)surface;
}

void _wl_keyboard_key(void *data, struct wl_keyboard *wl_keyboard,
                      uint32_t serial, uint32_t time, uint32_t key,
                      uint32_t state) {
  VT_PROFILE_SCOPE();
  (void)wl_keyboard;
  (void)serial;
  struct vt_input_backend_wl_t *wl = data;

  uint32_t                  key_xkb = key + 8;
  enum vt_input_key_state_t vts = (state == WL_KEYBOARD_KEY_STATE_PRESSED)
                                      ? VT_KEY_STATE_PRESSED
                                      : VT_KEY_STATE_RELEASED;

  vt_seat_handle_key(wl->comp->seat, key_xkb, vts, time);
}

void _wl_keyboard_modifiers(void *data, struct wl_keyboard *wl_keyboard,
                            uint32_t serial, uint32_t mods_depressed,
                            uint32_t mods_latched, uint32_t mods_locked,
                            uint32_t group) {
  VT_PROFILE_SCOPE();
  (void)wl_keyboard;
  (void)serial;
  struct vt_input_backend_wl_t *wl = data;
  struct vt_input_backend_t    *ibackend = wl->comp->input_backend;

  if (!ibackend->kb_state)
    return;
  xkb_state_update_mask(ibackend->kb_state, mods_depressed, mods_latched,
                        mods_locked, 0, 0, group);
}

void _wl_keyboard_repeat_info(void *data, struct wl_keyboard *wl_keyboard,
                              int32_t rate, int32_t delay) {
  (void)data;
  (void)wl_keyboard;
  (void)rate;
  (void)delay;
}

void _wl_pointer_motion(void *data, struct wl_pointer *wl_pointer,
                        uint32_t time, wl_fixed_t surface_x,
                        wl_fixed_t surface_y) {
  VT_PROFILE_SCOPE();
  struct vt_input_backend_wl_t *wl = data;
  (void)wl_pointer;

  struct vt_output_t *output = wl->pointer_output;

  if (output && output->user_data) {
    double x = output->x +
               wl_fixed_to_double(surface_x) / output->pixels_per_logical_x;
    double y = output->y +
               wl_fixed_to_double(surface_y) / output->pixels_per_logical_y;
    vt_seat_handle_pointer_motion(wl->comp->seat, x, y, time);
  }
}

void _wl_pointer_button(void *data, struct wl_pointer *wl_pointer,
                        uint32_t serial, uint32_t time, uint32_t button,
                        uint32_t state) {
  VT_PROFILE_SCOPE();
  struct vt_input_backend_wl_t *wl = data;
  (void)wl_pointer;
  (void)serial;

  vt_seat_handle_pointer_button(
      wl->comp->seat, button, (state == WL_POINTER_BUTTON_STATE_PRESSED), time);
}

void _wl_pointer_enter(void *data, struct wl_pointer *wl_pointer,
                       uint32_t serial, struct wl_surface *surface,
                       wl_fixed_t surface_x, wl_fixed_t surface_y) {
  VT_PROFILE_SCOPE();
  struct vt_input_backend_wl_t *wl = data;
  wl->pointer_output = NULL;
  struct vt_output_t *output;

  wl_list_for_each(output, &wl->comp->outputs, link_global) {
    if (output->native_window == surface) {
      wl->pointer_output = output;
      break;
    }
  }

  _wl_pointer_motion(data, wl_pointer, 0, surface_x, surface_y);
  // The parent compositor's enter serial is required for set_cursor.
  wl_pointer_set_cursor(wl_pointer, serial, NULL, 0, 0);
}

static void _wl_pointer_flush_axis(struct vt_input_backend_wl_t *wl) {
  VT_PROFILE_SCOPE();

  if (!wl->axis_pending)
    return;
  vt_seat_handle_pointer_axis(wl->comp->seat, &wl->pending_axis);
  memset(&wl->pending_axis, 0, sizeof(wl->pending_axis));
  wl->axis_pending = false;
}

void _wl_pointer_leave(void *data, struct wl_pointer *wl_pointer,
                       uint32_t serial, struct wl_surface *surface) {
  VT_PROFILE_SCOPE();
  struct vt_input_backend_wl_t *wl = data;
  (void)wl_pointer;
  (void)serial;
  (void)surface;

  _wl_pointer_flush_axis(wl);
  wl->pointer_output = NULL;
  vt_seat_handle_pointer_leave(wl->comp->seat);
}

void _wl_pointer_axis(void *data, struct wl_pointer *wl_pointer, uint32_t time,
                      uint32_t axis, wl_fixed_t value) {
  VT_PROFILE_SCOPE();
  struct vt_input_backend_wl_t *wl = data;

  if (axis > WL_POINTER_AXIS_HORIZONTAL_SCROLL)
    return;

  struct vt_pointer_axis_t *a = &wl->pending_axis.axes[axis];
  a->time = time;
  a->value = wl_fixed_to_double(value);
  a->has_value = true;
  wl->axis_pending = true;

  // wl_pointer versions before 5 have no frame event.
  if (wl_pointer_get_version(wl_pointer) < WL_POINTER_FRAME_SINCE_VERSION)
    _wl_pointer_flush_axis(wl);
}

void _wl_pointer_frame(void *data, struct wl_pointer *wl_pointer) {
  VT_PROFILE_SCOPE();
  struct vt_input_backend_wl_t *wl = data;
  (void)wl_pointer;
  _wl_pointer_flush_axis(wl);
}

void _wl_pointer_axis_source(void *data, struct wl_pointer *wl_pointer,
                             uint32_t axis_source) {
  VT_PROFILE_SCOPE();
  struct vt_input_backend_wl_t *wl = data;
  (void)wl_pointer;
  wl->pending_axis.has_source = true;
  wl->pending_axis.source = axis_source;
  wl->axis_pending = true;
}

void _wl_pointer_axis_stop(void *data, struct wl_pointer *wl_pointer,
                           uint32_t time, uint32_t axis) {
  VT_PROFILE_SCOPE();
  struct vt_input_backend_wl_t *wl = data;
  (void)wl_pointer;

  if (axis > WL_POINTER_AXIS_HORIZONTAL_SCROLL)
    return;
  wl->pending_axis.axes[axis].time = time;
  wl->pending_axis.axes[axis].stopped = true;
  wl->axis_pending = true;
}

void _wl_pointer_axis_discrete(void *data, struct wl_pointer *wl_pointer,
                               uint32_t axis, int32_t discrete) {
  VT_PROFILE_SCOPE();
  struct vt_input_backend_wl_t *wl = data;
  (void)wl_pointer;

  if (axis > WL_POINTER_AXIS_HORIZONTAL_SCROLL)
    return;
  wl->pending_axis.axes[axis].discrete = discrete;
  wl->pending_axis.axes[axis].has_discrete = true;
  wl->axis_pending = true;
}

void _wl_pointer_axis_value120(void *data, struct wl_pointer *wl_pointer,
                               uint32_t axis, int32_t value120) {
  VT_PROFILE_SCOPE();
  struct vt_input_backend_wl_t *wl = data;
  (void)wl_pointer;

  if (axis > WL_POINTER_AXIS_HORIZONTAL_SCROLL)
    return;
  wl->pending_axis.axes[axis].value120 = value120;
  wl->pending_axis.axes[axis].has_value120 = true;
  wl->axis_pending = true;
}

void _wl_pointer_axis_relative_direction(void              *data,
                                         struct wl_pointer *wl_pointer,
                                         uint32_t axis, uint32_t direction) {
  VT_PROFILE_SCOPE();
  struct vt_input_backend_wl_t *wl = data;
  (void)wl_pointer;

  if (axis > WL_POINTER_AXIS_HORIZONTAL_SCROLL)
    return;
  wl->pending_axis.axes[axis].direction = direction;
  wl->pending_axis.axes[axis].has_direction = true;
  wl->axis_pending = true;
}

static const struct wl_keyboard_listener keyboard_listener = {
    .keymap = _wl_keyboard_keymap,
    .enter = _wl_keyboard_enter,
    .leave = _wl_keyboard_leave,
    .key = _wl_keyboard_key,
    .modifiers = _wl_keyboard_modifiers,
    .repeat_info = _wl_keyboard_repeat_info,
};

static const struct wl_pointer_listener pointer_listener = {
    .enter = _wl_pointer_enter,
    .leave = _wl_pointer_leave,
    .motion = _wl_pointer_motion,
    .button = _wl_pointer_button,
    .axis = _wl_pointer_axis,
    .frame = _wl_pointer_frame,
    .axis_source = _wl_pointer_axis_source,
    .axis_stop = _wl_pointer_axis_stop,
    .axis_discrete = _wl_pointer_axis_discrete,
    .axis_value120 = _wl_pointer_axis_value120,
    .axis_relative_direction = _wl_pointer_axis_relative_direction,
};

bool input_backend_init_wl(struct vt_input_backend_t *backend,
                           void                      *native_handle) {
  if (!backend || !native_handle)
    return false;

  backend->user_data =
      VT_ALLOC(backend->comp, sizeof(struct vt_input_backend_wl_t));
  struct vt_input_backend_wl_t *wl = backend->user_data;

  if (!wl)
    return false;
  memset(wl, 0, sizeof(*wl));
  wl->comp = backend->comp;
  wl->kb_context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);

  if (!wl->kb_context)
    return false;
  wl->comp->input_backend->kb_context = wl->kb_context;

  wl->wl_seat = native_handle;
  wl->wl_keyboard = wl_seat_get_keyboard(wl->wl_seat);
  wl->wl_pointer = wl_seat_get_pointer(wl->wl_seat);
  wl_keyboard_add_listener(wl->wl_keyboard, &keyboard_listener, wl);
  wl_pointer_add_listener(wl->wl_pointer, &pointer_listener, wl);

  // keymap arrives async from the parent, clients binding wl_keyboard
  // before it lands would get a NULL keymap
  struct wl_display *parent =
      wl_proxy_get_display((struct wl_proxy *)wl->wl_seat);
  wl->registry = wl_display_get_registry(parent);
  wl_registry_add_listener(wl->registry, &relative_registry_listener, wl);

  if (wl_display_roundtrip(parent) < 0 || !backend->keymap) {
    VT_ERROR(backend->comp->log, "No keymap received from parent seat.");
    return false;
  }

  if (wl->relative_manager) {
    wl->relative_pointer = zwp_relative_pointer_manager_v1_get_relative_pointer(
        wl->relative_manager, wl->wl_pointer);

    if (!wl->relative_pointer || !vt_proto_relative_pointer_init(backend->comp))
      return false;

    zwp_relative_pointer_v1_add_listener(wl->relative_pointer,
                                         &relative_pointer_listener, wl);
  }

  VT_TRACE(backend->comp->log, "Initialized Wayland nested keyboard backend.");
  return true;
}

bool input_backend_terminate_wl(struct vt_input_backend_t *backend) {
  if (!backend || !backend->user_data)
    return false;
  struct vt_input_backend_wl_t *wl = backend->user_data;

  if (wl->relative_pointer)
    zwp_relative_pointer_v1_destroy(wl->relative_pointer);

  if (wl->relative_manager)
    zwp_relative_pointer_manager_v1_destroy(wl->relative_manager);

  if (wl->registry)
    wl_registry_destroy(wl->registry);

  if (wl->wl_keyboard) {
    wl_keyboard_destroy(wl->wl_keyboard);
    wl->wl_keyboard = NULL;
  }

  if (wl->wl_pointer) {
    wl_pointer_destroy(wl->wl_pointer);
    wl->wl_pointer = NULL;
  }
  VT_TRACE(backend->comp->log, "Terminated Wayland nested backend.");
  return true;
}

bool input_backend_suspend_wl(struct vt_input_backend_t *backend) {
  (void)backend;
  return true;
}

bool input_backend_resume_wl(struct vt_input_backend_t *backend) {
  (void)backend;
  return true;
}

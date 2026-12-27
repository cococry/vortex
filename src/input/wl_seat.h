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

#include "../core/surface.h"
#include "../core/util.h"

#include <linux/input-event-codes.h>
#include <stdint.h>
#include <wayland-server-core.h>
#include <wayland-util.h>
#include <xkbcommon/xkbcommon.h>

struct vt_keybind_t {
  xkb_keysym_t sym;
  uint32_t     mods;
  void (*callback)(struct vt_compositor_t *comp, void *user_data);
  struct wl_list link;
  void          *user_data;
};

struct vt_seat_focus_t {
  struct vt_surface_t *surf;
  struct wl_client    *client;
};

struct vt_seat_pointer_button_event_t {
  struct vt_surface_t *surface;
  uint32_t             button, serial;
  bool                 pressed;
  uint32_t             time;
  bool                 handled;
};

struct vt_seat_pointer_position_event_t {
  /* True when input moved the pointer or entered the compositor. */
  bool moved;
};

struct vt_kb_modifier_states_t {
  uint32_t depressed, latched, locked, group;
};

struct vt_seat_cursor_t {
  struct vt_surface_t *surf;

  struct vt_pointer_t *owner;

  int32_t hotspot_x;
  int32_t hotspot_y;

  int32_t root_hotspot_x, root_hotspot_y;
};

/* One wl_pointer.frame worth of scroll data (vertical and horizontal). */
struct vt_pointer_axis_t {
  uint32_t time;
  double   value;
  int32_t  discrete;
  int32_t  value120;
  uint32_t direction;
  bool     has_value, has_discrete, has_value120, has_direction, stopped;
};

struct vt_pointer_axis_event_t {
  struct vt_pointer_axis_t axes[2];
  uint32_t                 source;
  bool                     has_source;
};

struct vt_seat_cursor_image_t {
  struct vt_surface_t *surf;
  int32_t              hotspot_x, hotspot_y;
};

#define VT_CURSOR_SHAPE_COUNT 37

struct vt_seat_t {
  struct wl_global               *global;
  struct wl_list                  keyboards;
  struct wl_list                  pointers;
  struct wl_list                  relative_pointers;
  struct wl_list                  gesture_objects, active_gestures;
  struct vt_pointer_constraint_t *pointer_constraint;
  struct wl_list                  drag_resources;
  struct wl_list                  data_control_devices;

  struct {
    struct vt_data_source_t *source;
    struct wl_list           offers;
    uint32_t                 serial;
    bool                     have_serial;
  } selection;

  struct {
    uint32_t value, time;
  } input_serials[32];
  uint32_t input_serial_next, input_serial_count;

  struct {
    struct vt_data_source_t *source;
    struct wl_list           devices, offers;
    uint32_t                 serial;
    bool                     have_serial;
  } primary_selection;

  struct {
    struct wl_list          waiting, idled, inhibited;
    struct wl_event_source *recheck;
    uint64_t                last_activity;
  } idle;

  struct {
    struct vt_surface_t *origin;
    uint32_t             serial, button;
  } implicit_grab;

  struct {
    struct vt_surface_t     *origin, *target, *icon;
    struct wl_client        *client;
    struct vt_data_source_t *source;
    struct wl_resource      *device;
    uint32_t                 button;
    int64_t                  icon_x, icon_y;
  } drag;
  bool drag_escape_pressed;

  struct {
    struct wl_list            objects;
    struct vt_text_input_t   *active;
    struct xkb_compose_state *compose;
    uint32_t                  consumed[(KEY_CNT + 31) / 32];
    bool                      compose_attempted;
  } text_input;

  struct vt_seat_focus_t kb_focus, ptr_focus;

  struct vt_compositor_t *comp;

  struct wl_list                 keybinds, shell_keybinds;
  uint32_t                       consumed_keys[(KEY_CNT + 31) / 32];
  uint32_t                       serial;
  struct vt_kb_modifier_states_t _last_mods;

  double     pointer_x, pointer_y;
  wl_fixed_t pointer_surface_x, pointer_surface_y;

  struct vt_seat_cursor_t       cursor;
  struct vt_surface_t          *cursor_output_surface;
  struct vt_seat_cursor_image_t cursor_shapes[VT_CURSOR_SHAPE_COUNT];
  struct vt_box_t               cursor_box;
  bool                          cursor_box_valid;

  struct wl_signal pointer_button;
  /* Carries a vt_seat_pointer_position_event_t. */
  struct wl_signal pointer_position;
  bool             pointer_inside;
  uint32_t         consumed_buttons[(KEY_CNT + 31) / 32];
};

struct vt_keyboard_t {
  struct vt_seat_t   *seat;
  struct wl_resource *res;
  struct wl_list      link;

  uint32_t _keymap_size;
};

struct vt_pointer_t {
  struct vt_seat_t   *seat;
  struct wl_resource *res;
  struct wl_list      link;

  uint32_t enter_serial;
  int32_t  scroll_v120_remainder[2];
};

bool vt_seat_init(struct vt_seat_t *seat);

bool vt_seat_validate_input_serial(const struct vt_seat_t *seat,
                                   struct wl_client *client, uint32_t serial);

bool vt_seat_validate_input_serial_age(const struct vt_seat_t *seat,
                                       struct wl_client       *client,
                                       uint32_t serial, uint32_t now,
                                       uint32_t max_age);

void vt_seat_pointer_geometry_changed(struct vt_seat_t *seat);

void vt_seat_pointer_warp(struct vt_seat_t *seat, double x, double y);

bool vt_seat_pointer_cursor_allowed(struct vt_pointer_t *pointer,
                                    struct wl_client *client, uint32_t serial);

void vt_seat_pointer_set_shape(struct vt_pointer_t *pointer, uint32_t shape,
                               const char *name, const char *fallback);

struct vt_seat_cursor_image_t vt_seat_get_cursor_image(struct vt_seat_t *seat);

void vt_seat_refresh_cursor_outputs(struct vt_seat_t *seat);

void vt_seat_handle_key(struct vt_seat_t *seat, uint32_t keycode,
                        uint32_t state, uint32_t time);

void vt_seat_handle_pointer_motion(struct vt_seat_t *seat, double x, double y,
                                   uint32_t time);

void vt_seat_handle_pointer_leave(struct vt_seat_t *seat);

void vt_seat_handle_pointer_button(struct vt_seat_t *seat, uint32_t button,
                                   bool pressed, uint32_t time);

void vt_seat_handle_pointer_axis(struct vt_seat_t                     *seat,
                                 const struct vt_pointer_axis_event_t *event);

struct vt_keybind_t *vt_seat_add_global_keybind(
    struct vt_seat_t *seat, xkb_keysym_t sym, uint32_t mods,
    void (*callback)(struct vt_compositor_t *comp, void *user_data),
    void *user_data);

void vt_seat_send_keyboard_leave(struct vt_seat_t *seat);

void vt_seat_send_pointer_leave(struct vt_seat_t *seat);

void vt_seat_set_keyboard_focus(struct vt_seat_t    *seat,
                                struct vt_surface_t *surface);

void vt_seat_set_pointer_focus(struct vt_seat_t    *seat,
                               struct vt_surface_t *surf, double sx, double sy);

bool vt_seat_terminate(struct vt_seat_t *seat);

void vt_seat_refresh_keymap(struct vt_seat_t *seat);

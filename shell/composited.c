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

#include "config.h"
#include <vortex-client/render.h>
#include <wayland-client.h>

#if VT_HAS_OPENGL
#include <EGL/egl.h>
#include <wayland-egl.h>
#endif

#if VT_HAS_VULKAN
#include <runara/vulkan.h>
#include <vulkan/vulkan_wayland.h>
#endif

#include <linux/input-event-codes.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <errno.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

struct shell_t {
  struct vt_state_t  *state;
  struct vt_window_t *target;
  struct desktop     *desktop;
  bool                dirty, pending, quit;
};

struct renderer {
  struct wl_display  *display;
  struct wl_region   *empty_input;
  struct rn_state_t  *runara;
  struct vt_render_t *imports;
  bool                vulkan;
#if VT_HAS_OPENGL
  EGLDisplay egl;
  EGLConfig  config;
  EGLContext context;
#endif
};

struct target {
  struct vt_output_t        *output;
  struct wl_surface         *surface;
  struct rn_damage_target_t *damage;
  uint32_t                   width, height;
#if VT_HAS_VULKAN
  struct rn_vk_managed_surface_t *vk;
#endif
#if VT_HAS_OPENGL
  struct wl_egl_window *window;
  EGLSurface            egl;
#endif
};

/* The protocol delivers one batch at a time, in physical output pixels. */
struct output {
  struct wl_list          link;
  struct target           target;
  struct rn_damage_rect_t rects[64];
  size_t                  count;
  uint32_t                serial;
  bool                    active, redraw;
};

struct window {
  struct wl_list      link, views;
  struct vt_window_t *handle;
};

struct view {
  struct wl_list           link;
  struct vt_surface_t     *surface;
  struct vt_render_image_t texture;
  struct rn_rect_t         rect;
  uint32_t                 order;
  bool                     visible, requested, retained;
};

struct desktop {
  struct renderer renderer;
  struct wl_list  outputs, windows;
  bool            enabled, failed;
};

#if VT_HAS_VULKAN
static const char *const *instance_extensions(void *data, uint32_t *count) {
  (void)data;
  static const char *const names[] = {VK_KHR_SURFACE_EXTENSION_NAME,
                                      VK_KHR_WAYLAND_SURFACE_EXTENSION_NAME};
  *count = 2;
  return names;
}

static VkResult create_surface(void *data, VkInstance instance,
                               VkSurfaceKHR *surface) {
  struct target                      *target = data;
  const VkWaylandSurfaceCreateInfoKHR info = {
      .sType = VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR,
      .display = wl_proxy_get_display((struct wl_proxy *)target->surface),
      .surface = target->surface,
  };
  return vkCreateWaylandSurfaceKHR(instance, &info, NULL, surface);
}

static void framebuffer_size(void *data, uint32_t *width, uint32_t *height) {
  struct target *target = data;
  *width = target->width;
  *height = target->height;
}

static bool init_vulkan(struct renderer *r, void (*prepare_frame)(void *),
                        void            *user) {
  const struct rn_vk_init_options_t vk = {
      .user = user,
      .instance_extensions = instance_extensions,
      .prepare_frame = prepare_frame,
      .enable_dmabuf_import = true,
      .enable_render_fence_export = true,
  };
  r->runara = rn_state_init(&(struct rn_init_options_t){
      .render_backend = RN_RENDER_BACKEND_VULKAN,
      .enable_damage = true,
      .vk_options = &vk,
  });

  if (!r->runara)
    return false;

  const struct rn_vk_dmabuf_format_t *formats;
  size_t                              count;

  if (rn_vk_dmabuf_formats(r->runara, &formats, &count) == RN_OK && count)
    r->imports = vt_render_init(
        &(struct vt_renderer_init_options_t){.runara = r->runara});

  if (!r->imports) {
    rn_state_fini(r->runara);
    r->runara = NULL;
    return false;
  }
  r->vulkan = true;
  return true;
}
#endif

#if VT_HAS_OPENGL
static bool init_egl(struct renderer *r) {
  r->egl = eglGetDisplay((EGLNativeDisplayType)r->display);

  if (!eglInitialize(r->egl, NULL, NULL) || !eglBindAPI(EGL_OPENGL_API))
    return false;

  const EGLint config[] = {
      EGL_SURFACE_TYPE,
      EGL_WINDOW_BIT,
      EGL_RENDERABLE_TYPE,
      EGL_OPENGL_BIT,
      EGL_STENCIL_SIZE,
      8,
      EGL_RED_SIZE,
      8,
      EGL_GREEN_SIZE,
      8,
      EGL_BLUE_SIZE,
      8,
      EGL_NONE,
  };
  EGLint count;

  if (!eglChooseConfig(r->egl, config, &r->config, 1, &count) || !count)
    return false;

  const EGLint attrs[] = {
      EGL_CONTEXT_MAJOR_VERSION,
      3,
      EGL_CONTEXT_MINOR_VERSION,
      3,
      EGL_CONTEXT_OPENGL_PROFILE_MASK,
      EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT,
      EGL_NONE,
  };
  r->context = eglCreateContext(r->egl, r->config, EGL_NO_CONTEXT, attrs);
  return r->context != EGL_NO_CONTEXT;
}

static bool select_egl(struct renderer *r, struct target *target) {
  if (!target->window) {
    target->window =
        wl_egl_window_create(target->surface, target->width, target->height);

    if (!target->window)
      return false;
    target->egl = eglCreateWindowSurface(
        r->egl, r->config, (EGLNativeWindowType)target->window, NULL);
  }

  if (target->egl == EGL_NO_SURFACE)
    return false;

  if (eglGetCurrentSurface(EGL_DRAW) != target->egl &&
      !eglMakeCurrent(r->egl, target->egl, target->egl, r->context))
    return false;

  if (target->damage)
    return true;

  if (!r->runara) {
    r->runara = rn_state_init(&(struct rn_init_options_t){
        .render_backend = RN_RENDER_BACKEND_OPENGL,
        .enable_damage = true,
        .gl_load_proc = (rn_gl_load_proc)eglGetProcAddress,
    });

    if (!r->runara)
      return false;
    r->imports = vt_render_init(
        &(struct vt_renderer_init_options_t){.runara = r->runara});

    if (!r->imports)
      return false;
  }
  eglSwapInterval(r->egl, 0);
  return rn_gl_egl_damage_target_create(r->runara, r->egl, target->egl,
                                        &target->damage) == RN_OK;
}
#endif

/* An empty input region lets the server hit-test its ordinary desktop. */
static void global(void *data, struct wl_registry *registry, uint32_t id,
                   const char *interface, uint32_t version) {
  (void)version;
  struct renderer *r = data;

  if (strcmp(interface, wl_compositor_interface.name))
    return;
  struct wl_compositor *compositor =
      wl_registry_bind(registry, id, &wl_compositor_interface, 1);

  if (compositor) {
    r->empty_input = wl_compositor_create_region(compositor);
    wl_compositor_destroy(compositor);
  }
}

static void global_remove(void *data, struct wl_registry *registry,
                          uint32_t id) {
  (void)data;
  (void)registry;
  (void)id;
}

static bool renderer_init(struct renderer *r, struct vt_state_t *state,
                          void (*prepare_frame)(void *), void   *user) {
  r->display = vt_get_display(state);
  struct wl_registry *registry = wl_display_get_registry(r->display);

  if (!registry)
    return false;
  static const struct wl_registry_listener listener = {global, global_remove};
  wl_registry_add_listener(registry, &listener, r);
  int result = wl_display_roundtrip(r->display);
  wl_registry_destroy(registry);

  if (result < 0 || !r->empty_input)
    return false;

#if VT_HAS_VULKAN
  if (prepare_frame && init_vulkan(r, prepare_frame, user))
    return true;
#else
  (void)prepare_frame;
  (void)user;
#endif
#if VT_HAS_OPENGL
  return init_egl(r);
#else
  return false;
#endif
}

static bool target_select(struct renderer *r, struct target *target) {
  if (!target->surface) {
    target->surface = vt_output_get_surface(target->output);

    if (!target->surface)
      return false;
    wl_surface_set_input_region(target->surface, r->empty_input);
  }

#if VT_HAS_VULKAN
  if (r->vulkan) {
    if (!target->vk) {
      const struct rn_vk_surface_impl_t impl = {
          .user = target,
          .create_vk_surface = create_surface,
          .framebuffer_size = framebuffer_size,
          /* the server already paces damage on this output's page flips */
          .disable_vsync = true,
          .allow_vsync_fallback = true,
      };

      if (rn_vk_surface_create(r->runara, &impl, &target->vk) != RN_OK ||
          rn_damage_target_create(r->runara, NULL, &target->damage) != RN_OK)
        return false;
    }
    rn_vk_surface_set_current(r->runara, target->vk);
  }
#endif
#if VT_HAS_OPENGL
  if (!r->vulkan && !select_egl(r, target))
    return false;
#endif
  rn_canvas_set_bounds(
      r->runara, &(struct rn_box_u32_t){0, 0, target->width, target->height});
  return rn_damage_target_set(r->runara, target->damage) == RN_OK;
}

static void target_fini(struct renderer *r, struct target *target) {
  if (target->damage)
    rn_damage_target_destroy(r->runara, target->damage);
#if VT_HAS_VULKAN
  if (target->vk)
    rn_vk_surface_destroy(r->runara, target->vk);
#endif
#if VT_HAS_OPENGL
  if (target->egl && eglGetCurrentSurface(EGL_DRAW) == target->egl)
    eglMakeCurrent(r->egl, EGL_NO_SURFACE, EGL_NO_SURFACE, r->context);

  if (target->egl)
    eglDestroySurface(r->egl, target->egl);

  if (target->window)
    wl_egl_window_destroy(target->window);
#endif
  *target = (struct target){.output = target->output};
}

static void renderer_fini(struct renderer *r) {
  if (r->imports)
    vt_render_fini(r->imports);

  if (r->runara)
    rn_state_fini(r->runara);
#if VT_HAS_OPENGL
  if (r->egl) {
    eglMakeCurrent(r->egl, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);

    if (r->context)
      eglDestroyContext(r->egl, r->context);
    eglTerminate(r->egl);
  }
#endif
  if (r->empty_input)
    wl_region_destroy(r->empty_input);
  *r = (struct renderer){0};
}

static void prepare_frame(void *data) {
  struct desktop  *desktop = data;
  struct renderer *r = &desktop->renderer;
  struct window   *window;

  wl_list_for_each(window, &desktop->windows, link) {
    struct view *view;

    wl_list_for_each(view, &window->views, link) {
      /* Vulkan knows the selected image's repair region at this point. */
      if (!view->visible ||
          (r->vulkan && !rn_damage_intersects(r->runara, view->rect)))
        continue;

      if (vt_render_import(r->imports, vt_surface_get_buffer(view->surface),
                           &view->texture) != RN_OK) {
        desktop->failed = true;
        return;
      }
    }
  }
}

static bool desktop_init(struct shell_t *shell) {
  struct desktop *desktop = calloc(1, sizeof(*desktop));

  if (!desktop)
    return false;
  shell->desktop = desktop;
  wl_list_init(&desktop->outputs);
  wl_list_init(&desktop->windows);
  desktop->enabled =
      renderer_init(&desktop->renderer, shell->state, prepare_frame, desktop);
  return true;
}

static void desktop_add(struct shell_t *shell, struct vt_window_t *handle) {
  struct window *window = calloc(1, sizeof(*window));

  if (!window) {
    shell->desktop->failed = true;
    return;
  }
  window->handle = handle;
  wl_list_init(&window->views);
  wl_list_insert(shell->desktop->windows.prev, &window->link);
  vt_window_set_data(handle, window);
}

static void desktop_raise(struct shell_t *shell, struct vt_window_t *handle) {
  struct window *window = vt_window_get_data(handle);

  if (window) {
    wl_list_remove(&window->link);
    wl_list_insert(shell->desktop->windows.prev, &window->link);
  }
}

static void remove_view(struct view *view) {
  vt_render_release(&view->texture);
  wl_list_remove(&view->link);
  free(view);
}

static void desktop_remove(struct vt_window_t *handle) {
  struct window *window = vt_window_get_data(handle);

  if (!window)
    return;
  struct view *view, *next;

  wl_list_for_each_safe(view, next, &window->views, link) remove_view(view);
  wl_list_remove(&window->link);
  vt_window_set_data(handle, NULL);
  free(window);
}

static void desktop_surface_changed(struct vt_window_t  *handle,
                                    struct vt_surface_t *surface, bool closed,
                                    void *data) {
  struct shell_t *shell = data;
  struct window  *window = vt_window_get_data(handle);

  if (!window)
    return;

  struct view *view = NULL, *item;

  wl_list_for_each(item, &window->views, link) {
    if (item->surface == surface) {
      view = item;
      break;
    }
  }

  if (closed) {
    if (view)
      remove_view(view);
    return;
  }

  uint32_t order = vt_surface_get_order(surface);

  if (!view) {
    view = calloc(1, sizeof(*view));

    if (!view) {
      shell->desktop->failed = true;
      return;
    }
    view->surface = surface;
  } else {
    struct vt_buffer_t *buffer = vt_surface_get_buffer(surface);

    if (buffer && buffer != view->texture.buffer) {
      /* Keep a refreshed static image until the producer updates it. */
      view->retained = view->requested;
      view->requested = false;
    }
    /* A hidden view might never reach the next draw. */

    if (!view->visible && view->texture.buffer != buffer)
      vt_render_release(&view->texture);

    if (view->order == order)
      return;
    wl_list_remove(&view->link);
  }

  /* Subsurfaces may be below their parent. Creation order is insufficient. */
  view->order = order;
  struct wl_list *position = &window->views;

  wl_list_for_each(item, &window->views, link) {
    if (item->order > order)
      break;
    position = &item->link;
  }
  wl_list_insert(position, &view->link);
}

static struct output *find_output(struct desktop     *desktop,
                                  struct vt_output_t *handle) {
  struct output *output;

  wl_list_for_each(output, &desktop->outputs, link) {
    if (output->target.output == handle)
      return output;
  }
  return NULL;
}

static void desktop_output_configured(struct vt_output_t *handle, void *data) {
  struct desktop *desktop = ((struct shell_t *)data)->desktop;
  struct output  *output = find_output(desktop, handle);

  if (!output) {
    output = calloc(1, sizeof(*output));

    if (!output) {
      desktop->failed = true;
      return;
    }
    output->target.output = handle;
    wl_list_insert(&desktop->outputs, &output->link);
  }

  uint32_t width, height;
  vt_output_get_size(handle, &width, &height);

  if (width != output->target.width || height != output->target.height)
    target_fini(&desktop->renderer, &output->target);
  output->target.width = width;
  output->target.height = height;
  output->serial = 0;
  output->redraw = true;
}

static void desktop_output_removed(struct vt_output_t *handle, void *data) {
  struct desktop *desktop = ((struct shell_t *)data)->desktop;
  struct output  *output = find_output(desktop, handle);

  if (output) {
    target_fini(&desktop->renderer, &output->target);
    wl_list_remove(&output->link);
    free(output);
  }
}

static void desktop_damage(struct vt_output_t *handle, uint32_t serial,
                           const struct vt_geometry_t *rects, size_t count,
                           void *data) {
  struct desktop *desktop = ((struct shell_t *)data)->desktop;
  struct output  *output = find_output(desktop, handle);

  if (!output || !output->active)
    return;

  /* The callback's array expires on return. A full redraw covers overflow. */
  output->serial = serial;
  output->count = count <= 64 ? count : 0;

  for (size_t i = 0; i < output->count; i++)
    output->rects[i] = (struct rn_damage_rect_t){
        rects[i].x, rects[i].y, rects[i].width, rects[i].height};
}

static bool fullscreen(struct desktop *desktop, struct vt_geometry_t screen) {
  struct window *window;

  wl_list_for_each(window, &desktop->windows, link) {
    if (vt_window_is_minimized(window->handle) ||
        vt_window_get_mode(window->handle) != VT_WINDOW_FULLSCREEN)
      continue;
    struct vt_geometry_t box = vt_window_get_geometry(window->handle);

    if (box.x < (int64_t)screen.x + screen.width &&
        (int64_t)box.x + box.width > screen.x &&
        box.y < (int64_t)screen.y + screen.height &&
        (int64_t)box.y + box.height > screen.y)
      return true;
  }
  return false;
}

static struct rn_rect_t destination(struct target       *target,
                                    struct vt_geometry_t screen,
                                    struct vt_geometry_t window,
                                    struct vt_geometry_t surface) {
  double sx = (double)target->width / screen.width;
  double sy = (double)target->height / screen.height;
  double x = (double)window.x + surface.x - screen.x;
  double y = (double)window.y + surface.y - screen.y;
  double left = round(x * sx), top = round(y * sy);
  return (struct rn_rect_t){left, top, round((x + surface.width) * sx) - left,
                            round((y + surface.height) * sy) - top};
}

/* The stream describes the viewport in transformed buffer pixels. */
static struct rn_image_t mapped_image(struct view                *view,
                                      struct vt_surface_mapping_t map) {
  struct rn_image_t image = view->texture.image;
  float x1 = map.x, y1 = map.y, x2 = map.x + map.width, y2 = map.y + map.height;
  float w = image.width, h = image.height;
  image.swap_uv_axes = map.transform & 1;

  if (map.transform & WL_OUTPUT_TRANSFORM_FLIPPED) {
    float width = image.swap_uv_axes ? h : w;
    x1 = width - x1;
    x2 = width - x2;
  }

  for (int i = 0; i < 2; i++) {
    float x = i ? x2 : x1, y = i ? y2 : y1;

    switch (map.transform & 3) {
    case WL_OUTPUT_TRANSFORM_90:
      image.uv[2 * i] = y / w;
      image.uv[2 * i + 1] = 1 - x / h;
      break;
    case WL_OUTPUT_TRANSFORM_180:
      image.uv[2 * i] = 1 - x / w;
      image.uv[2 * i + 1] = 1 - y / h;
      break;
    case WL_OUTPUT_TRANSFORM_270:
      image.uv[2 * i] = 1 - y / w;
      image.uv[2 * i + 1] = x / h;
      break;
    default:
      image.uv[2 * i] = x / w;
      image.uv[2 * i + 1] = y / h;
      break;
    }
  }
  return image;
}

/* Buffer age can expand the repair region. Resolve missing views before
 * beginning the frame so a stationary window is never painted over. */
static bool layout(struct desktop *desktop, struct target *target,
                   struct vt_geometry_t screen, bool *queued) {
  bool           ready = true;
  struct window *window;

  wl_list_for_each(window, &desktop->windows, link) {
    struct vt_geometry_t box = vt_window_get_geometry(window->handle);
    bool                 minimized = vt_window_is_minimized(window->handle);
    struct view         *view;

    wl_list_for_each(view, &window->views, link) {
      struct rn_rect_t rect = destination(
          target, screen, box, vt_surface_get_geometry(view->surface));
      view->rect = rect;
      view->visible = !minimized && rect.width > 0 && rect.height > 0 &&
                      rect.x < target->width && rect.y < target->height &&
                      rect.x + rect.width > 0 && rect.y + rect.height > 0;

      if (!view->visible || vt_surface_get_buffer(view->surface))
        continue;
      ready = false;

      if (!view->requested) {
        view->requested = vt_surface_request_buffer(view->surface);
        *queued |= view->requested;
      }
    }
  }
  return ready;
}

/* Buffer age can expand the repair beyond this commit's damage. Start at
 * the frontmost opaque view that will overwrite every pixel needing repair. */
static struct view *covering_view(struct desktop *desktop) {
  struct rn_state_t      *rn = desktop->renderer.runara;
  struct rn_damage_rect_t rect;

  if (!rn_get_frame_damage_rect(rn, 0, &rect))
    return NULL;

  double left = rect.x, top = rect.y;
  double right = left + rect.width, bottom = top + rect.height;

  for (size_t i = 1; rn_get_frame_damage_rect(rn, i, &rect); ++i) {
    left = fmin(left, rect.x);
    top = fmin(top, rect.y);
    right = fmax(right, (double)rect.x + rect.width);
    bottom = fmax(bottom, (double)rect.y + rect.height);
  }

  struct window *window;

  wl_list_for_each_reverse(window, &desktop->windows, link) {
    struct view *view;

    wl_list_for_each_reverse(view, &window->views, link) {
      if (view->visible && view->rect.x <= left && view->rect.y <= top &&
          view->rect.x + view->rect.width >= right &&
          view->rect.y + view->rect.height >= bottom &&
          vt_surface_is_opaque(view->surface) &&
          vt_surface_get_mapping(view->surface).alpha == UINT32_MAX)
        return view;
    }
  }
  return NULL;
}

static bool draw(struct desktop *desktop, struct output *output) {
  struct renderer *r = &desktop->renderer;

  if (!target_select(r, &output->target))
    return false;
  struct rn_state_t *rn = r->runara;

  if (!r->vulkan)
    prepare_frame(desktop);

  /* Runara expands the repair region for the selected swapchain image. */
  const struct rn_damage_t damage = {output->rects, output->count};
  bool partial = output->active && !output->redraw && output->count;

  if (desktop->failed ||
      rn_set_frame_damage(rn, partial ? &damage : NULL) != RN_OK ||
      rn_begin(rn) != RN_OK)
    return false;

  if (desktop->failed) {
    rn_end(rn);
    return false;
  }

  const float  gray = 0x18 / 255.0f;
  struct view *first = covering_view(desktop);
  bool         ok = first || rn_clear_color(
                         rn, (struct rn_color_t){gray, gray, gray, 1}) == RN_OK;
  struct window *window;

  wl_list_for_each(window, &desktop->windows, link) {
    struct view *view;

    wl_list_for_each(view, &window->views, link) {
      if (first && first != view)
        continue;
      first = NULL;

      if (!view->visible || !rn_damage_intersects(rn, view->rect))
        continue;
      struct vt_surface_mapping_t map = vt_surface_get_mapping(view->surface);
      struct rn_image_t           image = mapped_image(view, map);
      image.opaque |= vt_surface_is_opaque(view->surface);
      struct rn_color_t tint = {1, 1, 1, map.alpha / (float)UINT32_MAX};

      if (rn_draw_texture(rn, &image, view->rect, tint) != RN_OK)
        ok = false;
    }
  }

  /* The WSI swap commits the buffer. Acknowledge on that same commit. */
  if (ok && output->serial && !rn_frame_skipped(rn))
    ok = vt_output_ack_damage(output->target.output, output->serial);

  if (rn_end(rn) != RN_OK || !ok || rn_frame_skipped(rn))
    return false;
  output->serial = 0;
  output->redraw = false;
  output->active = true;
  return true;
}

static void hand_back(struct output *output) {
  if (output->active)
    vt_output_present_damage(output->target.output, NULL, 0, NULL, 0);
  output->active = false;
  output->serial = 0;
}

static void release_textures(struct desktop *desktop, bool all) {
  struct window *window;

  wl_list_for_each(window, &desktop->windows, link) {
    struct view *view;

    wl_list_for_each(view, &window->views, link) {
      struct vt_buffer_t            *buffer = view->texture.buffer;
      const struct vt_buffer_info_t *info = vt_buffer_get_info(buffer);

      if (!all && (!info || !info->dmabuf || view->retained))
        continue;

      if (!all && buffer == vt_surface_get_buffer(view->surface))
        vt_surface_drop_buffer(view->surface);

      if (!vt_render_release(&view->texture))
        desktop->failed = true;
    }
  }
}

static void stop_renderer(struct desktop *desktop) {
  release_textures(desktop, true);
  struct output *output;

  wl_list_for_each(output, &desktop->outputs, link) {
    hand_back(output);
    target_fini(&desktop->renderer, &output->target);
    vt_output_get_size(output->target.output, &output->target.width,
                       &output->target.height);
  }
  renderer_fini(&desktop->renderer);
  desktop->enabled = false;
}

static bool desktop_update(struct shell_t *shell) {
  struct desktop *desktop = shell->desktop;

  if (!desktop->enabled)
    return false;

  if (desktop->failed) {
    stop_renderer(desktop);
    return true;
  }

  bool           submitted = false, active = false, queued = false;
  struct output *output;

  wl_list_for_each(output, &desktop->outputs, link) {
    struct vt_geometry_t screen = vt_output_get_geometry(output->target.output);

    if (!output->target.width || !output->target.height || screen.width <= 0 ||
        screen.height <= 0 || fullscreen(desktop, screen)) {
      if (output->active) {
        hand_back(output);
        submitted = true;
      }
      continue;
    }
    active = true;

    if (output->active && !output->redraw && !output->serial)
      continue;

    if (!layout(desktop, &output->target, screen, &queued))
      continue;

    if (!draw(desktop, output)) {
      bool retry = desktop->renderer.vulkan;
      stop_renderer(desktop);

      if (retry) {
        desktop->failed = false;
        desktop->enabled =
            renderer_init(&desktop->renderer, shell->state, NULL, NULL);
      }

      if (!desktop->enabled)
        fprintf(stderr, "vortex: using built-in composition\n");
      return true;
    }
    submitted = true;
  }

  if (submitted)
    release_textures(desktop, !active);
  return submitted || queued;
}

static void desktop_fini(struct shell_t *shell) {
  struct desktop *desktop = shell->desktop;

  if (!desktop)
    return;
  struct window *window, *next;

  wl_list_for_each_safe(window, next, &desktop->windows, link)
      desktop_remove(window->handle);
  struct output *output, *tmp;

  wl_list_for_each_safe(output, tmp, &desktop->outputs, link)
      desktop_output_removed(output->target.output, shell);
  renderer_fini(&desktop->renderer);
  free(desktop);
}

static volatile sig_atomic_t stopping;

static void _focus(struct shell_t *shell, struct vt_window_t *window,
                   bool raise) {
  if (raise) {
    vt_window_raise(window);
    desktop_raise(shell, window);
  }

  vt_focus(shell->state, window);
  shell->target = window;
  shell->dirty = true;
}

static void _restore_focus(struct shell_t *shell, struct vt_window_t *skip) {
  /* the window we're minimizing is still in the history until the next commit
   */
  struct vt_window_t *recent = NULL;

  while ((recent = vt_get_recent_window(shell->state, recent))) {
    if (recent != skip && !vt_window_is_minimized(recent)) {
      _focus(shell, recent, false);
      return;
    }
  }

  _focus(shell, NULL, false);
}

static void _added(struct vt_window_t *window, void *data) {
  desktop_add(data, window);

  if (!vt_window_is_minimized(window))
    _focus(data, window, false);
}

static void _closed(struct vt_window_t *window, void *data) {
  struct shell_t *shell = data;
  desktop_remove(window);

  if (shell->target == window || !shell->target)
    _restore_focus(shell, window);
}

static void _hover(struct vt_window_t *window, void *data) {
  struct shell_t *shell = data;

  if (window && window != shell->target)
    _focus(shell, window, false);
}

static void _button(struct vt_window_t *window, uint32_t serial,
                    uint32_t button, bool pressed, void *data) {
  (void)serial;
  (void)button;

  if (pressed)
    _focus(data, window, true);
}

static void _activate(struct vt_window_t *window, void *data) {
  if (vt_window_is_minimized(window))
    vt_window_set_minimized(window, false);

  _focus(data, window, true);
}

static void _mode(struct vt_window_t *window, enum vt_window_mode_t mode,
                  struct wl_output *output, void *data) {
  struct shell_t *shell = data;
  vt_window_set_mode(window, mode, output);
  shell->dirty = true;
}

static void _minimize(struct vt_window_t *window, void *data) {
  struct shell_t *shell = data;
  vt_window_set_minimized(window, true);
  shell->dirty = true;

  if (shell->target == window)
    _restore_focus(shell, window);
}

static void _interact(struct vt_window_t *window, uint32_t serial,
                      uint32_t edges, void *data) {
  if (!window || vt_window_get_mode(window) != VT_WINDOW_NORMAL)
    return;

  /* once the server has the press serial it can handle the whole drag */
  _focus(data, window, true);
  vt_window_begin_interaction(window, serial, edges);
}

static void _done(uint32_t serial, void *data) {
  struct shell_t *shell = data;

  if (!serial)
    return;

  shell->pending = false;
  /* a newer focus request may already be waiting for this ack */

  if (!shell->dirty)
    shell->target = vt_get_focused_window(shell->state);
}

static void _drag(enum vt_binding_event_t          event,
                  const struct vt_pointer_event_t *pointer, void *data) {
  if (event == VT_BINDING_PRESSED)
    _interact(pointer->window, pointer->serial, 0, data);
}

static void _resize(enum vt_binding_event_t          event,
                    const struct vt_pointer_event_t *pointer, void *data) {
  if (event == VT_BINDING_PRESSED)
    _interact(pointer->window, pointer->serial,
              VT_RESIZE_BOTTOM | VT_RESIZE_RIGHT, data);
}

static void _close(enum vt_binding_event_t event, void *data) {
  struct shell_t *shell = data;

  if (event == VT_BINDING_PRESSED && shell->target) {
    vt_window_close(shell->target);
    shell->dirty = true;
  }
}

static void _terminal(enum vt_binding_event_t event, void *data) {
  struct shell_t *shell = data;

  if (event != VT_BINDING_PRESSED)
    return;

  pid_t pid = fork();

  if (pid < 0) {
    perror("vortex: fork");
    return;
  }

  if (pid > 0)
    return;

  /* the server may itself be running inside another Wayland session */
  sigset_t mask;
  sigemptyset(&mask);
  sigprocmask(SIG_SETMASK, &mask, NULL);
  unsetenv("WAYLAND_SOCKET");

  if (setenv("WAYLAND_DISPLAY", vt_get_socket_name(shell->state), 1) == 0)
    execlp("sh", "sh", "-c", "exec ${TERMINAL:-weston-terminal}", (char *)NULL);

  perror("vortex: terminal");
  _exit(1);
}

static void _quit(enum vt_binding_event_t event, void *data) {
  struct shell_t *shell = data;

  if (event == VT_BINDING_PRESSED)
    shell->quit = true;
}

static bool _setup(struct shell_t *shell) {
  const struct vt_listener_t listener = {
      .window_added = _added,
      .window_closed = _closed,
      .pointer_focus_changed = _hover,
      .button = _button,
      .activate_requested = _activate,
      .mode_requested = _mode,
      .minimize_requested = _minimize,
      .interaction_requested = _interact,
      .done = _done,
      .surface_changed = desktop_surface_changed,
      .output_configured = desktop_output_configured,
      .output_removed = desktop_output_removed,
      .output_damage = desktop_damage,
  };

  struct vt_state_t *state = shell->state;
  shell->dirty = true; /* the first commit enables the pointer bindings */
  return vt_set_listener(state, &listener, shell) &&
         vt_bind_key(state, XKB_KEY_Escape, VT_MOD_ALT, _quit, shell) &&
         vt_bind_key(state, XKB_KEY_e, VT_MOD_ALT, _terminal, shell) &&
         vt_bind_key(state, XKB_KEY_q, VT_MOD_ALT, _close, shell) &&
         vt_bind_pointer(state, BTN_LEFT, VT_MOD_ALT, _drag, shell) &&
         vt_bind_pointer(state, BTN_RIGHT, VT_MOD_ALT, _resize, shell);
}

static void _signal(int sig) {
  if (sig == SIGCHLD) {
    int saved = errno;

    while (waitpid(-1, NULL, WNOHANG) > 0) {
    }

    errno = saved;
    return;
  }

  stopping = 1;
}

static bool _run(struct shell_t *shell) {
  struct sigaction action = {.sa_handler = _signal};

  if (sigaction(SIGINT, &action, NULL) < 0 ||
      sigaction(SIGTERM, &action, NULL) < 0 ||
      sigaction(SIGCHLD, &action, NULL) < 0)
    return false;

  /* let ppoll unblock signals atomically so we can't sleep through a quit */
  sigset_t mask, previous;
  sigemptyset(&mask);
  sigaddset(&mask, SIGINT);
  sigaddset(&mask, SIGTERM);

  if (sigprocmask(SIG_BLOCK, &mask, &previous) < 0)
    return false;

  while (!stopping && !shell->quit) {
    if (vt_poll(shell->state) < 0)
      return false;

    if (shell->quit)
      break;

    bool presented = desktop_update(shell);

    /* bundle everything from this dispatch and keep just one commit in flight
     */
    if (shell->dirty && !shell->pending) {
      if (!vt_commit(shell->state))
        return false;

      shell->dirty = false;
      shell->pending = true;
      continue;
    }

    /* Flush new Wayland requests before waiting for the next damage batch. */
    if (presented)
      continue;

    struct pollfd fd = {.fd = vt_get_fd(shell->state),
                        .events = vt_get_poll_events(shell->state)};

    if (ppoll(&fd, 1, NULL, &previous) < 0 && errno != EINTR)
      return false;
  }

  return true;
}

static const char *_server_path(char *path, size_t size) {
  ssize_t len = readlink("/proc/self/exe", path, size - 1);

  if (len > 0 && (size_t)len < size - 1) {
    path[len] = '\0';
    char *name = strrchr(path, '/') + 1;

    if (size - (name - path) >= sizeof("vortex-server")) {
      strcpy(name, "vortex-server");

      if (access(path, X_OK) == 0)
        return path;
    }
  }

  return "vortex-server";
}

int main(int argc, char **argv) {
  char        path[PATH_MAX];
  const char *server = _server_path(path, sizeof(path));

  for (int i = 1; i < argc; i++) {
    /* help and version exit before the server can send its socket name */
    if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help") ||
        !strcmp(argv[i], "-v") || !strcmp(argv[i], "--version")) {
      execvp(server, argv);
      perror("vortex: server");
      return 1;
    }
  }

  struct vt_init_options_t options = {
      .server_path = server,
      .server_args = (const char *const *)(argv + 1),
  };
  struct shell_t shell = {.state = vt_state_init(&options)};

  if (!shell.state) {
    perror("vortex: server");
    return 1;
  }

  bool ok = desktop_init(&shell) && _setup(&shell) && _run(&shell);

  if (!ok)
    perror("vortex: shell");

  desktop_fini(&shell);
  vt_state_fini(shell.state);
  return ok ? 0 : 1;
}

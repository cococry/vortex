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

#include "wl_fixes.h"
#include "src/core/core_types.h"

#include <wayland-server.h>

#ifdef WL_FIXES_DESTROY_REGISTRY_SINCE_VERSION
static void _fixes_destroy(struct wl_client *client, struct wl_resource *res);

static void _fixes_destroy_registry(struct wl_client   *client,
                                    struct wl_resource *res,
                                    struct wl_resource *registry);

static void _fixes_bind(struct wl_client *client, void *data, uint32_t version,
                        uint32_t id);

#ifdef WL_FIXES_ACK_GLOBAL_REMOVE_SINCE_VERSION
static void _fixes_ack_global_remove(struct wl_client   *client,
                                     struct wl_resource *res,
                                     struct wl_resource *registry,
                                     uint32_t            name);
#endif

static const struct wl_fixes_interface fixes_impl = {
    .destroy = _fixes_destroy,
    .destroy_registry = _fixes_destroy_registry,
#ifdef WL_FIXES_ACK_GLOBAL_REMOVE_SINCE_VERSION
    .ack_global_remove = _fixes_ack_global_remove,
#endif
};

static void _fixes_destroy(struct wl_client *client, struct wl_resource *res) {
  (void)client;
  wl_resource_destroy(res);
}

static void _fixes_destroy_registry(struct wl_client   *client,
                                    struct wl_resource *res,
                                    struct wl_resource *registry) {
  (void)client;
  (void)res;
  wl_resource_destroy(registry);
}

static void _fixes_bind(struct wl_client *client, void *data, uint32_t version,
                        uint32_t id) {
  (void)data;
  struct wl_resource *res =
      wl_resource_create(client, &wl_fixes_interface, version, id);

  if (!res) {
    wl_client_post_no_memory(client);
    return;
  }

  wl_resource_set_implementation(res, &fixes_impl, NULL, NULL);
}

#ifdef WL_FIXES_ACK_GLOBAL_REMOVE_SINCE_VERSION
static void _fixes_ack_global_remove(struct wl_client   *client,
                                     struct wl_resource *res,
                                     struct wl_resource *registry,
                                     uint32_t            name) {
  (void)client;
  wl_fixes_handle_ack_global_remove(res, registry, name);
}
#endif
#endif

bool vt_proto_wl_fixes_init(struct vt_compositor_t *comp) {
#ifdef WL_FIXES_DESTROY_REGISTRY_SINCE_VERSION
#ifdef WL_FIXES_ACK_GLOBAL_REMOVE_SINCE_VERSION
  const int version = 2;
#else
  const int version = 1;
#endif
  return wl_global_create(comp->wl.dsp, &wl_fixes_interface, version, NULL,
                          _fixes_bind) != NULL;
#else
  (void)comp;
  return true;
#endif
}

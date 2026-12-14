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

#include "single_pixel_buffer.h"
#include "single-pixel-buffer-v1-server-protocol.h"
#include "src/core/buffer.h"
#include "src/core/core_types.h"

#include <stdlib.h>
#include <wayland-server.h>

struct vt_single_pixel_buffer_t {
  uint32_t argb;
  uint32_t format;
};

static void _single_pixel_destroy(struct wl_client *client,
                                  struct wl_resource *res);

static void _single_pixel_buffer_unbind(struct wl_resource *res);

static void _single_pixel_data_destroy(struct vt_buffer_t *buf,
                                       const void *owner, void *data);

static bool _single_pixel_get_shm(struct vt_buffer_t *buf,
                                  struct vt_shm_attr_t *attr);

static void _single_pixel_create(struct wl_client *client,
                                  struct wl_resource *res, uint32_t id,
                                  uint32_t r, uint32_t g, uint32_t b, uint32_t a);

static void _single_pixel_bind(struct wl_client *client, void *data,
                                uint32_t version, uint32_t id);

static const struct wl_buffer_interface pixel_impl = {
    .destroy = _single_pixel_destroy,
};

static const struct vt_buffer_attachment_implementation_t pixel_data_impl = {
    .destroy = _single_pixel_data_destroy,
};

static const struct vt_buffer_implementation_t pixel_buffer_impl = {
    .get_shm = _single_pixel_get_shm,
};

static const struct wp_single_pixel_buffer_manager_v1_interface manager_impl = {
    .destroy = _single_pixel_destroy,
    .create_u32_rgba_buffer = _single_pixel_create,
};

static void _single_pixel_destroy(struct wl_client *client,
                                  struct wl_resource *res) {
  (void)client;
  wl_resource_destroy(res);
}

static void _single_pixel_buffer_unbind(struct wl_resource *res) {
  struct vt_buffer_t *buf = wl_resource_get_user_data(res);
  vt_buffer_unref(&buf);
}

static void _single_pixel_data_destroy(struct vt_buffer_t *buf,
                                       const void *owner, void *data) {
  (void)buf;
  (void)owner;
  free(data);
}

static bool _single_pixel_get_shm(struct vt_buffer_t *buf,
                                  struct vt_shm_attr_t *attr) {
  struct vt_buffer_attachment_t *attachment =
      vt_buffer_find_attachment(buf, NULL, &pixel_data_impl);
  if (!attachment)
    return false;

  struct vt_single_pixel_buffer_t *pixel = attachment->data;
  *attr = (struct vt_shm_attr_t){
      .data = &pixel->argb,
      .size = sizeof(pixel->argb),
      .width = 1,
      .height = 1,
      .stride = sizeof(pixel->argb),
      .format = pixel->format,
  };
  return true;
}

static void _single_pixel_create(struct wl_client *client,
                                  struct wl_resource *res, uint32_t id,
                                  uint32_t r, uint32_t g, uint32_t b, uint32_t a) {
  struct vt_compositor_t *comp = wl_resource_get_user_data(res);
  struct vt_buffer_t *buf = vt_buffer_create(comp, 1, 1, &pixel_buffer_impl);
  struct vt_single_pixel_buffer_t *pixel = malloc(sizeof(*pixel));
  if (!buf || !pixel || !vt_buffer_add_attachment(buf, NULL, pixel, &pixel_data_impl)) {
    free(pixel);
    vt_buffer_unref(&buf);
    wl_resource_post_no_memory(res);
    return;
  }

  /* the renderers use 8-bit premultiplied SHM, so round once when we get the color */
  const uint32_t step = UINT32_MAX / UINT8_MAX;
  pixel->argb = (((uint64_t)a + step / 2) / step << 24) |
                (((uint64_t)r + step / 2) / step << 16) |
                (((uint64_t)g + step / 2) / step << 8) |
                (((uint64_t)b + step / 2) / step);
  pixel->format = a == UINT32_MAX ? WL_SHM_FORMAT_XRGB8888 : WL_SHM_FORMAT_ARGB8888;

  struct wl_resource *buffer = wl_resource_create(client, &wl_buffer_interface, 1, id);
  if (!buffer) {
    vt_buffer_unref(&buf);
    wl_resource_post_no_memory(res);
    return;
  }

  wl_resource_set_implementation(buffer, &pixel_impl, buf,
                                 _single_pixel_buffer_unbind);
}

static void _single_pixel_bind(struct wl_client *client, void *data,
                                uint32_t version, uint32_t id) {
  struct wl_resource *res = wl_resource_create(
      client, &wp_single_pixel_buffer_manager_v1_interface, version, id);
  if (!res) {
    wl_client_post_no_memory(client);
    return;
  }

  wl_resource_set_implementation(res, &manager_impl, data, NULL);
}

bool vt_proto_single_pixel_buffer_init(struct vt_compositor_t *comp) {
  return wl_global_create(comp->wl.dsp, &wp_single_pixel_buffer_manager_v1_interface,
                          1, comp, _single_pixel_bind) != NULL;
}

struct vt_buffer_t *vt_proto_single_pixel_buffer_get(struct wl_resource *res) {
  if (!wl_resource_instance_of(res, &wl_buffer_interface, &pixel_impl))
    return NULL;

  return wl_resource_get_user_data(res);
}

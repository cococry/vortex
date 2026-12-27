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

#include "wl_output.h"
#include "src/core/core_types.h"
#include "surface_outputs.h"
#include "xdg_output.h"

#define _SUBSYS_NAME "WL_OUTPUT"

static void _output_release(struct wl_client *client, struct wl_resource *res);

static void _unbind_resource(struct wl_resource *res);

static void _output_send_state(struct vt_output_t *output,
                               struct wl_resource *res);

static void _bind_output(struct wl_client *client, void *data, uint32_t version,
                         uint32_t id);

static const struct wl_output_interface output_interface = {
    .release = _output_release,
};

static void _output_release(struct wl_client *client, struct wl_resource *res) {
  (void)client;
  wl_resource_destroy(res);
}

static void _unbind_resource(struct wl_resource *res) {
  wl_list_remove(wl_resource_get_link(res));
}

static void _output_send_state(struct vt_output_t *output,
                               struct wl_resource *res) {
  int version = wl_resource_get_version(res);
  wl_output_send_geometry(res, output->x, output->y, output->physical.mm_width,
                          output->physical.mm_height, output->physical.subpixel,
                          output->physical.make, output->physical.model,
                          output->physical.transform);

  if (version >= WL_OUTPUT_SCALE_SINCE_VERSION)
    wl_output_send_scale(res, output->current_scale);

  struct vt_output_mode_t *mode;

  wl_list_for_each(mode, &output->physical.modes, link) {
    wl_output_send_mode(res, mode->flags, mode->width, mode->height,
                        mode->refresh);
  }
}

static void _bind_output(struct wl_client *client, void *data, uint32_t version,
                         uint32_t id) {
  struct wl_resource *res =
      wl_resource_create(client, &wl_output_interface, version, id);

  if (!res) {
    wl_client_post_no_memory(client);
    return;
  }

  struct vt_output_t *output = data;

  if (!output) {
    wl_resource_set_implementation(res, &output_interface, NULL, NULL);
    return;
  }

  wl_list_insert(&output->proto.resources, wl_resource_get_link(res));

  wl_resource_set_implementation(res, &output_interface, output,
                                 _unbind_resource);

  _output_send_state(output, res);

  if (version >= WL_OUTPUT_NAME_SINCE_VERSION)
    wl_output_send_name(res, output->physical.name);

  if (version >= WL_OUTPUT_DESCRIPTION_SINCE_VERSION)
    wl_output_send_description(res, output->physical.model);

  if (version >= WL_OUTPUT_DONE_SINCE_VERSION)
    wl_output_send_done(res);

  vt_proto_surface_outputs_new_resource(output, res);
  VT_TRACE(output->backend->comp->log,
           "Binding wl_output: "
           "output=%p resource=%p client=%p id=%u version=%u "
           "pos=(%d,%d) "
           "physical=%dx%d mm "
           "subpixel=%d "
           "make=\"%s\" "
           "model=\"%s\" "
           "name=\"%s\" "
           "transform=%d "
           "scale=%d "
           "modes=%d",
           (void *)output, (void *)res, (void *)client, id, version, output->x,
           output->y, output->physical.mm_width, output->physical.mm_height,
           output->physical.subpixel,
           output->physical.make ? output->physical.make : "(null)",
           output->physical.model ? output->physical.model : "(null)",
           output->physical.name ? output->physical.name : "(null)",
           output->physical.transform, output->current_scale,
           wl_list_length(&output->physical.modes));
}

bool vt_proto_wl_output_init(struct vt_output_t *output) {
  if (!output || !output->backend)
    return false;
  output->proto.global =
      wl_global_create(output->backend->comp->wl.dsp, &wl_output_interface, 4,
                       output, _bind_output);

  return output->proto.global != NULL;
}

void vt_proto_wl_output_update(struct vt_output_t *output) {
  if (!output->proto.global)
    return;

  struct wl_resource *res;
  wl_resource_for_each(res, &output->proto.resources) {
    _output_send_state(output, res);
  }

  vt_proto_xdg_output_update(output);

  wl_resource_for_each(res, &output->proto.resources) {
    if (wl_resource_get_version(res) >= WL_OUTPUT_DONE_SINCE_VERSION)
      wl_output_send_done(res);
  }
}

void vt_proto_wl_output_fini(struct vt_output_t *output) {
  vt_proto_xdg_output_fini(output);
  vt_proto_surface_outputs_forget_output(output);

  struct wl_resource *res, *tmp;
  wl_resource_for_each_safe(res, tmp, &output->proto.resources) {
    struct wl_list *link = wl_resource_get_link(res);
    wl_list_remove(link);
    wl_list_init(link);
    wl_resource_set_user_data(res, NULL);
  }

  struct wl_global *global = output->proto.global;

  if (!global)
    return;

  output->proto.global = NULL;
  /* a bind can still be in flight, so leave it an inert wl_output */
  wl_global_set_user_data(global, NULL);
#ifdef WL_FIXES_ACK_GLOBAL_REMOVE_SINCE_VERSION
  wl_global_set_withdrawn_listener(global, wl_global_destroy);
#endif
  wl_global_remove(global);
}

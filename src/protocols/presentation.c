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

#define _POSIX_C_SOURCE 200809L
#include "presentation.h"
#include "presentation-time-server-protocol.h"
#include "src/core/core_types.h"
#include "src/core/scene.h"
#include "src/core/surface.h"

#include <stdlib.h>
#include <time.h>
#include <wayland-server.h>

struct vt_presentation_feedback_t {
  struct wl_resource *res;
  struct wl_list      link;
  bool                zero_copy;
};

static void _presentation_destroy(struct wl_client   *client,
                                  struct wl_resource *res);

static void _presentation_feedback_destroy(struct wl_resource *res);

static void _presentation_get_feedback(struct wl_client   *client,
                                       struct wl_resource *res,
                                       struct wl_resource *surface,
                                       uint32_t            id);

static void _presentation_bind(struct wl_client *client, void *data,
                               uint32_t version, uint32_t id);

static const struct wp_presentation_interface presentation_impl = {
    .destroy = _presentation_destroy,
    .feedback = _presentation_get_feedback,
};

static void _presentation_destroy(struct wl_client   *client,
                                  struct wl_resource *res) {
  (void)client;
  wl_resource_destroy(res);
}

static void _presentation_feedback_destroy(struct wl_resource *res) {
  struct vt_presentation_feedback_t *feedback = wl_resource_get_user_data(res);
  wl_list_remove(&feedback->link);
  free(feedback);
}

static void _presentation_get_feedback(struct wl_client   *client,
                                       struct wl_resource *res,
                                       struct wl_resource *surface,
                                       uint32_t            id) {
  struct vt_presentation_feedback_t *feedback = calloc(1, sizeof(*feedback));

  if (!feedback) {
    wl_resource_post_no_memory(res);
    return;
  }

  feedback->res =
      wl_resource_create(client, &wp_presentation_feedback_interface,
                         wl_resource_get_version(res), id);

  if (!feedback->res) {
    free(feedback);
    wl_resource_post_no_memory(res);
    return;
  }

  wl_list_init(&feedback->link);
  wl_resource_set_implementation(feedback->res, NULL, feedback,
                                 _presentation_feedback_destroy);

  struct vt_surface_t *surf = wl_resource_get_user_data(surface);

  if (surf) {
    wl_list_insert(surf->pending.presentation_feedbacks.prev, &feedback->link);
  } else {
    wp_presentation_feedback_send_discarded(feedback->res);
    wl_resource_destroy(feedback->res);
  }
}

static void _presentation_bind(struct wl_client *client, void *data,
                               uint32_t version, uint32_t id) {
  (void)data;
  struct wl_resource *res =
      wl_resource_create(client, &wp_presentation_interface, version, id);

  if (!res) {
    wl_client_post_no_memory(client);
    return;
  }

  wl_resource_set_implementation(res, &presentation_impl, NULL, NULL);
  wp_presentation_send_clock_id(res, CLOCK_MONOTONIC);
}

bool vt_proto_presentation_init(struct vt_compositor_t *comp) {
#ifdef WP_PRESENTATION_FEEDBACK_KIND_FIXED_RATE_SINCE_VERSION
  int version = VT_MIN(wp_presentation_interface.version, 3);
#else
  int version = VT_MIN(wp_presentation_interface.version, 2);
#endif
  return wl_global_create(comp->wl.dsp, &wp_presentation_interface, version,
                          NULL, _presentation_bind) != NULL;
}

void vt_proto_presentation_discard(struct wl_list *feedbacks) {
  struct vt_presentation_feedback_t *feedback, *tmp;

  wl_list_for_each_safe(feedback, tmp, feedbacks, link) {
    wp_presentation_feedback_send_discarded(feedback->res);
    wl_resource_destroy(feedback->res);
  }
}

void vt_proto_presentation_submit(struct vt_output_t *output) {
  struct vt_compositor_t        *comp = output->backend->comp;
  struct vt_presented_surface_t *entry;

  wl_list_for_each(entry, &output->presented_surfaces, link) {
    struct vt_surface_t *surf = entry->surf;

    if (!surf || wl_list_empty(&surf->presentation_feedbacks))
      continue;

    if (!vt_surface_has_role(surf, VT_SURFACE_ROLE_CURSOR) &&
        (vt_scene_node_primary_output(comp, surf->scene_node) != output ||
         !vt_scene_frame_surface_visible(comp->scene, surf)))
      continue;

    bool zero_copy = false;

    for (size_t i = 0; i < comp->scene->n_layers; i++) {
      const struct vt_output_layer_state_t *layer = &comp->scene->layers[i];

      if (layer->surface == surf && layer->accepted &&
          layer->use == surf->current_buf_use) {
        zero_copy = true;
        break;
      }
    }

    struct vt_presentation_feedback_t *feedback;

    wl_list_for_each(feedback, &surf->presentation_feedbacks, link) {
      feedback->zero_copy = zero_copy;
    }

    wl_list_insert_list(output->presentation_feedbacks.prev,
                        &surf->presentation_feedbacks);
    wl_list_init(&surf->presentation_feedbacks);
  }
}

void vt_proto_presentation_presented(struct vt_output_t *output, uint64_t sec,
                                     uint32_t nsec, uint64_t sequence,
                                     bool vsync, bool hardware_completion) {
  if (wl_list_empty(&output->presentation_feedbacks))
    return;

  uint32_t flags = 0;

  if (vsync)
    flags |= WP_PRESENTATION_FEEDBACK_KIND_VSYNC;

  if (hardware_completion)
    flags |= WP_PRESENTATION_FEEDBACK_KIND_HW_COMPLETION;

  uint32_t                           refresh = output->presentation_refresh_ns;
  struct vt_presentation_feedback_t *feedback, *tmp;

  wl_list_for_each_safe(feedback, tmp, &output->presentation_feedbacks, link) {
    struct wl_client   *client = wl_resource_get_client(feedback->res);
    struct wl_resource *res;
    wl_resource_for_each(res, &output->proto.resources) {
      if (wl_resource_get_client(res) == client)
        wp_presentation_feedback_send_sync_output(feedback->res, res);
    }

    uint32_t surface_flags = flags;

    if (feedback->zero_copy)
      surface_flags |= WP_PRESENTATION_FEEDBACK_KIND_ZERO_COPY;

    uint32_t version = wl_resource_get_version(feedback->res);
#ifdef WP_PRESENTATION_FEEDBACK_KIND_FIXED_RATE_SINCE_VERSION
    if (version >= WP_PRESENTATION_FEEDBACK_KIND_FIXED_RATE_SINCE_VERSION &&
        output->presentation_fixed_rate && refresh && vsync)
      surface_flags |= WP_PRESENTATION_FEEDBACK_KIND_FIXED_RATE;
#endif

    uint32_t interval =
        version == 1 && !output->presentation_fixed_rate ? 0 : refresh;
    wp_presentation_feedback_send_presented(feedback->res, sec >> 32, sec, nsec,
                                            interval, sequence >> 32, sequence,
                                            surface_flags);
    wl_resource_destroy(feedback->res);
  }
}

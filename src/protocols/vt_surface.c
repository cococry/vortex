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
#include "vt_surface.h"
#include "core/compositor.h"
#include "core/core_types.h"
#include "core/output.h"
#include "core/scene.h"
#include "core/surface.h"
#include "vt-surface-v1-server-protocol.h"
#include "vt_shell.h"
#include "wl_subcompositor.h"
#include "xdg_shell.h"
#include <drm/drm_fourcc.h>
#include <fcntl.h>
#include <linux/sync_file.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <unistd.h>

struct stream_t {
  struct wl_resource *res, *owner;
  struct vt_window_t *window;
  struct wl_list      link, views;
};

struct snapshot_t {
  struct wl_listener release;
  bool               registered;
  void              *data;
  int                fd;
};

struct view_t {
  struct wl_resource     *res;
  struct stream_t        *stream;
  struct vt_surface_t    *surface;
  struct wl_list          link;
  struct vt_box_t         geometry;
  uint32_t                order;
  bool                    seen, waiting, dirty, opaque;
  struct vt_box_t         damage;
  struct vt_buffer_use_t *sample, *previous;
  struct wl_event_source *expiry;
  struct snapshot_t       snapshots[2];
  struct vt_shm_attr_t    layout;
  struct vt_box_t         previous_damage;
  unsigned                next_snapshot;
  uint64_t                storage[4];
  unsigned                next_storage;
  uint32_t                mapping[6];
  bool                    mapped;
};

static void _destroy(struct wl_client *client, struct wl_resource *res);
static void _lease_destroy(struct wl_resource *res);
static void _release_fence(struct wl_client *client, struct wl_resource *res,
                           int fd);
static void _vt_surface_release_snapshot(struct wl_listener *listener,
                                         void               *data);
static void _vt_surface_clear_snapshots(struct view_t *view);
static bool _vt_surface_patch(struct view_t *view, struct snapshot_t *slot,
                              const struct vt_shm_attr_t *shm);
static int  _vt_surface_snapshot(struct snapshot_t          *slot,
                                 const struct vt_shm_attr_t *shm);
static bool _vt_surface_send_shm(struct view_t              *view,
                                 const struct vt_shm_attr_t *shm,
                                 struct wl_resource         *lease);
static bool _filtered(struct stream_t *stream);
static void _send_frame(struct view_t *view);
static void _ack(struct wl_client *client, struct wl_resource *res);
static void _request_frame(struct wl_client *client, struct wl_resource *res);
static void _view_destroy(struct wl_resource *res);
static void _stream_destroy(struct wl_resource *res);
static struct view_t *_find_view(struct stream_t     *stream,
                                 struct vt_surface_t *surf);
static struct view_t *_add_view(struct stream_t     *stream,
                                struct vt_surface_t *surf,
                                struct view_t       *parent);
static void _walk(struct stream_t *stream, struct vt_scene_node_t *node,
                  struct view_t *parent, struct vt_surface_t *changed,
                  bool pixels, uint32_t *order);
static void _refresh(struct stream_t *stream, struct vt_surface_t *changed,
                     bool pixels);

static const struct vt_surface_stream_v1_interface stream_impl = {
    .destroy = _destroy,
};

static const struct vt_surface_view_v1_interface view_impl = {
    .destroy = _destroy,
    .ack = _ack,
    .refresh = _request_frame,
};

static const struct vt_surface_buffer_v1_interface buffer_impl = {
    .destroy = _destroy,
    .release_fence = _release_fence,
};

static void _destroy(struct wl_client *client, struct wl_resource *res) {
  (void)client;
  wl_resource_destroy(res);
}

static void _lease_destroy(struct wl_resource *res) {
  struct vt_buffer_use_t *use = wl_resource_get_user_data(res);

  if (use)
    vt_buffer_use_unref(&use);
}

static void _release_fence(struct wl_client *client, struct wl_resource *res,
                           int fd) {
  (void)client;
  struct vt_buffer_use_t *use = wl_resource_get_user_data(res);
  struct sync_file_info   info = {0};

  if (!use || ioctl(fd, SYNC_IOC_FILE_INFO, &info) < 0 ||
      !vt_buffer_use_set_release_fence_fd(use, fd))
    wl_resource_post_error(res, 0, "invalid release fence");

  close(fd);
}

static void _vt_surface_release_snapshot(struct wl_listener *listener,
                                         void               *data) {
  (void)data;
  wl_list_remove(&listener->link);
  listener->notify = NULL;
}

static void _vt_surface_clear_snapshots(struct view_t *view) {
  for (unsigned i = 0; i < 2; i++) {
    struct snapshot_t *slot = &view->snapshots[i];

    if (!slot->data)
      continue;

    if (slot->release.notify)
      _vt_surface_release_snapshot(&slot->release, NULL);

    munmap(slot->data, view->layout.size);
    close(slot->fd);
    slot->data = NULL;
    slot->registered = false;
  }
}

static bool _vt_surface_patch(struct view_t *view, struct snapshot_t *slot,
                              const struct vt_shm_attr_t *shm) {
  /* each slot is two frames old. repair both updates in one copy. */
  struct vt_box_t a = view->previous_damage, b = view->damage;
  size_t          start = 0, end = shm->size;

  if (a.height > 0 && b.height > 0) {
    start = (size_t)VT_MIN(a.y, b.y) * shm->stride;
    size_t rows = VT_MAX(a.y + a.height, b.y + b.height);
    end = VT_MIN(rows * shm->stride, shm->size);
  }

  if (start >= end)
    return false;

  /* a client may truncate its pool. let the kernel catch bad pages. */
  if (shm->pool_fd > 0 &&
      pread(shm->pool_fd, (char *)slot->data + start, end - start,
            shm->offset + start) == (ssize_t)(end - start))
    return true;

  struct iovec dst = {(char *)slot->data + start, end - start};
  struct iovec src = {(char *)shm->data + start, end - start};
  return process_vm_readv(getpid(), &dst, 1, &src, 1, 0) ==
         (ssize_t)(end - start);
}

static int _vt_surface_snapshot(struct snapshot_t          *slot,
                                const struct vt_shm_attr_t *shm) {
  int fd = memfd_create("vortex-surface", MFD_CLOEXEC | MFD_ALLOW_SEALING);
  if (fd < 0)
    return -1;

  if (write(fd, shm->data, shm->size) != (ssize_t)shm->size) {
    close(fd);
    return -1;
  }

  int seals = F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL;
  if (slot) {
    void *data = mmap(NULL, shm->size, PROT_WRITE, MAP_SHARED, fd, 0);

    if (data != MAP_FAILED) {
      if (fcntl(fd, F_ADD_SEALS, seals | F_SEAL_FUTURE_WRITE) == 0) {
        slot->data = data;
        slot->fd = fd;
        return fd;
      }

      munmap(data, shm->size);
    }
  }

  if (fcntl(fd, F_ADD_SEALS, seals | F_SEAL_WRITE) < 0) {
    close(fd);
    return -1;
  }

  return fd;
}

static bool _vt_surface_send_shm(struct view_t              *view,
                                 const struct vt_shm_attr_t *shm,
                                 struct wl_resource         *lease) {
  if (!shm->size || shm->size > UINT32_MAX)
    return false;

  struct snapshot_t *slot = NULL;

  if (vt_proto_vt_shell_owns_client(view->stream->window->wm,
                                    wl_resource_get_client(lease))) {
    const struct vt_shm_attr_t *old = &view->layout;
    slot = &view->snapshots[view->next_snapshot];
    view->next_snapshot ^= 1;

    /* ack allows another frame, only destroy lets us reuse the storage. */
    if (slot->release.notify || old->width != shm->width ||
        old->height != shm->height || old->stride != shm->stride ||
        old->format != shm->format || old->size != shm->size) {
      _vt_surface_clear_snapshots(view);
      view->layout = *shm;
      view->layout.data = NULL;
    }

    if (slot->data && !_vt_surface_patch(view, slot, shm))
      _vt_surface_clear_snapshots(view);

    view->previous_damage = view->damage;
  }

  int fd = slot && slot->data ? slot->fd : _vt_surface_snapshot(slot, shm);
  if (fd < 0)
    return false;

  bool cache = slot && slot->data &&
               wl_resource_get_version(lease) >=
                   VT_SURFACE_BUFFER_V1_STORE_SINCE_VERSION;

  if (cache && slot->registered) {
    vt_surface_buffer_v1_send_reuse(lease, slot - view->snapshots);
  } else {
    vt_surface_buffer_v1_send_shm(lease, fd, shm->width, shm->height,
                                  shm->stride, shm->format, shm->size);

    if (cache) {
      vt_surface_buffer_v1_send_store(lease, slot - view->snapshots);
      slot->registered = true;
    }
  }

  if (slot && slot->data) {
    slot->release.notify = _vt_surface_release_snapshot;
    wl_resource_add_destroy_listener(lease, &slot->release);
  } else {
    close(fd);
  }

  return true;
}

static bool _filtered(struct stream_t *stream) {
  struct vt_window_manager_t *wm = stream->window->wm;

  if (!vt_proto_vt_shell_owns_client(wm, wl_resource_get_client(stream->res)) ||
      (stream->window->visibility.flags & VT_OCCLUSION_UNFILTERED) ||
      stream->window->visibility.projection.width)
    return false;

  /* a mixed desktop can still need the same buffer on another output */
  struct vt_output_t *output;

  wl_list_for_each(output, &wm->comp->outputs, link_global) {
    if (!vt_proto_vt_shell_damage(output))
      return false;
  }

  return !wl_list_empty(&wm->comp->outputs);
}

static int _expire_samples(void *data) {
  struct view_t *view = data;

  if (view->previous)
    vt_buffer_use_unref(&view->previous);

  if (view->sample)
    vt_buffer_use_unref(&view->sample);
  return 0;
}

static void _retain_sample(struct view_t *view, struct vt_buffer_use_t *use) {
  if (wl_resource_get_version(view->res) <
          VT_SURFACE_VIEW_V1_REFRESH_SINCE_VERSION ||
      view->sample == use)
    return;

  if (!view->expiry)
    view->expiry = wl_event_loop_add_timer(view->surface->comp->wl.evloop,
                                           _expire_samples, view);

  if (!view->expiry || wl_event_source_timer_update(view->expiry, 100) < 0) {
    _expire_samples(view);
    return;
  }

  if (view->previous)
    vt_buffer_use_unref(&view->previous);
  view->previous = view->sample;
  view->sample = vt_buffer_use_ref(use);
}

static void _send_frame(struct view_t *view) {
  struct vt_surface_t    *surf = view->surface;
  struct vt_buffer_use_t *use = surf->current_buf_use;

  if (!use || view->waiting)
    return;

  double x, y, width, height;
  vt_surface_source_pixels(surf, &x, &y, &width, &height);
  bool     cache = wl_resource_get_version(view->res) >= 4;
  uint32_t mapping[] = {
      wl_fixed_from_double(x),        wl_fixed_from_double(y),
      wl_fixed_from_double(width),    wl_fixed_from_double(height),
      surf->applied.buffer_transform, surf->applied.alpha_factor};

  if (!cache || !view->mapped ||
      memcmp(view->mapping, mapping, sizeof(mapping))) {
    vt_surface_view_v1_send_mapping(view->res, mapping[0], mapping[1],
                                    mapping[2], mapping[3], mapping[4],
                                    mapping[5]);
    memcpy(view->mapping, mapping, sizeof(mapping));
    view->mapped = true;
  }

  struct vt_dmabuf_attr_t dma;
  struct vt_shm_attr_t    shm;
  bool                    direct = vt_buffer_get_dmabuf(use->buf, &dma);

  if (!direct && !vt_buffer_get_shm(use->buf, &shm)) {
    wl_resource_post_error(view->res, 0, "could not export surface pixels");
    return;
  }

  if (!direct && !view->layout.size)
    memset(view->storage, 0, sizeof(view->storage));

  if (direct && view->layout.size) {
    _vt_surface_clear_snapshots(view);
    view->layout = (struct vt_shm_attr_t){0};
  }

  if (wl_resource_get_version(view->res) >=
      VT_SURFACE_VIEW_V1_OPAQUE_SINCE_VERSION) {
    pixman_box32_t bounds = {0, 0, surf->applied.width, surf->applied.height};
    bool           solid_format = direct ? (dma.format == DRM_FORMAT_XRGB8888 ||
                                  dma.format == DRM_FORMAT_XBGR8888 ||
                                  dma.format == DRM_FORMAT_RGB565)
                                         : shm.format == WL_SHM_FORMAT_XRGB8888;
    bool           opaque = solid_format || pixman_region32_contains_rectangle(
                                      &surf->applied.opaque_region, &bounds) ==
                                      PIXMAN_REGION_IN;

    if (opaque != view->opaque) {
      vt_surface_view_v1_send_opaque(view->res, opaque);
      view->opaque = opaque;
    }
  }

  struct wl_client   *client = wl_resource_get_client(view->res);
  struct wl_resource *lease = wl_resource_create(
      client, &vt_surface_buffer_v1_interface, cache ? 2 : 1, 0);

  if (!lease) {
    wl_client_post_no_memory(client);
    return;
  }

  wl_resource_set_implementation(lease, &buffer_impl,
                                 direct ? vt_buffer_use_ref(use) : NULL,
                                 _lease_destroy);
  struct vt_box_t damage = view->damage;

  if (!damage.width || !damage.height)
    damage = (struct vt_box_t){0, 0, use->buf->width, use->buf->height};

  vt_surface_view_v1_send_frame(view->res, lease, damage.x, damage.y,
                                damage.width, damage.height);

  if (direct) {
    _retain_sample(view, use);
    /* the same wl_buffer can return after several intervening frames */
    static uint64_t next_id;

    if (!use->buf->storage_id)
      use->buf->storage_id = ++next_id;

    uint64_t id = use->buf->storage_id;
    unsigned slot = 0;

    while (slot < 4 && view->storage[slot] != id)
      slot++;

    if (cache && slot < 4) {
      vt_surface_buffer_v1_send_reuse(lease, slot);
    } else {
      vt_surface_buffer_v1_send_dmabuf(lease, dma.width, dma.height, dma.format,
                                       dma.mod >> 32, dma.mod, id >> 32, id);

      for (int i = 0; i < dma.num_planes; i++)
        vt_surface_buffer_v1_send_plane(lease, dma.fds[i], dma.offsets[i],
                                        dma.strides[i]);

      if (cache) {
        slot = view->next_storage++ % 4;
        view->storage[slot] = id;
        vt_surface_buffer_v1_send_store(lease, slot);
      }
    }

    int fence = vt_buffer_use_acquire_fence(use);

    if (fence >= 0)
      vt_surface_buffer_v1_send_acquire_fence(lease, fence);
  } else if (!_vt_surface_send_shm(view, &shm, lease)) {
    wl_resource_post_error(view->res, 0, "could not export surface pixels");
    return;
  }

  vt_surface_buffer_v1_send_ready(lease);
  view->damage = (struct vt_box_t){0};
  view->waiting = true;
  view->dirty = false;
}

static void _request_frame(struct wl_client *client, struct wl_resource *res) {
  (void)client;
  struct view_t *view = wl_resource_get_user_data(res);

  if (view)
    _send_frame(view);
}

static void _ack(struct wl_client *client, struct wl_resource *res) {
  (void)client;
  struct view_t *view = wl_resource_get_user_data(res);

  if (!view || !view->waiting)
    return;

  view->waiting = false;

  if (!view->dirty)
    return;

  if (!_filtered(view->stream))
    _send_frame(view);

  /* visibility may have changed since the batch started waiting */
  struct vt_output_t *output;

  wl_list_for_each(output, &view->surface->comp->outputs, link_global) {
    vt_proto_vt_shell_schedule_damage(output);
  }
}

static void _view_destroy(struct wl_resource *res) {
  struct view_t *view = wl_resource_get_user_data(res);

  if (!view)
    return;

  if (view->expiry)
    wl_event_source_remove(view->expiry);
  _expire_samples(view);
  _vt_surface_clear_snapshots(view);
  wl_list_remove(&view->link);
  wl_resource_set_user_data(res, NULL);
  free(view);
}

static void _stream_destroy(struct wl_resource *res) {
  struct stream_t *stream = wl_resource_get_user_data(res);

  if (!stream)
    return;

  struct view_t *view, *next;

  wl_list_for_each_safe(view, next, &stream->views, link) {
    vt_surface_view_v1_send_closed(view->res);
    _view_destroy(view->res);
  }

  wl_list_remove(&stream->link);
  wl_resource_set_user_data(res, NULL);
  free(stream);
}

static struct view_t *_find_view(struct stream_t     *stream,
                                 struct vt_surface_t *surf) {
  struct view_t *view;

  wl_list_for_each(view, &stream->views, link) {
    if (view->surface == surf)
      return view;
  }

  return NULL;
}

static struct view_t *_add_view(struct stream_t     *stream,
                                struct vt_surface_t *surf,
                                struct view_t       *parent) {
  struct wl_client *client = wl_resource_get_client(stream->res);
  struct view_t    *view = calloc(1, sizeof(*view));

  if (view)
    view->res = wl_resource_create(client, &vt_surface_view_v1_interface,
                                   wl_resource_get_version(stream->res), 0);

  if (!view || !view->res) {
    free(view);
    wl_client_post_no_memory(client);
    return NULL;
  }

  view->surface = surf;
  view->stream = stream;
  view->dirty = true;
  view->order = UINT32_MAX;
  wl_list_insert(stream->views.prev, &view->link);
  wl_resource_set_implementation(view->res, &view_impl, view, _view_destroy);
  uint32_t role = VT_SURFACE_VIEW_V1_ROLE_TOPLEVEL;

  if (vt_surface_has_role(surf, VT_SURFACE_ROLE_SUBSURFACE))
    role = VT_SURFACE_VIEW_V1_ROLE_SUBSURFACE;
  else if (vt_surface_has_role(surf, VT_SURFACE_ROLE_XDG_POPUP))
    role = VT_SURFACE_VIEW_V1_ROLE_POPUP;

  vt_surface_stream_v1_send_surface(stream->res, view->res,
                                    parent ? parent->res : NULL, role);
  return view;
}

static void _walk(struct stream_t *stream, struct vt_scene_node_t *node,
                  struct view_t *parent, struct vt_surface_t *changed,
                  bool pixels, uint32_t *order) {
  struct vt_surface_t *surf =
      node->type == VT_SCENE_NODE_SURFACE ? node->surf : NULL;

  if (surf) {
    if (!surf->mapped || !surf->current_buf_use ||
        (parent && vt_surface_has_role(surf, VT_SURFACE_ROLE_XDG_TOPLEVEL)))
      return;

    struct view_t *view = _find_view(stream, surf);

    if (!view)
      view = _add_view(stream, surf, parent);

    if (!view)
      return;

    view->seen = true;
    parent = view;
    struct vt_subsurface_t *sub;

    wl_list_for_each(sub, &surf->subsurface.stacking, stacking_link) {
      if (sub->below_parent)
        _walk(stream, sub->scene_node, parent, changed, pixels, order);
    }

    struct vt_box_t          box = *vt_scene_node_get_global_bounds(node);
    struct vt_xdg_surface_t *xdg = stream->window->node->surf->role.data;
    struct vt_box_t root = vt_window_manager_get_geometry(xdg->toplevel);
    box.x -= root.x;
    box.y -= root.y;

    if (view->order != *order || box.x != view->geometry.x ||
        box.y != view->geometry.y || box.width != view->geometry.width ||
        box.height != view->geometry.height) {
      view->order = *order;
      view->geometry = box;
      vt_surface_view_v1_send_geometry(view->res, box.x, box.y, box.width,
                                       box.height, *order);
    }

    (*order)++;

    if (changed == surf && pixels)
      view->dirty = true;

    if (view->dirty && !_filtered(stream))
      _send_frame(view);
  }

  if (surf) {
    struct vt_subsurface_t *sub;

    wl_list_for_each(sub, &surf->subsurface.stacking, stacking_link) {
      if (!sub->below_parent)
        _walk(stream, sub->scene_node, parent, changed, pixels, order);
    }
  }

  for (uint32_t i = 0; i < node->child_count; i++) {
    struct vt_scene_node_t *child = node->childs[i];

    if (child->type == VT_SCENE_NODE_SURFACE &&
        vt_surface_has_role(child->surf, VT_SURFACE_ROLE_SUBSURFACE))
      continue;

    _walk(stream, child, parent, changed, pixels, order);
  }
}

static void _refresh(struct stream_t *stream, struct vt_surface_t *changed,
                     bool pixels) {
  struct view_t *view, *next;

  wl_list_for_each(view, &stream->views, link) { view->seen = false; }

  uint32_t order = 0;
  _walk(stream, stream->window->node, NULL, changed, pixels, &order);

  wl_list_for_each_reverse_safe(view, next, &stream->views, link) {
    if (!view->seen) {
      vt_surface_view_v1_send_closed(view->res);
      _view_destroy(view->res);
    }
  }
}

void vt_proto_vt_surface_subscribe(struct wl_resource *owner, uint32_t id,
                                   int version, struct vt_window_t *window) {
  struct wl_client *client = wl_resource_get_client(owner);
  struct stream_t  *stream = calloc(1, sizeof(*stream));

  if (stream)
    stream->res = wl_resource_create(client, &vt_surface_stream_v1_interface,
                                     version, id);

  if (!stream || !stream->res) {
    free(stream);
    wl_client_post_no_memory(client);
    return;
  }

  stream->owner = owner;
  stream->window = window;
  wl_list_init(&stream->views);
  wl_list_init(&stream->link);
  wl_resource_set_implementation(stream->res, &stream_impl, stream,
                                 _stream_destroy);

  if (window) {
    wl_list_insert(&window->wm->streams, &stream->link);
    _refresh(stream, NULL, false);

    if (_filtered(stream))
      vt_scene_node_damage_whole(window->wm->comp, window->node);
  }
}

void vt_proto_vt_surface_close(struct vt_window_t *window,
                               struct wl_resource *owner) {
  struct stream_t *stream, *next;

  wl_list_for_each_safe(stream, next, &window->wm->streams, link) {
    if (stream->owner == owner)
      _stream_destroy(stream->res);
  }
}

void vt_proto_vt_surface_update(struct vt_surface_t *surface, bool pixels,
                                bool refresh, pixman_region32_t *damage) {
  if (!surface)
    return;

  struct vt_window_manager_t *wm = &surface->comp->wm;

  if (wl_list_empty(&wm->streams))
    return;

  struct vt_scene_node_t *node = surface->scene_node;

  while (node &&
         !(node->type == VT_SCENE_NODE_SURFACE &&
           vt_surface_has_role(node->surf, VT_SURFACE_ROLE_XDG_TOPLEVEL)))
    node = node->parent;

  struct stream_t *stream;

  wl_list_for_each(stream, &wm->streams, link) {
    if (stream->window->node != node)
      continue;

    struct view_t *view = _find_view(stream, surface);

    if (view && view->previous && view->sample != surface->current_buf_use)
      vt_buffer_use_unref(&view->previous);

    if (pixels && view) {
      const pixman_box32_t *box = pixman_region32_extents(damage);

      if (view->dirty || !pixman_region32_not_empty(damage))
        view->damage = (struct vt_box_t){0};
      else
        view->damage = (struct vt_box_t){box->x1, box->y1, box->x2 - box->x1,
                                         box->y2 - box->y1};
    }

    if (refresh || !view)
      _refresh(stream, surface, pixels);
    else if (pixels) {
      view->dirty = true;

      if (!_filtered(stream))
        _send_frame(view);
    }

    if (!pixels && !wl_list_empty(&surface->frame_callbacks) &&
        vt_proto_vt_shell_owns_client(wm,
                                      wl_resource_get_client(stream->res))) {
      /* a callback-only commit shouldn't make the shell redraw */
      struct vt_output_t *output;

      wl_list_for_each(output, &surface->comp->outputs, link_global) {
        if (output->shell_surface) {
          vt_comp_schedule_repaint(surface->comp, output);
          break;
        }
      }
    }
  }
}

void vt_proto_vt_surface_frame(struct vt_output_t *output, uint32_t time) {
  struct vt_compositor_t *comp = output->backend->comp;

  if (!output->shell_surface || comp->session_lock.active)
    return;

  /* the application's surface isn't a layer anymore, but it still needs
   * frame callbacks to keep producing content for the shell */
  struct stream_t *stream;

  wl_list_for_each(stream, &comp->wm.streams, link) {
    if (!vt_proto_vt_shell_owns_client(&comp->wm,
                                       wl_resource_get_client(stream->res)))
      continue;

    struct view_t *view;

    wl_list_for_each(view, &stream->views, link) {
      if (!view->dirty && !wl_list_empty(&view->surface->frame_callbacks))
        vt_surface_frame_done(view->surface, time);
    }
  }
}

bool vt_proto_vt_surface_flush(struct vt_output_t *output,
                               pixman_region32_t  *damage) {
  struct vt_window_manager_t *wm = &output->backend->comp->wm;
  struct stream_t            *stream;

  wl_list_for_each(stream, &wm->streams, link) {
    if (!vt_proto_vt_shell_owns_client(wm, wl_resource_get_client(stream->res)))
      continue;

    bool filtered = _filtered(stream);

    if (filtered && !damage)
      continue;
    struct view_t *view;

    wl_list_for_each(view, &stream->views, link) {
      if (!view->dirty || (filtered && !vt_scene_surface_intersects_damage(
                                           view->surface, output, damage)))
        continue;

      if (view->waiting && damage)
        return false;

      _send_frame(view);
    }
  }

  return true;
}

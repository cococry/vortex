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

#include "drm_types.h"
#include <stdint.h>
#include <xf86drmMode.h>

struct vt_drm_liftoff_test_layer_t {
  struct liftoff_layer *liftoff_layer;

  struct vt_drm_framebuffer_t fb;
  bool                        has_fb;

  struct vt_buffer_use_t *use;
};

bool drm_refresh_liftoff_layers(struct vt_drm_kms_commit_t *commit);

drmModeAtomicReq *
drm_atomic_create_test_req(struct vt_drm_backend_state_t *drm,
                           struct vt_drm_output_state_t  *output,
                           uint32_t *mode_blob, uint32_t *flags);

bool drm_liftoff_set_layer_props(struct liftoff_layer *liftoff_layer,
                                 const struct vt_output_layer_state_t *layer,
                                 uint32_t fb_id, int in_fence_fd, uint64_t zpos,
                                 bool keep_fence);

bool drm_liftoff_set_layer_props_composited(
    struct liftoff_layer                 *liftoff_layer,
    const struct vt_output_layer_state_t *layer, uint64_t zpos);

void drm_liftoff_testing_finish(struct vt_drm_backend_state_t      *drm,
                                struct vt_drm_liftoff_test_layer_t *test_layers,
                                size_t layer_count);

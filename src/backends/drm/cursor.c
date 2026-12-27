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

#include "cursor.h"
#include "fb.h"
#include "src/core/profiling.h"

static void _drm_cursor_image_finish(struct vt_drm_backend_state_t *drm,
                                     struct vt_drm_cursor_image_t  *image) {
  VT_PROFILE_SCOPE();

  if (!drm || !image)
    return;

  if (image->has_fb) {
    drm_fb_finish(drm, &image->fb);
    image->has_fb = false;
  }

  if (image->bo) {
    gbm_bo_destroy(image->bo);
    image->bo = NULL;
  }

  if (image->use)
    vt_buffer_use_unref(&image->use);

  image->width = 0;
  image->height = 0;

  free(image);
}

struct vt_drm_cursor_image_t *
drm_cursor_image_ref(struct vt_drm_cursor_image_t *img) {
  VT_PROFILE_SCOPE();
  assert(img);

  img->refcount++;

  return img;
}

void drm_cursor_image_unref(struct vt_drm_cursor_image_t **img_ptr) {
  VT_PROFILE_SCOPE();

  assert(img_ptr && *img_ptr);

  struct vt_drm_cursor_image_t *img = *img_ptr;
  assert(img->drm);

  *img_ptr = NULL;

  assert(img->refcount > 0);

  if (--img->refcount != 0)
    return;

  _drm_cursor_image_finish(img->drm, img);
}

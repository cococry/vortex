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

#include "kms.h"
#include "cursor.h"
#include "src/core/profiling.h"

void drm_kms_commit_snapshot_cursor(struct vt_drm_kms_commit_t *commit) {
  VT_PROFILE_SCOPE();
  assert(commit && commit->output);

  if (commit->cursor_submitted)
    return;

  struct vt_drm_cursor_state_t *cursor = &commit->output->cursor;

  commit->cursor_submitted = true;
  commit->cursor_x = cursor->x;
  commit->cursor_y = cursor->y;
  commit->cursor_visible = cursor->visible;

  if (cursor->visible && cursor->image)
    commit->cursor_image = drm_cursor_image_ref(cursor->image);
}

void drm_kms_commit_release_cursor(struct vt_drm_kms_commit_t *commit) {
  VT_PROFILE_SCOPE();

  if (!commit)
    return;

  if (commit->cursor_image)
    drm_cursor_image_unref(&commit->cursor_image);

  commit->cursor_submitted = false;
}

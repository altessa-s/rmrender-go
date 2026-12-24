/* Copyright 2026 ALTESSA SOLUTIONS INC.
 * Use of this source code is governed by an MIT-style license that can be
 * found in the LICENSE file. */

#include <stdio.h>

#include "rmm_internal.h"

/* Returns the fixed description of a status. */
const char* rmm_status_string(rmm_status status) {
  switch (status) {
    case RMM_OK:
      return "success";
    case RMM_ERR_INVALID_ARGUMENT:
      return "invalid argument";
    case RMM_ERR_OUT_OF_MEMORY:
      return "out of memory";
    case RMM_ERR_INVALID_UTF8:
      return "invalid UTF-8";
    default:
      return "unknown status";
  }
}

/* Fills the error detail for status, when requested, and returns the status. */
rmm_status rmm_finish(rmm_error* error, rmm_status status) {
  if (error != nullptr) {
    *error = (rmm_error){.status = status};
    snprintf(error->message, sizeof error->message, "%s",
             rmm_status_string(status));
  }

  return status;
}

/* True when data and count describe an array whose byte size fits a size_t. */
bool rmm_array_valid(const void* data, size_t count, size_t element) {
  return (count == 0 || data != nullptr) && count <= SIZE_MAX / element;
}

/* True when every edge of the box is finite and its sums stay finite. */
bool rmm_box_valid(rmm_page_box b) {
  return isfinite(b.x0) && isfinite(b.y0) && isfinite(b.x1) && isfinite(b.y1) &&
         isfinite(b.x1 - b.x0) && isfinite(b.y1 - b.y0) &&
         isfinite(b.y0 + b.y1);
}

/* A point outside the frame can have a representable fraction even when
 * its distance from the origin exceeds the range of double. */
static double fraction(double point, double origin, double extent) {
  double delta = point - origin;

  if (isinf(delta)) return (point * .5 - origin * .5) / (extent * .5);

  return delta / extent;
}

/* Expresses box b as fractions of frame f; returns b unchanged for an empty
 * frame. */
rmm_page_box rmm_box_inside(rmm_page_box b, rmm_page_box f) {
  double w = f.x1 - f.x0, h = f.y1 - f.y0;

  if (!(w > 0 && h > 0)) return b;

  return (rmm_page_box){fraction(b.x0, f.x0, w), fraction(b.y0, f.y0, h),
                        fraction(b.x1, f.x0, w), fraction(b.y1, f.y0, h)};
}

/* Maps a fraction back to a coordinate inside the frame, avoiding overflow. */
static double within(double ratio, double origin, double extent) {
  /* Only the final coordinate needs to fit, even on targets without
   * implicit multiply-add contraction. */
  if (isinf(ratio * extent)) return fma(ratio, extent, origin);

  return origin + ratio * extent;
}

/* Expands fractional box b back into the coordinate space of frame f. */
rmm_page_box rmm_box_within(rmm_page_box b, rmm_page_box f) {
  double w = f.x1 - f.x0, h = f.y1 - f.y0;
  return (rmm_page_box){within(b.x0, f.x0, w), within(b.y0, f.y0, h),
                        within(b.x1, f.x0, w), within(b.y1, f.y0, h)};
}

/* Returns the smallest box that holds both a and b. */
rmm_page_box rmm_box_union(rmm_page_box a, rmm_page_box b) {
  return (rmm_page_box){fmin(a.x0, b.x0), fmin(a.y0, b.y0), fmax(a.x1, b.x1),
                        fmax(a.y1, b.y1)};
}

/* True when the page is null or carries no bands and no highlights. */
bool rmm_page_is_empty(const rmm_marked_page* page) {
  return page == nullptr ||
         (page->band_count == 0 && page->highlight_count == 0);
}

/* Wraps a recognized line as placed text with the same text and box. */
rmm_placed_text rmm_place_line(rmm_recognized_line line) {
  return (rmm_placed_text){line.text, line.box};
}

/* Checks the lines and their pieces; reports the piece total through pieces
 * when given. */
rmm_status rmm_validate_lines(const rmm_line* lines, size_t count,
                              size_t* pieces) {
  if (!rmm_array_valid(lines, count, sizeof *lines))
    return RMM_ERR_INVALID_ARGUMENT;

  size_t total = 0;

  for (size_t i = 0; i < count; i += 1) {
    if (!rmm_array_valid(lines[i].pieces, lines[i].count,
                         sizeof *lines[i].pieces) ||
        lines[i].count > SIZE_MAX - total)
      return RMM_ERR_INVALID_ARGUMENT;

    total += lines[i].count;

    for (size_t j = 0; j < lines[i].count; j += 1) {
      rmm_placed_text p = lines[i].pieces[j];

      if (!rmm_box_valid(p.box) ||
          !rmm_array_valid(p.text.bytes, p.text.length, 1))
        return RMM_ERR_INVALID_ARGUMENT;
      if (!rmm_utf8_valid(p.text)) return RMM_ERR_INVALID_UTF8;
    }
  }

  if (pieces != nullptr) *pieces = total;

  return RMM_OK;
}

/* Releases the storage behind a passages result. */
void rmm_passages_free(rmm_passages* r) {
  if (r != nullptr) rmm_arena_destroy(r->arena);
}

/* Releases the storage behind a blocks result. */
void rmm_blocks_free(rmm_blocks* r) {
  if (r != nullptr) rmm_arena_destroy(r->arena);
}

/* Releases the storage behind a readings result. */
void rmm_readings_free(rmm_readings* r) {
  if (r != nullptr) rmm_arena_destroy(r->arena);
}

/* Copyright 2026 ALTESSA SOLUTIONS INC.
 * Use of this source code is governed by an MIT-style license that can be
 * found in the LICENSE file. */

#ifndef RMR_WIDTH_H
#define RMR_WIDTH_H
#include <math.h>
#include <rmlines/types.h>
#include <rmrender/export.h>

/* Shared by the RMLines adapter and the platform marks libraries, so exported
 * from the adapter; not part of the public API. */

/* Older RMLines headers predate the masked eraser wire value. */
static constexpr rm_pen_tool rmr_masked_eraser = (rm_pen_tool)22;
/* Reports whether the tool erases whole paths rather than painting. */
static inline bool rmr_path_eraser(rm_pen_tool tool) {
  return tool == RM_TOOL_ERASER || tool == rmr_masked_eraser;
}

/* True when the point and its width are finite, the width is not negative
 * and both coordinates lie within +-limit. */
static inline bool rmr_valid_point(rm_stroke_point p, double limit) {
  return isfinite(p.x) && isfinite(p.y) && isfinite(p.width) && p.width >= 0 &&
         fabs(p.x) <= limit && fabs(p.y) <= limit;
}

/* Pro, Move and Pure, firmware 3.30.0.120, “Pen single point v2”
 * (2026-12-20): only column C survived reopening. Compare exactly,
 * since real taps as short as 0.01 px were visible. */
static inline bool rmr_coincident(const rm_stroke* s) {
  for (size_t i = 1; i < s->point_count; i++)

    if (s->points[i].x != s->points[0].x || s->points[i].y != s->points[0].y)
      return false;

  return true;
}

/* Firmware 3.30.0.120, Move Hh and Pro/Move tap captures: extents
 * through 1.84 page pixels disappeared, synthetic 2 px strokes stayed. */
static constexpr double rmr_min_highlighter_extent = 2.0;

/* True when the tablet drops this stroke when the page is reopened: a
 * coincident pen stroke, or a highlighter stroke spanning under
 * rmr_min_highlighter_extent. */
static inline bool rmr_hidden_ink(const rm_stroke* s) {
  if (s->tool != RM_TOOL_HIGHLIGHTER_1 && s->tool != RM_TOOL_HIGHLIGHTER_2)
    return rmr_coincident(s);

  if (s->point_count < 2) return true;

  double left = s->points[0].x, right = left, top = s->points[0].y,
         bottom = top;

  for (size_t i = 0; i < s->point_count; i++) {
    double x = s->points[i].x, y = s->points[i].y;

    if (!isfinite(x) || !isfinite(y)) return false;

    left = fmin(left, x);
    right = fmax(right, x);
    top = fmin(top, y);
    bottom = fmax(bottom, y);

    if (right - left >= rmr_min_highlighter_extent ||
        bottom - top >= rmr_min_highlighter_extent)
      return false;
  }

  return hypot(right - left, bottom - top) < rmr_min_highlighter_extent;
}

/* The drawn line width for a raw stroke width, bounded to [0.7, 200]. */
RMR_API double rmr_line_width(double raw);

/* The width a stroke point is drawn at, after the tool's own scaling. */
RMR_API float rmr_drawn_width(rm_pen_tool tool, rm_stroke_point p);

#endif

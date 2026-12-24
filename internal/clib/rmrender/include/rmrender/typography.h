/* Copyright 2026 ALTESSA SOLUTIONS INC.
 * Use of this source code is governed by an MIT-style license that can be
 * found in the LICENSE file. */

#ifndef RMR_TYPOGRAPHY_H
#define RMR_TYPOGRAPHY_H
#include "rmlines.h"

/* The font face of a paragraph. */
typedef enum rmr_type_face : uint32_t {
  RMR_FACE_SANS,   /* The sans-serif face. */
  RMR_FACE_MEDIUM, /* The medium-weight sans-serif face. */
  RMR_FACE_SERIF   /* The serif face. */
} rmr_type_face;

/* The metrics of a paragraph format: size, line height, ascent and descent. */
typedef struct {
  /* Font size, line height, ascent, descent, spacing before and after, and the
   * drop to the first baseline. */
  double size, height, ascent, descent, before, after, first_baseline_drop;
  rmr_type_face face; /* The face the paragraph uses. */
} rmr_type_metrics;

/* Calibrated paragraph metrics, independent of font implementation. UTF-8 is
 * strict, including embedded NUL. Counted bytes are bounded by
 * maximum_elements. Missing format means body. Output/error are unchanged on
 * success/failure respectively, following the core convention. */
[[nodiscard]] RMR_API rmr_status rmr_lines_type_metrics(
    const rm_paragraph_format* format, rm_str text, const rmr_limits* limits,
    rmr_type_metrics* out, rmr_error* error);

/* Resolves a font resource name to its font file bytes. */
typedef rmr_status (*rmr_font_resolve_fn)(void* context, const char* resource,
                                          rmr_asset_view* out);

/* A laid-out text line: its paragraph and UTF-16 range, with its position and
 * size. */
typedef struct {
  size_t paragraph, from, to; /* UTF-16 code-unit range */
  double baseline, start, end;
} rmr_text_line;

#endif

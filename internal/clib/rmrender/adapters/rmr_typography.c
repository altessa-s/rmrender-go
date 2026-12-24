/* Copyright 2026 ALTESSA SOLUTIONS INC.
 * Use of this source code is governed by an MIT-style license that can be
 * found in the LICENSE file. */

#include <math.h>
#include <rmrender/typography.h>
#include <stdio.h>

#include "../src/rmr_utf8.h"

/* Fill *e (if given) with status and message, and return status. */
static rmr_status fail(rmr_error* e, rmr_status status, const char* message) {
  if (e) {
    *e = (rmr_error){.code = status};
    snprintf(e->message, sizeof e->message, "%s", message);
  }

  return status;
}

/* True if c lies within [lo, hi]. */
static bool in(uint32_t c, uint32_t lo, uint32_t hi) {
  return c >= lo && c <= hi;
}

/* True if c falls in an Arabic script block. */
static bool arabic(uint32_t c) {
  return in(c, 0x600, 0x7bf) || in(c, 0xfb50, 0xfdff) || in(c, 0xfe70, 0xfeff);
}

/* True if c falls in a CJK or Hangul script block. */
static bool cjk(uint32_t c) {
  return in(c, 0x2e80, 0x9fff) || in(c, 0xac00, 0xd7af) ||
         in(c, 0x1100, 0x11ff);
}

/* True if c falls in a Cyrillic or combining-mark block. */
static bool cyrillic(uint32_t c) {
  return in(c, 0x400, 0x52f) || in(c, 0x370, 0x3ff) || in(c, 0x1f00, 0x1fff);
}

/* Computes the metrics of a paragraph format for the given text. */
rmr_status rmr_lines_type_metrics(const rm_paragraph_format* format,
                                  rm_str text, const rmr_limits* given,
                                  rmr_type_metrics* out, rmr_error* error) {
  rmr_limits limits = given ? *given : rmr_limits_default();

  if (!out || (!text.bytes && text.length))
    return fail(error, RMR_ERR_INVALID_ARGUMENT, "missing text or output");
  if (text.length > limits.maximum_elements)
    return fail(error, RMR_ERR_LIMIT, "text metrics work limit");

  int level = format ? rm_paragraph_format_heading_level(format) : 0;
  /* Columns: Latin, Noto, CJK, Thai, Arabic, Hebrew. */
  static const double heights[4][6] = {
      {45.55, 51.55, 54.55, 59.55, 75.55, 51.55},
      {76, 88, 93, 103, 136, 88},
      {55, 63, 67, 74, 98, 63},
      {43, 50, 53, 58, 77, 49}};
  static const double sizes[4] = {32, 64, 46, 36}, before[4] = {0, 64, 32, 16};

  if (level < 0 || level > 3) level = 0;

  int dominant = 0;
  bool first_cyrillic = false;
  double height = heights[level][0];

  for (size_t i = 0; i < text.length;) {
    uint32_t c;

    if (!rmr_utf8_scalar(text.bytes, text.length, &i, &c))
      return fail(error, RMR_ERR_INVALID_ARGUMENT, "invalid text UTF-8");

    bool cy = cyrillic(c);
    first_cyrillic |= cy;
    int script = arabic(c)             ? 4
                 : in(c, 0xe00, 0xe7f) ? 3
                 : cjk(c)              ? 2
                 : in(c, 0x590, 0x5ff) ? 5
                 : (cy || in(c, 0x900, 0x97f) || in(c, 0x1e00, 0x1eff) ||
                    in(c, 0x300, 0x36f))
                     ? 1
                     : 0;
    height = fmax(height, heights[level][script]);

    if (script == 5) script = 1;
    if (script > dominant) dominant = script;
  }

  double delta = height - heights[level][0], boost = 0;

  if (delta > 0) {
    boost = (dominant == 4 ? .48 : dominant == 2 ? .875 : .768) * delta;
    static const double measured[4][5] = {{0, 4.61, 0, 0, 14.36},
                                          {0, 9.22, 15.05, 20.80, 28.74},
                                          {0, 6.62, 10.81, 14.95, 20.66},
                                          {0, 0, 8.45, 11.70, 0}};
    rm_paragraph_style style =
        format ? rm_paragraph_format_style(format) : RM_PARA_BASIC;

    if ((level || style == RM_PARA_BASIC || style == RM_PARA_PLAIN) &&
        measured[level][dominant] != 0)
      boost = measured[level][dominant];
  }

  double size = sizes[level], ascent = .925 * size + boost;
  *out = (rmr_type_metrics){size,
                            height,
                            ascent,
                            height - ascent,
                            before[level],
                            24,
                            4 + (first_cyrillic ? 1.069 : .925) * size,
                            level == 1 || level == 2 ? RMR_FACE_SERIF
                            : level == 3             ? RMR_FACE_MEDIUM
                                                     : RMR_FACE_SANS};
  return RMR_OK;
}

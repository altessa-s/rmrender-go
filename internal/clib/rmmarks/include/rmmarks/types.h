/* Copyright 2026 ALTESSA SOLUTIONS INC.
 * Use of this source code is governed by an MIT-style license that can be
 * found in the LICENSE file. */

#ifndef RMMARKS_TYPES_H
#define RMMARKS_TYPES_H

#include <stddef.h>
#include <stdint.h>

#include "rmmarks/export.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Separate from RMLines' rm_* namespace: both headers may be included and
 * both libraries linked without a dependency between them. */
typedef struct rmm_str {
  /* Start of the bytes; NUL terminated as well as counted. */
  const char* bytes;
  /* Number of bytes, not counting the terminator. */
  size_t length;
} rmm_str;
/* Literal only. Inputs are counted UTF-8 and need not be NUL terminated.
 * An empty {nullptr, 0} is accepted. Outputs are also NUL terminated and
 * may contain embedded NULs: length, not strlen, is authoritative. */
#define RMM_STR(literal) ((rmm_str){(literal), sizeof(literal) - 1u})

/* A rectangle on a page, given by its top-left and bottom-right corners. */
typedef struct rmm_page_box {
  /* Left, top, right and bottom edges. */
  double x0, y0, x1, y1;
} rmm_page_box;
/* A piece of recognized text together with where it sits on the page. */
typedef struct rmm_placed_text {
  /* The recognized text. */
  rmm_str text;
  /* Where the text sits on the page. */
  rmm_page_box box;
} rmm_placed_text;
/* A line of text as a recognizer reports it: its words and the box around them.
 */
typedef struct rmm_recognized_line {
  /* The recognized text of the line. */
  rmm_str text;
  /* The box around the line. */
  rmm_page_box box;
} rmm_recognized_line;
/* A line of text made of placed pieces, left to right. */
typedef struct rmm_line {
  /* The pieces of the line. */
  const rmm_placed_text* pieces;
  /* Number of pieces. */
  size_t count;
} rmm_line;
/* A highlighted band on a page: where it lies, its color and the item it marks.
 */
typedef struct rmm_mark_band {
  /* The area the band covers. */
  rmm_page_box box;
  uint32_t color; /* Resolved RGB, not a palette index. */
  rmm_str item;   /* bytes == nullptr means absent. */
} rmm_mark_band;
/* The same mark strip seen in two coordinate spaces. */
typedef struct rmm_mark_strip {
  /* The strip in page coordinates, then in sheet coordinates. */
  rmm_page_box on_page, in_sheet;
} rmm_mark_strip;
/* A highlight of a page: the text under it and the band it belongs to. */
typedef struct rmm_marked_highlight {
  /* The highlighted text. */
  rmm_str text;
  /* The band the highlight was cut from. */
  rmm_mark_band band;
} rmm_marked_highlight;
/* A page's marks: its bands and its highlights. */
typedef struct rmm_marked_page {
  /* The mark bands of the page. */
  const rmm_mark_band* bands;
  /* Number of bands. */
  size_t band_count;
  /* The highlights of the page. */
  const rmm_marked_highlight* highlights;
  /* Number of highlights. */
  size_t highlight_count;
  rmm_str page_id; /* bytes == nullptr means absent. */
} rmm_marked_page;
/* Text read from under one band, placed on the page. */
typedef struct rmm_marked_passage {
  /* The text of the passage. */
  rmm_str text;
  /* Index of the band the passage belongs to. */
  size_t band;
  /* Where the passage sits on the page. */
  rmm_page_box place;
  rmm_str second; /* Absent if readings agree or only one found words. */
  /* Indices of the bands that read the same passage again. */
  const size_t* again;
  /* Number of entries in again. */
  size_t again_count;
} rmm_marked_passage;

/* One reading per band; duplicate band keys are invalid. Input arrays are
 * borrowed until the operation returns. A brought result can be passed
 * directly as the alone readings of rmm_text_passages. */
/* The readings of one band: the lines found under it. */
typedef struct rmm_band_reading {
  /* Key of the band the lines were read for. */
  size_t band;
  /* The lines found. */
  const rmm_line* lines;
  /* Number of lines. */
  size_t line_count;
} rmm_band_reading;

struct rmm_arena;
/* The passages produced by rmm_text_passages. Free with rmm_passages_free. */
typedef struct rmm_passages {
  /* The passages, in reading order. */
  const rmm_marked_passage* items;
  /* Number of passages. */
  size_t count;
  struct rmm_arena* arena; /* Private ownership. Do not modify. */
} rmm_passages;
/* The blocks produced by rmm_text_blocks. Free with rmm_blocks_free. */
typedef struct rmm_blocks {
  /* The boxes of the blocks. */
  const rmm_page_box* items;
  /* Number of blocks. */
  size_t count;
  /* Private ownership of the storage. Do not modify. */
  struct rmm_arena* arena;
} rmm_blocks;
/* The readings produced by rmm_text_brought. Free with rmm_readings_free. */
typedef struct rmm_readings {
  /* One reading per band. */
  const rmm_band_reading* items;
  /* Number of readings. */
  size_t count;
  /* Private ownership of the storage. Do not modify. */
  struct rmm_arena* arena;
} rmm_readings;

/* Result of an operation: success or the kind of failure. */
typedef enum rmm_status : int {
  /* Success. */
  RMM_OK = 0,
  /* An argument was null, out of range or inconsistent. */
  RMM_ERR_INVALID_ARGUMENT,
  /* An allocation failed. */
  RMM_ERR_OUT_OF_MEMORY,
  /* An input string is not valid UTF-8. */
  RMM_ERR_INVALID_UTF8,
} rmm_status;
/* Detail of a failure: the status and a short message. */
typedef struct rmm_error {
  /* The status of the failed operation. */
  rmm_status status;
  /* A human-readable description, NUL terminated. */
  char message[160];
} rmm_error;

/* A fixed, human-readable string for status; never null. */
RMM_API const char* rmm_status_string(rmm_status status);
/* Fractional coordinates, origin top-left; never clamped to [0, 1]. */
RMM_API rmm_page_box rmm_box_inside(rmm_page_box box, rmm_page_box frame);
/* Inverse of rmm_box_inside: expands fractional coordinates back into
 * frame's own coordinate space. */
RMM_API rmm_page_box rmm_box_within(rmm_page_box box, rmm_page_box frame);
/* True if page is null or has neither mark bands nor highlights. */
RMM_API bool rmm_page_is_empty(const rmm_marked_page* page);
/* Wraps a recognized line as placed text, keeping its text and box. */
RMM_API rmm_placed_text rmm_place_line(rmm_recognized_line line);

#ifdef __cplusplus
}
#endif
#endif

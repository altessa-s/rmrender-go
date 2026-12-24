/* Copyright 2026 ALTESSA SOLUTIONS INC.
 * Use of this source code is governed by an MIT-style license that can be
 * found in the LICENSE file. */

/* Writing what the tablet accepts — the other half of this library's charter,
 * and the narrower one. The writer builds **fresh pages only**: it never
 * edits an existing file, because inserting into somebody else's CRDT chains
 * is a different contract with a user's notebook at stake — that contract is
 * `editor.h`'s.
 *
 * The subset here is exactly what the tablet is known to accept: a typed-text
 * page with anchored and loose strokes, images, one layer, one author (two
 * when the text carries bold or italic). A new block type belongs here only
 * once its bytes are known and the tablet accepts them — the parser's
 * tolerance is no licence for the writer, which must produce what the tablet
 * takes, not what we can read. */

#ifndef RMLINES_WRITER_H
#define RMLINES_WRITER_H

#include "rmlines/export.h"
#include "rmlines/types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The sheet the page declares, the three ways the tablet declares it. Which
 * sheet it is decides where absolute units land — a page claiming the legacy
 * 1404 × 1872 puts its text in the side area of a Paper Pro Move. */
typedef struct rm_draft_sheet {
  /* `tag 5` of SceneInfo — the size as whole units. */
  uint32_t screen_width;
  /* Height of the same size in whole units. */
  uint32_t screen_height;
  /* `tags 7` and `8` — the same size unrounded, and the one the format
   * calls authoritative. Both must be finite and non-negative
   * (`RM_ERR_INVALID_ARGUMENT` otherwise); `0.0` on either axis falls back to
   * `(screen_width, screen_height)` on readback when both screen dimensions are
   * positive (otherwise `has_paper_size == false`). */
  double canvas_width;
  /* Height of the unrounded size. */
  double canvas_height;
} rm_draft_sheet;

/* The typed-text column: its width in the file's own units (non-negative;
 * `0.0f` falls back to `setting`), and which layout setting that is (`0`
 * Narrow, `1` Medium, `2` Wide, `4` Auto — `3` Reflow and values > 4 are
 * refused with `RM_ERR_INVALID_ARGUMENT`). */
typedef struct rm_draft_column {
  /* Column width in the file's units. */
  float width;
  /* Layout setting number: 0 Narrow, 1 Medium, 2 Wide, 4 Auto. */
  uint8_t setting;
} rm_draft_column;

/* The width and the setting that go together for this choice of column. */
RM_API rm_draft_column rm_draft_column_of(rm_text_column column);

/* One paragraph of the typed text. */
typedef struct rm_draft_paragraph {
  /* NUL-terminated UTF-8. Must not contain `'\n'`
   * (`RM_ERR_INVALID_ARGUMENT`): a paragraph is a paragraph, and the writer
   * puts the newlines in. Ill-formed bytes are written as U+FFFD, by the
   * Unicode "maximal subpart" rule. */
  const char* text;
  /* The `tag 1` style value; absent writes no style record (plain body). */
  bool has_style;
  /* The style value of `tag 1`; read only when `has_style` is set. */
  uint8_t style;
  /* `tag 2` / `tag 3` of the style record (emphasised paragraphs, nested
   * lists). */
  bool has_second;
  /* Value of `tag 2`; read only when `has_second` is set. */
  uint8_t second;
  /* Whether `third` is written. */
  bool has_third;
  /* Value of `tag 3`; read only when `has_third` is set. */
  uint32_t third;
  /* Whether the paragraph is set in bold. */
  bool bold;
  /* Whether the paragraph is set in italic. */
  bool italic;
} rm_draft_paragraph;

/* One sample of a stroke, with the raw numbers the file stores beside the
 * coordinates. The drawn half-width is `width / 4` in sheet units; the writer
 * stores, it does not interpret. */
typedef struct rm_draft_point {
  /* Position on the sheet. */
  float x, y;
  /* Raw pen speed as the file stores it. */
  uint16_t speed;
  /* Raw width as the file stores it; the drawn half-width is this divided by
   * four. */
  uint16_t width;
  /* Raw direction byte of the sample. */
  uint8_t direction;
  /* Raw pressure byte of the sample. */
  uint8_t pressure;
} rm_draft_point;

/* The defaults: a width of 12 and a pressure of 6. */
RM_API rm_draft_point rm_draft_point_make(float x, float y);

/* One stroke: the tool, the colour, and the points as written. */
typedef struct rm_draft_stroke {
  /* The tool the stroke is made with. */
  rm_pen_tool tool;
  /* The palette index, `tag 2` of the stroke. Validated per tool:
   * `RM_TOOL_SHADER` requires `RM_COLOR_HIGHLIGHT` + `has_argb`; highlighters
   * accept `RM_COLOR_HIGHLIGHT` + `has_argb` or `{3, 4, 5, 8, 14, 15, 16}`
   * without `has_argb`; erasers accept `0..16` excluding `9` without
   * `has_argb`; drawing pens accept `{0, 1, 2, 6, 7, 10, 11, 12, 13}` without
   * `has_argb`, and the fineliner, ballpoint, marker, paintbrush and pencil
   * (version 2) and the calligraphy pen also `RM_COLOR_HIGHLIGHT` +
   * `has_argb`. */
  rm_pen_color color;
  /* `tag 8`, 0xAARRGGBB. Allowed only with `RM_COLOR_HIGHLIGHT` (required for
   * `RM_TOOL_SHADER`). */
  bool has_argb;
  /* Explicit colour as 0xAARRGGBB; read only when `has_argb` is set. */
  uint32_t argb;
  /* `thicknessScale` — `1.0`, `2.0` or `3.0`, or the value a tablet writes:
   * the size setting times its model's base (Paper Pro 1.2289995, Paper Pure
   * 1.4180763, Paper Pro Move 1.9663551), as the exact doubles firmware
   * 3.30.0.120 writes. Highlighters take `1.0` or a base only. */
  double thickness;
  /* The samples of the stroke, in drawing order. */
  const rm_draft_point* points;
  /* Number of entries in `points`. */
  size_t point_count;
} rm_draft_stroke;

/* The defaults: no `argb` and a thickness of `1.0` for highlighters or `2.0`
 * otherwise. The points are borrowed, not copied. */
RM_API rm_draft_stroke rm_draft_stroke_make(rm_pen_tool tool,
                                            rm_pen_color color,
                                            const rm_draft_point* points,
                                            size_t point_count);

/* What an anchored stroke hangs on. */
typedef enum rm_anchor_kind : int32_t {
  /* The first character of the paragraph: `anchor_type 1`, threshold 0. */
  RM_ANCHOR_FIRST_CHARACTER,
  /* The sentinel "before the text": a line anchor, `anchor_type 2`,
   * threshold 35.75. */
  RM_ANCHOR_BEFORE_TEXT,
  /* The sentinel "after the text" — just past the last character typed,
   * in the paragraph the last Return closes. */
  RM_ANCHOR_AFTER_TEXT,
} rm_anchor_kind;

/* Where a mark is fastened in the typed text: a kind and, for the first
 * character of a paragraph, which paragraph. */
typedef struct rm_draft_anchor {
  /* What the stroke hangs on. */
  rm_anchor_kind kind;
  /* Read only for RM_ANCHOR_FIRST_CHARACTER. */
  int32_t paragraph;
} rm_draft_anchor;

/* A stroke hung on the typed text rather than on the sheet: its coordinates
 * are counted from the pen, so the ink follows the text when it reflows. */
typedef struct rm_draft_mark {
  /* Where the stroke is fastened in the text. */
  rm_draft_anchor anchor;
  /* `anchor_origin_x` — where the pen stands. The left edge of the text for
   * most anchors; the end of the last line for the sentinel after it. The
   * end of a line is the layout's to know, and the format has no layout —
   * so the number arrives from the caller. */
  float pen_origin;
  /* The stroke, with coordinates counted from the pen. */
  rm_draft_stroke stroke;
} rm_draft_mark;

/* A picture placed on the page. The pixels are not in the `.rm`: the file
 * lives beside the page (`<doc>/<page>/<file>`), and the page carries only
 * the 16-byte key and the placement. The key is opaque — minted at insert,
 * not a hash of the pixels — and the UV corners of an uncropped image are
 * plain noughts and ones. */
typedef struct rm_draft_image {
  /* The attachment's file name as the map spells it: `<uuid>.png`,
   * extension included. NUL-terminated UTF-8; ill-formed bytes are written
   * as U+FFFD. */
  const char* file;
  /* The 16 opaque bytes the item and the attachment map share. Sixteen
   * exactly — which is why this is an array and not a pointer and a count:
   * the item and the map have to name the attachment with the same bytes,
   * and a key of another length would be written out all the same, read
   * back as no image at all, and counted nowhere. */
  uint8_t key[16];
  /* The axis-aligned placement, in sheet units: x from the middle, y from
   * the top — or, for an anchored image, both counted from the pen at the
   * anchor, the way a mark's points are. */
  float x, y, width, height;
  /* Fastened to the typed text rather than to the sheet, when set. The
   * tablet hangs such an image on a group carrying the same four anchor
   * fields a mark's group does, and the item's parent is that group instead
   * of the layer. */
  bool has_anchor;
  /* Where the image is fastened; read only when `has_anchor` is set. */
  rm_draft_anchor anchor;
  /* `anchor_origin_x` for the anchored placement, exactly as on a mark.
   * Read only when `has_anchor`. */
  float pen_origin;
} rm_draft_image;

/* A page to be written: everything `rm_write_page` needs, in the same
 * vocabulary the parser answers in.
 *
 * The draft speaks values, not settings: stroke points carry the raw numbers
 * the file stores (a width of 12, not a pen with a ramp), and a mark carries
 * the horizontal its pen stands at — where that number comes from is the
 * caller's business, because the format knows no layout.
 *
 * Every array is borrowed for the duration of the call and copied nowhere. */
typedef struct rm_page_draft {
  /* The page's author, author index 1 of its identifier table. Must be non-nil
   * (at least one non-zero byte, `RM_ERR_INVALID_ARGUMENT`). A document's
   * `.content` spells the same UUID, in the same byte order. */
  uint8_t author[16];
  /* The author the formatting marks are written under, when non-empty
   * paragraphs emit formatting marks; when supplied it must be non-nil and
   * distinct from `author` (`RM_ERR_INVALID_ARGUMENT`). Left unset, one is
   * derived deterministically from `author`. */
  bool has_marks_author;
  /* The marks author; read only when `has_marks_author` is set. */
  uint8_t marks_author[16];
  /* The sheet the page declares. */
  rm_draft_sheet sheet;
  /* The typed-text column. */
  rm_draft_column column;
  /* The paragraphs of the typed text, in order. */
  const rm_draft_paragraph* paragraphs;
  /* Number of entries in `paragraphs`. */
  size_t paragraph_count;
  /* Strokes hung on nothing, in the sheet's own coordinates. */
  const rm_draft_stroke* strokes;
  /* Number of entries in `strokes`. */
  size_t stroke_count;
  /* Strokes hung on the text. */
  const rm_draft_mark* marks;
  /* Number of entries in `marks`. */
  size_t mark_count;
  /* Pictures placed on the page. They stand at the end of the drawing
   * chain, over the strokes — where a freshly inserted image stands on a
   * page the tablet wrote. */
  const rm_draft_image* images;
  /* Number of entries in `images`. */
  size_t image_count;
} rm_page_draft;

/* Write the whole `.rm` file of one page.
 *
 * On success `*out_bytes` is yours until `rm_bytes_free` and `*out_size` says
 * how many. Nothing is written on failure — a half-page is worse than none.
 *
 * Fails with RM_ERR_INVALID_ARGUMENT when the draft, either out parameter, or
 * an array whose count is not nought is null, including a stroke's points
 * (`rm_error.message` names the array); a null pointer beside a count of
 * nought is how a draft says it has none of that kind, and is no error.
 *
 * Fails with RM_ERR_ANCHOR_OUT_OF_RANGE when a mark or an image is fastened
 * to a paragraph the draft has not got (`rm_error.value` names it), and with
 * RM_ERR_TOO_MANY_TO_NUMBER when there are more items of one kind than a
 * page's identifier ranges can name (`rm_error.value` is the limit and
 * `rm_error.message` says of what). */
[[nodiscard]] RM_API rm_status rm_write_page(const rm_page_draft* draft,
                                             uint8_t** out_bytes,
                                             size_t* out_size,
                                             rm_error* out_error);

/* Release what `rm_write_page` handed over. Null is accepted and ignored. */
RM_API void rm_bytes_free(uint8_t* bytes);

#ifdef __cplusplus
}
#endif

#endif /* RMLINES_WRITER_H */

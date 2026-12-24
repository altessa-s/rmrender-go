/* Copyright 2026 ALTESSA SOLUTIONS INC.
 * Use of this source code is governed by an MIT-style license that can be
 * found in the LICENSE file. */

/* What the enumerations of the format mean: the questions a caller asks of a
 * tool, a paragraph style or a column, answered in one place so that no
 * consumer has to keep its own table of the tablet's numbers. */

#include <stdio.h>
#include <string.h>

#include "rm_model_internal.h"

/* The status as a bare English phrase. */
const char* rm_status_string(rm_status status) {
  switch (status) {
    case RM_OK:
      return "ok";
    case RM_ERR_UNEXPECTED_EOF:
      return "the stream ended inside a field";
    case RM_ERR_UNSUPPORTED_FORMAT:
      return "these bytes do not begin as a page";
    case RM_ERR_UNSUPPORTED_VERSION:
      return "a page of a generation this reader does not parse";
    case RM_ERR_MALFORMED_PAGE:
      return "a block would not read";
    case RM_ERR_OUT_OF_MEMORY:
      return "out of memory";
    case RM_ERR_ANCHOR_OUT_OF_RANGE:
      return "an anchor names a paragraph the draft has not got";

    case RM_ERR_TOO_MANY_TO_NUMBER:
      return "more items than a page's counters can name";
    case RM_ERR_INVALID_ARGUMENT:
      return "an argument the call cannot be made with";
    case RM_ERR_ITEMS_NOT_FOUND:
      return "items the page does not hold as living ones";
    case RM_ERR_UNVERIFIED:
      return "the edited page did not read back as meant";
    case RM_ERR_UNSUPPORTED_BLOCK_VERSION:
      return "a page block requires a newer reader";
    case RM_ERR_INCOMPLETE_PAGE:
      return "blocks of the page would not read";
  }

  return "an error without a name";
}

/* Whether two identifiers have the same author and counter. */
bool rm_item_id_equal(rm_item_id a, rm_item_id b) {
  return a.author == b.author && a.counter == b.counter;
}

/* Write `author:counter` into `out`, truncated to `size`, and return the length
 * the whole spelling takes. */
int rm_item_id_format(rm_item_id id, char* out, size_t size) {
  if (out == nullptr && size != 0) return -1;

  return snprintf(out, size, "%u:%llu", (unsigned)id.author,
                  (unsigned long long)id.counter);
}

/* Digits, into a number no wider than `limit` — read strictly as an unsigned
 * integer out of a string: one leading sign is allowed, a minus only on a
 * nought. Written out rather than left to `strtoull`, which takes leading
 * blanks, a minus on anything and a wrap past the top as a number all the
 * same. */
static bool parse_decimal(const char* text, size_t length, uint64_t limit,
                          uint64_t* out) {
  bool negative = false;

  if (length > 0 && (text[0] == '+' || text[0] == '-')) {
    negative = text[0] == '-';
    text += 1;
    length -= 1;
  }

  if (length == 0) return false;

  uint64_t value = 0;

  for (size_t i = 0; i < length; i += 1) {
    if (text[i] < '0' || text[i] > '9') return false;

    uint64_t digit = (uint64_t)(text[i] - '0');

    if (value > (limit - digit) / 10u) return false;

    value = value * 10u + digit;
  }

  if (negative && value != 0) return false;

  *out = value;
  return true;
}

/* Read an `author:counter` spelling; false for anything else, leaving `*out`
 * alone. */
bool rm_item_id_parse(const char* text, rm_item_id* out) {
  if (text == nullptr || out == nullptr) return false;

  const char* colon = strchr(text, ':');

  if (colon == nullptr) return false;

  const char* counter_text = colon + 1;
  uint64_t author, counter;

  if (!parse_decimal(text, (size_t)(colon - text), UINT8_MAX, &author) ||
      !parse_decimal(counter_text, strlen(counter_text), UINT64_MAX,
                     &counter)) {
    return false;
  }

  *out = (rm_item_id){.author = (uint8_t)author, .counter = counter};
  return true;
}

/* Whether the writer can put this tool down. */
bool rmi_pen_tool_valid(rm_pen_tool tool) {
  switch (tool) {
    case RM_TOOL_PAINTBRUSH_1:
    case RM_TOOL_PENCIL_1:
    case RM_TOOL_BALLPOINT_1:
    case RM_TOOL_MARKER_1:
    case RM_TOOL_FINELINER_1:
    case RM_TOOL_HIGHLIGHTER_1:
    case RM_TOOL_ERASER:
    case RM_TOOL_MECHANICAL_PENCIL_1:
    case RM_TOOL_ERASER_AREA:
    case RM_TOOL_PAINTBRUSH_2:
    case RM_TOOL_MECHANICAL_PENCIL_2:
    case RM_TOOL_PENCIL_2:
    case RM_TOOL_BALLPOINT_2:
    case RM_TOOL_MARKER_2:
    case RM_TOOL_FINELINER_2:
    case RM_TOOL_HIGHLIGHTER_2:
    case RM_TOOL_CALIGRAPHY:
    case RM_TOOL_MASKED_ERASER:
    case RM_TOOL_SHADER:
      return true;

    case RM_TOOL_UNKNOWN:
    default:
      return false;
  }
}

/* Whether the colour is an index the palette names. */
bool rmi_pen_color_valid(rm_pen_color color) {
  return (int32_t)color >= (int32_t)RM_COLOR_BLACK &&
         (int32_t)color <= (int32_t)RM_COLOR_HIGHLIGHTER_GRAY;
}

/* thicknessScale as the tablets write it on firmware 3.30.0.120: the size
 * setting (1, 2, 3) times a per-model base, computed in float32 — Paper Pro
 * 1.2289995, Paper Pure 1.4180763, Paper Pro Move 1.9663551. Every stroke of a
 * device carries one of exactly three values (device captures, 2026-12-20).
 * The highlighter has no size menu and writes the base alone. Plain 1.0, 2.0
 * and 3.0 stay valid for pages made by older firmware and other writers. */
static const double kDeviceBase[] = {1.2289994955062866, 1.4180762767791748,
                                     1.9663550853729248};
/* Size setting 2 on each device, in the order of kDeviceBase. */
static const double kDeviceDouble[] = {2.4579989910125732, 2.8361525535583496,
                                       3.9327101707458496};
/* Size setting 3 on each device, in the order of kDeviceBase. */
static const double kDeviceTriple[] = {3.6869983673095703, 4.2542290687561035,
                                       5.8990654945373535};

/* Whether value is one of the first count entries of list. */
static bool in_list(const double* list, size_t count, double value) {
  for (size_t i = 0; i < count; ++i)
    if (value == list[i]) return true;

  return false;
}

/* Whether the thickness scale is one the tablet writes for this tool: the base
 * of a device, or the size setting times it. */
bool rmi_pen_thickness_valid(rm_pen_tool tool, double thickness) {
  if (thickness == 1.0 || in_list(kDeviceBase, 3, thickness)) return true;
  if (rm_pen_tool_is_highlighter(tool)) return false;

  return thickness == 2.0 || thickness == 3.0 ||
         in_list(kDeviceDouble, 3, thickness) ||
         in_list(kDeviceTriple, 3, thickness);
}

/* The custom-colour slot needs a colour value. Ordinary palette entries and
 * the shader have different rules for that value. */
bool rmi_stroke_color_valid(rm_pen_tool tool, rm_pen_color color,
                            bool has_argb) {
  if (!rmi_pen_tool_valid(tool) || !rmi_pen_color_valid(color)) return false;

  if (tool == RM_TOOL_SHADER) {
    return color == RM_COLOR_HIGHLIGHT && has_argb;
  }

  if (rm_pen_tool_is_highlighter(tool)) {
    if (color == RM_COLOR_HIGHLIGHT) return has_argb;
    if (has_argb) return false;

    switch (color) {
      case RM_COLOR_YELLOW:
      case RM_COLOR_GREEN:
      case RM_COLOR_PINK:
      case RM_COLOR_GRAY_OVERLAP:
      case RM_COLOR_HIGHLIGHTER_BLUE:
      case RM_COLOR_HIGHLIGHTER_ORANGE:
      case RM_COLOR_HIGHLIGHTER_GRAY:
        return true;
      default:
        return false;
    }
  }

  if (rm_pen_tool_is_eraser(tool)) {
    return !has_argb && color != RM_COLOR_HIGHLIGHT;
  }

  /* A custom colour on a pen: the tablet keeps and shows the ARGB on the
   * fineliner, ballpoint and marker when the palette index is 9, and drops it
   * on any other index (Paper Pro, 3.30.0.120, device capture 2026-12-20).
   * The paintbrush, pencil and calligraphy pen show it too (Paper Pro Move,
   * device check 2026-12-24). The mechanical pencil is not verified. */
  if (color == RM_COLOR_HIGHLIGHT &&
      (tool == RM_TOOL_FINELINER_2 || tool == RM_TOOL_BALLPOINT_2 ||
       tool == RM_TOOL_MARKER_2 || tool == RM_TOOL_PAINTBRUSH_2 ||
       tool == RM_TOOL_PENCIL_2 || tool == RM_TOOL_CALIGRAPHY)) {
    return has_argb;
  }

  if (has_argb) return false;

  switch (color) {
    case RM_COLOR_BLACK:
    case RM_COLOR_GRAY:
    case RM_COLOR_WHITE:
    case RM_COLOR_BLUE:
    case RM_COLOR_RED:
    case RM_COLOR_GREEN_2:
    case RM_COLOR_CYAN:
    case RM_COLOR_MAGENTA:
    case RM_COLOR_YELLOW_2:
      return true;
    default:
      return false;
  }
}

/* Automatic column width follows the screen dimensions. Use medium when the
 * setting or the screen supplies no usable choice. */
float rmi_resolved_column_width(uint64_t setting, uint32_t screen_width,
                                uint32_t screen_height) {
  rm_text_column choice = RM_COLUMN_MEDIUM;

  if (setting <= 2u) {
    choice = (rm_text_column)setting;
  } else if (setting == 4u && screen_width != 0 && screen_height != 0) {
    choice = screen_width < 1000u   ? RM_COLUMN_NARROW
             : screen_width < 1500u ? RM_COLUMN_MEDIUM
                                    : RM_COLUMN_WIDE;
  }

  return rm_text_column_width(choice);
}

/* Whether the key is null or all zero bytes. */
bool rmi_uuid_is_nil(const uint8_t uuid[16]) {
  static constexpr uint8_t NIL_UUID[16] = {0};

  if (uuid == nullptr) return true;

  return memcmp(uuid, NIL_UUID, sizeof NIL_UUID) == 0;
}

/* Whether the tool is one of the erasers. */
bool rm_pen_tool_is_eraser(rm_pen_tool tool) {
  return tool == RM_TOOL_ERASER || tool == RM_TOOL_ERASER_AREA ||
         tool == RM_TOOL_MASKED_ERASER;
}

/* Whether the tool is one of the highlighters. */
bool rm_pen_tool_is_highlighter(rm_pen_tool tool) {
  return tool == RM_TOOL_HIGHLIGHTER_1 || tool == RM_TOOL_HIGHLIGHTER_2;
}

/* The list family a paragraph style belongs to, or RM_LIST_NONE. */
rm_list_family rm_paragraph_style_list_family(rm_paragraph_style style) {
  switch (style) {
    case RM_PARA_BULLET:
    case RM_PARA_BULLET_NESTED:
      return RM_LIST_BULLET;
    case RM_PARA_CHECKBOX:
    case RM_PARA_CHECKBOX_CHECKED:
    case RM_PARA_CHECKBOX_NESTED:
    case RM_PARA_CHECKBOX_CHECKED_NESTED:
      return RM_LIST_CHECKBOX;
    case RM_PARA_NUMBERED:
    case RM_PARA_NUMBERED_NESTED:
      return RM_LIST_NUMBERED;
    default:
      return RM_LIST_NONE;
  }
}

/* Whether the style is an item of a bullet, checkbox or numbered list. */
bool rm_paragraph_style_is_list_item(rm_paragraph_style style) {
  return rm_paragraph_style_list_family(style) != RM_LIST_NONE;
}

/* Extra style fields distinguish paragraphs that share the same first byte,
 * including the second heading and nested lists. */
rm_paragraph_style rm_paragraph_format_style(
    const rm_paragraph_format* format) {
  if (format == nullptr) return RM_PARA_UNKNOWN;

  switch (format->raw) {
    case 0:
      return RM_PARA_BASIC;
    case 1:
      return RM_PARA_PLAIN;
    case 2:
      return RM_PARA_HEADING;
    case 3:
      return RM_PARA_SUBHEADING;
    case 4:
      return RM_PARA_BULLET;
    case 5:
      return RM_PARA_BULLET_NESTED;
    case 6:
      return RM_PARA_CHECKBOX;

    case 7:
      return RM_PARA_CHECKBOX_CHECKED;
    case 8:
      return RM_PARA_CHECKBOX_NESTED;
    case 9:
      return RM_PARA_CHECKBOX_CHECKED_NESTED;
    case 10:
      return RM_PARA_NUMBERED;
    case 11:
      return RM_PARA_NUMBERED_NESTED;
    case 12:
      return RM_PARA_IMAGE_BLOCK;
    default:
      return RM_PARA_UNKNOWN;
  }
}

/* Whether the record carries tag 2 or tag 3. */
bool rm_paragraph_format_has_further_fields(const rm_paragraph_format* format) {
  if (format == nullptr) return false;

  return format->has_second || format->has_third;
}

/* The heading level of the paragraph: 1 to 3, or 0 when it is not a heading. */
int rm_paragraph_format_heading_level(const rm_paragraph_format* format) {
  if (format == nullptr) return 0;

  switch (rm_paragraph_format_style(format)) {
    case RM_PARA_HEADING:
      return 1;
    case RM_PARA_SUBHEADING:
      return rm_paragraph_format_has_further_fields(format) ? 2 : 3;
    default:
      return 0;
  }
}

/* The nesting depth of a list item, counted from 1; 1 for anything else. */
int rm_paragraph_format_level(const rm_paragraph_format* format) {
  if (format == nullptr) return 1;
  if (!rm_paragraph_style_is_list_item(rm_paragraph_format_style(format)))
    return 1;
  if (!format->has_third) return 1;

  return (int)(format->third & 0x0Fu) + 1;
}

/* The state bits of a checkbox item's `tag 3`. */
constexpr uint32_t TICKED_BIT = 0x100u;
/* Set on an item whose nested items are ticked. */
constexpr uint32_t TICKED_NESTED_BIT = 0x200u;

/* Whether the paragraph's style belongs to the checkbox family of lists. */
static bool is_checkbox(const rm_paragraph_format* format) {
  return rm_paragraph_style_list_family(rm_paragraph_format_style(format)) ==
         RM_LIST_CHECKBOX;
}

/* Whether tag 3 or the paragraph style says the checkbox is ticked. */
bool rm_paragraph_format_is_ticked(const rm_paragraph_format* format) {
  if (format == nullptr) return false;

  rm_paragraph_style style = rm_paragraph_format_style(format);

  if (style == RM_PARA_CHECKBOX_CHECKED ||
      style == RM_PARA_CHECKBOX_CHECKED_NESTED)
    return true;

  return is_checkbox(format) && format->has_third &&
         (format->third & TICKED_BIT) != 0;
}

/* Whether bit 9 of tag 3 says an item nested under this one is ticked. */
bool rm_paragraph_format_has_ticked_nested_items(
    const rm_paragraph_format* format) {
  if (format == nullptr) return false;

  return is_checkbox(format) && format->has_third &&
         (format->third & TICKED_NESTED_BIT) != 0;
}

/* How the checkbox of a paragraph is shown, reading the nested items when the
 * file does not say. */
rm_checkbox_state rm_text_block_checkbox_state(const rm_text_block* text,
                                               size_t paragraph) {
  if (text == nullptr || text->paragraphs == nullptr ||
      paragraph >= text->paragraph_count)
    return RM_CHECKBOX_NONE;

  const rm_paragraph* line = &text->paragraphs[paragraph];

  if (!line->has_format || !is_checkbox(&line->format)) return RM_CHECKBOX_NONE;
  if (rm_paragraph_format_is_ticked(&line->format)) return RM_CHECKBOX_TICKED;
  if (rm_paragraph_format_has_ticked_nested_items(&line->format))
    return RM_CHECKBOX_PARTIAL;

  /* The nested items are the paragraphs after this one that stand deeper, up
   * to the first that does not — whatever their own families. */
  int level = rm_paragraph_format_level(&line->format);

  for (size_t next = paragraph + 1; next < text->paragraph_count; next += 1) {
    const rm_paragraph* nested = &text->paragraphs[next];
    bool listed =
        nested->has_format && rm_paragraph_style_is_list_item(
                                  rm_paragraph_format_style(&nested->format));

    if ((listed ? rm_paragraph_format_level(&nested->format) : 0) <= level)
      break;
    if (rm_paragraph_format_is_ticked(&nested->format))
      return RM_CHECKBOX_PARTIAL;
  }

  return RM_CHECKBOX_UNTICKED;
}

/* The width of the column in the file's units. */
float rm_text_column_width(rm_text_column column) {
  switch (column) {
    case RM_COLUMN_NARROW:
      return 740.0f;
    case RM_COLUMN_MEDIUM:
      return 936.0f;
    case RM_COLUMN_WIDE:
      return 1152.0f;
  }

  return 740.0f;
}

/* The number tag 9 of the scene block stores for the column. */
uint8_t rm_text_column_setting(rm_text_column column) {
  switch (column) {
    case RM_COLUMN_NARROW:
      return 0;
    case RM_COLUMN_MEDIUM:
      return 1;
    case RM_COLUMN_WIDE:
      return 2;
  }

  return 0;
}

/* How much of the sheet's width typed text may claim. Set against the
 * tablet's own pairing of column to device: 1152 / 1404 = 0.82 is what it
 * does on a reMarkable 2, so 0.85 admits that and nothing wider. */
constexpr double RM_TEXT_SHARE_OF_SHEET = 0.85;

/* The widest column that fits a sheet of this width with room to spare. */
rm_text_column rm_text_column_widest_fitting(double sheet_width) {
  double usable = sheet_width * RM_TEXT_SHARE_OF_SHEET;
  rm_text_column widest = RM_COLUMN_NARROW;
  const rm_text_column all[] = {RM_COLUMN_NARROW, RM_COLUMN_MEDIUM,
                                RM_COLUMN_WIDE};

  for (size_t i = 0; i < sizeof all / sizeof *all; i += 1) {
    if ((double)rm_text_column_width(all[i]) <= usable) widest = all[i];
  }

  return widest;
}

/* Copyright 2026 ALTESSA SOLUTIONS INC.
 * Use of this source code is governed by an MIT-style license that can be
 * found in the LICENSE file. */

#ifndef RMRENDER_H
#define RMRENDER_H
#include <stddef.h>
#include <stdint.h>

#include "export.h"
#define RMRENDER_VERSION_MAJOR 1
#define RMRENDER_VERSION_MINOR 6
#define RMRENDER_VERSION_PATCH 4
/* The number of PDF points in one tablet unit. */
constexpr double RMR_POINTS_PER_UNIT = 0.317180616;

/* The status every rmrender call returns. */
typedef enum rmr_status : uint32_t {
  RMR_OK, /* The call succeeded. */
  /* An argument was null, out of range or malformed. */
  RMR_ERR_INVALID_ARGUMENT,
  RMR_ERR_OUT_OF_MEMORY, /* An allocation failed. */
  RMR_ERR_LIMIT,         /* The input or output exceeded a limit. */
  RMR_ERR_UNSUPPORTED,   /* The backend lacks a capability the input needs. */
  RMR_ERR_BACKEND,       /* The backend failed. */
  RMR_ERR_CANCELLED      /* The caller cancelled the call. */
} rmr_status;

/* Error details: the status code, the item index and a message. */
typedef struct {
  rmr_status code;   /* The status the call returned. */
  size_t index;      /* Index of the item that failed, when there is one. */
  char message[192]; /* Human-readable message. */
} rmr_error;

/* A point. */
typedef struct {
  double x, y; /* Horizontal and vertical coordinates. */
} rmr_point;

/* A rectangle by its origin and size. */
typedef struct {
  double x, y, width, height; /* Origin and size. */
} rmr_rect;

/* An affine transform: the matrix a, b, c, d and the translation tx, ty. */
typedef struct {
  double a, b, c, d, tx, ty; /* The matrix entries and the translation. */
} rmr_transform;

/* A color in floating-point channels, with alpha. */
typedef struct {
  double red, green, blue, alpha; /* Color channels and alpha, each in 0..1. */
} rmr_color;

/* The end cap of a stroke. */
typedef enum rmr_cap : uint32_t {
  RMR_CAP_ROUND,  /* Rounded end. */
  RMR_CAP_SQUARE, /* Squared end that extends past the point. */
  RMR_CAP_BUTT    /* Flat end at the point. */
} rmr_cap;

/* The join between segments of a stroke. */
typedef enum rmr_join : uint32_t {
  RMR_JOIN_ROUND, /* Rounded join. */
  RMR_JOIN_BEVEL, /* Beveled join. */
  RMR_JOIN_MITER  /* Pointed join, cut at the miter limit. */
} rmr_join;

/* The way a draw blends with what lies beneath it. */
typedef enum rmr_blend : uint32_t {
  RMR_BLEND_NORMAL,  /* Source over the page. */
  RMR_BLEND_DARKEN,  /* The darker of source and page. */
  RMR_BLEND_MULTIPLY /* Source multiplied with the page. */
} rmr_blend;

/* The kind of a path element. */
typedef enum rmr_element_kind : uint32_t {
  RMR_MOVE,  /* Start a new subpath at end. */
  RMR_LINE,  /* Straight line to end. */
  RMR_CURVE, /* Cubic curve to end with two control points. */
  RMR_CLOSE  /* Close the subpath. */
} rmr_element_kind;

/* One element of a path: its kind and the points that belong to it. */
typedef struct {
  rmr_element_kind kind; /* What the element does. */
  /* The end point and the two control points of a curve. */
  rmr_point end, control1, control2;
} rmr_element;

/* A borrowed path made of elements. */
typedef struct {
  const rmr_element* elements; /* The elements. */
  size_t count;                /* Number of elements. */
} rmr_path_view;

/* A path whose elements the caller owns and frees. */
typedef struct {
  rmr_element* elements; /* The elements. */
  size_t count;          /* Number of elements. */
} rmr_path;

/* Width is already calibrated, in page units; coordinates are .rm coordinates
 * (x from page centre, y down). Outline does NOT apply pressure or raw-width
 * scaling. */
typedef struct {
  rmr_point position; /* Centre of the sample. */
  double width;       /* Calibrated width of the stroke at the sample. */
} rmr_sample;

/* The size limits a call enforces on its input and output. */
typedef struct {
  /* The most points, path elements, draws and plan bytes allowed. */
  size_t maximum_points, maximum_elements, maximum_draws, maximum_plan_bytes;
  /* The most bytes a bitmap and a PDF may take. */
  size_t maximum_bitmap_bytes, maximum_pdf_bytes;
  uint32_t maximum_bitmap_side; /* The longest side of a bitmap in pixels. */
  /* The largest absolute coordinate and the largest width accepted. */
  double maximum_coordinate, maximum_width;
} rmr_limits;

/* How a draw paints its shape. */
typedef enum rmr_draw_mode : uint32_t {
  RMR_FILL,        /* Fill the path. */
  RMR_STROKE,      /* Stroke the path. */
  RMR_IMAGE,       /* Draw an image clipped to the path. */
  RMR_FILL_STROKE, /* Fill and stroke the path in one operation. */
  RMR_TEXT,        /* Draw a line of text. */
  RMR_PDF          /* Draw a page of a PDF. */
} rmr_draw_mode;

/* Optional one-bit image mask: MSB first, row zero at top, 0 paints, 1 is
 * paper. A zero-initialized view disables masking. Nonempty masks are supported
 * only for RMR_FILL, clipped to its path, and deep-copied into the plan. */
typedef struct {
  const uint8_t* bytes; /* The mask bits. */
  /* Size of the mask in pixels and row stride in bytes. */
  size_t width, height, stride;
  rmr_rect box; /* The page area the mask covers. */
} rmr_mask_view;

/* Encoded PNG/JPEG, copied into the plan. Transform maps top-down normalized
 * image coordinates (u,v) to page coordinates. RMR_IMAGE uses path as its
 * nonzero clip, color.alpha and blend as paint; RGB is ignored. Images cannot
 * carry masks, erasers or groups. Decoder and decoded-size limits belong to
 * the backend; plan byte limits bound the encoded data. */
typedef struct {
  const uint8_t* bytes;    /* The encoded image bytes. */
  size_t size;             /* Length of the encoded image in bytes. */
  rmr_transform transform; /* Maps image coordinates to page coordinates. */
} rmr_image_view;

/* One UTF-8 Helvetica line, font fallback/shaping supplied by the platform.
 * Baseline origin and relative ink/typographic bounds are y-down page units.
 * At most 65,536 UTF-8 bytes; plans deep-copy bytes (no terminator required).
 * Bounds come from the same text provider used by the drawing backend. No path,
 * mask, image, erasers or group on TEXT. Color/blend apply normally. */
typedef struct {
  const char* utf8; /* The text in UTF-8. */
  size_t size;      /* Length of the text in bytes. */
  double font_size; /* Font size in page units. */
  rmr_point origin; /* The origin of the baseline. */
  rmr_rect bounds;  /* The bounds of the text relative to the origin. */
} rmr_text_view;

/* One draw of a plan: its shape, mode, colors, blend and optional mask. */
typedef struct {
  rmr_path_view path; /* The shape of the draw. */
  rmr_draw_mode mode; /* How the shape is painted. */
  rmr_color color;    /* The paint color. */
  rmr_blend blend;    /* How the draw blends with the page. */
  double line_width;  /* Stroke width in page units. */
  rmr_cap cap;        /* Cap at the ends of stroked lines. */
  rmr_join join;      /* Join between stroked segments. */
  rmr_mask_view mask; /* Optional mask that cuts holes in the paint. */
  /* Subtract these nonzero-filled contours in order before painting. Stroke
   * mode first becomes its native stroked outline; mask applies afterward.
   * Plans own deep copies. Eraser references count toward maximum_elements. */
  const rmr_path_view* erasers;
  size_t eraser_count; /* Number of erasers. */
  /* Contiguous equal nonzero tokens form one isolated transparency group.
   * A different token (including zero) ends the group. Members must have
   * color.alpha=1 and blend=NORMAL; group style is identical within a run.
   * Tokens have no relationship across runs. Zero means ordinary drawing. */
  uint64_t group;
  double group_alpha; /* Alpha of the transparency group the draw belongs to. */
  rmr_blend group_blend; /* Blend mode of that group. */
  /* The image of an RMR_IMAGE draw, or the PDF of an RMR_PDF draw. */
  rmr_image_view image;
  /* FILL_STROKE uses color for fill, stroke_color for outline, each with
   * its own alpha, in one native operation. No masks/erasers/groups on this
   * mode. Native MITER uses miter_limit (default 10); rmr_outline uses limit 2.
   */
  rmr_color stroke_color;
  rmr_text_view text; /* The text of an RMR_TEXT draw. */
  /* RMR_PDF: image.bytes contains an entire PDF, image.transform maps a
   * normalized top-down visible box to page space. Use CropBox intersected
   * with MediaBox, falling back to MediaBox for a missing or empty crop.
   * pdf_page is zero-based.
   * Path clips the source; no masks/erasers/groups. Source rotation is
   * honored. PDF input is copied, native decoding is backend-owned. */
  size_t pdf_page;
  /* Zero selects the backend default 10; explicit values must be >= 1. */
  double miter_limit;
} rmr_draw;

/* A render plan: the draws to execute in order. */
typedef struct rmr_plan rmr_plan;

/* A byte buffer that the caller frees. */
typedef struct {
  uint8_t* bytes; /* The bytes. */
  size_t size;    /* Length in bytes. */
} rmr_buffer;

/* One render call owns its context. Immutable plans may be shared between
 * calls. All output arguments are unchanged on failure. Error is optional and
 * unchanged on success. Owning results must not be copied; free before reusing
 * an output. */
/* Library version string (e.g. "1.2.0"), statically owned. */
RMR_API const char* rmr_version(void);

/* Static, null-terminated description of status, for logging. */
RMR_API const char* rmr_status_string(rmr_status status);

/* Built-in default limits, used wherever a limits pointer is null. */
RMR_API rmr_limits rmr_limits_default(void);

/* Releases path's elements and zeroes it; a null pointer is a no-op. */
RMR_API void rmr_path_free(rmr_path* path);

/* Releases buffer's bytes and zeroes it; a null pointer is a no-op. */
RMR_API void rmr_buffer_free(rmr_buffer* buffer);

/* Calibrated stroke outline from sampled centerline points and widths. */
[[nodiscard]] RMR_API rmr_status rmr_outline(const rmr_sample* points,
                                             size_t count, rmr_cap cap,
                                             rmr_join join,
                                             const rmr_limits* limits,
                                             rmr_path* out, rmr_error* error);

/* Deep copies commands and paths. Viewport crops; geometry is never silently
 * rescaled to fit it. Draw order is caller supplied. No automatic layer
 * grouping. */
[[nodiscard]] RMR_API rmr_status
rmr_plan_create(const rmr_draw* draws, size_t count, rmr_rect viewport,
                const rmr_limits* limits, rmr_plan** out, rmr_error* error);

/* Concatenate borrowed plans in order into an independent owned plan.
 * The caller accounts for borrowed input memory; scratch/result share limits.
 * Group tokens are kept distinct across plan boundaries. */
[[nodiscard]] RMR_API rmr_status
rmr_plan_concat(const rmr_plan* const* plans, size_t count, rmr_rect viewport,
                const rmr_limits* limits, rmr_plan** out, rmr_error* error);

/* Releases plan's draws, elements, masks and eraser storage; a null pointer
 * is a no-op. */
RMR_API void rmr_plan_free(rmr_plan* plan);

/* Accounted owned heap bytes; excludes allocator/native framework overhead. */
RMR_API size_t rmr_plan_bytes(const rmr_plan* plan);

/* Number of draw commands; null plan returns 0. */
RMR_API size_t rmr_plan_count(const rmr_plan* plan);

/* The viewport plan was created with, or {0,0,0,0} if plan is null. */
RMR_API rmr_rect rmr_plan_viewport(const rmr_plan* plan);

/* Borrowed draw at index, valid until plan is freed; out-of-range or null
 * plan returns nullptr. */
RMR_API const rmr_draw* rmr_plan_draw(const rmr_plan* plan, size_t index);

/* Bounds conservatively include curve control points and stroked caps/joins. */
RMR_API rmr_rect rmr_plan_bounds(const rmr_plan* plan);

/* Maps a .rm viewport to a top-left-origin, y-down PDF transform at
 * points_per_unit scale. */
[[nodiscard]] RMR_API rmr_status rmr_page_to_pdf(rmr_rect viewport,
                                                 double points_per_unit,
                                                 rmr_transform* out,
                                                 rmr_error* error);

/* Applies transform to point. */
RMR_API rmr_point rmr_transform_point(rmr_transform transform, rmr_point point);

/* Rounded output sheet and .rm -> bottom-left, y-up output transform.
 * Width/height are output units (PDF points, or pixels for a bitmap).
 * No native handles; constructing this value allocates nothing. */
typedef struct {
  double width, height;    /* Width and height in points. */
  rmr_transform transform; /* Maps page units to the sheet's points. */
} rmr_sheet;

/* A paper size that sheets and PDF pages are laid out for. */
typedef enum rmr_paper : uint32_t {
  RMR_PAPER_A4,     /* ISO A4 portrait. */
  RMR_PAPER_LETTER, /* US Letter portrait. */
  RMR_PAPER_TABLET  /* The tablet's own canvas. */
} rmr_paper;

/* A4/Letter turn with a landscape canvas; TABLET uses POINTS_PER_UNIT. */
[[nodiscard]] RMR_API rmr_status rmr_paper_points(rmr_paper paper,
                                                  double canvas_width,
                                                  double canvas_height,
                                                  rmr_point* out,
                                                  rmr_error* error);

/* Round max(floor, bounds.size*scale) to whole units, ties away from zero.
 * Centre horizontally and align the content's top; do not rescale after
 * rounding. bounds is in .rm coordinates (y down).
 * A rounded zero size or arithmetic overflow returns LIMIT. */
[[nodiscard]] RMR_API rmr_status rmr_sheet_create(rmr_rect bounds,
                                                  double floor_width,
                                                  double floor_height,
                                                  double scale, rmr_sheet* out,
                                                  rmr_error* error);

/* Paper floor with the fixed width-derived scale, for a measured page. */
[[nodiscard]] RMR_API rmr_status
rmr_paper_sheet(rmr_paper paper, double canvas_width, double canvas_height,
                rmr_rect bounds, rmr_sheet* out, rmr_error* error);

#endif

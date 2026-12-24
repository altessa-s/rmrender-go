/* Copyright 2026 ALTESSA SOLUTIONS INC.
 * Use of this source code is governed by an MIT-style license that can be
 * found in the LICENSE file. */

#ifndef RMR_OUTPUT_H
#define RMR_OUTPUT_H
#include "backend.h"

/* A bitmap of pixel rows with its size and row stride. */
typedef struct {
  uint8_t* pixels; /* Premultiplied RGBA8 pixels, first row at top. */
  size_t width, height, stride; /* Size in pixels and row stride in bytes. */
} rmr_bitmap;

/* Premultiplied RGBA8, tightly packed, first row at top. */
/* Frees pixels and zeroes bitmap; a null bitmap is a no-op. */
RMR_API void rmr_bitmap_free(rmr_bitmap* bitmap);

/* How PDF output draws grained ink (pencils, brushes, ballpoints): its 1-bit
 * grain is a stencil mask clipped to the stroke's outline. MASK draws opaque
 * ink's stencil straight onto the page, half the bytes of GROUP; GROUP wraps
 * each stroke in a transparency group of its own, as rmrender 1.4 did on
 * Cairo, where viewers antialias the clipped edge twice and draw it lighter.
 * Translucent ink is grouped either way. The Apple backend always draws the
 * MASK way; it accepts both values. */
typedef enum rmr_pdf_grain : uint32_t {
  RMR_PDF_GRAIN_MASK, /* Grain is a stencil mask clipped to the stroke. */
  RMR_PDF_GRAIN_GROUP /* Each grained stroke is a transparency group. */
} rmr_pdf_grain;

/* What a document export does with an unreadable page: a page whose .rm file
 * is in the archive but does not parse, because it is truncated, malformed or
 * of a version RMLines does not read. A listed page without a .rm file is not
 * one: the tablet writes none for a page nobody wrote on, and such a page is
 * always drawn as an empty page on its template. An allocation failure or a
 * limit met while parsing still fails the export, whatever the policy.
 *
 * STRICT, the default, fails the export with the parser's status (BACKEND, or
 * UNSUPPORTED for a newer version), error.index set to the page's zero-based
 * place in the document and a message naming it and its ID. BLANK draws the
 * page as one without a .rm file: an empty page on its template or, over an
 * imported PDF, the PDF page without marks. PLACEHOLDER draws "Rendering
 * error" in the middle of the page, dark grey on a light rounded box, its type
 * 5% of the page's width, in Noto Sans, the face typed text is set in, so that
 * the label embeds as typed text does: on a plain sheet of the page's size
 * without its template or, over an imported PDF, on the PDF page without
 * marks. The label needs the export's fonts; without them the export fails as
 * a page of typed text does. SVG pages carry it as glyph outlines. */
typedef enum rmr_unreadable_policy : uint32_t {
  RMR_UNREADABLE_STRICT,     /* Fail the export when a page cannot be read. */
  RMR_UNREADABLE_BLANK,      /* Leave the page blank. */
  RMR_UNREADABLE_PLACEHOLDER /* Draw a placeholder in place of the page. */
} rmr_unreadable_policy;

/* Told of an unreadable page by a document export: page is its zero-based
 * place in the document and status what parsing it failed with. Called once
 * per unreadable page the export reaches, in page order, on the calling
 * thread, before the page is drawn or, under STRICT, before the export fails
 * with it. It must not call back into rmrender. */
typedef void (*rmr_unreadable_fn)(void* context, size_t page,
                                  rmr_status status);

/* Document page progress, synchronous on the calling thread. The context
 * is borrowed for the export call. On Linux it can run with the PDFium lock
 * held: it must be quick and must not call back into rmrender. */
typedef void (*rmr_progress_fn)(void* context, size_t completed, size_t total);

/* PDF drawing options for the *_with_options entry points. Start from
 * rmr_pdf_options_default(), which fills abi_version and struct_size, and
 * change the fields needed. A null options pointer selects the defaults. A
 * newer library reads only the fields within struct_size and gives fields
 * added after them their default; a wrong abi_version, a struct_size smaller
 * than this first version or an unknown value returns INVALID_ARGUMENT. */
#define RMR_PDF_OPTIONS_ABI 1u
/* Options of PDF output, with the ABI version first. */
typedef struct {
  uint32_t abi_version; /* ABI version of this struct. */
  size_t struct_size;   /* Size of this struct as the caller built it. */
  rmr_pdf_grain grain;  /* How grained ink is drawn. */
  /* Read when struct_size covers it. 0, the default, writes ink paths at full
   * precision, exactly as CoreGraphics would. 1 to 6 round the Apple backend's
   * ink path coordinates to that many decimal places of a point (stroke
   * coordinates, in page units, to as many places, which is finer): 2 is
   * invisible at print resolution and makes ink-heavy files about a quarter
   * smaller. On pages holding text, images or embedded PDFs, CoreGraphics
   * draws the marks from the first of them to the last at full precision; the
   * Cairo backend ignores this field. */
  uint32_t decimals;
  /* Read when struct_size covers them, by the document exports only (PDF in
   * every mode, and SVG through *_document_svg_with_options): what they do
   * with an unreadable page (see rmr_unreadable_policy) and, when
   * on_unreadable is not null, whom they tell of each, with
   * unreadable_context. */
  rmr_unreadable_policy unreadable;
  rmr_unreadable_fn on_unreadable; /* Called for a page that cannot be read. */
  void* unreadable_context;        /* Context passed to on_unreadable. */
  /* Document exports only (all PDF modes, buffer or output, and SVG): called
   * with (0, total) before any page is drawn, then once after each completed
   * page, with completed increasing through total. Completed means settled:
   * its page output is written and that page's work cannot fail any more.
   * Reports may lag drawing by the pipeline window. No completion is reported
   * for a failed or cancelled page, or for work still pending when export
   * fails or is cancelled. Final PDF assembly can still fail after all pages
   * settle; progress does not promise a successful export.
   * total is the selected output page count after maximum_pages: live/recovered
   * archive pages, or source PDF pages when none are listed, or one blank page
   * for an empty notebook. Refused/hidden source references, skipped blocks,
   * missing .rm files and BLANK/PLACEHOLDER pages do not remove output pages.
   * STRICT or unsupported preserving/recomposed pages fail, without reducing
   * total. Argument validation, opening the attached PDF and page-count checks
   * fail without a report.
   * Once (0, total) is reported, any later failure follows that initial
   * report, including a STRICT unreadable-page failure during preflight.
   * Read only when struct_size covers both fields; null means no calls.
   * A null callback adds no progress work. */
  rmr_progress_fn progress;
  void* progress_context; /* Borrowed; default null. */
} rmr_pdf_options;

/* {RMR_PDF_OPTIONS_ABI, sizeof(rmr_pdf_options), RMR_PDF_GRAIN_MASK, 0,
 * RMR_UNREADABLE_STRICT, nullptr, nullptr, nullptr, nullptr}. */
RMR_API rmr_pdf_options rmr_pdf_options_default(void);

/* Where the *_to_output entry points write a PDF: write receives the file's
 * bytes in order, on the calling thread, as the export completes them, never
 * with size 0; bytes are borrowed for the call only. It returns RMR_OK to go
 * on; any other status stops the export, which returns that status with the
 * message "PDF output write failed" and never calls write again. write must
 * not call back into rmrender. Set abi_version to RMR_OUTPUT_ABI and
 * struct_size to sizeof(rmr_output); a wrong abi_version, a struct_size
 * smaller than this first version or a null write returns INVALID_ARGUMENT
 * before anything is written.
 *
 * The file is the one the buffer entry points return, byte for byte, but what
 * has been written no longer takes memory. On any failure, cancellation
 * included, write has received part of a file, which the caller discards
 * (write to a temporary file, renamed once the export succeeds).
 * maximum_pdf_bytes still bounds the whole file as it bounds a buffer, and the
 * inputs and intermediates it bounds stay bounded by it: raise it to write
 * larger files. */
#define RMR_OUTPUT_ABI 1u
/* A streaming output: the callbacks that receive the rendered bytes. */
typedef struct {
  uint32_t abi_version; /* ABI version of this struct. */
  size_t struct_size;   /* Size of this struct as the caller built it. */
  /* Receives the next bytes of the output. */
  rmr_status (*write)(void* context, const uint8_t* bytes, size_t size);
  void* context; /* Context passed to write. */
} rmr_output;

#endif

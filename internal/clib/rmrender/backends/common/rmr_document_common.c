/* Copyright 2026 ALTESSA SOLUTIONS INC.
 * Use of this source code is governed by an MIT-style license that can be
 * found in the LICENSE file. */

/* Document export, shared by the Apple and Cairo document libraries. Each one
 * compiles this file with its own rmr_text_platform.h on the include path,
 * which names the backend's entry points. */

#include <rmlines/parser.h>
#include <stdio.h>

#include "../common/rmr_pdf_options.h"
#include "../common/rmr_pdf_output.h"
#include "rmr_pdf_platform.h"
#include "rmr_text_platform.h"
#include RMR_TEXT_DOCUMENT_HEADER

/* How the PDF output relates to a source PDF: fresh, preserved or recomposed.
 */
typedef enum {
  PDF_FRESH,       /* A PDF built from scratch. */
  PDF_INCREMENTAL, /* An incremental update of the source PDF. */
  PDF_RECOMPOSED,  /* The source PDF recomposed from its pages. */
  SVG_PAGES        /* SVG output, one document per page. */
} pdf_output_mode;

/* Renders one assembled page as SVG on its sheet: the visible source PDF page
 * becomes a PDF command under the marks, mapped like the PDF overlay maps it.
 * used counts output bytes already produced against maximum_pdf_bytes. */
static rmr_status page_svg(const rmr_pdf_page* page, rmr_asset_view pdf,
                           double raster_dpi, const rmr_limits* limits,
                           size_t used, rmr_cancel_fn cancel, void* context,
                           rmr_buffer* out, rmr_error* e) {
  size_t marks = rmr_plan_count(page->marks);
  bool source = page->has_source && page->source_visible;
  rmr_limits remaining = *limits;

  if (marks + 1 > remaining.maximum_plan_bytes / sizeof(rmr_draw))
    return RMR_TEXT_FAIL(e, RMR_ERR_LIMIT, "SVG page scratch limit");

  rmr_draw* draws = calloc(marks + 1, sizeof *draws);

  if (!draws)
    return RMR_TEXT_FAIL(e, RMR_ERR_OUT_OF_MEMORY,
                         "SVG page allocation failed");

  remaining.maximum_plan_bytes -= (marks + 1) * sizeof *draws;

  rmr_rect r = page->source_rect;
  rmr_element clip[] = {
      {.kind = RMR_MOVE, .end = {r.x, r.y}},
      {.kind = RMR_LINE, .end = {r.x + r.width, r.y}},
      {.kind = RMR_LINE, .end = {r.x + r.width, r.y + r.height}},
      {.kind = RMR_LINE, .end = {r.x, r.y + r.height}},
      {.kind = RMR_CLOSE}};

  if (source)
    draws[0] = (rmr_draw){
        .mode = RMR_PDF,
        .path = {clip, 5},
        .color = {0, 0, 0, 1},
        .image = {pdf.bytes, pdf.size, {r.width, 0, 0, r.height, r.x, r.y}},
        .pdf_page = page->source_page};

  for (size_t i = 0; i < marks; i++)
    draws[(source ? 1 : 0) + i] = *rmr_plan_draw(page->marks, i);

  rmr_plan* plan = nullptr;
  rmr_status s =
      rmr_plan_create(draws, marks + (source ? 1 : 0),
                      rmr_plan_viewport(page->marks), &remaining, &plan, e);
  free(draws);

  if (s != RMR_OK) return s;

  remaining = *limits;
  remaining.maximum_pdf_bytes -= used;
  rmr_svg_pages pages = {0};
  const rmr_plan* plans[] = {plan};
  s = RMR_TEXT_NATIVE(svg)(plans, &page->sheet, 1, raster_dpi, &remaining,
                           cancel, context, &pages, e);
  rmr_plan_free(plan);

  if (s != RMR_OK) return s;

  *out = pages.pages[0];
  pages.pages[0] = (rmr_buffer){0};
  rmr_svg_pages_free(&pages);
  return RMR_OK;
}

/* The size a page's marks are planned at and the viewport that plan gets,
 * measured before the plan is built so the page's sheet can be made early. */
typedef struct {
  rmr_point size;    /* The size of the page on the canvas. */
  rmr_rect viewport; /* The part of the canvas the page covers. */
} page_shape;

/* Build the marks plan of parsed (a blank sheet when null) at size or, with
 * out null, measure only the viewport that plan would get. Marks over a source
 * PDF paint no notebook template, as AnnotatedPDFRenderer, and keep a 5 mm
 * centreline margin; outlines draws typed text as glyph outlines. */
static rmr_status page_marks(const rm_page* parsed, bool source, bool outlines,
                             rmr_point size,
                             const rmr_page_resources* resources,
                             const RMR_TEXT_NATIVE(fonts) * fonts,
                             const rmr_limits* limits, rmr_rect* viewport,
                             rmr_plan** out, rmr_error* e) {
  rm_page page = parsed ? *parsed
                        : (rm_page){.background_visible = true,
                                    .root_document_visible = true};

  if (source) page.has_template_name = false;

  rmr_ink_edge edge = source ? RMR_EDGE_CENTRELINE : RMR_EDGE_RIBBON;
  double margin = source ? 5 * 72 / 25.4 / RMR_POINTS_PER_UNIT : 0;

  if (!out)
    return RMR_TEXT_NATIVE(page_bounds)(&page, size, edge, margin, fonts,
                                        limits, viewport, e);

  return (outlines ? RMR_TEXT_NATIVE(page_outline_plan)
                   : RMR_TEXT_NATIVE(page_plan))(
      &page, size, edge, margin, resources, fonts, limits, out, e);
}

/* *plan with the label of an unreadable page of size drawn over it, as
 * RMR_UNREADABLE_PLACEHOLDER asks: *plan is replaced by the two together, over
 * its own viewport. outlines sets the label's text as glyph outlines, as the
 * SVG pages set typed text. */
static rmr_status with_label(rmr_point size, bool outlines,
                             const RMR_TEXT_NATIVE(fonts) * fonts,
                             const rmr_limits* limits, rmr_plan** plan,
                             rmr_error* e) {
  rmr_rect viewport = rmr_plan_viewport(*plan);
  rmr_plan *label = nullptr, *both = nullptr;
  rmr_status s = RMR_TEXT_NATIVE(unreadable_plan)(
      (rmr_rect){-size.x / 2, 0, size.x, size.y}, viewport, fonts, outlines,
      limits, &label, e);

  if (s == RMR_OK) {
    const rmr_plan* parts[] = {*plan, label};
    s = rmr_plan_concat(parts, 2, viewport, limits, &both, e);
  }

  rmr_plan_free(label);

  if (s == RMR_OK) {
    rmr_plan_free(*plan);
    *plan = both;
  }

  return s;
}

/* Fails with unreadable page index, as RMR_UNREADABLE_STRICT asks: the
 * parser's status s, the page's index and a message naming it and its id. */
static rmr_status unreadable_page(rmr_error* e, rmr_status s, size_t index,
                                  const rmr_document_page* page) {
  if (e) {
    *e = (rmr_error){.code = s, .index = index};
    snprintf(e->message, sizeof e->message,
             "unreadable page %zu (%s): RMLines could not parse it", index,
             page && page->id ? page->id : "");
  }

  return s;
}

/* Marks for the PDF writers: each page is parsed and planned as it is drawn,
 * at the shape measured for its sheet, and its plan is freed once drawn, so
 * the export holds one page's plan at a time however long the document. */
typedef struct {
  const rmr_archive_document* document; /* The document being exported. */
  const page_shape* shapes; /* The size and viewport of each page. */
  /* The images and templates the pages draw with. */
  const rmr_page_resources* resources;
  const RMR_TEXT_NATIVE(fonts) * fonts; /* The fonts text is laid out with. */
  const rmr_limits* limits;             /* The limits the export runs under. */
  /* Whether the page is listed, has a source page and is drawn as a
   * placeholder. */
  bool listed, source, placeholder;
  rmr_plan* built; /* The plan built for the page being exported. */
} planner;

/* rmr_pdf_marks acquire: page i parsed and planned. */
static rmr_status plan_acquire(void* context, size_t i, const rmr_plan** out,
                               rmr_error* e) {
  planner* p = context;
  rm_page* parsed = nullptr;
  rmr_status unreadable = RMR_OK;
  rmr_status status = p->listed ? rmr_archive_document_read_page(
                                      p->document, i, &parsed, &unreadable, e)
                                : RMR_OK;
  bool label = unreadable != RMR_OK && p->placeholder;

  if (status == RMR_OK && label) parsed->has_template_name = false;
  if (status == RMR_OK)
    status =
        page_marks(parsed, p->source, false, p->shapes[i].size, p->resources,
                   p->fonts, p->limits, nullptr, &p->built, e);
  if (status == RMR_OK && label)
    status =
        with_label(p->shapes[i].size, false, p->fonts, p->limits, &p->built, e);

  rm_page_free(parsed);

  if (status != RMR_OK) return status;

  rmr_rect viewport = rmr_plan_viewport(p->built);

  if (memcmp(&viewport, &p->shapes[i].viewport, sizeof viewport)) {
    rmr_plan_free(p->built);
    p->built = nullptr;
    return RMR_TEXT_FAIL(e, RMR_ERR_BACKEND,
                         "page plan differs from its measured sheet");
  }

  *out = p->built;
  return RMR_OK;
}

/* rmr_pdf_marks release: free the plan of the page just drawn. */
static void plan_release(void* context, size_t i) {
  (void)i;
  planner* p = context;
  rmr_plan_free(p->built);
  p->built = nullptr;
}

/* Shared implementation behind the three public document-to-PDF entry
 * points and SVG output; lays out every page into a plan and sheet, then
 * dispatches to recompose, incremental, or overlay PDF output according to
 * mode, or renders each page to SVG as soon as it is assembled. */
static rmr_status document_pdf(
    const rmr_archive_document* document,
    const rmr_page_resources* given_resources,
    const RMR_TEXT_NATIVE(fonts) * fonts, rmr_paper paper, size_t maximum_pages,
    const rmr_limits* given, const rmr_pdf_options* options,
    rmr_cancel_fn cancel, void* context, const rmr_output* output,
    rmr_buffer* out, rmr_document_report* report, rmr_error* e,
    pdf_output_mode mode, double raster_dpi, rmr_svg_pages* svg) {
  if (!document || (mode == SVG_PAGES ? !svg : !out && !output) ||
      paper > RMR_PAPER_TABLET)
    return RMR_TEXT_FAIL(e, RMR_ERR_INVALID_ARGUMENT,
                         "invalid document render input");

  rmr_pdf_options checked;

  if (!rmr_pdf_options_read(options, &checked))
    return RMR_TEXT_FAIL(e, RMR_ERR_INVALID_ARGUMENT, "invalid PDF options");

  bool placeholder = checked.unreadable == RMR_UNREADABLE_PLACEHOLDER;
  /* The export writes through guard, so that a failure of output's own is
   * reported as one however deep in the export it happens. */
  rmr_output_guard guard = {0};

  if (output && !rmr_output_valid(output))
    return RMR_TEXT_FAIL(e, RMR_ERR_INVALID_ARGUMENT, "invalid PDF output");
  if (output) rmr_output_guard_init(&guard, output);

  const rmr_output* target = output ? &guard.output : nullptr;

  rmr_limits limits = given ? *given : rmr_limits_default(), remaining = limits;
  rmr_asset_view pdf = rmr_archive_document_pdf(document);
  RMR_TEXT_NATIVE(pdf_source)* source = nullptr;
  rmr_status status = RMR_OK;
  /* Failures detected here; every inner call has already filled e. */
  const char* failure = nullptr;

  if (pdf.bytes) {
    status = RMR_TEXT_NATIVE(pdf_source_create)(pdf.bytes, pdf.size, &limits,
                                                &source, e);

    if (status != RMR_OK) return status;
  }

  size_t listed = rmr_archive_document_count(document),
         total = listed ? listed : RMR_TEXT_NATIVE(pdf_source_count)(source);

  if (!total) total = 1; /* An empty notebook exports one blank sheet. */

  size_t count = maximum_pages && maximum_pages < total ? maximum_pages : total;

  if (!count || count > limits.maximum_draws ||
      count > limits.maximum_plan_bytes /
                  (sizeof(rm_page) + sizeof(rm_page*) + sizeof(rmr_pdf_page) +
                   sizeof(page_shape))) {
    RMR_TEXT_NATIVE(pdf_source_free)(source);
    return RMR_TEXT_FAIL(e, count ? RMR_ERR_LIMIT : RMR_ERR_INVALID_ARGUMENT,
                         "document page count invalid");
  }

  rmr_progress progress = {
      .fn = checked.progress, .ctx = checked.progress_context, .total = count};

  if (progress.fn) progress.fn(progress.ctx, 0, count);

  /* papers keeps only what rmr_lines_document_canvas reads of each page, its
   * declared paper size, so that no parsed page is held across pages. */
  rm_page* papers = calloc(count, sizeof *papers);
  const rm_page** listing = calloc(count, sizeof *listing);
  rmr_pdf_page* pages = calloc(count, sizeof *pages);
  page_shape* shapes = calloc(count, sizeof *shapes);
  rmr_buffer* documents =
      mode == SVG_PAGES ? calloc(count, sizeof *documents) : nullptr;

  if (!papers || !listing || !pages || !shapes ||
      (mode == SVG_PAGES && !documents)) {
    free(papers);
    free(listing);
    free(pages);
    free(shapes);
    free(documents);
    RMR_TEXT_NATIVE(pdf_source_free)(source);
    return RMR_TEXT_FAIL(e, RMR_ERR_OUT_OF_MEMORY,
                         "document page allocation failed");
  }

  remaining.maximum_plan_bytes -= count * (sizeof *papers + sizeof *listing +
                                           sizeof *pages + sizeof *shapes);

  if (documents) remaining.maximum_plan_bytes -= count * sizeof *documents;

  /* PDF output measures each page's viewport here and builds its plan only
   * when the writer draws it (see planner), so memory stays bounded by one
   * page's plan however long the document. */
  size_t produced = 0;
  rm_page* parsed = nullptr;
  planner marks_planner = {};
  rmr_document_report result = {.document_pages = total,
                                .rendered_pages = count};

  for (size_t i = 0; i < count && listed; i++) {
    if (cancel && cancel(context)) {
      status = RMR_ERR_CANCELLED;
      failure = "document render cancelled";
      goto done;
    }

    rmr_status unreadable = RMR_OK;
    status =
        rmr_archive_document_read_page(document, i, &parsed, &unreadable, e);

    if (status != RMR_OK) goto done;

    if (unreadable != RMR_OK) {
      if (checked.on_unreadable)
        checked.on_unreadable(checked.unreadable_context, i, unreadable);

      if (checked.unreadable == RMR_UNREADABLE_STRICT) {
        status = unreadable_page(e, unreadable, i,
                                 rmr_archive_document_page(document, i));
        goto done;
      }
    }

    if (parsed->skipped_blocks > SIZE_MAX - result.skipped_blocks) {
      status = RMR_ERR_LIMIT;
      failure = "skipped block count limit";
      goto done;
    }

    result.skipped_blocks += parsed->skipped_blocks;
    papers[i] = (rm_page){.has_paper_size = parsed->has_paper_size,
                          .paper_size = parsed->paper_size};
    listing[i] = &papers[i];
    rm_page_free(parsed);
    parsed = nullptr;
  }

  rmr_point canvas;
  status = rmr_lines_document_canvas(
      listing, count, rmr_archive_document_canvas(document),
      rmr_archive_document_landscape(document), &remaining, &canvas, e);

  if (status != RMR_OK) goto done;

  rmr_page_resources resources =
      given_resources ? *given_resources : (rmr_page_resources){0};

  if (!resources.image) {
    resources.image = rmr_archive_document_image;
    resources.image_context = (void*)(uintptr_t)document;
  }

  for (size_t i = 0; i < count; i++) {
    if (cancel && cancel(context)) {
      status = RMR_ERR_CANCELLED;
      failure = "document render cancelled";
      goto done;
    }

    /* Under PLACEHOLDER, an unreadable page is a plain sheet: no template. */
    rmr_status unreadable = RMR_OK;

    if (listed) {
      status =
          rmr_archive_document_read_page(document, i, &parsed, &unreadable, e);

      if (status != RMR_OK) goto done;
    }

    bool label = unreadable != RMR_OK && placeholder;

    if (label) parsed->has_template_name = false;

    rm_page blank = {.background_visible = true, .root_document_visible = true};
    const rm_page* page = parsed ? parsed : &blank;
    rmr_document_page record =
        listed ? *rmr_archive_document_page(document, i)
               : (rmr_document_page){.has_source = true, .source_page = i};

    if (source)
      record = rmr_document_page_checked(
          record, RMR_TEXT_NATIVE(pdf_source_count)(source));

    result.refused_sources += record.refused_source ? 1u : 0u;

    rmr_point size = canvas, points = {canvas.x * RMR_POINTS_PER_UNIT,
                                       canvas.y * RMR_POINTS_PER_UNIT};

    if (source && record.has_source) {
      status = RMR_TEXT_NATIVE(pdf_source_size)(source, record.source_page,
                                                &points, e);

      if (status != RMR_OK) goto done;

      size = (rmr_point){points.x / RMR_POINTS_PER_UNIT,
                         points.y / RMR_POINTS_PER_UNIT};
    } else if (source && page->has_paper_size) {
      const rm_page* one[] = {page};
      status = rmr_lines_document_canvas(one, 1, (rmr_point){0}, false,
                                         &remaining, &size, e);

      if (status != RMR_OK) goto done;

      points = (rmr_point){size.x * RMR_POINTS_PER_UNIT,
                           size.y * RMR_POINTS_PER_UNIT};
    }

    /* SVG renders the page now from its plan; PDF only measures it here. */
    rmr_rect viewport;

    if (mode == SVG_PAGES) {
      rmr_plan* plan = nullptr;
      status = page_marks(parsed, source, true, size, &resources, fonts,
                          &remaining, nullptr, &plan, e);

      if (status == RMR_OK && label)
        status = with_label(size, true, fonts, &remaining, &plan, e);

      if (status != RMR_OK) {
        rmr_plan_free(plan);
        goto done;
      }

      pages[i].marks = plan;
      remaining.maximum_plan_bytes -= rmr_plan_bytes(plan);
      viewport = rmr_plan_viewport(plan);
    } else {
      status = page_marks(parsed, source, false, size, &resources, fonts,
                          &remaining, &viewport, nullptr, e);

      if (status != RMR_OK) goto done;
    }

    status = source ? rmr_sheet_create(viewport, points.x, points.y,
                                       RMR_POINTS_PER_UNIT, &pages[i].sheet, e)
                    : rmr_paper_sheet(paper, size.x, size.y, viewport,
                                      &pages[i].sheet, e);

    if (status != RMR_OK) goto done;

    if (source) {
      // PDF dimensions remain fractional; bitmap sheet rounding is a
      // separate public contract and must not alter the page geometry.
      double scale = RMR_POINTS_PER_UNIT;
      pages[i].sheet.width = fmax(points.x, viewport.width * scale);
      pages[i].sheet.height = fmax(points.y, viewport.height * scale);
      pages[i].sheet.transform =
          (rmr_transform){scale,
                          0,
                          0,
                          -scale,
                          (pages[i].sheet.width - viewport.width * scale) / 2 -
                              viewport.x * scale,
                          pages[i].sheet.height + viewport.y * scale};
    }

    pages[i].source_rect = (rmr_rect){-size.x / 2, 0, size.x, size.y};
    pages[i].source_page = record.source_page;
    pages[i].has_source = source && record.has_source;
    pages[i].source_visible = page->root_document_visible;
    shapes[i] = (page_shape){size, viewport};
    rm_page_free(parsed);
    parsed = nullptr;

    if (mode == SVG_PAGES) {
      status = page_svg(&pages[i], pdf, raster_dpi, &remaining, produced,
                        cancel, context, &documents[i], e);

      if (status != RMR_OK) goto done;

      rmr_progress_advance_to(&progress, i + 1);
      produced += documents[i].size;
      remaining.maximum_plan_bytes += rmr_plan_bytes(pages[i].marks);
      rmr_plan_free((rmr_plan*)(uintptr_t)pages[i].marks);
      pages[i].marks = nullptr;
    }
  }

  if (mode == SVG_PAGES) {
    *svg = (rmr_svg_pages){documents, count};
    documents = nullptr;

    if (report) *report = result;

    goto done;
  }

  /* The writers get the whole budget left, and so does each page's plan:
   * one plan is held at a time, freed once its page is drawn. */
  marks_planner = (planner){.document = document,
                            .shapes = shapes,
                            .resources = &resources,
                            .fonts = fonts,
                            .limits = &remaining,
                            .listed = listed,
                            .source = source,
                            .placeholder = placeholder};
  rmr_pdf_marks marks = {plan_acquire, plan_release, &marks_planner, &progress};

  if (mode == PDF_RECOMPOSED && source)
    status = RMR_TEXT_NATIVE(pdf_recompose_marks)(source, pages, count, &marks,
                                                  &remaining, options, cancel,
                                                  context, target, out, e);
  else if (mode == PDF_INCREMENTAL && source)
    status = RMR_TEXT_NATIVE(pdf_incremental_marks)(
        source, pages, count, &marks, &remaining, options, cancel, context,
        target, out, nullptr, e);
  else
    status = RMR_TEXT_NATIVE(pdf_overlay_marks)(
        source, pages, count, &marks, &remaining, options, cancel, context,
        target, out, &result.pdf, e);
  if (status == RMR_OK && report) *report = result;

done:

  if (status != RMR_OK) rmr_progress_silence(&progress);

  for (size_t i = 0; i < count; i++)
    rmr_plan_free((rmr_plan*)(uintptr_t)pages[i].marks);

  rmr_svg_pages unused = {documents, documents ? count : 0};
  rmr_svg_pages_free(&unused);
  rm_page_free(parsed);
  rmr_plan_free(marks_planner.built);
  free(papers);
  free(listing);
  free(pages);
  free(shapes);
  RMR_TEXT_NATIVE(pdf_source_free)(source);

  if (output && guard.status != RMR_OK) {
    status = guard.status;
    failure = "PDF output write failed";
  }

  return failure ? RMR_TEXT_FAIL(e, status, failure) : status;
}

/* Renders a document to a PDF. */
rmr_status RMR_TEXT_NATIVE(document_pdf)(
    const rmr_archive_document* document, const rmr_page_resources* resources,
    const RMR_TEXT_NATIVE(fonts) * fonts, rmr_paper paper, size_t maximum_pages,
    const rmr_limits* limits, rmr_cancel_fn cancel, void* context,
    rmr_buffer* out, rmr_document_report* report, rmr_error* error) {
  return document_pdf(document, resources, fonts, paper, maximum_pages, limits,
                      nullptr, cancel, context, nullptr, out, report, error,
                      PDF_FRESH, 0, nullptr);
}

/* Renders a document over its source PDF, keeping the source pages. */
rmr_status RMR_TEXT_NATIVE(document_pdf_preserving)(
    const rmr_archive_document* document, const rmr_page_resources* resources,
    const RMR_TEXT_NATIVE(fonts) * fonts, rmr_paper paper, size_t maximum_pages,
    const rmr_limits* limits, rmr_cancel_fn cancel, void* context,
    rmr_buffer* out, rmr_document_report* report, rmr_error* error) {
  return document_pdf(document, resources, fonts, paper, maximum_pages, limits,
                      nullptr, cancel, context, nullptr, out, report, error,
                      PDF_INCREMENTAL, 0, nullptr);
}

/* Renders a document as a PDF recomposed from its source pages. */
rmr_status RMR_TEXT_NATIVE(document_pdf_recomposed)(
    const rmr_archive_document* document, const rmr_page_resources* resources,
    const RMR_TEXT_NATIVE(fonts) * fonts, rmr_paper paper, size_t maximum_pages,
    const rmr_limits* limits, rmr_cancel_fn cancel, void* context,
    rmr_buffer* out, rmr_document_report* report, rmr_error* error) {
  return document_pdf(document, resources, fonts, paper, maximum_pages, limits,
                      nullptr, cancel, context, nullptr, out, report, error,
                      PDF_RECOMPOSED, 0, nullptr);
}

/* Renders a document to a PDF with options. */
rmr_status RMR_TEXT_NATIVE(document_pdf_with_options)(
    const rmr_archive_document* document, const rmr_page_resources* resources,
    const RMR_TEXT_NATIVE(fonts) * fonts, rmr_paper paper, size_t maximum_pages,
    const rmr_limits* limits, const rmr_pdf_options* options,
    rmr_cancel_fn cancel, void* context, rmr_buffer* out,
    rmr_document_report* report, rmr_error* error) {
  return document_pdf(document, resources, fonts, paper, maximum_pages, limits,
                      options, cancel, context, nullptr, out, report, error,
                      PDF_FRESH, 0, nullptr);
}

/* Renders a document over its source PDF with options. */
rmr_status RMR_TEXT_NATIVE(document_pdf_preserving_with_options)(
    const rmr_archive_document* document, const rmr_page_resources* resources,
    const RMR_TEXT_NATIVE(fonts) * fonts, rmr_paper paper, size_t maximum_pages,
    const rmr_limits* limits, const rmr_pdf_options* options,
    rmr_cancel_fn cancel, void* context, rmr_buffer* out,
    rmr_document_report* report, rmr_error* error) {
  return document_pdf(document, resources, fonts, paper, maximum_pages, limits,
                      options, cancel, context, nullptr, out, report, error,
                      PDF_INCREMENTAL, 0, nullptr);
}

/* Renders a document as a recomposed PDF with options. */
rmr_status RMR_TEXT_NATIVE(document_pdf_recomposed_with_options)(
    const rmr_archive_document* document, const rmr_page_resources* resources,
    const RMR_TEXT_NATIVE(fonts) * fonts, rmr_paper paper, size_t maximum_pages,
    const rmr_limits* limits, const rmr_pdf_options* options,
    rmr_cancel_fn cancel, void* context, rmr_buffer* out,
    rmr_document_report* report, rmr_error* error) {
  return document_pdf(document, resources, fonts, paper, maximum_pages, limits,
                      options, cancel, context, nullptr, out, report, error,
                      PDF_RECOMPOSED, 0, nullptr);
}

/* Renders a document to a PDF and streams it to an output. */
rmr_status RMR_TEXT_NATIVE(document_pdf_to_output)(
    const rmr_archive_document* document, const rmr_page_resources* resources,
    const RMR_TEXT_NATIVE(fonts) * fonts, rmr_paper paper, size_t maximum_pages,
    const rmr_limits* limits, const rmr_pdf_options* options,
    rmr_cancel_fn cancel, void* context, const rmr_output* output,
    rmr_document_report* report, rmr_error* error) {
  if (!output)
    return RMR_TEXT_FAIL(error, RMR_ERR_INVALID_ARGUMENT, "invalid PDF output");

  return document_pdf(document, resources, fonts, paper, maximum_pages, limits,
                      options, cancel, context, output, nullptr, report, error,
                      PDF_FRESH, 0, nullptr);
}

/* Renders a document over its source PDF and streams it to an output. */
rmr_status RMR_TEXT_NATIVE(document_pdf_preserving_to_output)(
    const rmr_archive_document* document, const rmr_page_resources* resources,
    const RMR_TEXT_NATIVE(fonts) * fonts, rmr_paper paper, size_t maximum_pages,
    const rmr_limits* limits, const rmr_pdf_options* options,
    rmr_cancel_fn cancel, void* context, const rmr_output* output,
    rmr_document_report* report, rmr_error* error) {
  if (!output)
    return RMR_TEXT_FAIL(error, RMR_ERR_INVALID_ARGUMENT, "invalid PDF output");

  return document_pdf(document, resources, fonts, paper, maximum_pages, limits,
                      options, cancel, context, output, nullptr, report, error,
                      PDF_INCREMENTAL, 0, nullptr);
}

/* Renders a document as a recomposed PDF and streams it to an output. */
rmr_status RMR_TEXT_NATIVE(document_pdf_recomposed_to_output)(
    const rmr_archive_document* document, const rmr_page_resources* resources,
    const RMR_TEXT_NATIVE(fonts) * fonts, rmr_paper paper, size_t maximum_pages,
    const rmr_limits* limits, const rmr_pdf_options* options,
    rmr_cancel_fn cancel, void* context, const rmr_output* output,
    rmr_document_report* report, rmr_error* error) {
  if (!output)
    return RMR_TEXT_FAIL(error, RMR_ERR_INVALID_ARGUMENT, "invalid PDF output");

  return document_pdf(document, resources, fonts, paper, maximum_pages, limits,
                      options, cancel, context, output, nullptr, report, error,
                      PDF_RECOMPOSED, 0, nullptr);
}

/* Renders a document to SVG. */
rmr_status RMR_TEXT_NATIVE(document_svg)(
    const rmr_archive_document* document, const rmr_page_resources* resources,
    const RMR_TEXT_NATIVE(fonts) * fonts, rmr_paper paper, size_t maximum_pages,
    double raster_dpi, const rmr_limits* limits, rmr_cancel_fn cancel,
    void* context, rmr_svg_pages* out, rmr_document_report* report,
    rmr_error* error) {
  return document_pdf(document, resources, fonts, paper, maximum_pages, limits,
                      nullptr, cancel, context, nullptr, nullptr, report, error,
                      SVG_PAGES, raster_dpi, out);
}

/* Renders a document to SVG with options. */
rmr_status RMR_TEXT_NATIVE(document_svg_with_options)(
    const rmr_archive_document* document, const rmr_page_resources* resources,
    const RMR_TEXT_NATIVE(fonts) * fonts, rmr_paper paper, size_t maximum_pages,
    double raster_dpi, const rmr_limits* limits, const rmr_pdf_options* options,
    rmr_cancel_fn cancel, void* context, rmr_svg_pages* out,
    rmr_document_report* report, rmr_error* error) {
  return document_pdf(document, resources, fonts, paper, maximum_pages, limits,
                      options, cancel, context, nullptr, nullptr, report, error,
                      SVG_PAGES, raster_dpi, out);
}

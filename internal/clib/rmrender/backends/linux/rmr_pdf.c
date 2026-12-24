/* Copyright 2026 ALTESSA SOLUTIONS INC.
 * Use of this source code is governed by an MIT-style license that can be
 * found in the LICENSE file. */

#include <fpdf_annot.h>
#include <fpdf_doc.h>
#include <limits.h>
#include <rmrender/linux_pdf.h>

#include "../../src/rmr_pdf_edit.h"
#include "../common/rmr_pdf_options.h"
#include "../common/rmr_pdf_output.h"
#include "rmr_linux_internal.h"
#include "rmr_pdf_platform.h"

/* A source PDF opened with PDFium, with its data and document. */
struct rmr_linux_pdf_source {
  rmr_buffer data;                 /* The PDF bytes. */
  size_t count;                    /* Number of pages. */
  rmr_pdf_page_geometry* geometry; /* MediaBox and rotation of each page. */
  /* The visible rectangle of each page after rotation and cropping. */
  rmr_rect* visible;
};

/* Frees a parsed PDF source and its page geometry table; accepts null. */
void rmr_linux_pdf_source_free(rmr_linux_pdf_source* s) {
  if (s) {
    rmr_buffer_free(&s->data);
    free(s->geometry);
    free(s->visible);
    free(s);
  }
}

/* Returns the source's page count, or 0 for a null source. */
size_t rmr_linux_pdf_source_count(const rmr_linux_pdf_source* s) {
  return s ? s->count : 0;
}

/* Opens a source PDF from bytes. */
rmr_status rmr_linux_pdf_source_create(const uint8_t* bytes, size_t size,
                                       const rmr_limits* given,
                                       rmr_linux_pdf_source** out,
                                       rmr_error* e) {
  if (!bytes || !size || !out)
    return rmr_linux_error(e, RMR_ERR_INVALID_ARGUMENT, "missing PDF input");

  rmr_limits l = given ? *given : rmr_limits_default();
  size_t count = 0;
  rmr_status status = rmr_pdf_pages(bytes, size, &l, nullptr, 0, &count, e);

  if (status != RMR_OK) return status;

  if (!count || count > INT_MAX ||
      count > l.maximum_plan_bytes /
                  (sizeof(rmr_pdf_page_geometry) + sizeof(rmr_rect)))
    return rmr_linux_error(e, RMR_ERR_LIMIT, "PDF page limit");

  rmr_linux_pdf_source* s = calloc(1, sizeof *s);

  if (!s) return rmr_linux_error(e, RMR_ERR_OUT_OF_MEMORY, "allocation failed");

  s->geometry = calloc(count, sizeof *s->geometry);
  s->visible = calloc(count, sizeof *s->visible);
  s->data.bytes = malloc(size);

  if (!s->geometry || !s->visible || !s->data.bytes) {
    rmr_linux_pdf_source_free(s);
    return rmr_linux_error(e, RMR_ERR_OUT_OF_MEMORY, "allocation failed");
  }

  memcpy(s->data.bytes, bytes, size);
  s->data.size = size;
  s->count = count;
  status = rmr_pdf_pages(bytes, size, &l, s->geometry, count, &count, e);

  rmr_pdfium_lock();
  FPDF_DOCUMENT doc = FPDF_LoadMemDocument64(bytes, size, nullptr);

  if (status == RMR_OK && (!doc || FPDF_GetPageCount(doc) != (int)count))
    status = RMR_ERR_UNSUPPORTED;

  for (size_t i = 0; i < count && status == RMR_OK; i++) {
    FPDF_PAGE page = FPDF_LoadPage(doc, (int)i);
    float a, b, c, d;

    if (!page || !s->geometry[i].has_media)
      status = RMR_ERR_UNSUPPORTED;
    else {
      rmr_rect r = s->geometry[i].media;
      // PDFium resolves inherited boxes, defaulting CropBox to MediaBox
      // and intersecting the two in unrotated PDF coordinates.
      FS_RECTF bounds;

      if (!FPDF_GetPageBoundingBox(page, &bounds) ||
          (FPDFPage_GetMediaBox(page, &a, &b, &c, &d) &&
           (fabs(r.x - a) > 1e-3 || fabs(r.y - b) > 1e-3 ||
            fabs(r.width - (c - a)) > 1e-3 ||
            fabs(r.height - (d - b)) > 1e-3)) ||
          FPDFPage_GetRotation(page) * 90 != s->geometry[i].rotate)
        status = RMR_ERR_UNSUPPORTED;
      else
        s->visible[i] = bounds.right > bounds.left && bounds.top > bounds.bottom
                            ? (rmr_rect){bounds.left, bounds.bottom,
                                         bounds.right - bounds.left,
                                         bounds.top - bounds.bottom}
                            : r;
    }

    if (page) FPDF_ClosePage(page);
  }

  if (doc) FPDF_CloseDocument(doc);

  rmr_pdfium_unlock();

  if (status != RMR_OK) {
    rmr_linux_pdf_source_free(s);
    return rmr_linux_error(e, status,
                           "PDF readers disagree or source unsupported");
  }

  *out = s;
  return RMR_OK;
}

/* Reports the visible size of a source page in PDF points, or an error when the
 * page is out of range. */
rmr_status rmr_linux_pdf_source_size(const rmr_linux_pdf_source* s, size_t page,
                                     rmr_point* out, rmr_error* e) {
  if (!s || !out || page >= s->count)
    return rmr_linux_error(e, RMR_ERR_INVALID_ARGUMENT,
                           "source page out of range");

  rmr_rect visible = s->visible[page];
  *out = s->geometry[page].rotate % 180
             ? (rmr_point){visible.height, visible.width}
             : (rmr_point){visible.width, visible.height};
  return RMR_OK;
}

/* Maps a source page's visible box, through its rotation, into page p's
 * placement rectangle and sheet transform. */
static rmr_transform placement(const rmr_linux_pdf_source* source,
                               const rmr_pdf_page* p) {
  rmr_rect m = source->visible[p->source_page], r = p->source_rect;
  rmr_transform t =
      rmr_pdfium_normalize(m, source->geometry[p->source_page].rotate);
  return rmr_transform_concat(
      rmr_transform_concat(t,
                           (rmr_transform){r.width, 0, 0, r.height, r.x, r.y}),
      p->sheet.transform);
}

/* Returns the inverse of an invertible affine transform. */
static rmr_transform inverse(rmr_transform t) {
  double det = t.a * t.d - t.b * t.c;
  return (rmr_transform){t.d / det,
                         -t.b / det,
                         -t.c / det,
                         t.a / det,
                         (t.c * t.ty - t.d * t.tx) / det,
                         (t.b * t.tx - t.a * t.ty) / det};
}

/* Returns the axis-aligned bounding box of a w by h rectangle under
 * transform t. */
static rmr_rect box(rmr_transform t, double w, double h) {
  double x[] = {t.tx, t.a * w + t.tx, t.c * h + t.tx, t.a * w + t.c * h + t.tx},
         y[] = {t.ty, t.b * w + t.ty, t.d * h + t.ty, t.b * w + t.d * h + t.ty};
  double left = x[0], right = x[0], bottom = y[0], top = y[0];

  for (size_t i = 1; i < 4; i++) {
    left = fmin(left, x[i]);
    right = fmax(right, x[i]);
    bottom = fmin(bottom, y[i]);
    top = fmax(top, y[i]);
  }

  return (rmr_rect){left, bottom, right - left, top - bottom};
}

/* Updates a source PDF with marks as an incremental update. */
rmr_status rmr_linux_pdf_update_marks(
    const rmr_linux_pdf_source* source, const rmr_pdf_page* pages, size_t count,
    const rmr_pdf_marks* marks, const rmr_limits* given,
    const rmr_pdf_options* given_options, rmr_cancel_fn cancel, void* ctx,
    bool fresh, const rmr_output* output, rmr_buffer* out,
    rmr_pdf_incremental_report* report, rmr_error* e) {
  if (!source || !pages || !count || (!out && !output))
    return rmr_linux_error(e, RMR_ERR_INVALID_ARGUMENT, "missing PDF pages");

  rmr_pdf_options options;

  if (!rmr_pdf_options_read(given_options, &options))
    return rmr_linux_error(e, RMR_ERR_INVALID_ARGUMENT, "invalid PDF options");

  if (count != source->count)
    return rmr_linux_error(e, RMR_ERR_UNSUPPORTED,
                           "incremental output preserves page count/order");

  rmr_limits l = given ? *given : rmr_limits_default();

  if (count > l.maximum_draws)
    return rmr_linux_error(e, RMR_ERR_LIMIT, "PDF allocation limit");

  /* Each page's overlay goes into the update as soon as it is drawn and is
   * freed then: one overlay is held at a time, however long the document. */
  rmr_pdf_update* update = nullptr;
  rmr_status s =
      rmr_pdf_update_create(source->data.bytes, source->data.size, fresh, &l,
                            cancel, ctx, output, &update, e);
  bool reported = s != RMR_OK; /* set once a marks or PDF call has filled e */
  rmr_progress* progress = marks ? marks->progress : nullptr;

  for (size_t i = 0; i < count && s == RMR_OK; i++) {
    const rmr_pdf_page* p = &pages[i];

    if (cancel && cancel(ctx)) {
      s = RMR_ERR_CANCELLED;
      break;
    }

    if (!p->has_source || !p->source_visible || p->source_page != i) {
      s = RMR_ERR_UNSUPPORTED;
      break;
    }

    rmr_rect r = p->source_rect;

    if ((!marks && !p->marks) || !isfinite(r.x) || !isfinite(r.y) ||
        !isfinite(r.width) || !isfinite(r.height) || r.width <= 0 ||
        r.height <= 0) {
      s = RMR_ERR_INVALID_ARGUMENT;
      break;
    }

    const rmr_plan* plan = nullptr;
    s = rmr_pdf_marks_acquire(marks, pages, i, &plan, e);
    reported = s != RMR_OK;

    if (s != RMR_OK) break;

    if (!rmr_plan_count(plan)) {
      rmr_pdf_marks_release(marks, i);
      rmr_progress_advance_to(progress, i + 1);
      continue;
    }

    rmr_transform t = inverse(placement(source, p));
    rmr_buffer pdf = {0};
    s = rmr_linux_pdf_sheets_with_options(&plan, &p->sheet, 1, &l, &options,
                                          cancel, ctx, &pdf, e);
    rmr_pdf_marks_release(marks, i);
    reported = s != RMR_OK;

    if (s != RMR_OK) break;

    rmr_rect b = box(t, p->sheet.width, p->sheet.height),
             m = source->geometry[i].media;
    double left = fmin(b.x, m.x), bottom = fmin(b.y, m.y),
           right = fmax(b.x + b.width, m.x + m.width),
           top = fmax(b.y + b.height, m.y + m.height);
    rmr_pdf_overlay overlay = {
        .page = i,
        .pdf = pdf.bytes,
        .size = pdf.size,
        .transform = t,
        .replace_box = b.x < m.x - .01 || b.y < m.y - .01 ||
                       b.x + b.width > m.x + m.width + .01 ||
                       b.y + b.height > m.y + m.height + .01,
        .box = {left, bottom, right - left, top - bottom}};
    s = rmr_pdf_update_page(update, &overlay, 1, e);
    reported = s != RMR_OK;
    rmr_buffer_free(&pdf);

    if (s == RMR_OK) rmr_progress_advance_to(progress, i + 1);
  }

  if (s == RMR_OK) {
    s = rmr_pdf_update_finish(update, out, report, e);
    reported = s != RMR_OK;
  }

  rmr_pdf_update_free(update);
  return s == RMR_OK || reported
             ? s
             : rmr_linux_error(e, s, "incremental PDF export failed");
}

/* Appends marks to a source PDF as an incremental update. */
rmr_status rmr_linux_pdf_incremental_marks(
    const rmr_linux_pdf_source* source, const rmr_pdf_page* pages, size_t count,
    const rmr_pdf_marks* marks, const rmr_limits* limits,
    const rmr_pdf_options* options, rmr_cancel_fn cancel, void* ctx,
    const rmr_output* output, rmr_buffer* out,
    rmr_pdf_incremental_report* report, rmr_error* e) {
  return rmr_linux_pdf_update_marks(source, pages, count, marks, limits,
                                    options, cancel, ctx, false, output, out,
                                    report, e);
}

/* Appends plans to a source PDF as an incremental update. */
rmr_status rmr_linux_pdf_incremental(
    const rmr_linux_pdf_source* source, const rmr_pdf_page* pages, size_t count,
    const rmr_limits* limits, rmr_cancel_fn cancel, void* ctx, rmr_buffer* out,
    rmr_pdf_incremental_report* report, rmr_error* e) {
  return rmr_linux_pdf_incremental_marks(source, pages, count, nullptr, limits,
                                         nullptr, cancel, ctx, nullptr, out,
                                         report, e);
}

/* Appends plans to a source PDF as an incremental update, with options. */
rmr_status rmr_linux_pdf_incremental_with_options(
    const rmr_linux_pdf_source* source, const rmr_pdf_page* pages, size_t count,
    const rmr_limits* limits, const rmr_pdf_options* options,
    rmr_cancel_fn cancel, void* ctx, rmr_buffer* out,
    rmr_pdf_incremental_report* report, rmr_error* e) {
  return rmr_linux_pdf_incremental_marks(source, pages, count, nullptr, limits,
                                         options, cancel, ctx, nullptr, out,
                                         report, e);
}

/* Outline entries kept from a source PDF and how deep they may nest, as the
 * Apple backend bounds them (outline_shape says how). */
typedef struct {
  rmr_pdf_local_link* links; /* The links of the pages. */
  rmr_pdf_outline* outline;  /* The outline entries. */
  FPDF_BOOKMARK* bookmarks;  /* each entry's, in outline order */
  size_t* page_map;
  /* Counts, memory used in bytes and work charged against the limits. */
  size_t link_count, outline_count, bytes, work;
  size_t link_capacity, outline_capacity; /* Table sizes of the two lists. */
  bool outline_limit; /* set when the outline exceeds its bounds */
} navigation;

/* Frees a navigation collection's outline titles and arrays. */
static void navigation_free(navigation* n) {
  for (size_t i = 0; i < n->outline_count; i++)
    free((void*)(uintptr_t)n->outline[i].title);

  free(n->links);
  free(n->outline);
  free(n->bookmarks);
  free(n->page_map);
}

/* items, an array of *capacity size-byte items, with room for item `count`:
 * reallocated to twice its capacity when full; null, items unchanged, when
 * memory runs out. */
static void* room(void* items, size_t* capacity, size_t count, size_t size) {
  if (count < *capacity) return items;

  size_t more = *capacity ? *capacity * 2 : 16;
  void* grown = realloc(items, more * size);

  if (grown) *capacity = more;

  return grown;
}

/* Resolves dest to an output page and point through source geometry and the
 * target page's placement; returns false when dest is absent or its page is
 * not visible in the output. */
static bool local_destination(FPDF_DOCUMENT src, FPDF_DEST dest,
                              const rmr_linux_pdf_source* source,
                              const rmr_pdf_page* pages, size_t count,
                              size_t current, const size_t* page_map,
                              rmr_pdf_destination* out) {
  if (!dest) return false;

  int index = FPDFDest_GetDestPageIndex(src, dest);

  if (index < 0 || (size_t)index >= source->count) return false;

  size_t target = SIZE_MAX;

  if (current < count && pages[current].has_source &&
      pages[current].source_visible &&
      pages[current].source_page == (size_t)index)
    target = current;
  else
    target = page_map[index];

  if (target == SIZE_MAX) return false;

  rmr_rect m = source->visible[index];
  FPDF_BOOL has_x = 0, has_y = 0, has_zoom = 0;
  float x = 0, y = 0, zoom = 0;
  FPDFDest_GetLocationInPage(dest, &has_x, &has_y, &has_zoom, &x, &y, &zoom);
  double px = has_x ? x : m.x, py = has_y ? y : m.y + m.height;

  if (!isfinite(px) || !isfinite(py)) return false;

  rmr_transform t = placement(source, &pages[target]);
  *out = (rmr_pdf_destination){
      target, {t.a * px + t.c * py + t.tx, t.b * px + t.d * py + t.ty}};
  return true;
}

/* Returns link's destination, following a GoTo action when the link has no
 * direct destination. */
static FPDF_DEST link_destination(FPDF_DOCUMENT doc, FPDF_LINK link) {
  FPDF_DEST dest = FPDFLink_GetDest(doc, link);
  FPDF_ACTION action = FPDFLink_GetAction(link);

  if (!dest && action && FPDFAction_GetType(action) == PDFACTION_GOTO)
    dest = FPDFAction_GetDest(doc, action);

  return dest;
}

/* Returns the next bookmark after a sibling under a parent. */
FPDF_BOOKMARK rmr_linux_bookmark_next(FPDF_DOCUMENT document,
                                      FPDF_BOOKMARK parent,
                                      FPDF_BOOKMARK previous, size_t* remaining,
                                      bool* overflow) {
  FPDF_BOOKMARK entry = previous
                            ? FPDFBookmark_GetNextSibling(document, previous)
                            : FPDFBookmark_GetFirstChild(document, parent);

  if (entry) {
    if (!*remaining) {
      *overflow = true;
      return nullptr;
    }

    --*remaining;
  }

  return entry;
}

/* Collects preserved local links and the bookmark outline from src, remapped
 * onto the output pages described by pages/count. */
static rmr_status navigation_collect(navigation* n, FPDF_DOCUMENT src,
                                     const rmr_linux_pdf_source* source,
                                     const rmr_pdf_page* pages, size_t count,
                                     const rmr_limits* l, rmr_cancel_fn cancel,
                                     void* ctx, rmr_pdf_report* stats) {
  if (source->count > l->maximum_plan_bytes / sizeof *n->page_map)
    return RMR_ERR_LIMIT;

  n->bytes = source->count * sizeof *n->page_map;
  n->page_map = malloc(n->bytes);

  if (!n->page_map) return RMR_ERR_OUT_OF_MEMORY;

  for (size_t i = 0; i < source->count; i++) n->page_map[i] = SIZE_MAX;

  for (size_t i = 0; i < count; i++)

    if (pages[i].has_source && pages[i].source_visible &&
        n->page_map[pages[i].source_page] == SIZE_MAX)
      n->page_map[pages[i].source_page] = i;

  for (size_t i = 0; i < count; i++) {
    if (cancel && cancel(ctx)) return RMR_ERR_CANCELLED;
    if (!pages[i].has_source || !pages[i].source_visible) continue;

    FPDF_PAGE page = FPDF_LoadPage(src, (int)pages[i].source_page);

    if (!page) return RMR_ERR_BACKEND;

    int pos = 0;
    FPDF_LINK link;
    rmr_status status = RMR_OK;

    while (FPDFLink_Enumerate(page, &pos, &link)) {
      if (++n->work > l->maximum_elements) {
        status = RMR_ERR_LIMIT;
        break;
      }

      FPDF_DEST dest = link_destination(src, link);

      if (!dest)
        continue; /* URI/unsupported links counted by the composition pass. */

      rmr_pdf_local_link entry = {.page = i};
      FS_RECTF rect;

      if (!local_destination(src, dest, source, pages, count, i, n->page_map,
                             &entry.destination) ||
          !FPDFLink_GetAnnotRect(link, &rect)) {
        stats->links_dropped++;
        continue;
      }

      rmr_transform t = placement(source, &pages[i]);
      t.tx += t.a * rect.left + t.c * rect.bottom;
      t.ty += t.b * rect.left + t.d * rect.bottom;
      entry.rect = box(t, rect.right - rect.left, rect.top - rect.bottom);

      if (sizeof entry > l->maximum_plan_bytes - n->bytes) {
        status = RMR_ERR_LIMIT;
        break;
      }

      void* next =
          room(n->links, &n->link_capacity, n->link_count, sizeof entry);

      if (!next) {
        status = RMR_ERR_OUT_OF_MEMORY;
        break;
      }

      n->links = next;
      n->links[n->link_count++] = entry;
      n->bytes += sizeof entry;
      stats->links_preserved++;
    }

    FPDF_ClosePage(page);

    if (status != RMR_OK) return status;
  }

  /* Breadth first keeps parents before children. PDFium can resolve malformed
   * objects differently from the core reader, so its collection must also
   * stop at the entry count the independent shape check accepted. */
  bool usable = false;
  size_t accepted_entries = 0;
  rmr_status shape = rmr_pdf_outline_shape(
      source->data.bytes, source->data.size, l, &usable, &accepted_entries);

  if (shape != RMR_OK) {
    n->outline_limit = shape == RMR_ERR_LIMIT;
    return shape;
  }

  size_t parent = SIZE_MAX;
  size_t remaining = accepted_entries;
  bool overflow = false;

  while (usable) {
    FPDF_BOOKMARK native_parent =
        parent == SIZE_MAX ? nullptr : n->bookmarks[parent];
    FPDF_BOOKMARK b = rmr_linux_bookmark_next(src, native_parent, nullptr,
                                              &remaining, &overflow);

    while (b) {
      if (cancel && cancel(ctx)) return RMR_ERR_CANCELLED;
      if (++n->work > l->maximum_elements) return RMR_ERR_LIMIT;

      unsigned long length = FPDFBookmark_GetTitle(b, nullptr, 0);
      size_t fixed = sizeof(rmr_pdf_outline) + sizeof(FPDF_BOOKMARK);

      if (length < 2 || length % 2 ||
          length > l->maximum_plan_bytes - n->bytes ||
          fixed > l->maximum_plan_bytes - n->bytes - length)
        return RMR_ERR_LIMIT;

      uint8_t* title = malloc(length);

      if (!title) return RMR_ERR_OUT_OF_MEMORY;

      if (FPDFBookmark_GetTitle(b, title, length) != length ||
          title[length - 1] || title[length - 2]) {
        free(title);
        return RMR_ERR_INVALID_ARGUMENT;
      }

      if (n->outline_count == n->outline_capacity) {
        /* The two arrays grow together; one that grew is kept even if the
         * other could not. */
        size_t entries = n->outline_capacity, handles = entries;
        void* o =
            room(n->outline, &entries, n->outline_count, sizeof *n->outline);

        if (o) n->outline = o;

        void* h = room(n->bookmarks, &handles, n->outline_count,
                       sizeof *n->bookmarks);

        if (h) n->bookmarks = h;

        if (!o || !h) {
          free(title);
          return RMR_ERR_OUT_OF_MEMORY;
        }

        n->outline_capacity = entries;
      }

      rmr_pdf_outline entry = {.parent = parent,
                               .title = title,
                               .title_size = length - 2,
                               .destination = {.page = SIZE_MAX},
                               .open = FPDFBookmark_GetCount(b) >= 0};
      FPDF_DEST dest = FPDFBookmark_GetDest(src, b);
      FPDF_ACTION action = FPDFBookmark_GetAction(b);

      if (!dest && action && FPDFAction_GetType(action) == PDFACTION_GOTO)
        dest = FPDFAction_GetDest(src, action);

      local_destination(src, dest, source, pages, count, SIZE_MAX, n->page_map,
                        &entry.destination);

      n->outline[n->outline_count] = entry;
      n->bookmarks[n->outline_count++] = b;
      n->bytes += fixed + length;
      b = rmr_linux_bookmark_next(src, native_parent, b, &remaining, &overflow);
    }

    if (overflow) {
      for (size_t i = 0; i < n->outline_count; i++)
        free((void*)(uintptr_t)n->outline[i].title);

      n->outline_count = 0;
      break;
    }

    parent = parent == SIZE_MAX ? 0 : parent + 1;

    if (parent >= n->outline_count) break;
  }

  return RMR_OK;
}

/* The state of a PDF composition: its builder, source and pages. */
typedef struct {
  rmr_pdf_builder* builder;  /* The builder that assembles the PDF. */
  const rmr_pdf_page* pages; /* The pages to compose. */
  const navigation* nav;     /* The links and outline read from the source. */
  size_t next_link;          /* Index of the next link to write. */
} composer;

/* rmr_linux_page_fn for the overlay: the page PDFium composed with the
 * source page (extra), the marks drawn after it in one form as PDFium formed
 * the marks page (single precision box), and the page's local links. */
static rmr_status compose_page(void* context, size_t page,
                               const uint32_t* forms, size_t count,
                               rmr_buffer extra, rmr_error* e) {
  composer* k = context;
  const rmr_pdf_page* p = &k->pages[page];
  uint32_t marks = 0;
  rmr_status s = RMR_OK;
  rmr_error builder = {0};

  if (count)
    s = rmr_pdf_builder_wrap(k->builder, (double)(float)p->sheet.width,
                             (double)(float)p->sheet.height, forms, count,
                             &marks, &builder);

  /* Links were collected page by page. */
  size_t first = k->next_link;

  while (k->next_link < k->nav->link_count &&
         k->nav->links[k->next_link].page == page)
    k->next_link++;

  /* A page without local links may have no link array to point into. */
  const rmr_pdf_local_link* links =
      k->next_link > first ? k->nav->links + first : nullptr;

  if (s == RMR_OK)
    s = rmr_pdf_builder_page(k->builder, page, extra.bytes, extra.size, 0, 0,
                             marks ? &marks : nullptr, marks ? 1 : 0, links,
                             k->next_link - first, &builder);

  free(extra.bytes);
  return s == RMR_OK ? s : rmr_linux_builder_error(e, s, &builder);
}

/* Overlays marks on the pages of a source PDF. */
rmr_status rmr_linux_pdf_overlay_marks(
    const rmr_linux_pdf_source* source, const rmr_pdf_page* pages, size_t count,
    const rmr_pdf_marks* provider, const rmr_limits* given,
    const rmr_pdf_options* given_options, rmr_cancel_fn cancel, void* ctx,
    const rmr_output* output, rmr_buffer* out, rmr_pdf_report* report,
    rmr_error* e) {
  if (!pages || !count || (!out && !output))
    return rmr_linux_error(e, RMR_ERR_INVALID_ARGUMENT, "missing PDF pages");

  rmr_pdf_options options;

  if (!rmr_pdf_options_read(given_options, &options))
    return rmr_linux_error(e, RMR_ERR_INVALID_ARGUMENT, "invalid PDF options");

  rmr_limits l = given ? *given : rmr_limits_default();

  if (count > l.maximum_draws || count > INT_MAX)
    return rmr_linux_error(e, RMR_ERR_LIMIT, "PDF page limit");

  rmr_buffer result = {0};
  rmr_status s = RMR_OK;
  bool reported = false; /* set once a marks or drawing call has filled e */
  rmr_error why = {0}; /* a failure no call reported, once its cause is known */
  bool drawn = false;  /* set once the failure is a page's own */
  rmr_pdf_report stats = {0};

  rmr_pdfium_lock();
  FPDF_DOCUMENT src = source
                          ? FPDF_LoadMemDocument64(source->data.bytes,
                                                   source->data.size, nullptr)
                          : nullptr;

  if (source && !src) s = RMR_ERR_BACKEND;

  /* Local links and the outline are known up front, so that each page is
   * written once, complete, into a file that never holds a whole document
   * in PDFium: only the page being composed is. */
  navigation nav = {0};

  if (s == RMR_OK && src) {
    s = navigation_collect(&nav, src, source, pages, count, &l, cancel, ctx,
                           &stats);

    if (s == RMR_ERR_CANCELLED)
      rmr_linux_error(&why, s, "PDF collection cancelled");
    else if (s == RMR_ERR_LIMIT && nav.outline_limit)
      rmr_linux_error(&why, s, "PDF outline limit");
  }

  rmr_pdf_builder* builder = nullptr;
  rmr_linux_parts* parts = nullptr;
  rmr_progress* progress = provider ? provider->progress : nullptr;
  composer k = {.pages = pages, .nav = &nav};
  rmr_output_guard guard = {0}; /* output, closed once the export fails */

  if (s == RMR_OK) {
    rmr_limits remaining = l;
    remaining.maximum_plan_bytes -= nav.bytes;
    s = rmr_pdf_builder_create(&remaining, nullptr, nullptr, &builder);

    if (s != RMR_OK) /* Only the file's header is written yet. */
      rmr_linux_error(
          &why, s,
          s == RMR_ERR_LIMIT ? RMR_LINUX_BYTE_LIMIT : RMR_LINUX_ALLOCATION);
  }

  if (s == RMR_OK) {
    k.builder = builder;

    if (output) {
      rmr_output_guard_init(&guard, output);
      rmr_pdf_builder_output(builder, &guard.output);
    }

    if (!rmr_pdf_builder_pages(builder, count)) s = RMR_ERR_LIMIT;
  }

  if (s == RMR_OK) {
    s = rmr_linux_parts_create(builder, compose_page, &k, progress, &parts);

    if (s != RMR_OK) rmr_linux_error(&why, s, RMR_LINUX_ALLOCATION);
  }

  for (size_t i = 0; i < count && s == RMR_OK; i++) {
    if (cancel && cancel(ctx)) {
      s = rmr_linux_error(&why, RMR_ERR_CANCELLED, "PDF composition cancelled");
      break;
    }

    drawn = true;

    const rmr_pdf_page* p = &pages[i];

    if ((!provider && !p->marks) ||
        (p->has_source && (!source || p->source_page >= source->count))) {
      s = RMR_ERR_INVALID_ARGUMENT;
      break;
    }

    const rmr_plan* plan = nullptr;
    s = rmr_pdf_marks_acquire(provider, pages, i, &plan, e);
    reported = s != RMR_OK;

    if (s != RMR_OK) break;

    s = rmr_linux_parts_draw(parts, i, plan, &p->sheet, &l, options.grain,
                             cancel, ctx, e);
    rmr_pdf_marks_release(provider, i);
    reported = s != RMR_OK;

    if (s != RMR_OK) break;

    /* The page is composed with its source in a document of its own: content
     * generation walks every object of the document holding the page. Its
     * marks are drawn after it, as they are formed. */
    FPDF_DOCUMENT single = FPDF_CreateNewDocument();
    FPDF_PAGE page =
        single ? FPDFPage_New(single, 0, p->sheet.width, p->sheet.height)
               : nullptr;

    if (!page) s = RMR_ERR_BACKEND;

    if (s == RMR_OK && p->has_source && p->source_visible) {
      rmr_rect r = p->source_rect;

      if (!isfinite(r.width) || !isfinite(r.height) || !isfinite(r.x) ||
          !isfinite(r.y) || r.width <= 0 || r.height <= 0)
        s = RMR_ERR_INVALID_ARGUMENT;
      else {
        rmr_transform t = placement(source, p);
        s = rmr_pdfium_form(single, page, src, p->source_page,
                            source->geometry[p->source_page].media, t);
        FPDF_PAGE original = FPDF_LoadPage(src, (int)p->source_page);

        if (!original)
          s = RMR_ERR_BACKEND;
        else {
          rmr_rect media = source->geometry[p->source_page].media;
          FS_RECTF crop;

          if (FPDF_GetPageBoundingBox(original, &crop) &&
              (fabs(crop.left - media.x) > .001 ||
               fabs(crop.bottom - media.y) > .001 ||
               fabs(crop.right - media.x - media.width) > .001 ||
               fabs(crop.top - media.y - media.height) > .001)) {
            rmr_transform shifted = t;
            shifted.tx += t.a * crop.left + t.c * crop.bottom;
            shifted.ty += t.b * crop.left + t.d * crop.bottom;
            rmr_rect b =
                box(shifted, crop.right - crop.left, crop.top - crop.bottom);
            FPDFPage_SetCropBox(page, (float)b.x, (float)b.y,
                                (float)(b.x + b.width),
                                (float)(b.y + b.height));
          }

          int pos = 0;
          FPDF_LINK link;
          size_t work = 0;

          while (s == RMR_OK && FPDFLink_Enumerate(original, &pos, &link)) {
            if (work++ >= l.maximum_elements) {
              s = RMR_ERR_LIMIT;
              break;
            }

            if (link_destination(src, link)) continue;

            FPDF_ACTION action = FPDFLink_GetAction(link);
            unsigned long length =
                action ? FPDFAction_GetURIPath(src, action, nullptr, 0) : 0;
            FS_RECTF rect;

            if (!action || FPDFAction_GetType(action) != PDFACTION_URI ||
                !length || length > l.maximum_plan_bytes || length > 65536 ||
                !FPDFLink_GetAnnotRect(link, &rect)) {
              stats.links_dropped++;
              continue;
            }

            char* uri = malloc(length);

            if (!uri) {
              s = RMR_ERR_OUT_OF_MEMORY;
              break;
            }

            if (FPDFAction_GetURIPath(src, action, uri, length) != length ||
                uri[length - 1] != 0) {
              free(uri);
              stats.links_dropped++;
              continue;
            }

            rmr_transform shifted = t;
            shifted.tx += t.a * rect.left + t.c * rect.bottom;
            shifted.ty += t.b * rect.left + t.d * rect.bottom;
            rmr_rect b =
                box(shifted, rect.right - rect.left, rect.top - rect.bottom);
            FPDF_ANNOTATION annot = FPDFPage_CreateAnnot(page, FPDF_ANNOT_LINK);
            FS_RECTF target = {(float)b.x, (float)(b.y + b.height),
                               (float)(b.x + b.width), (float)b.y};

            if (!annot || !FPDFAnnot_SetRect(annot, &target) ||
                !FPDFAnnot_SetURI(annot, uri))
              s = RMR_ERR_BACKEND;
            else
              stats.links_preserved++;

            if (annot) FPDFPage_CloseAnnot(annot);

            free(uri);
          }

          FPDF_ClosePage(original);
        }
      }
    }

    if (s == RMR_OK && !FPDFPage_GenerateContent(page)) s = RMR_ERR_BACKEND;
    if (page) FPDF_ClosePage(page);

    rmr_buffer composed = {0};

    if (s == RMR_OK) {
      s = rmr_pdfium_save(single, &l, &composed);

      if (s == RMR_ERR_LIMIT) rmr_linux_error(&why, s, RMR_LINUX_BYTE_LIMIT);
    }

    if (single) FPDF_CloseDocument(single);

    if (s == RMR_OK) {
      s = rmr_linux_parts_close(parts, i, composed);

      if (s != RMR_OK) rmr_linux_error(&why, s, RMR_LINUX_ALLOCATION);
    }

    if (s == RMR_OK) {
      s = rmr_linux_parts_collect(parts, false, &why);
      drawn = false;
    }
  }

  if (s == RMR_OK) s = rmr_linux_parts_collect(parts, true, &why);

  /* Pages before the failing one may still be queued: a failure in them is
   * earlier in the file and is the one reported, whichever thread got there
   * first. They are finished with the output closed, as the export fails
   * either way. A cancellation stops at once. */
  if (s != RMR_OK) rmr_progress_silence(progress);

  if (drawn && s != RMR_OK && s != RMR_ERR_CANCELLED) {
    rmr_error earlier = {0};
    guard.closed = true;
    rmr_status first = rmr_linux_parts_collect(parts, true, &earlier);

    if (first != RMR_OK) {
      s = first;
      why = earlier;
      reported = false;
    }
  }

  rmr_linux_parts_free(parts);

  if (s == RMR_OK) {
    rmr_error builder_error = {0};
    s = rmr_pdf_builder_finish(builder, nav.outline, nav.outline_count, &result,
                               &builder_error);

    if (s != RMR_OK) rmr_linux_builder_error(&why, s, &builder_error);
  }

  rmr_pdf_builder_free(builder);

  navigation_free(&nav);

  if (src) FPDF_CloseDocument(src);

  rmr_pdfium_unlock();

  if (s == RMR_OK) {
    if (!output) *out = result;
    if (report) *report = stats;

  } else

    rmr_buffer_free(&result);

  return s == RMR_OK || reported
             ? s
             : rmr_linux_error(
                   e, s,
                   why.message[0] ? why.message : "PDF composition failed");
}

/* Overlays plans on the pages of a source PDF. */
rmr_status rmr_linux_pdf_overlay(const rmr_linux_pdf_source* source,
                                 const rmr_pdf_page* pages, size_t count,
                                 const rmr_limits* limits, rmr_cancel_fn cancel,
                                 void* ctx, rmr_buffer* out,
                                 rmr_pdf_report* report, rmr_error* e) {
  return rmr_linux_pdf_overlay_marks(source, pages, count, nullptr, limits,
                                     nullptr, cancel, ctx, nullptr, out, report,
                                     e);
}

/* Overlays plans on the pages of a source PDF, with options. */
rmr_status rmr_linux_pdf_overlay_with_options(
    const rmr_linux_pdf_source* source, const rmr_pdf_page* pages, size_t count,
    const rmr_limits* limits, const rmr_pdf_options* options,
    rmr_cancel_fn cancel, void* ctx, rmr_buffer* out, rmr_pdf_report* report,
    rmr_error* e) {
  return rmr_linux_pdf_overlay_marks(source, pages, count, nullptr, limits,
                                     options, cancel, ctx, nullptr, out, report,
                                     e);
}

/* Returns the PDF bytes held by the source, valid until it is freed. */
const uint8_t* rmr_linux_pdf_source_data(const rmr_linux_pdf_source* s) {
  return s->data.bytes;
}

/* Returns the number of PDF bytes held by the source. */
size_t rmr_linux_pdf_source_length(const rmr_linux_pdf_source* s) {
  return s->data.size;
}

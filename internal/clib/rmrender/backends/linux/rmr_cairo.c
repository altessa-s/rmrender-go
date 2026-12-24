/* Copyright 2026 ALTESSA SOLUTIONS INC.
 * Use of this source code is governed by an MIT-style license that can be
 * found in the LICENSE file. */

#include <gdk-pixbuf/gdk-pixbuf.h>
#include <limits.h>
#include <pango/pangocairo.h>
#include <rmrender/pdf.h>

#include "../../src/rmr_pdf_edit.h"
#include "../common/rmr_pdf_options.h"
#include "rmr_linux_internal.h"

/* Cairo's FT font map shares one FT_Library across faces. Protect glyph
 * loading, layout and font subsetting, including retained-font cleanup.
 * When both locks are needed, acquire PDFium's lock before this one; never
 * enter PDFium while holding the font lock. */
static GRecMutex font_lock;

/* Locks the font mutex that serializes Pango and Cairo font use. */
void rmr_linux_font_lock(void) { g_rec_mutex_lock(&font_lock); }

/* Unlocks the mutex that serializes Pango and Cairo font use. */
void rmr_linux_font_unlock(void) { g_rec_mutex_unlock(&font_lock); }

/* parts, set for PDF output, receives each finished segment as part `tag`'s
 * marks; sink is the segment's, on the heap so that a worker can finish it. */
typedef struct {
  cairo_t* cr;              /* The Cairo context drawn into. */
  cairo_surface_t* surface; /* The surface behind the context. */
  rmr_sink* sink; /* The sink that PDF output goes to, or null for bitmaps. */
  rmr_limits limits; /* The limits the drawing runs under. */
  rmr_sheet sheet;   /* The sheet drawn on. */
  uint64_t group; /* Id of the transparency group being drawn, 0 outside one. */
  double alpha;   /* Alpha of the open group. */
  rmr_blend blend; /* Blend mode of the open group. */
  /* The parts of the PDF this page belongs to, or null. */
  rmr_linux_parts* parts;
  size_t tag;          /* The tag of the page in the parts. */
  rmr_pdf_grain grain; /* How grained ink is drawn in the PDF. */
  /* Whether anything was drawn, whether the clip is the viewport, and whether
   * text was shown. */
  bool dirty, clip_viewport, has_text;
  bool over; /* a part passed maximum_pdf_bytes */
} drawing;

/* Maps a blend mode to the matching Cairo compositing operator. */
static cairo_operator_t blend(rmr_blend b) {
  return b == RMR_BLEND_DARKEN     ? CAIRO_OPERATOR_DARKEN
         : b == RMR_BLEND_MULTIPLY ? CAIRO_OPERATOR_MULTIPLY
                                   : CAIRO_OPERATOR_OVER;
}

/* Sets the context's source color from an RMR color. */
static void color(cairo_t* cr, rmr_color c) {
  cairo_set_source_rgba(cr, c.red, c.green, c.blue, c.alpha);
}

/* Replays a path view's elements into the context as a new path. */
static void path(cairo_t* cr, rmr_path_view p) {
  cairo_new_path(cr);

  for (size_t i = 0; i < p.count; i++) {
    const rmr_element* v = &p.elements[i];

    switch (v->kind) {
      case RMR_MOVE:
        cairo_move_to(cr, v->end.x, v->end.y);
        break;
      case RMR_LINE:
        cairo_line_to(cr, v->end.x, v->end.y);
        break;
      case RMR_CURVE:
        cairo_curve_to(cr, v->control1.x, v->control1.y, v->control2.x,
                       v->control2.y, v->end.x, v->end.y);
        break;
      case RMR_CLOSE:
        cairo_close_path(cr);
        break;
    }
  }
}

/* Computes the ceiling pixel width and height for a surface of size w by
 * h, rejecting non-finite or non-positive sizes and sizes that exceed the
 * side or byte limits in l. */
static rmr_status dimensions(double w, double h, const rmr_limits* l,
                             size_t* width, size_t* height) {
  if (!isfinite(w) || !isfinite(h) || w <= 0 || h <= 0)
    return RMR_ERR_INVALID_ARGUMENT;
  if (w > l->maximum_bitmap_side || h > l->maximum_bitmap_side || w > INT_MAX ||
      h > INT_MAX)
    return RMR_ERR_LIMIT;

  *width = (size_t)ceil(w);
  *height = (size_t)ceil(h);
  if (*width > 64000000 / *height ||
      *width > l->maximum_bitmap_bytes / 4 / *height)
    return RMR_ERR_LIMIT;

  return RMR_OK;
}

/* Flattens the active transparency group onto the context using the
 * stored blend mode and alpha, if a group is currently open. */
static void group_end(drawing* c) {
  if (!c->group) return;

  cairo_pop_group_to_source(c->cr);
  cairo_set_operator(c->cr, blend(c->blend));
  cairo_paint_with_alpha(c->cr, c->alpha);
  c->group = 0;
}

/* Applies the sheet's transform to the context, inverting the vertical
 * axis against the sheet height so .rm coordinates land correctly in
 * Cairo's top-down space. */
static void setup(drawing* c) {
  cairo_matrix_t m = {
      c->sheet.transform.a,  -c->sheet.transform.b,
      c->sheet.transform.c,  -c->sheet.transform.d,
      c->sheet.transform.tx, c->sheet.height - c->sheet.transform.ty};
  cairo_transform(c->cr, &m);
}

/* The parts of a PDF in progress: its builder, finished pages and their
 * callback. */
struct rmr_linux_parts {
  rmr_pdf_builder* builder;   /* The builder that assembles the PDF. */
  rmr_pdf_pipeline* pipeline; /* The pipeline that compresses the pages. */
  size_t window;              /* How many pages may be pending at once. */
  rmr_progress* progress;     /* Progress reporting, or null. */
  rmr_linux_page_fn done;     /* Callback that receives each finished page. */
  void* context;              /* Context passed to the callback. */
  uint32_t* forms;            /* Object numbers of the page forms. */
  size_t count, capacity;     /* Number of forms and the table size. */
};

/* A segment handed to a worker: its context, surface and sink. */
typedef struct {
  cairo_t* cr;              /* The Cairo context of the page. */
  cairo_surface_t* surface; /* The surface behind the context. */
  rmr_sink* sink;           /* The sink the page's PDF bytes go to. */
  bool has_text;            /* Whether text was shown on the page. */
} segment;

/* Cairo PDF write callback for a segment's sink. The sink keeps its failure
 * and drops later bytes, but Cairo is told every write succeeded: when its PDF
 * stream fails part way, Cairo never releases what the page recorded (mask
 * snapshots among it), so it is left to finish the page and free it. */
static cairo_status_t segment_write(void* closure, const unsigned char* data,
                                    unsigned int length) {
  (void)rmr_linux_write(closure, data, length);
  return CAIRO_STATUS_SUCCESS;
}

/* Cairo rasterizes unsupported paints at their page-level union, including
 * enclosing transparency groups. At 300 ppi a rounded page side of 7,863
 * points fits Cairo's 32,767-pixel image limit. Larger fallback images fail
 * show_page and leave Cairo holding the page's recorded paints. */
constexpr double FALLBACK_SIDE = 7863;

/* Bound every fallback image by the whole rounded page. Set this before any
 * drawing and leave it until show_page, when Cairo reads the resolution.
 * Each segment has a fresh single-page surface, so a following short page
 * starts at 300 ppi again without changing any preceding page. */
static void fallback_resolution(cairo_surface_t* surface, double width,
                                double height, size_t maximum_bytes) {
  double w = fmax(1, ceil(width)), h = fmax(1, ceil(height));
  double side = fmax(w, h), resolution = 300;

  if (side > FALLBACK_SIDE) {
    resolution = 300 * FALLBACK_SIDE / side;
    double pixels = fmax(1, (double)(maximum_bytes / 4));
    /* Reserve a pixel on each axis for Cairo's outward rounding. Solving
     * (w * scale + 1) * (h * scale + 1) <= pixels also bounds narrow pages,
     * where rounding the shorter axis can otherwise exceed the area budget.
     * One pixel on the longer axis is the positive minimum. */
    double scale = 2 * (pixels - 1) /
                   (w + h + sqrt((w - h) * (w - h) + 4 * w * h * pixels));
    resolution = fmax(72 / side, fmin(resolution, 72 * scale));
  }

  cairo_surface_set_fallback_resolution(surface, resolution, resolution);
}

/* Begins a new single-page Cairo PDF surface writing into a new sink, with
 * the sheet transform already applied. A failed sink allocation leaves an
 * error surface. */
static void segment_start(drawing* c) {
  c->sink = calloc(1, sizeof *c->sink);

  if (c->sink) *c->sink = (rmr_sink){.maximum = c->limits.maximum_pdf_bytes};

  c->surface =
      c->sink ? cairo_pdf_surface_create_for_stream(
                    segment_write, c->sink, c->sheet.width, c->sheet.height)
              : cairo_image_surface_create(CAIRO_FORMAT_INVALID, 0, 0);

  if (c->sink)
    fallback_resolution(c->surface, c->sheet.width, c->sheet.height,
                        c->limits.maximum_bitmap_bytes);

  c->cr = cairo_create(c->surface);
  setup(c);
  c->dirty = false;
  c->has_text = false;
}

/* Shows, finishes and destroys a segment's page; its bytes or failure. */
static rmr_status segment_finish(segment* g, rmr_buffer* out) {
  /* Only text-bearing surfaces subset fonts during PDF serialization. */
  if (g->has_text) rmr_linux_font_lock();

  cairo_show_page(g->cr);
  cairo_status_t cs = cairo_status(g->cr);
  cairo_destroy(g->cr);
  cairo_surface_finish(g->surface);

  if (cs == CAIRO_STATUS_SUCCESS) cs = cairo_surface_status(g->surface);

  cairo_surface_destroy(g->surface);

  if (g->has_text) rmr_linux_font_unlock();

  rmr_status s = g->sink ? g->sink->status : RMR_ERR_OUT_OF_MEMORY;

  if (s == RMR_OK && cs != CAIRO_STATUS_SUCCESS) s = RMR_ERR_BACKEND;
  if (s == RMR_OK)
    *out = g->sink->data;
  else if (g->sink)
    free(g->sink->data.bytes);

  free(g->sink);
  return s;
}

/* Worker: Cairo's serialization of a segment, into the batch's chunk. */
static void part_run(rmr_pdf_batch* b) {
  segment* g = b->work;
  rmr_buffer bytes = {0};
  b->status = segment_finish(g, &bytes);
  b->chunk = (rmr_pdf_text){bytes.bytes, bytes.size, bytes.size, false};
  free(g);
  b->work = nullptr;
}

/* A segment never finished: its Cairo objects and sink are released. */
static void part_discard(rmr_pdf_batch* b) {
  segment* g = b->work;
  rmr_buffer bytes = {0};

  if (segment_finish(g, &bytes) == RMR_OK) free(bytes.bytes);

  free(g);
  b->work = nullptr;
}

/* Queues a part of page tag: a segment to finish, or ready bytes. */
static rmr_status part_submit(rmr_linux_parts* parts, size_t tag, segment* g,
                              rmr_buffer ready) {
  rmr_pdf_batch* b = calloc(1, sizeof *b);

  if (!b) {
    if (g) {
      rmr_buffer bytes = {0};

      if (segment_finish(g, &bytes) == RMR_OK) free(bytes.bytes);

      free(g);
    }

    free(ready.bytes);
    return RMR_ERR_OUT_OF_MEMORY;
  }

  b->tag = tag;

  if (g) {
    b->work = g;
    b->run = part_run;
    b->discard = part_discard;
  } else

    b->chunk = (rmr_pdf_text){ready.bytes, ready.size, ready.size, false};
  rmr_pdf_pipeline_submit(parts->pipeline, b);
  return RMR_OK;
}

/* Ends the current segment: a segment something was drawn on is queued to be
 * finished on a worker as the page's next part; an empty one is finished
 * here and dropped. Returns the first failure encountered. */
static rmr_status segment_end(drawing* c) {
  group_end(c);
  segment g = {c->cr, c->surface, c->sink, c->has_text};
  c->cr = nullptr;
  c->surface = nullptr;
  c->sink = nullptr;

  if (c->dirty && g.sink) {
    segment* moved = malloc(sizeof *moved);

    if (moved) {
      *moved = g;
      return part_submit(c->parts, c->tag, moved, (rmr_buffer){0});
    }
  }

  rmr_buffer bytes = {0};
  rmr_status s = segment_finish(&g, &bytes);
  free(bytes.bytes);

  if (s == RMR_ERR_LIMIT) c->over = true;

  return s == RMR_OK && c->dirty ? RMR_ERR_OUT_OF_MEMORY : s;
}

/* Creates a Pango layout for a label of the given text and font size. */
PangoLayout* rmr_linux_label(cairo_t* cr, const char* text, size_t size,
                             double font_size) {
  PangoLayout* p = pango_cairo_create_layout(cr);
  PangoFontDescription* f = pango_font_description_new();
  pango_font_description_set_family(
      f, "Helvetica,Arial,Liberation Sans,Noto Sans,sans-serif");
  pango_font_description_set_absolute_size(f, font_size * PANGO_SCALE);
  pango_layout_set_font_description(p, f);
  pango_font_description_free(f);
  pango_layout_set_text(p, text, (int)size);
  pango_layout_set_single_paragraph_mode(p, TRUE);
  return p;
}

/* Computes ink and logical text metrics for text via Pango, rejecting
 * invalid UTF-8, oversized text, and non-finite or out-of-range font
 * sizes. */
static rmr_status measure_locked(void* ctx, const char* text, size_t size,
                                 double font_size, rmr_text_metrics* out) {
  (void)ctx;

  if (!out || !text || size > 65536 || !isfinite(font_size) || font_size <= 0 ||
      font_size > 100000 || !g_utf8_validate(text, (gssize)size, nullptr))
    return RMR_ERR_INVALID_ARGUMENT;

  cairo_surface_t* s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
  cairo_t* cr = cairo_create(s);
  PangoLayout* p = rmr_linux_label(cr, text, size, font_size);
  PangoRectangle ink, logical;
  pango_layout_get_extents(p, &ink, &logical);
  double base = (double)pango_layout_get_baseline(p) / PANGO_SCALE;

  double x = fmin(ink.x, logical.x) / (double)PANGO_SCALE,
         y = fmin(ink.y, logical.y) / (double)PANGO_SCALE - base;
  double right =
      fmax(ink.x + ink.width, logical.x + logical.width) / (double)PANGO_SCALE;
  double bottom = fmax(ink.y + ink.height, logical.y + logical.height) /
                      (double)PANGO_SCALE -
                  base;
  *out = (rmr_text_metrics){(double)logical.width / PANGO_SCALE,
                            {x, y, right - x, bottom - y}};

  g_object_unref(p);
  cairo_destroy(cr);
  cairo_surface_destroy(s);
  return RMR_OK;
}

/* Measures one line of text for the text provider. */
static rmr_status measure(void* ctx, const char* text, size_t size,
                          double font_size, rmr_text_metrics* out) {
  rmr_linux_font_lock();
  rmr_status status = measure_locked(ctx, text, size, font_size, out);
  rmr_linux_font_unlock();
  return status;
}

/* Returns the text provider backed by Pango. */
rmr_text_provider rmr_linux_text_provider(void) {
  return (rmr_text_provider){RMR_TEXT_PROVIDER_ABI, sizeof(rmr_text_provider),
                             nullptr, measure};
}

/* The size limits that apply while an image is decoded. */
typedef struct {
  const rmr_limits* limits; /* The limits the image decoding runs under. */
  rmr_status status;        /* The first error the decoder hit. */
} image_size;

/* GdkPixbufLoader size-prepared callback: checks w by h against the
 * bitmap limits and, if they are exceeded, shrinks the decode target to
 * 1x1 to abort the load early. */
static void prepared(GdkPixbufLoader* loader, int w, int h, void* data) {
  image_size* s = data;
  size_t x, y;
  s->status = dimensions(w, h, s->limits, &x, &y);

  if (s->status != RMR_OK) gdk_pixbuf_loader_set_size(loader, 1, 1);
}

/* Decodes a PNG or JPEG image into a premultiplied ARGB32 Cairo surface,
 * enforcing l's size limits. Returns RMR_ERR_BACKEND for an unrecognized
 * or undecodable format. */
static rmr_status image_surface(const rmr_image_view* im, const rmr_limits* l,
                                cairo_surface_t** out) {
  const char* type =
      im->size >= 8 && !memcmp(im->bytes, "\x89PNG\r\n\x1a\n", 8)   ? "png"
      : im->size >= 2 && im->bytes[0] == 255 && im->bytes[1] == 216 ? "jpeg"
                                                                    : nullptr;

  if (!type) return RMR_ERR_BACKEND;

  GdkPixbufLoader* loader = gdk_pixbuf_loader_new_with_type(type, nullptr);

  if (!loader) return RMR_ERR_BACKEND;

  image_size check = {l, RMR_OK};
  g_signal_connect(loader, "size-prepared", G_CALLBACK(prepared), &check);
  bool ok = gdk_pixbuf_loader_write(loader, im->bytes, im->size, nullptr) != 0;
  bool closed = gdk_pixbuf_loader_close(loader, nullptr) != 0;
  GdkPixbuf* pix = ok && closed && check.status == RMR_OK
                       ? gdk_pixbuf_loader_get_pixbuf(loader)
                       : nullptr;
  rmr_status status = check.status;

  if (status == RMR_OK && !pix) status = RMR_ERR_BACKEND;

  if (status == RMR_OK) {
    int w = gdk_pixbuf_get_width(pix), h = gdk_pixbuf_get_height(pix),
        channels = gdk_pixbuf_get_n_channels(pix),
        stride = gdk_pixbuf_get_rowstride(pix);
    cairo_surface_t* surface =
        cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);

    if (cairo_surface_status(surface) != CAIRO_STATUS_SUCCESS)
      status = RMR_ERR_OUT_OF_MEMORY;
    else {
      unsigned char *src = gdk_pixbuf_get_pixels(pix),
                    *dst = cairo_image_surface_get_data(surface);
      int pitch = cairo_image_surface_get_stride(surface);

      for (int y = 0; y < h; y++)

        for (int x = 0; x < w; x++) {
          const uint8_t* v =
              src + (size_t)y * (size_t)stride + (size_t)x * (size_t)channels;
          uint32_t a = channels == 4 ? v[3] : 255;
          uint32_t pixel = (a << 24) | (((v[0] * a + 127) / 255) << 16) |
                           (((v[1] * a + 127) / 255) << 8) |
                           ((v[2] * a + 127) / 255);
          memcpy(dst + (size_t)y * (size_t)pitch + (size_t)x * 4, &pixel, 4);
        }

      cairo_surface_mark_dirty(surface);
      *out = surface;
    }
    if (status != RMR_OK) cairo_surface_destroy(surface);
  }

  g_object_unref(loader);
  return status;
}

/* Reads the media box of embedded PDF page d->pdf_page, as rmr_pdf_pages
 * resolves it, and the transform n that maps PDFium's visible box of the
 * loaded page onto the unit square through the page's rotation. */
static rmr_status pdf_page_geometry(const drawing* c, const rmr_draw* d,
                                    FPDF_PAGE page, rmr_rect* media,
                                    rmr_transform* n) {
  size_t count = 0;
  rmr_pdf_page_geometry g = {0};
  rmr_status s = rmr_pdf_page_at(d->image.bytes, d->image.size, &c->limits,
                                 d->pdf_page, &g, &count, nullptr);

  /* The page-count bound is the one the per-page geometry table this used to
   * allocate was held to. */
  if (s == RMR_OK &&
      (d->pdf_page >= count || count > c->limits.maximum_plan_bytes / sizeof g))
    s = RMR_ERR_LIMIT;

  if (s == RMR_OK && !g.has_media) s = RMR_ERR_UNSUPPORTED;

  if (s != RMR_OK) return s;

  FS_RECTF page_box;
  *media = g.media;

  if (!rmr_pdfium_visible_box(page, *media, &page_box)) return RMR_ERR_BACKEND;

  rmr_rect m = {page_box.left, page_box.bottom, page_box.right - page_box.left,
                page_box.top - page_box.bottom};
  *n = rmr_pdfium_normalize(m, g.rotate);
  return RMR_OK;
}

/* Forms page d->pdf_page of doc straight into the destination PDF: the page
 * goes into a wrapper document as one form object, blended and faded as d
 * says, which is clipped to d's path and submitted as the page's next
 * part. */
static rmr_status paint_pdf_as_form(drawing* c, const rmr_draw* d,
                                    FPDF_DOCUMENT doc, rmr_rect media,
                                    rmr_transform n) {
  rmr_status s = segment_end(c);

  if (s != RMR_OK) return s;

  rmr_transform q = c->sheet.transform;
  rmr_transform final =
      rmr_transform_concat(rmr_transform_concat(n, d->image.transform), q);

  FPDF_DOCUMENT wrapper = FPDF_CreateNewDocument();
  FPDF_PAGE wrap =
      wrapper ? FPDFPage_New(wrapper, 0, c->sheet.width, c->sheet.height)
              : nullptr;

  if (!wrap)
    s = RMR_ERR_OUT_OF_MEMORY;
  else {
    s = rmr_pdfium_form(wrapper, wrap, doc, d->pdf_page, media, final);

    if (s == RMR_OK) {
      FPDF_PAGEOBJECT object = FPDFPage_GetObject(wrap, 0);
      FPDFPageObj_SetBlendMode(object, d->blend == RMR_BLEND_DARKEN ? "Darken"
                                       : d->blend == RMR_BLEND_MULTIPLY
                                           ? "Multiply"
                                           : "Normal");

      if (!FPDFPageObj_SetFillColor(
              object, 0, 0, 0, (unsigned int)lrint(d->color.alpha * 255)) ||
          !FPDFPage_GenerateContent(wrap))
        s = RMR_ERR_BACKEND;

      rmr_buffer raw = {0}, clipped = {0};

      if (s == RMR_OK) {
        s = rmr_pdfium_save(wrapper, &c->limits, &raw);

        if (s == RMR_ERR_LIMIT) c->over = true;
      }

      if (s == RMR_OK)
        s = rmr_pdf_clip(raw.bytes, raw.size, d->path, q, &c->limits, &clipped);

      /* The clipped page becomes the page's next part. */
      if (s == RMR_OK) {
        s = part_submit(c->parts, c->tag, nullptr, clipped);
        clipped = (rmr_buffer){0};
      }

      rmr_buffer_free(&clipped);
      rmr_buffer_free(&raw);
    }

    FPDF_ClosePage(wrap);
  }

  if (wrapper) FPDF_CloseDocument(wrapper);

  segment_start(c);
  return s;
}

/* Rasterizes page to a bitmap at the resolution the current transform
 * gives it and composites the bitmap as an image, faded by d's alpha. */
static rmr_status paint_pdf_raster(drawing* c, const rmr_draw* d,
                                   FPDF_PAGE page, rmr_transform n) {
  rmr_transform t = d->image.transform;
  cairo_matrix_t cm;
  cairo_get_matrix(c->cr, &cm);
  double sx = hypot(cm.xx * t.a + cm.xy * t.b, cm.yx * t.a + cm.yy * t.b);
  double sy = hypot(cm.xx * t.c + cm.xy * t.d, cm.yx * t.c + cm.yy * t.d);
  size_t iw, ih;
  rmr_status s = dimensions(fmax(1, sx), fmax(1, sy), &c->limits, &iw, &ih);

  if (s == RMR_OK) {
    cairo_surface_t* surf =
        cairo_image_surface_create(CAIRO_FORMAT_ARGB32, (int)iw, (int)ih);

    if (cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS)
      s = RMR_ERR_OUT_OF_MEMORY;
    else {
      FPDF_BITMAP bm = FPDFBitmap_CreateEx(
          (int)iw, (int)ih, FPDFBitmap_BGRA, cairo_image_surface_get_data(surf),
          cairo_image_surface_get_stride(surf));

      if (!bm)
        s = RMR_ERR_BACKEND;
      else {
        FPDFBitmap_FillRect(bm, 0, 0, (int)iw, (int)ih, 0);

        if (s == RMR_OK) {
          n = rmr_pdfium_raw_transform(page, n);
          double pw = FPDF_GetPageWidthF(page), ph = FPDF_GetPageHeightF(page);
          FS_MATRIX matrix = {(float)(n.a * (double)iw),
                              (float)(n.b * (double)ih),
                              (float)(-n.c * (double)iw),
                              (float)(-n.d * (double)ih),
                              (float)((n.tx + n.c * ph) * (double)iw),
                              (float)((n.ty + n.d * ph) * (double)ih)};
          double xx[] = {matrix.e, matrix.a * pw + matrix.e,
                         matrix.c * ph + matrix.e,
                         matrix.a * pw + matrix.c * ph + matrix.e};
          double yy[] = {matrix.f, matrix.b * pw + matrix.f,
                         matrix.d * ph + matrix.f,
                         matrix.b * pw + matrix.d * ph + matrix.f};
          double left = xx[0], right = xx[0], top = yy[0], bottom = yy[0];

          for (size_t k = 1; k < 4; k++) {
            left = fmin(left, xx[k]);
            right = fmax(right, xx[k]);
            top = fmin(top, yy[k]);
            bottom = fmax(bottom, yy[k]);
          }

          FS_RECTF clip = {(float)left, (float)top, (float)right,
                           (float)bottom};

          /* Use the same software glyph rasterizer on macOS and Linux. */
          FPDF_RenderPageBitmapWithMatrix(bm, page, &matrix, &clip,
                                          FPDF_NO_NATIVETEXT);
        }

        FPDFBitmap_Destroy(bm);

        /* PDFium BGRA is straight alpha; Cairo ARGB32 is premultiplied. */
        uint8_t* pixels = cairo_image_surface_get_data(surf);
        size_t stride = (size_t)cairo_image_surface_get_stride(surf);

        for (size_t yy = 0; yy < ih; yy++)

          for (size_t xx = 0; xx < iw; xx++) {
            uint8_t* v = pixels + yy * stride + xx * 4;

            for (size_t channel = 0; channel < 3; channel++)
              v[channel] = (uint8_t)(((unsigned)v[channel] * v[3] + 127) / 255);
          }

        cairo_surface_mark_dirty(surf);
        cairo_matrix_t m = {t.a / (double)iw,
                            t.b / (double)iw,
                            t.c / (double)ih,
                            t.d / (double)ih,
                            t.tx,
                            t.ty};
        cairo_transform(c->cr, &m);
        cairo_set_source_surface(c->cr, surf, 0, 0);
        cairo_paint_with_alpha(c->cr, d->color.alpha);
      }
    }

    cairo_surface_destroy(surf);
  }

  return s;
}

/* Paints an embedded PDF page. When c has a destination PDF, forms the
 * source page directly into it with blending and clipping applied via a
 * wrapper document; otherwise rasterizes the page to a bitmap and
 * composites it as an image. Must be called with the PDFium lock held. */
static rmr_status paint_pdf_locked(drawing* c, const rmr_draw* d) {
  if (d->image.size > c->limits.maximum_pdf_bytes) {
    c->over = true;
    return RMR_ERR_LIMIT;
  }

  if (d->pdf_page > INT_MAX) return RMR_ERR_LIMIT;

  FPDF_DOCUMENT doc =
      FPDF_LoadMemDocument64(d->image.bytes, d->image.size, nullptr);

  if (!doc) return RMR_ERR_BACKEND;

  FPDF_PAGE page = FPDF_LoadPage(doc, (int)d->pdf_page);
  rmr_status s = page ? RMR_OK : RMR_ERR_BACKEND;
  rmr_rect media = {0};
  rmr_transform n = {0};

  if (s == RMR_OK) s = pdf_page_geometry(c, d, page, &media, &n);

  if (s == RMR_OK)
    s = c->parts ? paint_pdf_as_form(c, d, doc, media, n)
                 : paint_pdf_raster(c, d, page, n);

  if (page) FPDF_ClosePage(page);

  FPDF_CloseDocument(doc);
  return s;
}

/* Paints an embedded PDF page while holding the process-wide PDFium
 * lock. */
static rmr_status paint_pdf(drawing* c, const rmr_draw* d) {
  rmr_pdfium_lock();
  rmr_status s = paint_pdf_locked(c, d);
  rmr_pdfium_unlock();
  return s;
}

/* Backend begin callback: clips the context to the viewport when the
 * drawing was configured to clip it. */
static rmr_status begin(void* ctx, rmr_rect viewport) {
  drawing* c = ctx;

  if (c->clip_viewport) {
    cairo_rectangle(c->cr, viewport.x, viewport.y, viewport.width,
                    viewport.height);
    cairo_clip(c->cr);
  }

  return RMR_OK;
}

/* Opens d's transparency group when the command stream moves into another
 * one, flattening the group the previous command was in. */
static void enter_group(drawing* c, const rmr_draw* d) {
  if (c->group == d->group) return;

  group_end(c);

  if (d->group) {
    cairo_push_group(c->cr);
    c->group = d->group;
    c->alpha = d->group_alpha;
    c->blend = d->group_blend;
  }
}

/* Paints d's image through its transform, faded by d's alpha, inside the
 * clip draw has set. */
static rmr_status paint_image(drawing* c, const rmr_draw* d) {
  cairo_surface_t* image = nullptr;
  rmr_status s = image_surface(&d->image, &c->limits, &image);

  if (s == RMR_OK) {
    rmr_transform t = d->image.transform;
    double w = cairo_image_surface_get_width(image),
           h = cairo_image_surface_get_height(image);
    cairo_matrix_t m = {t.a / w, t.b / w, t.c / h, t.d / h, t.tx, t.ty};
    cairo_transform(c->cr, &m);
    cairo_set_source_surface(c->cr, image, 0, 0);
    cairo_paint_with_alpha(c->cr, d->color.alpha);
    cairo_surface_destroy(image);
  }

  return s;
}

/* Shows d's text label with its baseline at d's origin. Takes the font lock,
 * which draw releases once the context is restored. */
static void paint_text(drawing* c, const rmr_draw* d) {
  cairo_t* cr = c->cr;
  c->has_text = true;
  rmr_linux_font_lock();
  PangoLayout* p =
      rmr_linux_label(cr, d->text.utf8, d->text.size, d->text.font_size);
  cairo_move_to(
      cr, d->text.origin.x,
      d->text.origin.y - (double)pango_layout_get_baseline(p) / PANGO_SCALE);
  pango_cairo_show_layout(cr, p);
  g_object_unref(p);
}

/* Paints d's ink through its 1-bit grain mask inside the path's clip: in a
 * group faded to its alpha when the ink is translucent, or when grain asks
 * for a group, on a PDF page. */
static rmr_status paint_masked(drawing* c, const rmr_draw* d) {
  cairo_t* cr = c->cr;
  cairo_clip(cr);
  size_t mw, mh;
  rmr_status s = dimensions((double)d->mask.width, (double)d->mask.height,
                            &c->limits, &mw, &mh);

  if (s == RMR_OK) {
    cairo_surface_t* mask =
        cairo_image_surface_create(CAIRO_FORMAT_A8, (int)mw, (int)mh);

    if (cairo_surface_status(mask) != CAIRO_STATUS_SUCCESS)
      s = RMR_ERR_OUT_OF_MEMORY;
    else {
      uint8_t* data = cairo_image_surface_get_data(mask);
      size_t stride = (size_t)cairo_image_surface_get_stride(mask);

      for (size_t y = 0; y < mh; y++)

        for (size_t x = 0; x < mw; x++)
          data[y * stride + x] =
              (d->mask.bytes[y * d->mask.stride + x / 8] & (128u >> (x % 8)))
                  ? 0
                  : 255;

      cairo_surface_mark_dirty(mask);
      cairo_translate(cr, d->mask.box.x, d->mask.box.y);
      cairo_scale(cr, d->mask.box.width / (double)mw,
                  d->mask.box.height / (double)mh);
      cairo_pattern_t* pat = cairo_pattern_create_for_surface(mask);
      cairo_pattern_set_filter(pat, CAIRO_FILTER_NEAREST);
      /* Translucent ink is masked opaque in a group painted at its alpha.
       * Opaque ink is masked straight onto the page unless grain asks for
       * the group too: a group repeats the clip inside it, and viewers
       * antialias the edge twice, lighter than the Apple backend draws it.
       */
      bool layered =
          c->parts && (d->color.alpha < 1 || c->grain == RMR_PDF_GRAIN_GROUP);

      if (layered) {
        cairo_push_group(cr);
        cairo_set_source_rgba(cr, d->color.red, d->color.green, d->color.blue,
                              1);
      }

      cairo_mask(cr, pat);
      cairo_pattern_destroy(pat);

      if (layered) {
        cairo_pop_group_to_source(cr);
        cairo_paint_with_alpha(cr, d->color.alpha);
      }
    }

    cairo_surface_destroy(mask);
  }

  return s;
}

/* Paints the current path as d's mode says: through the grain mask when d
 * has one, otherwise stroked, filled and stroked, or filled. */
static rmr_status paint_path(drawing* c, const rmr_draw* d) {
  cairo_t* cr = c->cr;

  if (d->mask.bytes) return paint_masked(c, d);

  switch (d->mode) {
    case RMR_STROKE:
      cairo_stroke(cr);
      break;
    case RMR_FILL_STROKE:
      cairo_fill_preserve(cr);
      color(cr, d->stroke_color);
      cairo_stroke(cr);
      break;
    default:
      cairo_fill(cr);
      break;
  }

  return RMR_OK;
}

/* Cuts d's erasers out of the isolated group the command was drawn into,
 * then paints the group onto the page with d's blend mode. */
static void cut_erasers(drawing* c, const rmr_draw* d) {
  cairo_t* cr = c->cr;
  /* Restore the page matrix after masks, then remove earlier ink only. */
  cairo_identity_matrix(cr);
  setup(c);

  if (d->mask.bytes) {
    /* Not under the outline a grain mask is clipped to: where its edge
     * covers c of a pixel the cut would take only c of the ink, and leave
     * (1 - c) * c of a mark erased whole as a faint outline. Under its
     * extents instead, whole device units: the cut reaches no further than
     * the mask, so a PDF rasterizes the group over the area it did and
     * what an eraser leaves is drawn as before. That raster is finer than
     * a unit, so in a PDF an edge of the outline lying within one of its
     * pixels of the extents keeps a fringe, a few percent at most; an
     * unclipped cut would remove it and rasterize the rest anew. */
    double x1, y1, x2, y2;
    cairo_clip_extents(cr, &x1, &y1, &x2, &y2);
    cairo_reset_clip(cr);
    cairo_rectangle(cr, x1, y1, x2 - x1, y2 - y1);
    cairo_clip(cr);
  }

  cairo_set_operator(cr, CAIRO_OPERATOR_DEST_OUT);
  cairo_set_source_rgba(cr, 0, 0, 0, 1);

  for (size_t i = 0; i < d->eraser_count; i++) {
    path(cr, d->erasers[i]);
    cairo_fill(cr);
  }

  cairo_pop_group_to_source(cr);
  cairo_set_operator(cr, blend(d->blend));
  cairo_paint(cr);
}

/* rmr_backend draw callback: dispatches one draw command to the image, PDF,
 * text or path painter, inside a group of its own when erasers cut it. */
static rmr_status draw(void* ctx, const rmr_draw* d) {
  drawing* c = ctx;
  enter_group(c, d);

  if (d->mode == RMR_PDF && c->parts) return paint_pdf(c, d);

  cairo_t* cr = c->cr;
  cairo_save(cr);
  cairo_set_operator(cr, blend(d->blend));
  color(cr, d->color);

  bool isolate = d->eraser_count > 0;

  if (isolate) {
    cairo_push_group(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
  }

  cairo_set_line_width(cr, d->line_width);
  cairo_set_line_cap(cr, d->cap == RMR_CAP_ROUND    ? CAIRO_LINE_CAP_ROUND
                         : d->cap == RMR_CAP_SQUARE ? CAIRO_LINE_CAP_SQUARE
                                                    : CAIRO_LINE_CAP_BUTT);
  cairo_set_line_join(cr, d->join == RMR_JOIN_ROUND   ? CAIRO_LINE_JOIN_ROUND
                          : d->join == RMR_JOIN_BEVEL ? CAIRO_LINE_JOIN_BEVEL
                                                      : CAIRO_LINE_JOIN_MITER);
  cairo_set_miter_limit(cr, d->miter_limit != 0 ? d->miter_limit : 10);

  rmr_status s = RMR_OK;
  path(cr, d->path);

  switch (d->mode) {
    case RMR_PDF:
      cairo_clip(cr);
      s = paint_pdf(c, d);
      break;
    case RMR_IMAGE:
      cairo_clip(cr);
      s = paint_image(c, d);
      break;
    case RMR_TEXT:
      paint_text(c, d);
      break;
    default:
      s = paint_path(c, d);
      break;
  }

  if (isolate) cut_erasers(c, d);

  cairo_restore(cr);

  /* Text has no erasers or groups; restore releases its retained font while
   * the text draw's lock is still held. Other draws carry no font state. */
  if (d->mode == RMR_TEXT) rmr_linux_font_unlock();

  c->dirty = true;

  if (s == RMR_OK && cairo_status(cr) != CAIRO_STATUS_SUCCESS)
    s = RMR_ERR_BACKEND;

  return s;
}

/* Backend end callback: flattens any open transparency group and
 * reports whether the context is left in an error state. */
static rmr_status end(void* ctx) {
  drawing* c = ctx;
  group_end(c);
  return cairo_status(c->cr) == CAIRO_STATUS_SUCCESS ? RMR_OK : RMR_ERR_BACKEND;
}

/* Backend abort callback: flattens any open transparency group without
 * reporting a status. */
static void abort_draw(void* ctx) { group_end(ctx); }

/* Builds the rmr_backend vtable bound to c, advertising the feature
 * bitmask this backend supports. */
static rmr_backend backend(drawing* c) {
  return (rmr_backend){RMR_BACKEND_ABI,
                       sizeof(rmr_backend),
                       (UINT64_C(1) << 12) - 1,
                       c,
                       begin,
                       draw,
                       end,
                       abort_draw};
}

/* Checks that a sheet has finite, positive, bounded dimensions and a
 * uniformly scaled transform with no rotation or shear and a flipped y
 * axis. */
static bool sheet_valid(const rmr_sheet* s) {
  if (!s || !isfinite(s->width) || !isfinite(s->height) || s->width <= 0 ||
      s->height <= 0 || s->width > 1000000 || s->height > 1000000)
    return false;

  rmr_transform t = s->transform;
  return isfinite(t.a) && t.a > 0 && t.a <= 1e6 && t.b == 0 && t.c == 0 &&
         t.d == -t.a && isfinite(t.tx) && isfinite(t.ty) &&
         fabs(t.tx) <= 1e12 && fabs(t.ty) <= 1e12;
}

/* Renders a plan onto an explicit sheet into a bitmap: validates the
 * sheet and background color, paints the background, executes the plan
 * through the Cairo backend, then converts the premultiplied ARGB32
 * surface to unpremultiplied RGBA bytes. */
static rmr_status bitmap_on_sheet(const rmr_plan* plan, const rmr_sheet* sheet,
                                  bool clip, rmr_color bg,
                                  const rmr_limits* given, rmr_cancel_fn cancel,
                                  void* ctx, rmr_bitmap* out, rmr_error* e) {
  if (!plan || !out || !sheet_valid(sheet) ||
      floor(sheet->width) != sheet->width ||
      floor(sheet->height) != sheet->height || !isfinite(bg.red) ||
      !isfinite(bg.green) || !isfinite(bg.blue) || !isfinite(bg.alpha) ||
      bg.red < 0 || bg.red > 1 || bg.green < 0 || bg.green > 1 || bg.blue < 0 ||
      bg.blue > 1 || bg.alpha < 0 || bg.alpha > 1)
    return rmr_linux_error(e, RMR_ERR_INVALID_ARGUMENT, "invalid bitmap input");

  drawing c = {.limits = given ? *given : rmr_limits_default(),
               .sheet = *sheet,
               .clip_viewport = clip};
  size_t w, h;
  rmr_status s = dimensions(sheet->width, sheet->height, &c.limits, &w, &h);

  if (s != RMR_OK) return rmr_linux_error(e, s, "bitmap limit");

  c.surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, (int)w, (int)h);
  cairo_status_t created = cairo_surface_status(c.surface);

  if (created != CAIRO_STATUS_SUCCESS) {
    cairo_surface_destroy(c.surface);
    return rmr_linux_error(e,
                           created == CAIRO_STATUS_NO_MEMORY
                               ? RMR_ERR_OUT_OF_MEMORY
                               : RMR_ERR_BACKEND,
                           "bitmap allocation failed");
  }

  c.cr = cairo_create(c.surface);
  color(c.cr, bg);
  cairo_paint(c.cr);
  setup(&c);
  rmr_backend b = backend(&c);
  s = rmr_plan_execute(plan, &b, cancel, ctx, e);

  if (c.has_text) rmr_linux_font_lock();

  cairo_destroy(c.cr);

  if (c.has_text) rmr_linux_font_unlock();

  cairo_surface_flush(c.surface);

  if (s == RMR_OK) {
    uint8_t* pixels = malloc(w * h * 4);

    if (!pixels)
      s = RMR_ERR_OUT_OF_MEMORY;
    else {
      const uint8_t* src = cairo_image_surface_get_data(c.surface);
      size_t stride = (size_t)cairo_image_surface_get_stride(c.surface);

      for (size_t y = 0; y < h; y++)

        for (size_t x = 0; x < w; x++) {
          uint32_t v;
          memcpy(&v, src + y * stride + x * 4, 4);
          uint8_t* p = pixels + (y * w + x) * 4;
          p[0] = (uint8_t)(v >> 16);
          p[1] = (uint8_t)(v >> 8);
          p[2] = (uint8_t)v;
          p[3] = (uint8_t)(v >> 24);
        }

      *out = (rmr_bitmap){pixels, w, h, w * 4};
    }
  }

  cairo_surface_destroy(c.surface);
  return s == RMR_OK ? s
                     : rmr_linux_error(e, s, "Linux bitmap rendering failed");
}

/* Renders a plan to a bitmap on a sheet, with the sheet's background and
 * margins. */
rmr_status rmr_linux_bitmap_on_sheet(const rmr_plan* plan,
                                     const rmr_sheet* sheet, rmr_color bg,
                                     const rmr_limits* given,
                                     rmr_cancel_fn cancel, void* ctx,
                                     rmr_bitmap* out, rmr_error* e) {
  return bitmap_on_sheet(plan, sheet, false, bg, given, cancel, ctx, out, e);
}

/* Renders a plan to a bitmap at the given scale. */
rmr_status rmr_linux_bitmap(const rmr_plan* plan, double scale, rmr_color bg,
                            const rmr_limits* limits, rmr_cancel_fn cancel,
                            void* ctx, rmr_bitmap* out, rmr_error* e) {
  if (!plan || !isfinite(scale) || scale <= 0)
    return rmr_linux_error(e, RMR_ERR_INVALID_ARGUMENT, "invalid bitmap scale");

  rmr_rect v = rmr_plan_viewport(plan);
  rmr_sheet sh = {.width = ceil(v.width * scale),
                  .height = ceil(v.height * scale),
                  .transform = {scale, 0, 0, -scale, -v.x * scale,
                                ceil(v.height * scale) + v.y * scale}};
  return bitmap_on_sheet(plan, &sh, true, bg, limits, cancel, ctx, out, e);
}

/* Creates the parts of a PDF that the given builder will assemble. */
rmr_status rmr_linux_parts_create(rmr_pdf_builder* builder,
                                  rmr_linux_page_fn done, void* context,
                                  rmr_progress* progress,
                                  rmr_linux_parts** out) {
  rmr_linux_parts* p = calloc(1, sizeof *p);

  if (!p) return RMR_ERR_OUT_OF_MEMORY;

  size_t workers = rmr_pdf_pipeline_workers();
  *p = (rmr_linux_parts){.builder = builder,
                         .pipeline = rmr_pdf_pipeline_create(workers),
                         .window = 2 * workers + 2,
                         .done = done,
                         .context = context,
                         .progress = progress};

  if (!p->pipeline) {
    free(p);
    return RMR_ERR_OUT_OF_MEMORY;
  }

  *out = p;
  return RMR_OK;
}

/* Frees the parts, their pipeline and their form list; a null pointer is a
 * no-op. */
void rmr_linux_parts_free(rmr_linux_parts* p) {
  if (!p) return;

  rmr_pdf_pipeline_free(p->pipeline);
  free(p->forms);
  free(p);
}

/* Draws a plan as one page of the parts. */
rmr_status rmr_linux_parts_draw(rmr_linux_parts* parts, size_t page,
                                const rmr_plan* plan, const rmr_sheet* sheet,
                                const rmr_limits* limits, rmr_pdf_grain grain,
                                rmr_cancel_fn cancel, void* context,
                                rmr_error* e) {
  drawing c = {.limits = *limits,
               .sheet = *sheet,
               .parts = parts,
               .tag = page,
               .grain = grain};
  segment_start(&c);
  rmr_backend b = backend(&c);
  rmr_status s = rmr_plan_execute(plan, &b, cancel, context, e);

  if (c.cr) {
    rmr_status finish = segment_end(&c);

    if (s == RMR_OK && finish != RMR_OK)
      s = rmr_linux_error(e, finish,
                          finish == RMR_ERR_LIMIT ? RMR_LINUX_BYTE_LIMIT
                          : finish == RMR_ERR_OUT_OF_MEMORY
                              ? RMR_LINUX_ALLOCATION
                              : "PDF drawing failed");
  }

  /* rmr_plan_execute cannot tell the drawing's own byte limit apart. */
  if (s == RMR_ERR_LIMIT && c.over) rmr_linux_error(e, s, RMR_LINUX_BYTE_LIMIT);

  return s;
}

/* Closes a page of the parts, adding extra content. */
rmr_status rmr_linux_parts_close(rmr_linux_parts* parts, size_t page,
                                 rmr_buffer extra) {
  rmr_pdf_batch* b = calloc(1, sizeof *b);

  if (!b) {
    free(extra.bytes);
    return RMR_ERR_OUT_OF_MEMORY;
  }

  *b = (rmr_pdf_batch){.tag = page, .last = true, .extra = extra};
  rmr_pdf_pipeline_submit(parts->pipeline, b);
  return RMR_OK;
}

/* Collects the finished pages of the parts into the builder. */
rmr_status rmr_linux_parts_collect(rmr_linux_parts* p, bool all, rmr_error* e) {
  for (;;) {
    size_t pending = rmr_pdf_pipeline_pending(p->pipeline);

    if (!pending) return RMR_OK;

    rmr_pdf_batch* b =
        rmr_pdf_pipeline_next(p->pipeline, all || pending > p->window);

    if (!b) return RMR_OK;

    rmr_status s = b->status;
    rmr_error builder = {0};

    if (s != RMR_OK)
      /* A segment Cairo finished on a worker: its sink's failure. */
      rmr_linux_error(e, s,
                      s == RMR_ERR_LIMIT           ? RMR_LINUX_BYTE_LIMIT
                      : s == RMR_ERR_OUT_OF_MEMORY ? RMR_LINUX_ALLOCATION
                                                   : "PDF drawing failed");
    else if (b->last) {
      s = p->done(p->context, b->tag, p->forms, p->count, b->extra, e);
      b->extra = (rmr_buffer){0};
      p->count = 0;

      if (s == RMR_OK) rmr_progress_advance_to(p->progress, b->tag + 1);

    } else {
      if (p->count == p->capacity) {
        size_t capacity = p->capacity ? p->capacity * 2 : 8;
        void* grown = realloc(p->forms, capacity * sizeof *p->forms);

        if (grown) {
          p->forms = grown;
          p->capacity = capacity;
        }
      }

      if (p->count == p->capacity)
        s = rmr_linux_error(e, RMR_ERR_OUT_OF_MEMORY, RMR_LINUX_ALLOCATION);
      else {
        s = rmr_pdf_builder_form(p->builder, b->chunk.bytes, b->chunk.size,
                                 &p->forms[p->count++], &builder);

        if (s != RMR_OK) rmr_linux_builder_error(e, s, &builder);
      }
    }

    rmr_pdf_batch_free(b);

    if (s != RMR_OK) return s;
  }
}

/* The output of a PDF with sheets: the builder and the sheet being drawn. */
typedef struct {
  rmr_pdf_builder* builder; /* The builder that assembles the PDF. */
  const rmr_sheet* sheets;  /* The sheets of the pages. */
} sheets_output;

/* rmr_linux_page_fn for rmr_linux_render_pdf: a page of its sheet's size
 * drawing the parts, as PDFium sized it (single precision). */
static rmr_status sheet_page(void* context, size_t page, const uint32_t* forms,
                             size_t count, rmr_buffer extra, rmr_error* e) {
  sheets_output* o = context;
  free(extra.bytes);
  rmr_error builder = {0};
  rmr_status s = rmr_pdf_builder_page(o->builder, page, nullptr, 0,
                                      (double)(float)o->sheets[page].width,
                                      (double)(float)o->sheets[page].height,
                                      forms, count, nullptr, 0, &builder);
  return s == RMR_OK ? s : rmr_linux_builder_error(e, s, &builder);
}

/* Renders plans to a PDF on sheets. */
rmr_status rmr_linux_render_pdf(const rmr_plan* const* plans,
                                const rmr_sheet* sheets, size_t count,
                                const rmr_limits* limits, rmr_pdf_grain grain,
                                rmr_cancel_fn cancel, void* ctx,
                                rmr_buffer* out, rmr_error* e) {
  if (!plans || !sheets || !count || !out)
    return rmr_linux_error(e, RMR_ERR_INVALID_ARGUMENT, "invalid PDF pages");
  if (count > limits->maximum_draws || count > INT_MAX)
    return rmr_linux_error(e, RMR_ERR_LIMIT, "PDF page count limit");

  for (size_t i = 0; i < count; i++)

    if (!plans[i] || !sheet_valid(&sheets[i]))
      return rmr_linux_error(e, RMR_ERR_INVALID_ARGUMENT, "invalid PDF sheet");

  /* Each page's Cairo segments become forms of the page, as PDFium formed
   * them, written straight into the output as they are finished. */
  rmr_pdf_builder* builder = nullptr;
  rmr_linux_parts* parts = nullptr;
  sheets_output output = {.sheets = sheets};
  rmr_error why = {0}; /* the failure, once its cause is known */
  rmr_status s = rmr_pdf_builder_create(limits, nullptr, nullptr, &builder);

  if (s != RMR_OK) /* Only the file's header is written yet. */
    rmr_linux_error(
        &why, s,
        s == RMR_ERR_LIMIT ? RMR_LINUX_BYTE_LIMIT : RMR_LINUX_ALLOCATION);
  else {
    output.builder = builder;

    if (!rmr_pdf_builder_pages(builder, count)) s = RMR_ERR_LIMIT;
  }

  if (s == RMR_OK) {
    s = rmr_linux_parts_create(builder, sheet_page, &output, nullptr, &parts);

    if (s != RMR_OK) rmr_linux_error(&why, s, RMR_LINUX_ALLOCATION);
  }

  bool drawn = false; /* set once the failure is a page's */

  for (size_t i = 0; i < count && s == RMR_OK; i++) {
    if (cancel && cancel(ctx)) {
      s = rmr_linux_error(&why, RMR_ERR_CANCELLED, "PDF composition cancelled");
      break;
    }

    s = rmr_linux_parts_draw(parts, i, plans[i], &sheets[i], limits, grain,
                             cancel, ctx, &why);
    drawn = s != RMR_OK;

    if (s == RMR_OK) {
      s = rmr_linux_parts_close(parts, i, (rmr_buffer){0});

      if (s != RMR_OK) rmr_linux_error(&why, s, RMR_LINUX_ALLOCATION);

      drawn = s != RMR_OK;
    }

    if (s == RMR_OK) s = rmr_linux_parts_collect(parts, false, &why);
  }

  if (s == RMR_OK) s = rmr_linux_parts_collect(parts, true, &why);

  /* Pages before the failing one may still be queued: a failure in them is
   * earlier in the file and is the one reported, whichever thread got there
   * first. A cancellation stops at once. */
  if (drawn && s != RMR_ERR_CANCELLED) {
    rmr_error earlier = {0};
    rmr_status first = rmr_linux_parts_collect(parts, true, &earlier);

    if (first != RMR_OK) {
      s = first;
      why = earlier;
    }
  }

  rmr_linux_parts_free(parts);

  if (s == RMR_OK) {
    rmr_error builder_error = {0};
    s = rmr_pdf_builder_finish(builder, nullptr, 0, out, &builder_error);

    if (s != RMR_OK) rmr_linux_builder_error(&why, s, &builder_error);
  }

  rmr_pdf_builder_free(builder);

  if (s == RMR_OK) return s;

  return rmr_linux_error(
      e, s, why.message[0] ? why.message : "Linux PDF rendering failed");
}

/* Serializes count plans/sheets into a single PDF, holding the
 * process-wide PDFium lock for the call. */
rmr_status rmr_linux_pdf_sheets_with_options(
    const rmr_plan* const* plans, const rmr_sheet* sheets, size_t count,
    const rmr_limits* given, const rmr_pdf_options* given_options,
    rmr_cancel_fn cancel, void* ctx, rmr_buffer* out, rmr_error* e) {
  rmr_limits limits = given ? *given : rmr_limits_default();
  rmr_pdf_options options;

  if (!rmr_pdf_options_read(given_options, &options))
    return rmr_linux_error(e, RMR_ERR_INVALID_ARGUMENT, "invalid PDF options");

  rmr_pdfium_lock();
  rmr_status s = rmr_linux_render_pdf(plans, sheets, count, &limits,
                                      options.grain, cancel, ctx, out, e);
  rmr_pdfium_unlock();
  return s;
}

/* Renders plans to a PDF on sheets, with default options. */
rmr_status rmr_linux_pdf_sheets(const rmr_plan* const* plans,
                                const rmr_sheet* sheets, size_t count,
                                const rmr_limits* limits, rmr_cancel_fn cancel,
                                void* ctx, rmr_buffer* out, rmr_error* e) {
  return rmr_linux_pdf_sheets_with_options(plans, sheets, count, limits,
                                           nullptr, cancel, ctx, out, e);
}

/* Renders plans to a PDF with options. */
rmr_status rmr_linux_pdf_with_options(const rmr_plan* const* plans,
                                      size_t count, double scale,
                                      const rmr_limits* given,
                                      const rmr_pdf_options* options,
                                      rmr_cancel_fn cancel, void* ctx,
                                      rmr_buffer* out, rmr_error* e) {
  if (!plans || !out || !count || !isfinite(scale) || scale <= 0)
    return rmr_linux_error(e, RMR_ERR_INVALID_ARGUMENT, "invalid PDF input");

  rmr_limits limits = given ? *given : rmr_limits_default();

  if (count > limits.maximum_draws ||
      count > limits.maximum_plan_bytes / sizeof(rmr_sheet))
    return rmr_linux_error(e, RMR_ERR_LIMIT, "PDF sheets limit");

  rmr_sheet* sheets = calloc(count, sizeof *sheets);

  if (!sheets)
    return rmr_linux_error(e, RMR_ERR_OUT_OF_MEMORY, "allocation failed");

  for (size_t i = 0; i < count; i++) {
    rmr_rect v = rmr_plan_viewport(plans[i]);
    sheets[i] = (rmr_sheet){.width = v.width * scale,
                            .height = v.height * scale,
                            .transform = {scale, 0, 0, -scale, -v.x * scale,
                                          (v.height + v.y) * scale}};
  }

  rmr_status s = rmr_linux_pdf_sheets_with_options(
      plans, sheets, count, &limits, options, cancel, ctx, out, e);
  free(sheets);
  return s;
}

/* Renders plans to a PDF, one page per plan. */
rmr_status rmr_linux_pdf(const rmr_plan* const* plans, size_t count,
                         double scale, const rmr_limits* limits,
                         rmr_cancel_fn cancel, void* ctx, rmr_buffer* out,
                         rmr_error* e) {
  return rmr_linux_pdf_with_options(plans, count, scale, limits, nullptr,
                                    cancel, ctx, out, e);
}

/* Copyright 2026 ALTESSA SOLUTIONS INC.
 * Use of this source code is governed by an MIT-style license that can be
 * found in the LICENSE file. */

#include <glib.h>
#include <limits.h>

#include "../../src/rmr_pdf_edit.h"
#include "rmr_linux_internal.h"

/* PDFium is process-global and not thread safe. All entry points are
 * serialized. Never destroy the engine while another library may retain a
 * PDFium handle. */
static GRecMutex mutex;
/* Whether PDFium has been initialized. */
static gsize initialized;

/* Locks the mutex that serializes PDFium calls. */
void rmr_pdfium_lock(void) {
  if (g_once_init_enter(&initialized)) {
    g_rec_mutex_init(&mutex);
    FPDF_InitLibrary();
    g_once_init_leave(&initialized, 1);
  }

  g_rec_mutex_lock(&mutex);
}

/* Unlocks the mutex that serializes PDFium calls. */
void rmr_pdfium_unlock(void) { g_rec_mutex_unlock(&mutex); }

/* Records a Linux backend error and returns its status. */
rmr_status rmr_linux_error(rmr_error* e, rmr_status s, const char* message) {
  if (e) {
    *e = (rmr_error){.code = s};
    snprintf(e->message, sizeof e->message, "%s", message);
  }

  return s;
}

/* Records a builder error and returns its status. */
rmr_status rmr_linux_builder_error(rmr_error* e, rmr_status s,
                                   const rmr_error* builder) {
  return rmr_linux_error(
      e, s, builder->message[0] ? builder->message : "PDF assembly failed");
}

/* Appends bytes that Cairo wrote to a sink. */
cairo_status_t rmr_linux_write(void* ctx, const unsigned char* data,
                               unsigned int size) {
  rmr_sink* s = ctx;

  if (s->status != RMR_OK) return CAIRO_STATUS_WRITE_ERROR;

  if ((size_t)size > s->maximum - s->data.size) {
    s->status = RMR_ERR_LIMIT;
    return CAIRO_STATUS_WRITE_ERROR;
  }

  if (!size) return CAIRO_STATUS_SUCCESS;

  size_t needed = s->data.size + size;

  if (needed > s->capacity) {
    /* Cairo writes in small pieces; grow geometrically, never past the limit.
     */
    size_t grown = s->capacity < 4096 ? 4096 : s->capacity;

    while (grown < needed)
      grown = grown > s->maximum / 2 ? s->maximum : grown * 2;

    if (grown > s->maximum) grown = s->maximum;

    uint8_t* p = realloc(s->data.bytes, grown);

    if (!p) {
      s->status = RMR_ERR_OUT_OF_MEMORY;
      return CAIRO_STATUS_NO_MEMORY;
    }

    s->data.bytes = p;
    s->capacity = grown;
  }

  memcpy(s->data.bytes + s->data.size, data, size);
  s->data.size = needed;
  return CAIRO_STATUS_SUCCESS;
}

/* A PDFium file writer that collects its bytes in a buffer. */
typedef struct {
  FPDF_FILEWRITE base; /* The PDFium writer callbacks; must be first. */
  rmr_sink sink;       /* The sink the saved bytes go to. */
} writer;

/* PDFium write callback: forwards to rmr_linux_write(), rejecting sizes
 * larger than UINT_MAX. */
static int write_block(FPDF_FILEWRITE* base, const void* data,
                       unsigned long size) {
  writer* w = (writer*)base;

  if (size > UINT_MAX) {
    w->sink.status = RMR_ERR_LIMIT;
    return 0;
  }

  return rmr_linux_write(&w->sink, data, (unsigned int)size) ==
         CAIRO_STATUS_SUCCESS;
}

/* Saves a PDFium document into a buffer. */
rmr_status rmr_pdfium_save(FPDF_DOCUMENT doc, const rmr_limits* limits,
                           rmr_buffer* out) {
  writer w = {.base = {1, write_block},
              .sink = {.maximum = limits->maximum_pdf_bytes}};
  bool ok = FPDF_SaveAsCopy(doc, &w.base, FPDF_NO_INCREMENTAL) != 0;

  if (!ok || w.sink.status != RMR_OK) {
    free(w.sink.data.bytes);
    return w.sink.status ? w.sink.status : RMR_ERR_BACKEND;
  }

  *out = w.sink.data;
  return RMR_OK;
}

/* Maps the rotated visible box to the top-down unit square. */
rmr_transform rmr_pdfium_normalize(rmr_rect m, int rotation) {
  rmr_transform t;

  switch (rotation) {
    case 90:
      t = (rmr_transform){0, 1 / m.width,     1 / m.height,
                          0, -m.y / m.height, -m.x / m.width};
      break;
    case 180:
      t = (rmr_transform){-1 / m.width,   0, 0, 1 / m.height, 1 + m.x / m.width,
                          -m.y / m.height};
      break;
    case 270:
      t = (rmr_transform){0, -1 / m.width,       -1 / m.height,
                          0, 1 + m.y / m.height, 1 + m.x / m.width};
      break;
    default:
      t = (rmr_transform){
          1 / m.width, 0, 0, -1 / m.height, -m.x / m.width, 1 + m.y / m.height};
      break;
  }

  return t;
}

/* Fills box with the page bounding box; an empty box is first repaired by
 * resetting the crop box to media. False when PDFium has no bounding box. */
bool rmr_pdfium_visible_box(FPDF_PAGE page, rmr_rect media, FS_RECTF* box) {
  if (!FPDF_GetPageBoundingBox(page, box)) return false;
  if (box->right > box->left && box->top > box->bottom) return true;

  FPDFPage_SetCropBox(page, (float)media.x, (float)media.y,
                      (float)(media.x + media.width),
                      (float)(media.y + media.height));
  return FPDF_GetPageBoundingBox(page, box) && box->right > box->left &&
         box->top > box->bottom;
}

/* Imports a page of a source document as a form object of the destination. */
rmr_status rmr_pdfium_form(FPDF_DOCUMENT dest, FPDF_PAGE page,
                           FPDF_DOCUMENT source, size_t index, rmr_rect media,
                           rmr_transform t) {
  if (index > INT_MAX) return RMR_ERR_LIMIT;

  FPDF_PAGE original = FPDF_LoadPage(source, (int)index);

  if (!original) return RMR_ERR_BACKEND;

  FS_RECTF bounds;
  bool valid = rmr_pdfium_visible_box(original, media, &bounds);

  if (valid) t = rmr_pdfium_raw_transform(original, t);

  FPDF_ClosePage(original);

  if (!valid) return RMR_ERR_BACKEND;

  FPDF_XOBJECT x = FPDF_NewXObjectFromPage(dest, source, (int)index);

  if (!x) return RMR_ERR_BACKEND;

  FPDF_PAGEOBJECT object = FPDF_NewFormObjectFromXObject(x);
  FPDF_CloseXObject(x);

  if (!object) return RMR_ERR_BACKEND;

  FPDFPageObj_Transform(object, t.a, t.b, t.c, t.d, t.tx, t.ty);
  FPDFPage_InsertObject(page, object);
  return RMR_OK;
}

/* Returns the transform of a page in raw PDF space. */
rmr_transform rmr_pdfium_raw_transform(FPDF_PAGE page, rmr_transform t) {
  FS_RECTF b = {0};
  FPDF_GetPageBoundingBox(page, &b);
  rmr_transform inverse;

  switch (FPDFPage_GetRotation(page)) {
    case 1:
      inverse = (rmr_transform){0, 1, -1, 0, b.right, b.bottom};
      break;
    case 2:
      inverse = (rmr_transform){-1, 0, 0, -1, b.right, b.top};
      break;
    case 3:
      inverse = (rmr_transform){0, -1, 1, 0, b.left, b.top};
      break;
    default:
      inverse = (rmr_transform){1, 0, 0, 1, b.left, b.bottom};
      break;
  }

  return rmr_transform_concat(inverse, t);
}

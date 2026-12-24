/* Copyright 2026 ALTESSA SOLUTIONS INC.
 * Use of this source code is governed by an MIT-style license that can be
 * found in the LICENSE file. */

/* What backends/common/rmr_page_text_common.c and rmr_document_common.c need
 * from the Apple backend: the names they build their entry points under, the
 * error helper they report through and the backend's unit raster. */

#ifndef RMR_TEXT_PLATFORM_H
#define RMR_TEXT_PLATFORM_H
#include "rmr_typography_internal.h"

/* The backend's public name for a shared entry point. */
#define RMR_TEXT_NATIVE(name) rmr_apple_##name
/* The helper that records a text error and returns its status. */
#define RMR_TEXT_FAIL rmr_apple_text_error
/* The grain span rasterizer used when the caller gives none; Cairo has none. */
#define RMR_TEXT_UNIT_RASTER rmr_apple_unit_raster
/* The public header declaring the backend's document export. */
#define RMR_TEXT_DOCUMENT_HEADER <rmrender/apple_document.h>

#endif

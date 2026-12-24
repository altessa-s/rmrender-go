/* Copyright 2026 ALTESSA SOLUTIONS INC.
 * Use of this source code is governed by an MIT-style license that can be
 * found in the LICENSE file. */

/* What backends/common/rmr_page_text_common.c and rmr_document_common.c need
 * from the Cairo backend: the names they build their entry points under and
 * the error helper they report through. It has no unit raster of its own. */

#ifndef RMR_TEXT_PLATFORM_H
#define RMR_TEXT_PLATFORM_H
#include "rmr_typography_internal.h"

/* The backend's public name for a shared entry point. */
#define RMR_TEXT_NATIVE(name) rmr_linux_##name
/* The helper that records a text error and returns its status. */
#define RMR_TEXT_FAIL rmr_linux_error
/* The public header declaring the backend's document export. */
#define RMR_TEXT_DOCUMENT_HEADER <rmrender/linux_document.h>

#endif

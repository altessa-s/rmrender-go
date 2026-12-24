/* Copyright 2026 ALTESSA SOLUTIONS INC.
 * Use of this source code is governed by an MIT-style license that can be
 * found in the LICENSE file. */

#ifndef RMR_UTF8_H
#define RMR_UTF8_H
#include <stddef.h>
#include <stdint.h>

/* Decode one scalar starting at *at < length, rejecting noncanonical UTF-8. */
static inline bool rmr_utf8_scalar(const char* text, size_t length, size_t* at,
                                   uint32_t* scalar) {
  unsigned c = (unsigned char)text[(*at)++];

  if (c < 128) {
    *scalar = c;
    return true;
  }

  unsigned count = c >= 0xc2 && c <= 0xdf   ? 1
                   : c >= 0xe0 && c <= 0xef ? 2
                   : c >= 0xf0 && c <= 0xf4 ? 3
                                            : 0;

  if (!count || count > length - *at) return false;

  unsigned value = c & (0x7fu >> count);

  for (unsigned j = 0; j < count; j++) {
    unsigned b = (unsigned char)text[(*at)++];

    if ((b & 0xc0) != 0x80) return false;

    value = (value << 6) | (b & 63);
  }

  if ((count == 1 && value < 128) || (count == 2 && value < 2048) ||
      (count == 3 && value < 65536) || value > 0x10ffff ||
      (value >= 0xd800 && value <= 0xdfff))
    return false;

  *scalar = value;
  return true;
}

#endif

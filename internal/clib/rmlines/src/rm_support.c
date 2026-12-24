/* Copyright 2026 ALTESSA SOLUTIONS INC.
 * Use of this source code is governed by an MIT-style license that can be
 * found in the LICENSE file. */

/* The arena, the two buffers, the UTF-8 repair, the identifier map and the
 * grouping — everything the format's own code is built on and nothing of the
 * format itself. */

#include "rm_support.h"

#include <stdlib.h>

/* ------------------------------------------------------------------ */
/* Arena                                                               */
/* ------------------------------------------------------------------ */

/* One block of memory in an arena's chain. */
typedef struct rm_arena_chunk {
  /* The next, older chunk. */
  struct rm_arena_chunk* next;
  /* Bytes handed out from `data`. */
  size_t used;
  /* Bytes `data` holds. */
  size_t capacity;
  /* The storage the allocations come from. */
  alignas(max_align_t) unsigned char data[];
} rm_arena_chunk;

/* The arena: a chain of chunks, newest first. */
struct rm_arena {
  /* The chunk allocations are being taken from. */
  rm_arena_chunk* head;
};

/* Big enough that an ordinary page is one or two chunks, small enough that a
 * page with nothing on it does not cost a megabyte. */
constexpr size_t RM_ARENA_CHUNK = 64u * 1024u;

/* Create an empty arena with no chunk allocated yet. */
rm_arena* rm_arena_create(void) {
  rm_arena* arena = calloc(1, sizeof *arena);
  return arena;
}

/* Free every chunk of the arena and the arena itself. */
void rm_arena_destroy(rm_arena* arena) {
  if (arena == nullptr) return;

  rm_arena_chunk* chunk = arena->head;

  while (chunk != nullptr) {
    rm_arena_chunk* next = chunk->next;
    free(chunk);
    chunk = next;
  }

  free(arena);
}

/* False when rounding up would carry past what a `size_t` holds: the mask
 * below would then answer a number *smaller* than the request, and the caller
 * would hand out less memory than it was asked for without noticing. */
static bool rm_align_up(size_t value, size_t* out) {
  constexpr size_t align = alignof(max_align_t);

  if (value > SIZE_MAX - (align - 1u)) return false;

  *out = (value + (align - 1u)) & ~(align - 1u);
  return true;
}

#ifdef RMLINES_TESTING
static _Thread_local size_t rm_test_arena_remaining = SIZE_MAX;
static _Thread_local bool rm_test_arena_failed;

/* Test hook: make the allocation after `count` more successes fail. */
void rm_test_arena_fail_after(size_t count) {
  rm_test_arena_remaining = count;
  rm_test_arena_failed = false;
}

/* Test hook: whether a counted failure has fired. */
bool rm_test_arena_did_fail(void) { return rm_test_arena_failed; }
#endif

void* rm_arena_alloc(rm_arena* arena, size_t size) {
#ifdef RMLINES_TESTING
  if (rm_test_arena_remaining != SIZE_MAX) {
    if (rm_test_arena_remaining == 0) {
      rm_test_arena_remaining = SIZE_MAX;
      rm_test_arena_failed = true;
      return nullptr;
    }

    rm_test_arena_remaining -= 1;
  }
#endif
  if (arena == nullptr) return nullptr;
  if (size == 0) size = 1;
  if (!rm_align_up(size, &size)) return nullptr;

  rm_arena_chunk* head = arena->head;

  if (head != nullptr && head->capacity - head->used >= size) {
    void* result = head->data + head->used;
    head->used += size;
    return result;
  }

  if (head != nullptr && size > RM_ARENA_CHUNK) {
    if (size > SIZE_MAX - sizeof(rm_arena_chunk)) return nullptr;

    rm_arena_chunk* chunk = malloc(sizeof(rm_arena_chunk) + size);

    if (chunk == nullptr) return nullptr;

    chunk->next = head->next;
    chunk->used = size;
    chunk->capacity = size;
    head->next = chunk;
    return chunk->data;
  }

  size_t capacity = size > RM_ARENA_CHUNK ? size : RM_ARENA_CHUNK;

  if (capacity > SIZE_MAX - sizeof(rm_arena_chunk)) return nullptr;

  rm_arena_chunk* chunk = malloc(sizeof(rm_arena_chunk) + capacity);

  if (chunk == nullptr) return nullptr;

  chunk->next = arena->head;
  chunk->used = 0;
  chunk->capacity = capacity;
  arena->head = chunk;
  head = chunk;
  void* result = head->data + head->used;
  head->used += size;
  return result;
}

/* Allocate zeroed memory for `count` items of `size` bytes, or null on overflow
 * or allocation failure. */
void* rm_arena_calloc(rm_arena* arena, size_t count, size_t size) {
  if (count != 0 && size > SIZE_MAX / count) return nullptr;

  size_t total = count * size;
  void* result = rm_arena_alloc(arena, total);

  if (result != nullptr) memset(result, 0, total == 0 ? 1 : total);

  return result;
}

/* Copy `length` bytes into the arena and add a NUL terminator. */
char* rm_arena_strndup(rm_arena* arena, const char* bytes, size_t length) {
  if (length > SIZE_MAX - 1u || (length != 0 && bytes == nullptr))
    return nullptr;

  char* copy = rm_arena_alloc(arena, length + 1u);

  if (copy == nullptr) return nullptr;
  if (length != 0) memcpy(copy, bytes, length);

  copy[length] = '\0';
  return copy;
}

/* ------------------------------------------------------------------ */
/* Growable arrays                                                     */
/* ------------------------------------------------------------------ */

/* Ready an empty vector of elements `elem_size` bytes wide. */
void rm_vec_init(rm_vec* vec, size_t elem_size) {
  *vec = (rm_vec){.elem = elem_size};
}

/* Free the storage and leave the vector empty. */
void rm_vec_free(rm_vec* vec) {
  free(vec->data);
  vec->data = nullptr;
  vec->count = 0;
  vec->capacity = 0;
}

/* Grow the storage to `capacity` elements; a smaller capacity changes nothing.
 */
bool rm_vec_reserve(rm_vec* vec, size_t capacity) {
  if (vec == nullptr || vec->elem == 0) return false;
  if (capacity <= vec->capacity) return true;
  if (capacity > SIZE_MAX / vec->elem) return false;

  void* grown = realloc(vec->data, capacity * vec->elem);

  if (grown == nullptr) return false;

  vec->data = grown;
  vec->capacity = capacity;
  return true;
}

/* Copy one element onto the end, growing the storage when it is full. */
bool rm_vec_push(rm_vec* vec, const void* element) {
  if (vec == nullptr || vec->elem == 0 || element == nullptr) return false;

  if (vec->count == vec->capacity) {
    if (vec->capacity > SIZE_MAX / 2u) return false;

    size_t next = vec->capacity == 0 ? 8u : vec->capacity * 2u;

    if (!rm_vec_reserve(vec, next)) return false;
  }

  memcpy(rm_vec_at(vec, vec->count), element, vec->elem);
  vec->count += 1;
  return true;
}

/* Ready an empty buffer. */
void rm_buf_init(rm_buf* buf) { *buf = (rm_buf){0}; }

void rm_buf_free(rm_buf* buf) {
  free(buf->bytes);
  *buf = (rm_buf){0};
}

/* Keep the first error. A later append cannot make a truncated block writable
 * again. */
void rmi_buf_fail(rm_buf* buf, rm_buf_err error) {
  if (buf == nullptr || error == RM_BUF_OK) return;
  if (buf->error == RM_BUF_OK) buf->error = error;
}

/* Carry the failure of `src` over to `dst`, if there is one. */
void rmi_buf_propagate(rm_buf* dst, const rm_buf* src) {
  if (src == nullptr || src->error == RM_BUF_OK) return;

  rmi_buf_fail(dst, src->error);
}

/* Map the buffer's failure to the status a caller reports. */
rm_status rmi_buf_status(const rm_buf* buf) {
  if (buf == nullptr || buf->error == RM_BUF_OK) return RM_OK;

  return buf->error == RM_BUF_ERR_TOO_LONG ? RM_ERR_TOO_MANY_TO_NUMBER
                                           : RM_ERR_OUT_OF_MEMORY;
}

/* Make room for `extra` more bytes, growing the capacity by doubling. False,
 * and the buffer marked failed, when the growth cannot be satisfied. */
static bool rm_buf_grow(rm_buf* buf, size_t extra) {
  if (buf->error != RM_BUF_OK) return false;
  if (buf->capacity - buf->count >= extra) return true;

  if (extra > SIZE_MAX - buf->count) {
    rmi_buf_fail(buf, RM_BUF_ERR_TOO_LONG);
    return false;
  }

  size_t needed = buf->count + extra;
  size_t capacity = buf->capacity == 0 ? 256u : buf->capacity;

  while (capacity < needed) {
    if (capacity > SIZE_MAX / 2u) {
      rmi_buf_fail(buf, RM_BUF_ERR_TOO_LONG);
      return false;
    }

    capacity *= 2u;
  }

  uint8_t* grown = realloc(buf->bytes, capacity);

  if (grown == nullptr) {
    rmi_buf_fail(buf, RM_BUF_ERR_OOM);
    return false;
  }

  buf->bytes = grown;
  buf->capacity = capacity;
  return true;
}

/* Copy `length` bytes onto the end of the buffer. */
void rm_buf_append(rm_buf* buf, const void* bytes, size_t length) {
  if (length == 0) return;

  if (bytes == nullptr) {
    rmi_buf_fail(buf, RM_BUF_ERR_OOM);
    return;
  }

  if (!rm_buf_grow(buf, length)) return;

  memcpy(buf->bytes + buf->count, bytes, length);
  buf->count += length;
}

/* Append one byte. */
void rm_buf_append_byte(rm_buf* buf, uint8_t byte) {
  if (!rm_buf_grow(buf, 1)) return;

  buf->bytes[buf->count++] = byte;
}

/* Cut the buffer back to `count` bytes; a larger count changes nothing. */
void rm_buf_shrink(rm_buf* buf, size_t count) {
  if (buf == nullptr || buf->error != RM_BUF_OK) return;
  if (count <= buf->count) buf->count = count;
}

/* Overwrite four bytes at `offset` with a little-endian integer; the bytes must
 * already be in the buffer. */
void rm_write_u32_at(rm_buf* buf, size_t offset, uint32_t value) {
  if (buf == nullptr || buf->error != RM_BUF_OK) return;

  if (offset > buf->count || buf->count - offset < 4u) {
    rmi_buf_fail(buf, RM_BUF_ERR_OOM);
    return;
  }

  for (unsigned shift = 0; shift < 32u; shift += 8u) {
    buf->bytes[offset + (shift >> 3)] = (uint8_t)((value >> shift) & 0xFFu);
  }
}

/* Hand the bytes to the caller and reset the buffer; null and a zero size when
 * it had failed. */
uint8_t* rm_buf_take(rm_buf* buf, size_t* out_size) {
  if (buf->error != RM_BUF_OK) {
    rm_buf_free(buf);

    if (out_size != nullptr) *out_size = 0;

    return nullptr;
  }

  /* An empty buffer still hands back a pointer: a caller that frees what it
   * was given must not have to know whether it got anything. */
  if (buf->bytes == nullptr) {
    buf->bytes = malloc(1);

    if (buf->bytes == nullptr) {
      if (out_size != nullptr) *out_size = 0;

      return nullptr;
    }
  }

  uint8_t* bytes = buf->bytes;

  if (out_size != nullptr) *out_size = buf->count;

  *buf = (rm_buf){0};
  return bytes;
}

/* ------------------------------------------------------------------ */
/* UTF-8                                                               */
/* ------------------------------------------------------------------ */

/* How long a sequence the lead byte promises, or 0 when it is not a lead.
 *
 * The ranges are Unicode\u2019s own table and not the bit patterns that look
 * like it: 0xC0 and 0xC1 lead only overlong forms of ASCII, and 0xF5 upwards
 * only scalars past U+10FFFF. Read as leads they would make an ill-formed
 * pair decode as one replacement where a conformant decoder gives two \u2014
 * and the file numbers characters by scalar, so one replacement too few
 * shifts every anchor behind it. */
static int rm_utf8_lead_length(uint8_t byte) {
  if (byte < 0x80u) return 1;
  if (byte >= 0xC2u && byte <= 0xDFu) return 2;
  if (byte >= 0xE0u && byte <= 0xEFu) return 3;
  if (byte >= 0xF0u && byte <= 0xF4u) return 4;

  return 0;
}

/* The range a continuation byte may take, which narrows for the first one
 * after certain leads — that is what rules out the overlong forms and the
 * surrogates without decoding the scalar first. */
static bool rm_utf8_continuation_ok(uint8_t lead, int position, uint8_t byte) {
  uint8_t low = 0x80u;
  uint8_t high = 0xBFu;

  if (position == 1) {
    if (lead == 0xE0u)
      low = 0xA0u;
    else if (lead == 0xEDu)
      high = 0x9Fu;
    else if (lead == 0xF0u)
      low = 0x90u;
    else if (lead == 0xF4u)
      high = 0x8Fu;
  }

  return byte >= low && byte <= high;
}

/* Whether the bytes are well-formed UTF-8. */
bool rm_utf8_is_valid(const char* bytes, size_t length) {
  if (length == 0) return true;
  if (bytes == nullptr) return false;

  const uint8_t* in = (const uint8_t*)bytes;

  for (size_t i = 0; i < length;) {
    if (in[i] < 0x80u) {
      i += 1u;
      continue;
    }

    int wanted = rm_utf8_lead_length(in[i]);

    if (wanted == 0 || (size_t)wanted > length - i) return false;

    for (int pos = 1; pos < wanted; pos += 1) {
      if (!rm_utf8_continuation_ok(in[i], pos, in[i + (size_t)pos]))
        return false;
    }

    i += (size_t)wanted;
  }

  return true;
}

/* Copy the bytes to `out`, writing U+FFFD for each maximal ill-formed subpart,
 * and terminate with NUL. */
size_t rm_utf8_repair(const char* bytes, size_t length, char* out) {
  const uint8_t* in = (const uint8_t*)bytes;
  size_t written = 0;
  size_t i = 0;

  while (i < length) {
    int wanted = rm_utf8_lead_length(in[i]);

    if (wanted == 0) {
      /* A continuation byte or one of the five-byte leads the format
       * never had: one replacement, one byte consumed (maximal subpart). */
      out[written++] = (char)0xEFu;
      out[written++] = (char)0xBFu;
      out[written++] = (char)0xBDu;
      i += 1;
      continue;
    }

    /* The maximal subpart: consume as much of the sequence as is well-formed,
     * replace that whole run with one U+FFFD, and resume at the first byte
     * that did not belong to it. */
    size_t taken = 1;
    bool complete = true;

    while (taken < (size_t)wanted) {
      if (i + taken >= length ||
          !rm_utf8_continuation_ok(in[i], (int)taken, in[i + taken])) {
        complete = false;
        break;
      }

      taken += 1;
    }

    if (complete) {
      memcpy(out + written, in + i, taken);
      written += taken;
    } else {
      out[written++] = (char)0xEFu;
      out[written++] = (char)0xBFu;
      out[written++] = (char)0xBDu;
    }

    i += taken;
  }

  out[written] = '\0';
  return written;
}

/* Text a C caller hands over is bytes, and bytes need not be UTF-8. Every
 * ill-formed run is replaced by U+FFFD before anything is counted, so that
 * the counters, the page info and the anchors agree with what a reader reads
 * back. A null string is an empty one. Malloc'd; null when out of memory. */
char* rmi_utf8_repair_alloc(const char* text) {
  if (text == nullptr) text = "";

  size_t length = strlen(text);
  size_t bound = rm_utf8_repair_bound(length);

  if (!bound) return nullptr;

  char* out = malloc(bound);

  if (out == nullptr) return nullptr;

  out[rm_utf8_repair(text, length, out)] = '\0';
  return out;
}

/* Count the scalars of valid UTF-8 by counting the bytes that are not
 * continuations. */
size_t rm_utf8_scalar_count(const char* bytes, size_t length) {
  const uint8_t* in = (const uint8_t*)bytes;
  size_t count = 0;

  for (size_t i = 0; i < length; i += 1) {
    if ((in[i] & 0xC0u) != 0x80u) count += 1;
  }

  return count;
}

/* Count the scalars the repaired text will have without allocating a copy.
 * The writer reserves character IDs before it builds the text records. */
size_t rmi_utf8_repaired_scalar_count(const char* bytes, size_t length) {
  const uint8_t* in = (const uint8_t*)bytes;
  size_t count = 0;
  size_t i = 0;

  while (i < length) {
    int wanted = rm_utf8_lead_length(in[i]);

    if (wanted == 0) {
      count += 1u;
      i += 1u;
      continue;
    }

    size_t taken = 1u;

    while (taken < (size_t)wanted) {
      if (i + taken >= length ||
          !rm_utf8_continuation_ok(in[i], (int)taken, in[i + taken])) {
        break;
      }

      taken += 1u;
    }

    count += 1u;
    i += taken;
  }

  return count;
}

/* Decode the scalar at `offset` and return the offset after it. */
size_t rm_utf8_next(const char* bytes, size_t length, size_t offset,
                    uint32_t* out_scalar) {
  if (bytes == nullptr || offset >= length) {
    if (out_scalar != nullptr) *out_scalar = 0xFFFDu;

    return length;
  }

  const uint8_t* in = (const uint8_t*)bytes;
  int wanted = rm_utf8_lead_length(in[offset]);

  if (wanted == 0 || (size_t)wanted > length - offset) {
    if (out_scalar != nullptr) *out_scalar = 0xFFFDu;

    return offset + 1u;
  }

  uint32_t scalar;

  switch (wanted) {
    case 1:
      scalar = in[offset];
      break;
    case 2:
      scalar = (uint32_t)(in[offset] & 0x1Fu) << 6 | (in[offset + 1] & 0x3Fu);
      break;
    case 3:
      scalar = (uint32_t)(in[offset] & 0x0Fu) << 12 |
               (uint32_t)(in[offset + 1] & 0x3Fu) << 6 |
               (in[offset + 2] & 0x3Fu);
      break;
    default:
      scalar = (uint32_t)(in[offset] & 0x07u) << 18 |
               (uint32_t)(in[offset + 1] & 0x3Fu) << 12 |
               (uint32_t)(in[offset + 2] & 0x3Fu) << 6 |
               (in[offset + 3] & 0x3Fu);
      break;
  }

  if (out_scalar != nullptr) *out_scalar = scalar;

  return offset + (size_t)wanted;
}

/* ------------------------------------------------------------------ */
/* Identifier map                                                      */
/* ------------------------------------------------------------------ */

/* One slot of the open-addressed identifier table. */
typedef struct rm_idmap_slot {
  /* The identifier stored here. */
  rm_crdt_id key;
  /* The value stored under the identifier. */
  uint64_t value;
  /* Whether the slot holds an entry. */
  bool used;
} rm_idmap_slot;

/* Ready an empty map. */
void rm_idmap_init(rm_idmap* map) { *map = (rm_idmap){0}; }

void rm_idmap_free(rm_idmap* map) {
  free(map->slots);
  *map = (rm_idmap){0};
}

/* splitmix64 over the counter, the author folded in. The counters of one
 * author run consecutively, which is exactly the input a weak hash smears
 * into one run of slots. */
static uint64_t rm_idmap_hash(rm_crdt_id key) {
  uint64_t x = key.counter + 0x9E3779B97F4A7C15u * (uint64_t)(key.author + 1u);
  x ^= x >> 30;
  x *= 0xBF58476D1CE4E5B9u;
  x ^= x >> 27;
  x *= 0x94D049BB133111EBu;
  x ^= x >> 31;
  return x;
}

/* The slot `key` occupies, or the empty slot it would go in. Null only when
 * the map has no slots at all. */
static rm_idmap_slot* rm_idmap_find(const rm_idmap* map, rm_crdt_id key) {
  if (map->capacity == 0) return nullptr;

  size_t mask = map->capacity - 1u;
  size_t index = (size_t)rm_idmap_hash(key) & mask;

  for (;;) {
    rm_idmap_slot* slot = &map->slots[index];

    if (!slot->used) return slot;
    if (rm_crdt_equal(slot->key, key)) return slot;

    index = (index + 1u) & mask;
  }
}

/* Move every entry into a fresh table of `capacity` slots. False, and the map
 * left as it was, on allocation failure. */
static bool rm_idmap_rehash(rm_idmap* map, size_t capacity) {
  if (capacity > SIZE_MAX / sizeof(rm_idmap_slot)) return false;

  rm_idmap_slot* slots = calloc(capacity, sizeof *slots);

  if (slots == nullptr) return false;

  rm_idmap old = *map;
  map->slots = slots;
  map->capacity = capacity;
  map->count = 0;

  for (size_t i = 0; i < old.capacity; i += 1) {
    if (!old.slots[i].used) continue;

    rm_idmap_slot* slot = rm_idmap_find(map, old.slots[i].key);
    *slot = old.slots[i];
    map->count += 1;
  }

  free(old.slots);
  return true;
}

/* Set or replace the value under `key`, growing the table as it fills. */
bool rm_idmap_set(rm_idmap* map, rm_crdt_id key, uint64_t value) {
  /* Grow before inserting past three quarters full. Consecutive counters are
   * common on the page, and a long run of occupied slots costs every lookup
   * through it. */
  if (map->capacity == 0 ||
      map->count + 1u > map->capacity - (map->capacity >> 2)) {
    if (map->capacity > SIZE_MAX / 2u) return false;

    size_t capacity = map->capacity == 0 ? 64u : map->capacity * 2u;

    if (!rm_idmap_rehash(map, capacity)) return false;
  }

  rm_idmap_slot* slot = rm_idmap_find(map, key);

  if (!slot->used) {
    slot->used = true;
    slot->key = key;
    map->count += 1;
  }

  slot->value = value;
  return true;
}

/* Look up `key`; `out_value` may be null. */
bool rm_idmap_get(const rm_idmap* map, rm_crdt_id key, uint64_t* out_value) {
  rm_idmap_slot* slot = rm_idmap_find(map, key);

  if (slot == nullptr || !slot->used) return false;
  if (out_value != nullptr) *out_value = slot->value;

  return true;
}

/* Remove `key` and give back the value it held. */
bool rm_idmap_take(rm_idmap* map, rm_crdt_id key, uint64_t* out_value) {
  rm_idmap_slot* slot = rm_idmap_find(map, key);

  if (slot == nullptr || !slot->used) return false;
  if (out_value != nullptr) *out_value = slot->value;

  /* Backward-shift deletion: a tombstone would need its own state and a
   * second pass in every probe, and the maps here are small enough that
   * moving the run is cheaper. */
  size_t mask = map->capacity - 1u;
  size_t hole = (size_t)(slot - map->slots);
  size_t scan = hole;

  for (;;) {
    scan = (scan + 1u) & mask;

    if (!map->slots[scan].used) break;

    size_t home = (size_t)rm_idmap_hash(map->slots[scan].key) & mask;

    /* Does `scan` belong at or before the hole, walking forward from its
     * home slot? If so it may move up into the hole. */
    size_t from_home = (scan - home) & mask;
    size_t hole_from_home = (hole - home) & mask;

    if (hole_from_home <= from_home) {
      map->slots[hole] = map->slots[scan];
      hole = scan;
    }
  }

  map->slots[hole].used = false;
  map->count -= 1;
  return true;
}

/* Advance a cursor over the occupied slots and return the next entry. */
bool rm_idmap_next(const rm_idmap* map, size_t* cursor, rm_crdt_id* out_key,
                   uint64_t* out_value) {
  for (size_t i = *cursor; i < map->capacity; i += 1) {
    if (!map->slots[i].used) continue;
    if (out_key != nullptr) *out_key = map->slots[i].key;
    if (out_value != nullptr) *out_value = map->slots[i].value;

    *cursor = i + 1u;
    return true;
  }

  *cursor = map->capacity;
  return false;
}

/* ------------------------------------------------------------------ */
/* Opaque-key map                                                      */
/* ------------------------------------------------------------------ */

/* One slot of the open-addressed key table. */
typedef struct rm_keymap_slot {
  /* The 16-byte key stored here. */
  uint8_t key[16];
  /* The value stored under the key. */
  uint64_t value;
  /* Whether the slot holds an entry. */
  bool used;
} rm_keymap_slot;

/* Ready an empty map. */
void rm_keymap_init(rm_keymap* map) { *map = (rm_keymap){0}; }

void rm_keymap_free(rm_keymap* map) {
  free(map->slots);
  *map = (rm_keymap){0};
}

/* splitmix64 over both halves of the key. The attachment keys are the
 * document index's own, and neighbouring assets of one page differ in a few
 * bytes — which is the input a hash that only folds them smears into one run
 * of slots. */
static uint64_t rm_keymap_hash(const uint8_t key[16]) {
  uint64_t x = 0;

  for (int half = 0; half < 2; half += 1) {
    uint64_t part = 0;

    for (int i = 0; i < 8; i += 1)
      part |= (uint64_t)key[half * 8 + i] << (8 * i);

    x ^= part + 0x9E3779B97F4A7C15u * (uint64_t)(half + 1);
    x ^= x >> 30;
    x *= 0xBF58476D1CE4E5B9u;
    x ^= x >> 27;
    x *= 0x94D049BB133111EBu;
    x ^= x >> 31;
  }

  return x;
}

/* The slot `key` occupies, or the empty slot it would go in. Null only when
 * the map has no slots at all. */
static rm_keymap_slot* rm_keymap_find(const rm_keymap* map,
                                      const uint8_t key[16]) {
  if (map->capacity == 0) return nullptr;

  size_t mask = map->capacity - 1u;
  size_t index = (size_t)rm_keymap_hash(key) & mask;

  for (;;) {
    rm_keymap_slot* slot = &map->slots[index];

    if (!slot->used) return slot;
    if (memcmp(slot->key, key, 16) == 0) return slot;

    index = (index + 1u) & mask;
  }
}

/* Move every entry into a fresh table of `capacity` slots. False, and the map
 * left as it was, on allocation failure. */
static bool rm_keymap_rehash(rm_keymap* map, size_t capacity) {
  if (capacity > SIZE_MAX / sizeof(rm_keymap_slot)) return false;

  rm_keymap_slot* slots = calloc(capacity, sizeof *slots);

  if (slots == nullptr) return false;

  rm_keymap old = *map;
  map->slots = slots;
  map->capacity = capacity;
  map->count = 0;

  for (size_t i = 0; i < old.capacity; i += 1) {
    if (!old.slots[i].used) continue;

    rm_keymap_slot* slot = rm_keymap_find(map, old.slots[i].key);
    *slot = old.slots[i];
    map->count += 1;
  }

  free(old.slots);
  return true;
}

/* Set or replace the value under `key`, growing the table as it fills. */
bool rm_keymap_set(rm_keymap* map, const uint8_t key[16], uint64_t value) {
  if (map->capacity == 0 ||
      map->count + 1u > map->capacity - (map->capacity >> 2)) {
    if (map->capacity > SIZE_MAX / 2u) return false;

    size_t capacity = map->capacity == 0 ? 16u : map->capacity * 2u;

    if (!rm_keymap_rehash(map, capacity)) return false;
  }

  rm_keymap_slot* slot = rm_keymap_find(map, key);

  if (!slot->used) {
    slot->used = true;
    memcpy(slot->key, key, 16);
    map->count += 1;
  }

  slot->value = value;
  return true;
}

/* Look up `key`; `out_value` may be null. */
bool rm_keymap_get(const rm_keymap* map, const uint8_t key[16],
                   uint64_t* out_value) {
  rm_keymap_slot* slot = rm_keymap_find(map, key);

  if (slot == nullptr || !slot->used) return false;
  if (out_value != nullptr) *out_value = slot->value;

  return true;
}

/* ------------------------------------------------------------------ */
/* Grouping                                                            */
/* ------------------------------------------------------------------ */

/* Free the index and the arrays and leave the grouping empty. */
void rm_grouping_free(rm_grouping* grouping) {
  rm_idmap_free(&grouping->index);
  free(grouping->starts);
  free(grouping->ends);
  free(grouping->items);
  *grouping = (rm_grouping){0};
}

/* Group `count` items by the identifier `key_of` gives each: one pass to count
 * the groups, a second to place the items. */
bool rm_grouping_build(rm_grouping* grouping, size_t count,
                       rm_crdt_id (*key_of)(size_t index, void* ctx),
                       void* ctx) {
  *grouping = (rm_grouping){0};
  rm_idmap_init(&grouping->index);

  if (count == 0) return true;
  if (count > UINT32_MAX) return false;

  /* Count the groups and how big each one is, then lay the runs out and fill
   * them in a second pass. Two passes rather than an array per group: the
   * item order inside a group has to stay the order they were seen. */
  uint32_t* counts = calloc(count, sizeof *counts);
  uint32_t* group_of = calloc(count, sizeof *group_of);

  if (counts == nullptr || group_of == nullptr) {
    free(counts);
    free(group_of);
    return false;
  }

  size_t groups = 0;

  for (size_t i = 0; i < count; i += 1) {
    rm_crdt_id key = key_of(i, ctx);

    uint64_t number;

    if (!rm_idmap_get(&grouping->index, key, &number)) {
      number = groups;

      if (!rm_idmap_set(&grouping->index, key, number)) {
        free(counts);
        free(group_of);
        goto fail;
      }

      groups += 1;
    }

    group_of[i] = (uint32_t)number;
    counts[number] += 1;
  }

  grouping->starts = calloc(groups, sizeof *grouping->starts);
  grouping->ends = calloc(groups, sizeof *grouping->ends);
  grouping->items = calloc(count, sizeof *grouping->items);

  if (grouping->starts == nullptr || grouping->ends == nullptr ||
      grouping->items == nullptr) {
    free(counts);
    free(group_of);
    goto fail;
  }

  uint32_t running = 0;

  for (size_t g = 0; g < groups; g += 1) {
    grouping->starts[g] = running;
    grouping->ends[g] = running;
    running += counts[g];
  }

  free(counts);

  for (size_t i = 0; i < count; i += 1) {
    uint32_t number = group_of[i];
    grouping->items[grouping->ends[number]] = (uint32_t)i;
    grouping->ends[number] += 1;
  }

  free(group_of);
  grouping->group_count = groups;
  grouping->item_count = count;
  return true;

fail:
  rm_grouping_free(grouping);
  return false;
}

/* Find the run of items of the group named by `key`. */
bool rm_grouping_find(const rm_grouping* grouping, rm_crdt_id key,
                      const uint32_t** out_items, size_t* out_count) {
  uint64_t number;

  if (!rm_idmap_get(&grouping->index, key, &number)) {
    if (out_items != nullptr) *out_items = nullptr;
    if (out_count != nullptr) *out_count = 0;

    return false;
  }

  if (out_items != nullptr)
    *out_items = grouping->items + grouping->starts[number];

  if (out_count != nullptr) {
    *out_count = grouping->ends[number] - grouping->starts[number];
  }

  return true;
}

/* Find the number of the group named by `key`. */
bool rm_grouping_number(const rm_grouping* grouping, rm_crdt_id key,
                        size_t* out_number) {
  uint64_t number;

  if (!rm_idmap_get(&grouping->index, key, &number)) return false;
  if (out_number != nullptr) *out_number = (size_t)number;

  return true;
}

/* The address of the element at `index`. */
void* rm_vec_at(const rm_vec* vec, size_t index) {
  return (unsigned char*)vec->data + index * vec->elem;
}

/* Add the characters and newlines of `length` bytes of valid UTF-8 to the
 * counts. */
void rm_text_counts_add(rm_text_counts* counts, const char* text,
                        size_t length) {
  for (size_t i = 0; i < length;) {
    uint32_t scalar;
    i = rm_utf8_next(text, length, i, &scalar);
    counts->chars += scalar > 0xffff ? 2 : 1;

    if (scalar == '\n') ++counts->lines;
  }
}

/* The largest buffer rm_utf8_repair can need for `length` bytes: three bytes
 * per input byte and a NUL, or zero on overflow. */
size_t rm_utf8_repair_bound(size_t length) {
  return length <= (SIZE_MAX - 1) / 3 ? length * 3u + 1u : 0;
}

/* Whether two identifiers are the same. */
bool rm_crdt_equal(rm_crdt_id a, rm_crdt_id b) {
  return a.counter == b.counter && a.author == b.author;
}

/* Build an identifier from its parts. */
rm_crdt_id rm_crdt_make(uint8_t author, uint64_t counter) {
  return (rm_crdt_id){.counter = counter, .author = author};
}

/* Whether the map holds `key`. */
bool rm_idmap_contains(const rm_idmap* map, rm_crdt_id key) {
  return rm_idmap_get(map, key, nullptr);
}

/* Convert an internal identifier to the public one. */
rm_item_id rm_item_id_of(rm_crdt_id id) {
  return (rm_item_id){.author = id.author, .counter = id.counter};
}

/* Convert a public identifier to the internal one. */
rm_crdt_id rm_crdt_of(rm_item_id id) {
  return rm_crdt_make(id.author, id.counter);
}

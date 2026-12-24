/* Copyright 2026 ALTESSA SOLUTIONS INC.
 * Use of this source code is governed by an MIT-style license that can be
 * found in the LICENSE file. */

/* Per-result arena; derived from the same ownership approach as RMLines. */

#include <stdlib.h>

#include "rmm_internal.h"

/* ------------------------------------------------------------------ */
/* Arena                                                               */
/* ------------------------------------------------------------------ */

/* One block of arena memory, chained to the previous one. */
typedef struct rmm_arena_chunk {
  /* The previously filled chunk, or null. */
  struct rmm_arena_chunk* next;
  /* Bytes already handed out from data. */
  size_t used;
  /* Total bytes available in data. */
  size_t capacity;
  /* The memory handed out, aligned for any type. */
  alignas(max_align_t) unsigned char data[];
} rmm_arena_chunk;

/* An arena: the list of chunks, newest first. */
struct rmm_arena {
  /* The chunk currently being filled. */
  rmm_arena_chunk* head;
};

/* Big enough that an ordinary page is one or two chunks, small enough that a
 * page with nothing on it does not cost a megabyte. */
constexpr size_t RMM_ARENA_CHUNK = 4096u;

#ifdef RMMARKS_TESTING
/* Allocations still allowed before the injected failure; SIZE_MAX when the
 * hook is disarmed. Per thread, so parallel tests do not share a budget. */
static thread_local size_t rmm_test_remaining = SIZE_MAX;
/* True once the armed allocation has been failed. */
static thread_local bool rmm_test_failed;

/* Lets count more allocations succeed and fails the one after them, once;
 * SIZE_MAX disarms the hook. */
void rmm_test_fail_after(size_t count) {
  rmm_test_remaining = count;
  rmm_test_failed = false;
}

/* True once an allocation armed by rmm_test_fail_after has been failed. */
bool rmm_test_did_fail(void) { return rmm_test_failed; }
#endif

/* True for the one allocation rmm_test_fail_after armed, which disarms the
 * hook again; always false outside test builds. */
static bool rmm_should_fail(void) {
#ifdef RMMARKS_TESTING
  if (rmm_test_remaining != SIZE_MAX) {
    if (rmm_test_remaining == 0) {
      rmm_test_remaining = SIZE_MAX;
      rmm_test_failed = true;
      return true;
    }

    rmm_test_remaining -= 1;
  }
#endif
  return false;
}

/* Creates an empty arena; returns null on allocation failure. */
rmm_arena* rmm_arena_create(void) {
  if (rmm_should_fail()) return nullptr;

  rmm_arena* arena = calloc(1, sizeof *arena);
  return arena;
}

/* Frees the arena and everything allocated from it. Accepts null. */
void rmm_arena_destroy(rmm_arena* arena) {
  if (arena == nullptr) return;

  rmm_arena_chunk* chunk = arena->head;

  while (chunk != nullptr) {
    rmm_arena_chunk* next = chunk->next;
    free(chunk);
    chunk = next;
  }

  free(arena);
}

/* False when rounding up would carry past what a `size_t` holds: the mask
 * below would then answer a number *smaller* than the request, and the caller
 * would hand out less memory than it was asked for without noticing. */
static bool rmm_align_up(size_t value, size_t* out) {
  constexpr size_t align = alignof(max_align_t);

  if (value > SIZE_MAX - (align - 1u)) return false;

  *out = (value + (align - 1u)) & ~(align - 1u);
  return true;
}

/* Returns size bytes aligned for any type; null on failure or overflow. */
void* rmm_arena_alloc(rmm_arena* arena, size_t size) {
  if (rmm_should_fail()) return nullptr;
  if (arena == nullptr) return nullptr;
  if (size == 0) size = 1;
  if (!rmm_align_up(size, &size)) return nullptr;

  rmm_arena_chunk* head = arena->head;

  if (head == nullptr || head->capacity - head->used < size) {
    size_t capacity = size > RMM_ARENA_CHUNK ? size : RMM_ARENA_CHUNK;

    if (capacity > SIZE_MAX - sizeof(rmm_arena_chunk)) return nullptr;

    rmm_arena_chunk* chunk = malloc(sizeof(rmm_arena_chunk) + capacity);

    if (chunk == nullptr) return nullptr;

    chunk->next = arena->head;
    chunk->used = 0;
    chunk->capacity = capacity;
    arena->head = chunk;
    head = chunk;
  }

  void* result = head->data + head->used;
  head->used += size;
  return result;
}

/* Allocates room for count elements of the given size; null on overflow. */
void* rmm_arena_array(rmm_arena* arena, size_t count, size_t size) {
  if (count != 0 && size > SIZE_MAX / count) return nullptr;

  return rmm_arena_alloc(arena, count * size);
}

/* Like rmm_arena_array, with the memory zeroed. */
void* rmm_arena_calloc(rmm_arena* arena, size_t count, size_t size) {
  void* result = rmm_arena_array(arena, count, size);

  if (result != nullptr) {
    size_t total = count * size;
    memset(result, 0, total == 0 ? 1 : total);
  }

  return result;
}

/* Copies length bytes into the arena and appends a NUL terminator. */
char* rmm_arena_strndup(rmm_arena* arena, const char* bytes, size_t length) {
  if (length == SIZE_MAX) return nullptr;

  char* copy = rmm_arena_alloc(arena, length + 1u);

  if (copy == nullptr) return nullptr;
  if (length != 0) memcpy(copy, bytes, length);

  copy[length] = '\0';
  return copy;
}

/* Copyright 2026 ALTESSA SOLUTIONS INC.
 * Use of this source code is governed by an MIT-style license that can be
 * found in the LICENSE file. */

#include "rmm_internal.h"

/* Position of a piece: its line and its place in that line. */
typedef struct {
  /* Index of the line, then of the piece within the line. */
  size_t line, piece;
} identity;

/* The pieces chosen for one band, with their joined text and extent. */
typedef struct {
  /* Identities of the chosen pieces, in input order. */
  identity* pieces;
  /* Number of chosen pieces. */
  size_t count;
  /* The chosen words joined with spaces. */
  rmm_str text;
  /* The box around the chosen pieces. */
  rmm_page_box place;
  /* Hash of the identities, to compare selections quickly. */
  uint64_t hash;
} selection;

/* A later band that selected the same pieces as an earlier one. */
typedef struct repeat {
  /* Index of the repeating band. */
  size_t band;
  /* The next repeat in the list, or null. */
  struct repeat* next;
} repeat;

/* Working state of one band while passages are built. */
typedef struct {
  /* What the band selected from the page. */
  selection selected;
  /* First and last of the later bands that repeated this selection. */
  repeat *first, *last;
  /* Number of repeats recorded. */
  size_t repeats;
} passage_work;

/* A band key paired with the index of its reading. */
typedef struct {
  /* The band key, then the index of its reading. */
  size_t key, index;
} key_index;

/* Mixes the bits of x into a well-spread 64-bit value, for hashing. */
static uint64_t hash_number(uint64_t x) {
  x = (x ^ (x >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
  x = (x ^ (x >> 27)) * UINT64_C(0x94d049bb133111eb);
  return x ^ (x >> 31);
}

/* Smallest power of two at least twice count, for an open-addressed hash
 * table. Returns 0 if that would overflow size_t. */
static size_t table_capacity(size_t count) {
  if (count > SIZE_MAX / 2) return 0;

  size_t capacity = 8;

  while (capacity < count * 2) {
    if (capacity > SIZE_MAX / 2) return 0;

    capacity *= 2;
  }

  return capacity;
}

/* An open-addressed hash table of 1-based indices into some array; a zero
 * slot is empty. The caller owns the array and decides what matches. */
typedef struct {
  /* The slots, capacity of them. */
  size_t* slots;
  /* capacity - 1, where capacity is a power of two. */
  size_t mask;
} slot_table;

/* Allocates from arena a table that can hold count indices at a load of at
 * most one half. Returns false on overflow or allocation failure. */
static bool slot_table_create(rmm_arena* arena, size_t count, slot_table* out) {
  size_t capacity = table_capacity(count);
  size_t* slots = rmm_arena_calloc(arena, capacity, sizeof *slots);

  if (!capacity || !slots) return false;

  *out = (slot_table){slots, capacity - 1};
  return true;
}

/* Probes t from hash and returns the first slot that is empty or holds an
 * index for which matches, called with context and that 0-based index,
 * answers true. The caller inserts by storing its index + 1 in an empty
 * slot. */
static size_t slot_table_find(slot_table t, uint64_t hash,
                              bool (*matches)(const void* context,
                                              size_t index),
                              const void* context) {
  size_t slot = (size_t)hash & t.mask;

  while (t.slots[slot] && !matches(context, t.slots[slot] - 1))
    slot = (slot + 1) & t.mask;

  return slot;
}

/* qsort comparator ordering key_index entries by key. */
static int key_order(const void* a, const void* b) {
  const key_index *x = a, *y = b;
  return (x->key > y->key) - (x->key < y->key);
}

/* Binary search for key among keys, sorted by key_order. Returns the
 * matching index, or SIZE_MAX if key is not present. */
static size_t find_key(const key_index* keys, size_t count, size_t key) {
  size_t lo = 0, hi = count;

  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;

    if (keys[mid].key < key)
      lo = mid + 1;
    else if (keys[mid].key > key)
      hi = mid;
    else
      return keys[mid].index;
  }

  return SIZE_MAX;
}

/* True if box's edges are in order. An inverted box marks nothing: a band
 * or strip frame with one selects nothing, and a word with one is left out
 * of its line. */
static bool ordered(rmm_page_box box) {
  return box.x0 <= box.x1 && box.y0 <= box.y1;
}

/* Writes the bounding box of line's ordered pieces to *out; returns false,
 * leaving *out alone, when the line has none. */
static bool span(rmm_line line, rmm_page_box* out) {
  bool found = false;
  rmm_page_box box = {0};

  for (size_t i = 0; i < line.count; i += 1) {
    rmm_page_box piece = line.pieces[i].box;

    if (!ordered(piece)) continue;

    box = found ? rmm_box_union(box, piece) : piece;
    found = true;
  }

  if (found) *out = box;

  return found;
}

/* Length of the overlap between intervals [a, b] and [c, d], or zero if
 * they do not overlap. */
static double overlap(double a, double b, double c, double d) {
  return fmax(0, fmin(b, d) - fmax(a, c));
}

/* True if band's vertical extent, with a small slack, reaches line's
 * vertical middle. */
static bool covers(rmm_page_box band, rmm_page_box line) {
  double middle = (line.y0 + line.y1) / 2;
  double height = line.y1 - line.y0;
  /* The union of finite pieces can span more than DBL_MAX. Its five
   * percent tolerance still fits. */
  double slack = isinf(height)
                     ? (line.y1 * .5 - line.y0 * .5) * (2 * RMM_PAST_THE_MIDDLE)
                     : height * RMM_PAST_THE_MIDDLE;
  return band.y0 - slack <= middle && middle <= band.y1 + slack;
}

/* True if band covers at least RMM_WHOLE_LINE of the line's width. */
static bool covers_whole_width(rmm_page_box band, rmm_page_box line) {
  double width = line.x1 - line.x0;
  double shared = overlap(band.x0, band.x1, line.x0, line.x1);

  if (isinf(width)) {
    /* The intersection fits inside the validated band. Scale both
     * lengths equally to retain the coverage ratio. */
    width = line.x1 * .5 - line.x0 * .5;
    shared *= .5;
  }

  return width > 0 && shared / width >= RMM_WHOLE_LINE;
}

/* True if b horizontally overlaps at least RMM_LEAST_WIDTH of p's width,
 * or, when p has no positive width, if p falls entirely within b. */
static bool half_covered(rmm_page_box b, rmm_page_box p) {
  double width = p.x1 - p.x0;

  if (!(width > 0)) return b.x0 <= p.x0 && p.x1 <= b.x1;

  return overlap(b.x0, b.x1, p.x0, p.x1) / width >= RMM_LEAST_WIDTH;
}

/* True if b and p horizontally share at least RMM_LEAST_TOUCH of the
 * narrower box's width, or any overlap at all when one has no width. */
static bool touched(rmm_page_box b, rmm_page_box p) {
  double width = fmin(p.x1 - p.x0, b.x1 - b.x0);
  double shared = overlap(b.x0, b.x1, p.x0, p.x1);
  return width > 0 ? shared / width >= RMM_LEAST_TOUCH : shared > 0;
}

/* The selection identity is (line index, piece index), never the text.
 * Two identical words in different places are two different passages. */
static rmm_status select_text(rmm_arena* arena, rmm_page_box band,
                              const rmm_line* lines, size_t count, size_t total,
                              const rmm_page_box* spans, const bool* spanned,
                              selection* out) {
  *out = (selection){0};
  if (!total || !ordered(band)) return RMM_OK;

  identity* selected = nullptr;
  size_t used = 0, bytes = 0;
  rmm_page_box place = {0};
  uint64_t hash = UINT64_C(0xcbf29ce484222325);

  for (size_t i = 0; i < count; i += 1) {
    rmm_line line = lines[i];

    if (!line.count) continue;

    rmm_page_box bounds = {0};

    if (spans ? !spanned[i] : !span(line, &bounds)) continue;
    if (spans) bounds = spans[i];
    if (!covers(band, bounds)) continue;

    bool whole = covers_whole_width(band, bounds);
    bool half = false;

    if (!whole) {
      for (size_t j = 0; j < line.count && !half; j += 1)
        half = ordered(line.pieces[j].box) &&
               half_covered(band, line.pieces[j].box);
    }

    for (size_t j = 0; j < line.count; j += 1) {
      rmm_placed_text p = line.pieces[j];

      if (!ordered(p.box)) continue;
      if (!whole && !(half ? half_covered(band, p.box) : touched(band, p.box)))
        continue;
      if (p.text.length > SIZE_MAX - bytes ||
          (used && bytes + p.text.length == SIZE_MAX))
        return RMM_ERR_OUT_OF_MEMORY;

      bytes += p.text.length + (used ? 1u : 0u);

      if (!selected) {
        selected = rmm_arena_array(arena, total, sizeof *selected);

        if (!selected) return RMM_ERR_OUT_OF_MEMORY;
      }

      selected[used] = (identity){i, j};
      place = used ? rmm_box_union(place, p.box) : p.box;
      used += 1;
      hash = (hash ^ hash_number(i)) * UINT64_C(0x100000001b3);
      hash = (hash ^ hash_number(j)) * UINT64_C(0x100000001b3);
    }
  }

  if (!used) return RMM_OK;
  if (bytes == SIZE_MAX) return RMM_ERR_OUT_OF_MEMORY;

  char* text = rmm_arena_alloc(arena, bytes + 1);

  if (!text) return RMM_ERR_OUT_OF_MEMORY;

  size_t at = 0;

  for (size_t i = 0; i < used; i += 1) {
    rmm_str piece = lines[selected[i].line].pieces[selected[i].piece].text;

    if (i) text[at++] = ' ';
    if (piece.length) memcpy(text + at, piece.bytes, piece.length);

    at += piece.length;
  }

  text[at] = '\0';
  rmm_str trimmed = rmm_trim((rmm_str){text, at});

  if (!trimmed.length) return RMM_OK;

  *out = (selection){selected, used, trimmed, place, hash};
  return RMM_OK;
}

/* True if a and b selected the exact same set of (line, piece) pieces. */
static bool same_selection(selection a, selection b) {
  if (a.hash != b.hash || a.count != b.count) return false;

  for (size_t i = 0; i < a.count; i += 1)
    if (a.pieces[i].line != b.pieces[i].line ||
        a.pieces[i].piece != b.pieces[i].piece)
      return false;

  return true;
}

/* Copies s into a new arena-owned string at *out. Returns false, leaving
 * *out unchanged, on allocation failure. */
static bool copy_string(rmm_arena* arena, rmm_str s, rmm_str* out) {
  char* bytes = rmm_arena_strndup(arena, s.bytes, s.length);

  if (!bytes) return false;

  *out = (rmm_str){bytes, s.length};
  return true;
}

/* qsort comparator ordering passages by (place.y0, place.x0, band). */
static int passage_order(const void* a, const void* b) {
  const rmm_marked_passage *x = a, *y = b;

  if (x->place.y0 != y->place.y0)
    return (x->place.y0 > y->place.y0) - (x->place.y0 < y->place.y0);
  if (x->place.x0 != y->place.x0)
    return (x->place.x0 > y->place.x0) - (x->place.x0 < y->place.x0);

  return (x->band > y->band) - (x->band < y->band);
}

/* What rmm_text_passages shares across bands while it builds passages. */
typedef struct {
  /* Owns the result, which outlives the call. */
  rmm_arena* arena;
  /* Owns the working state, freed when the call returns. */
  rmm_arena* work;
  /* The bands being read. */
  const rmm_page_box* bands;
  /* The page lines. */
  const rmm_line* lines;
  /* Number of page lines, then of pieces across them. */
  size_t line_count, total;
  /* Each page line's bounds, or null when select_text computes them. */
  const rmm_page_box* spans;
  /* Whether each page line has bounds in spans: false for a line whose
   * pieces are all inverted. */
  const bool* spanned;
  /* The alternate readings. */
  const rmm_band_reading* alone;
  /* Number of alternate readings. */
  size_t alone_count;
  /* The readings' bands with their indices, sorted by band. */
  const key_index* keys;
  /* Number of pieces in each alternate reading. */
  const size_t* alone_totals;
  /* The result being filled. */
  rmm_passages* result;
  /* The result's passages, one slot per band. */
  rmm_marked_passage* items;
  /* Working state of each passage, by the passage's index. */
  passage_work* meta;
  /* Passages that quote a page selection, keyed by the selection's hash. */
  slot_table quoted;
} passage_build;

/* What a probe of passage_build.quoted compares against. */
typedef struct {
  /* The page selection being looked up. */
  const selection* page;
  /* The working state that holds each quoted selection. */
  const passage_work* meta;
} quoted_probe;

/* True if the passage at index quoted exactly the probe's page selection. */
static bool quotes_selection(const void* context, size_t index) {
  const quoted_probe* probe = context;
  return same_selection(*probe->page, probe->meta[index].selected);
}

/* Records band as one more repeat of the passage whose working state is
 * first, keeping the repeats in band order. */
static rmm_status record_repeat(rmm_arena* work, passage_work* first,
                                size_t band) {
  repeat* again = rmm_arena_calloc(work, 1, sizeof *again);

  if (!again) return RMM_ERR_OUT_OF_MEMORY;

  again->band = band;

  if (first->last)
    first->last->next = again;
  else
    first->first = again;

  first->last = again;
  first->repeats += 1;
  return RMM_OK;
}

/* Reads band's own alternate reading into *cut, leaving it empty when the
 * band has none. Whether it becomes the passage's second text is decided by
 * build_page_passage, once the quoted box is checked and the text copied. */
static rmm_status merge_alone_readings(passage_build* b, rmm_arena* scratch,
                                       size_t band, selection* cut) {
  size_t own = find_key(b->keys, b->alone_count, band);

  if (own == SIZE_MAX) return RMM_OK;

  return select_text(scratch, b->bands[band], b->alone[own].lines,
                     b->alone[own].line_count, b->alone_totals[own], nullptr,
                     nullptr, cut);
}

/* Reads band from the page and from its alternate reading, then either
 * records it as a repeat of an earlier passage with the same page selection
 * or appends a new passage quoting whichever selection it has. scratch holds
 * the band's temporary selections. */
static rmm_status build_page_passage(passage_build* b, rmm_arena* scratch,
                                     size_t band) {
  selection page = {0}, cut = {0};
  rmm_status status =
      select_text(scratch, b->bands[band], b->lines, b->line_count, b->total,
                  b->spans, b->spanned, &page);

  if (status != RMM_OK) return status;

  size_t slot = 0;

  if (page.count) {
    quoted_probe probe = {&page, b->meta};
    slot = slot_table_find(b->quoted, page.hash, quotes_selection, &probe);

    if (b->quoted.slots[slot])
      return record_repeat(b->work, &b->meta[b->quoted.slots[slot] - 1], band);
  }

  status = merge_alone_readings(b, scratch, band, &cut);

  if (status != RMM_OK) return status;

  selection quoted = page.count ? page : cut;

  if (!quoted.count) return RMM_OK;
  if (!rmm_box_valid(quoted.place)) return RMM_ERR_INVALID_ARGUMENT;

  size_t at = b->result->count;
  rmm_marked_passage* p = &b->items[at];
  p->band = band;
  p->place = quoted.place;

  if (!copy_string(b->arena, quoted.text, &p->text))
    return RMM_ERR_OUT_OF_MEMORY;

  if (page.count && cut.count) {
    bool equal;
    status = rmm_text_equal(scratch, page.text, cut.text, &equal);

    if (status != RMM_OK) return status;

    if (!equal && !copy_string(b->arena, cut.text, &p->second))
      return RMM_ERR_OUT_OF_MEMORY;
  }

  if (page.count) {
    identity* identities =
        rmm_arena_array(b->work, page.count, sizeof *identities);

    if (!identities) return RMM_ERR_OUT_OF_MEMORY;

    memcpy(identities, page.pieces, page.count * sizeof *identities);
    b->meta[at].selected = (selection){
        .pieces = identities, .count = page.count, .hash = page.hash};
    b->quoted.slots[slot] = at + 1;
  }

  b->result->count += 1;
  return RMM_OK;
}

/* Copies each passage's list of repeating bands into the result arena. */
static rmm_status attach_repeats(passage_build* b) {
  for (size_t i = 0; i < b->result->count; i += 1)
    if (b->meta[i].repeats) {
      size_t* again =
          rmm_arena_calloc(b->arena, b->meta[i].repeats, sizeof *again);

      if (!again) return RMM_ERR_OUT_OF_MEMORY;

      size_t at = 0;

      for (repeat* r = b->meta[i].first; r; r = r->next) again[at++] = r->band;

      b->items[i].again = again;
      b->items[i].again_count = at;
    }

  return RMM_OK;
}

/* Builds one passage per band from page lines and alternate readings; see
 * text.h. */
rmm_status rmm_text_passages(const rmm_page_box* bands, size_t band_count,
                             const rmm_line* lines, size_t line_count,
                             const rmm_band_reading* alone, size_t alone_count,
                             rmm_passages** out, rmm_error* error) {
  if (!out || !rmm_array_valid(bands, band_count, sizeof *bands) ||
      !rmm_array_valid(alone, alone_count, sizeof *alone))
    return rmm_finish(error, RMM_ERR_INVALID_ARGUMENT);

  size_t total;
  rmm_status status = rmm_validate_lines(lines, line_count, &total);

  if (status != RMM_OK) return rmm_finish(error, status);

  for (size_t i = 0; i < band_count; i += 1)
    if (!rmm_box_valid(bands[i]))
      return rmm_finish(error, RMM_ERR_INVALID_ARGUMENT);

  rmm_arena *arena = rmm_arena_create(), *work = rmm_arena_create(),
            *scratch = nullptr;

  if (!arena || !work) {
    status = RMM_ERR_OUT_OF_MEMORY;
    goto fail;
  }

  passage_build b = {.arena = arena,
                     .work = work,
                     .bands = bands,
                     .lines = lines,
                     .line_count = line_count,
                     .total = total,
                     .alone = alone,
                     .alone_count = alone_count};
  b.result = rmm_arena_calloc(arena, 1, sizeof *b.result);
  b.items = rmm_arena_calloc(arena, band_count, sizeof *b.items);
  b.meta = rmm_arena_calloc(work, band_count, sizeof *b.meta);
  key_index* keys = rmm_arena_calloc(work, alone_count, sizeof *keys);
  size_t* alone_totals =
      rmm_arena_calloc(work, alone_count, sizeof *alone_totals);
  bool table = slot_table_create(work, band_count, &b.quoted);

  if (!b.result || !b.items || !b.meta || !keys || !alone_totals || !table) {
    status = RMM_ERR_OUT_OF_MEMORY;
    goto fail;
  }

  *b.result = (rmm_passages){b.items, 0, arena};
  b.keys = keys;
  b.alone_totals = alone_totals;

  for (size_t i = 0; i < alone_count; i += 1) {
    keys[i] = (key_index){alone[i].band, i};
    status = rmm_validate_lines(alone[i].lines, alone[i].line_count,
                                &alone_totals[i]);

    if (status != RMM_OK) goto fail;
  }

  qsort(keys, alone_count, sizeof *keys, key_order);

  for (size_t i = 1; i < alone_count; i += 1)
    if (keys[i - 1].key == keys[i].key) {
      status = RMM_ERR_INVALID_ARGUMENT;
      goto fail;
    }

  /* Multiple bands reuse the same unions. Single-piece lines already
   * store their own bounds, so a second copy rarely helps sparse pages. */
  if (band_count > 1 && total > line_count) {
    rmm_page_box* spans = rmm_arena_array(work, line_count, sizeof *spans);
    bool* spanned = rmm_arena_calloc(work, line_count, sizeof *spanned);

    if (!spans || !spanned) {
      status = RMM_ERR_OUT_OF_MEMORY;
      goto fail;
    }

    for (size_t i = 0; i < line_count; i += 1)
      spanned[i] = span(lines[i], &spans[i]);

    b.spans = spans;
    b.spanned = spanned;
  }

  for (size_t i = 0; i < band_count; i += 1) {
    scratch = rmm_arena_create();

    if (!scratch) {
      status = RMM_ERR_OUT_OF_MEMORY;
      goto fail;
    }

    status = build_page_passage(&b, scratch, i);

    if (status != RMM_OK) goto fail;

    rmm_arena_destroy(scratch);
    scratch = nullptr;
  }

  status = attach_repeats(&b);

  if (status != RMM_OK) goto fail;

  qsort(b.items, b.result->count, sizeof *b.items, passage_order);
  rmm_arena_destroy(work);
  *out = b.result;
  return rmm_finish(error, RMM_OK);
fail:
  rmm_arena_destroy(scratch);
  rmm_arena_destroy(work);
  rmm_arena_destroy(arena);
  return rmm_finish(error, status);
}

/* Builds passages from recognized lines, each treated as a single piece; see
 * text.h. */
rmm_status rmm_text_passages_from_reading(const rmm_page_box* bands,
                                          size_t band_count,
                                          const rmm_recognized_line* lines,
                                          size_t line_count, rmm_passages** out,
                                          rmm_error* error) {
  if (!out || !rmm_array_valid(lines, line_count, sizeof *lines))
    return rmm_finish(error, RMM_ERR_INVALID_ARGUMENT);

  rmm_arena* work = rmm_arena_create();

  if (!work) return rmm_finish(error, RMM_ERR_OUT_OF_MEMORY);

  rmm_line* rows = rmm_arena_calloc(work, line_count, sizeof *rows);
  rmm_placed_text* pieces = rmm_arena_calloc(work, line_count, sizeof *pieces);
  rmm_status status = RMM_ERR_OUT_OF_MEMORY;

  if (rows && pieces) {
    for (size_t i = 0; i < line_count; i += 1) {
      pieces[i] = rmm_place_line(lines[i]);
      rows[i] = (rmm_line){pieces + i, 1};
    }

    status = rmm_text_passages(bands, band_count, rows, line_count, nullptr, 0,
                               out, nullptr);
  }

  rmm_arena_destroy(work);
  return rmm_finish(error, status);
}

/* A box with its input position, so a sort can stay stable. */
typedef struct {
  /* The box being ordered. */
  rmm_page_box box;
  /* Index of the box in the input. */
  size_t position;
} ordered_box;

/* qsort comparator ordering boxes by y0, with ties broken by original
 * position to keep the sort stable. */
static int vertical_order(const void* a, const void* b) {
  const ordered_box *x = a, *y = b;

  if (x->box.y0 != y->box.y0)
    return (x->box.y0 > y->box.y0) - (x->box.y0 < y->box.y0);

  return (x->position > y->position) - (x->position < y->position);
}

/* qsort comparator ordering boxes by (y0, x0). */
static int box_order(const void* a, const void* b) {
  const rmm_page_box *x = a, *y = b;

  if (x->y0 != y->y0) return (x->y0 > y->y0) - (x->y0 < y->y0);

  return (x->x0 > y->x0) - (x->x0 < y->x0);
}

/* Groups adjoining passages into blocks and returns their boxes; see text.h. */
rmm_status rmm_text_blocks(const rmm_marked_passage* passages, size_t count,
                           rmm_blocks** out, rmm_error* error) {
  if (!out || !rmm_array_valid(passages, count, sizeof *passages))
    return rmm_finish(error, RMM_ERR_INVALID_ARGUMENT);

  for (size_t i = 0; i < count; i += 1)
    if (!rmm_box_valid(passages[i].place))
      return rmm_finish(error, RMM_ERR_INVALID_ARGUMENT);

  rmm_arena *arena = rmm_arena_create(), *work = rmm_arena_create();
  rmm_status status = RMM_ERR_OUT_OF_MEMORY;

  if (!arena || !work) goto fail;

  rmm_blocks* result = rmm_arena_calloc(arena, 1, sizeof *result);
  rmm_page_box* blocks = rmm_arena_calloc(arena, count, sizeof *blocks);
  ordered_box* ordered = rmm_arena_calloc(work, count, sizeof *ordered);

  if (!result || !blocks || !ordered) goto fail;

  *result = (rmm_blocks){blocks, 0, arena};
  double max_gap = 0;

  for (size_t i = 0; i < count; i += 1) {
    rmm_page_box box = passages[i].place;
    ordered[i] = (ordered_box){box, i};
    max_gap = fmax(max_gap, (box.y1 - box.y0) * RMM_WITHIN_A_LINE);
  }

  qsort(ordered, count, sizeof *ordered, vertical_order);

  size_t active = 0;
  double bottom = -INFINITY;

  for (size_t i = 0; i < count; i += 1) {
    rmm_page_box grown = ordered[i].box;
    double gap = (grown.y1 - grown.y0) * RMM_WITHIN_A_LINE;

    /* Later passages start at or below this one. Even a chain of merges
     * cannot cross a gap wider than every incoming passage allows. */
    if (grown.y0 - bottom > max_gap) active = result->count;

    bottom = fmax(bottom, grown.y1);

    bool joining = true;

    while (joining) {
      joining = false;
      size_t apart = active;

      for (size_t j = active; j < result->count; j += 1) {
        rmm_page_box b = blocks[j];
        double distance = fmax(grown.y0 - b.y1, b.y0 - grown.y1);
        /* A zero-height passage has no gap of its own, so a block it
         * touches at that height is an overlap, not a miss. Without this
         * the same two passages group differently when their order is
         * reversed. Positive heights keep the strict gap test. */
        bool meets = distance < gap || (gap == 0 && distance == 0);

        if (meets && grown.x0 < b.x1 && b.x0 < grown.x1) {
          grown = rmm_box_union(grown, b);
          joining = true;
        } else
          blocks[apart++] = b;
      }

      result->count = apart;
    }

    if (!rmm_box_valid(grown)) {
      status = RMM_ERR_INVALID_ARGUMENT;
      goto fail;
    }

    blocks[result->count++] = grown;
  }

  qsort(blocks, result->count, sizeof *blocks, box_order);
  rmm_arena_destroy(work);
  *out = result;
  return rmm_finish(error, RMM_OK);
fail:
  rmm_arena_destroy(work);
  rmm_arena_destroy(arena);
  return rmm_finish(error, status);
}

/* What rmm_text_brought shares between matching lines to strips and
 * copying them into groups. */
typedef struct {
  /* Owns the result, which outlives the call. */
  rmm_arena* arena;
  /* The sheet lines being grouped. */
  const rmm_line* lines;
  /* Number of sheet lines. */
  size_t line_count;
  /* The mark strips, paired by index with numbered. */
  const rmm_mark_strip* strips;
  /* The band number of each strip. */
  const size_t* numbered;
  /* Number of strips that have a band number. */
  size_t paired;
  /* The result being filled. */
  rmm_readings* result;
  /* The result's groups, one per distinct band. */
  rmm_band_reading* groups;
  /* Group of each line, or SIZE_MAX when no strip owns it. */
  size_t* assignment;
  /* Strip that owns each assigned line. */
  size_t* chosen;
  /* Lines already copied into each group. */
  size_t* used;
  /* Groups keyed by band number. */
  slot_table bands;
  /* Each group's line array, writable while it is filled. */
  rmm_line** group_lines;
} brought_build;

/* What a probe of brought_build.bands compares against. */
typedef struct {
  /* The groups found so far. */
  const rmm_band_reading* groups;
  /* The band number being looked up. */
  size_t band;
} band_probe;

/* True if the group at index belongs to the probe's band. */
static bool has_band(const void* context, size_t index) {
  const band_probe* probe = context;
  return probe->groups[index].band == probe->band;
}

/* Assigns each line to the first strip whose sheet extent holds the line's
 * vertical middle, opening a group the first time a band appears, and
 * counts every group's lines. */
static void match_lines_to_strips(brought_build* b) {
  for (size_t i = 0; i < b->line_count; i += 1) {
    b->assignment[i] = SIZE_MAX;

    rmm_page_box box;

    if (!span(b->lines[i], &box)) continue;

    double middle = (box.y0 + box.y1) / 2;

    for (size_t j = 0; j < b->paired; j += 1) {
      rmm_page_box sheet = b->strips[j].in_sheet;

      if (!ordered(sheet) || !ordered(b->strips[j].on_page)) continue;
      if (!(sheet.y0 <= middle && middle <= sheet.y1)) continue;

      band_probe probe = {b->groups, b->numbered[j]};
      size_t slot = slot_table_find(b->bands, hash_number(b->numbered[j]),
                                    has_band, &probe);

      if (!b->bands.slots[slot]) {
        b->groups[b->result->count].band = b->numbered[j];
        b->bands.slots[slot] = ++b->result->count;
      }

      size_t group = b->bands.slots[slot] - 1;
      b->assignment[i] = group;
      b->chosen[i] = j;
      b->groups[group].line_count += 1;
      break;
    }
  }
}

/* Gives every group its line array, then copies each assigned line into its
 * group with the piece boxes mapped from the strip's sheet extent onto its
 * page extent. */
static rmm_status copy_groups(brought_build* b) {
  for (size_t i = 0; i < b->result->count; i += 1) {
    b->group_lines[i] = rmm_arena_calloc(b->arena, b->groups[i].line_count,
                                         sizeof **b->group_lines);

    if (!b->group_lines[i]) return RMM_ERR_OUT_OF_MEMORY;

    b->groups[i].lines = b->group_lines[i];
  }

  for (size_t i = 0; i < b->line_count; i += 1)
    if (b->assignment[i] != SIZE_MAX) {
      size_t group = b->assignment[i];
      rmm_line line = b->lines[i];
      rmm_mark_strip strip = b->strips[b->chosen[i]];
      size_t kept = 0;

      for (size_t j = 0; j < line.count; j += 1)
        kept += ordered(line.pieces[j].box);

      rmm_placed_text* pieces =
          rmm_arena_calloc(b->arena, kept, sizeof *pieces);

      if (!pieces) return RMM_ERR_OUT_OF_MEMORY;

      size_t at = 0;

      for (size_t j = 0; j < line.count; j += 1) {
        if (!ordered(line.pieces[j].box)) continue;

        rmm_placed_text* p = &pieces[at++];
        p->box = rmm_box_within(
            rmm_box_inside(line.pieces[j].box, strip.in_sheet), strip.on_page);

        if (!rmm_box_valid(p->box)) return RMM_ERR_INVALID_ARGUMENT;
        if (!copy_string(b->arena, line.pieces[j].text, &p->text))
          return RMM_ERR_OUT_OF_MEMORY;
      }

      b->group_lines[group][b->used[group]++] = (rmm_line){pieces, kept};
    }

  return RMM_OK;
}

/* Groups lines by the mark strip that owns them, mapping boxes from sheet to
 * page coordinates; see text.h. */
rmm_status rmm_text_brought(const rmm_line* lines, size_t line_count,
                            const rmm_mark_strip* strips, size_t strip_count,
                            const size_t* numbered, size_t number_count,
                            rmm_readings** out, rmm_error* error) {
  if (!out || !rmm_array_valid(strips, strip_count, sizeof *strips) ||
      !rmm_array_valid(numbered, number_count, sizeof *numbered))
    return rmm_finish(error, RMM_ERR_INVALID_ARGUMENT);

  rmm_status status = rmm_validate_lines(lines, line_count, nullptr);

  if (status != RMM_OK) return rmm_finish(error, status);

  size_t paired = strip_count < number_count ? strip_count : number_count;

  for (size_t i = 0; i < paired; i += 1)
    if (!rmm_box_valid(strips[i].on_page) || !rmm_box_valid(strips[i].in_sheet))
      return rmm_finish(error, RMM_ERR_INVALID_ARGUMENT);

  rmm_arena *arena = rmm_arena_create(), *work = rmm_arena_create();
  status = RMM_ERR_OUT_OF_MEMORY;

  if (!arena || !work) goto fail;

  brought_build b = {.arena = arena,
                     .lines = lines,
                     .line_count = line_count,
                     .strips = strips,
                     .numbered = numbered,
                     .paired = paired};
  b.result = rmm_arena_calloc(arena, 1, sizeof *b.result);

  /* Each group needs both a matching line and a numbered strip. */
  size_t max_groups = paired < line_count ? paired : line_count;
  b.groups = rmm_arena_calloc(arena, max_groups, sizeof *b.groups);
  b.assignment = rmm_arena_calloc(work, line_count, sizeof *b.assignment);
  b.chosen = rmm_arena_calloc(work, line_count, sizeof *b.chosen);
  b.used = rmm_arena_calloc(work, max_groups, sizeof *b.used);
  bool table = slot_table_create(work, max_groups, &b.bands);
  b.group_lines = rmm_arena_calloc(work, max_groups, sizeof *b.group_lines);

  if (!b.result || !b.groups || !b.assignment || !b.chosen || !b.used ||
      !table || !b.group_lines)
    goto fail;

  *b.result = (rmm_readings){b.groups, 0, arena};
  match_lines_to_strips(&b);
  status = copy_groups(&b);

  if (status != RMM_OK) goto fail;

  rmm_arena_destroy(work);
  *out = b.result;
  return rmm_finish(error, RMM_OK);
fail:
  rmm_arena_destroy(work);
  rmm_arena_destroy(arena);
  return rmm_finish(error, status);
}

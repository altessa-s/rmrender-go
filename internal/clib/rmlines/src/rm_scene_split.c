/* Copyright 2026 ALTESSA SOLUTIONS INC.
 * Use of this source code is governed by an MIT-style license that can be
 * found in the LICENSE file. */

/* Splitting scene tombstones.
 *
 * A scene tombstone with a deleted length above one stands for a run of
 * consecutive scalar IDs, and another item may name any of them as its left
 * or right neighbour. The scene walk resolves neighbours by exact ID, so a
 * run is cut into virtual tombstones at the IDs the other items name, and
 * only there: a run nobody names inside stays one item. */

#include <stdlib.h>

#include "rm_crdt.h"
#include "rm_scene.h"

/* Cuts from different authors belong to different counter ranges. Order by
 * author first so a search can stay within one range. */
static int compare_scene_cuts(const void* a, const void* b) {
  const rm_crdt_id* x = a;
  const rm_crdt_id* y = b;

  if (x->author != y->author) return (int)x->author - (int)y->author;

  return (x->counter > y->counter) - (x->counter < y->counter);
}

/* A span of counters of one author, with the item it came from. */
typedef struct scene_span_ref {
  /* First and last counter of the span. */
  uint64_t start, last;
  /* Index of the span's item before sorting. */
  uint32_t orig_idx;
  /* Author whose counters the span covers. */
  uint8_t author;
} scene_span_ref;

/* Order two span references by author, then by first counter. */
static int compare_scene_span_refs(const void* a, const void* b) {
  const scene_span_ref* x = a;
  const scene_span_ref* y = b;

  if (x->author != y->author) return (int)x->author - (int)y->author;
  if (x->start != y->start)
    return (x->start > y->start) - (x->start < y->start);
  if (x->last != y->last) return (x->last > y->last) - (x->last < y->last);

  return (x->orig_idx > y->orig_idx) - (x->orig_idx < y->orig_idx);
}

/* The working state of one split, shared by its three passes and released
 * in one place by `split_state_free`. */
typedef struct split_state {
  /* The scene whose items are split and replaced. */
  rmi_scene* scene;
  /* The scene's items as the blocks left them, and their number. */
  const rmi_scene_item* items;
  size_t count;
  /* Every ID another item names as a boundary, sorted by author and counter
   * with duplicates removed (`rm_crdt_id`). */
  rm_vec cuts;
  /* One component's items as text rows, rebuilt for each component. */
  rm_vec rows;
  /* One component's rows after the split, rebuilt for each component. */
  rm_vec parts;
  /* Every split piece of every component, as scene items. */
  rm_vec pool;
  /* The items' counter spans, sorted by author and first counter. */
  scene_span_ref* refs;
  /* For each original item, the index in `pool` of its first piece. */
  uint32_t* first_part;
  /* For each original item, how many pieces it was split into; zero for an
   * item kept whole. */
  uint32_t* part_count;
} split_state;

/* Release every buffer of `state`. The scene itself is not touched. */
static void split_state_free(split_state* state) {
  free(state->part_count);
  free(state->first_part);
  free(state->refs);
  rm_vec_free(&state->pool);
  rm_vec_free(&state->parts);
  rm_vec_free(&state->rows);
  rm_vec_free(&state->cuts);
}

/* Gather the boundaries the items name: the ID just past each left
 * neighbour and each right neighbour itself. They are sorted and
 * deduplicated in place, so `cuts.count` ends as the number of distinct
 * cuts. Out of memory is the only failure. */
static rm_status collect_cuts(split_state* state) {
  for (size_t k = 0; k < state->count; ++k) {
    rm_crdt_id left = state->items[k].left, right = state->items[k].right;

    if (!rm_crdt_equal(left, RM_CRDT_NONE) && left.counter < UINT64_MAX) {
      ++left.counter;

      if (!rm_vec_push(&state->cuts, &left)) return RM_ERR_OUT_OF_MEMORY;
    }

    if (!rm_crdt_equal(right, RM_CRDT_NONE) &&
        !rm_vec_push(&state->cuts, &right))
      return RM_ERR_OUT_OF_MEMORY;
  }

  rm_crdt_id* cut = state->cuts.data;
  size_t unique_cuts = 0;

  if (state->cuts.count > 0) {
    qsort(cut, state->cuts.count, sizeof *cut, compare_scene_cuts);

    for (size_t k = 0; k < state->cuts.count; ++k) {
      if (unique_cuts == 0 || !rm_crdt_equal(cut[unique_cuts - 1], cut[k])) {
        cut[unique_cuts++] = cut[k];
      }
    }
  }

  state->cuts.count = unique_cuts;
  return RM_OK;
}

/* The range of distinct cuts of `author` that fall inside
 * (`comp_start`, `comp_last`]: the first index in `*out_lo`, the number in
 * the return value. */
static size_t component_cuts(const split_state* state, uint8_t author,
                             uint64_t comp_start, uint64_t comp_last,
                             size_t* out_lo) {
  const rm_crdt_id* cut = state->cuts.data;
  size_t unique_cuts = state->cuts.count;
  size_t cut_lo = 0, cut_hi_bound = unique_cuts;

  while (cut_lo < cut_hi_bound) {
    size_t mid = cut_lo + (cut_hi_bound - cut_lo) / 2u;

    if (cut[mid].author < author ||
        (cut[mid].author == author && cut[mid].counter <= comp_start)) {
      cut_lo = mid + 1u;
    } else {
      cut_hi_bound = mid;
    }
  }

  size_t cut_hi = cut_lo;

  while (cut_hi < unique_cuts && cut[cut_hi].author == author &&
         cut[cut_hi].counter <= comp_last) {
    cut_hi += 1u;
  }

  *out_lo = cut_lo;
  return cut_hi - cut_lo;
}

/* Split the overlapping spans `refs[comp_lo, comp_hi)` at their `comp_cuts`
 * cuts starting at `cut_lo`, and add the pieces to the pool. A component
 * whose split would exceed its budget is counted as a block that would not
 * read and left whole. */
static rm_status split_component(split_state* state, size_t comp_lo,
                                 size_t comp_hi, size_t cut_lo,
                                 size_t comp_cuts) {
  const rmi_scene_item* items = state->items;
  const rm_crdt_id* cut = state->cuts.data;
  state->rows.count = 0;
  state->parts.count = 0;

  for (size_t k = comp_lo; k < comp_hi; ++k) {
    const rmi_scene_item* it = &items[state->refs[k].orig_idx];
    text_item row = {.id = it->id,
                     .left = it->left,
                     .right = it->right,
                     .deleted = it->deleted};

    if (!rm_vec_push(&state->rows, &row)) return RM_ERR_OUT_OF_MEMORY;
  }

  size_t comp_count = comp_hi - comp_lo;
  size_t base = comp_cuts <= SIZE_MAX - 16u ? comp_cuts + 16u : SIZE_MAX;
  size_t comp_budget =
      comp_count <= (SIZE_MAX - base) / 4u ? comp_count * 4u + base : SIZE_MAX;
  rm_status split_status = rm_split_text_runs_with_cuts(
      state->rows.data, state->rows.count, cut + cut_lo, comp_cuts, comp_budget,
      &state->parts);

  if (split_status == RM_ERR_OUT_OF_MEMORY) return RM_ERR_OUT_OF_MEMORY;

  if (split_status == RM_ERR_MALFORMED_PAGE) {
    rmi_scene_note_unread(state->scene,
                          "overlapping scene tombstones exceed split budget");
    return RM_OK;
  }

  for (size_t p = 0; p < state->parts.count; ++p) {
    const text_item* part = rm_vec_at(&state->parts, p);
    uint32_t orig_idx = state->refs[comp_lo + part->source].orig_idx;
    rmi_scene_item item = items[orig_idx];
    item.id = part->id;
    item.left = part->left;
    item.right = part->right;
    item.deleted = part->deleted;

    if (state->pool.count > UINT32_MAX) return RM_ERR_TOO_MANY_TO_NUMBER;

    if (state->part_count[orig_idx] == 0)
      state->first_part[orig_idx] = (uint32_t)state->pool.count;

    state->part_count[orig_idx] += 1;

    if (!rm_vec_push(&state->pool, &item)) return RM_ERR_OUT_OF_MEMORY;
  }

  return RM_OK;
}

/* Sort the items' spans, walk them as components of overlapping spans of one
 * author, and split each component that holds a multi-ID tombstone and has
 * a cut inside it. */
static rm_status expand_items(split_state* state) {
  size_t count = state->count;
  state->refs = calloc(count, sizeof *state->refs);
  state->first_part = calloc(count, sizeof *state->first_part);
  state->part_count = calloc(count, sizeof *state->part_count);

  if (!state->refs || !state->first_part || !state->part_count)
    return RM_ERR_OUT_OF_MEMORY;

  const rmi_scene_item* items = state->items;
  scene_span_ref* refs = state->refs;

  for (size_t k = 0; k < count; ++k) {
    refs[k] = (scene_span_ref){
        .start = items[k].id.counter,
        .last = rmi_span_last(items[k].id.counter, items[k].deleted),
        .orig_idx = (uint32_t)k,
        .author = items[k].id.author,
    };
  }

  qsort(refs, count, sizeof *refs, compare_scene_span_refs);

  for (size_t comp_lo = 0; comp_lo < count;) {
    uint8_t author = refs[comp_lo].author;
    uint64_t comp_start = refs[comp_lo].start;
    uint64_t comp_last = refs[comp_lo].last;
    size_t comp_hi = comp_lo + 1u;
    bool needs_split = items[refs[comp_lo].orig_idx].deleted > 1;

    while (comp_hi < count && refs[comp_hi].author == author &&
           refs[comp_hi].start <= comp_last) {
      if (refs[comp_hi].last > comp_last) comp_last = refs[comp_hi].last;
      if (items[refs[comp_hi].orig_idx].deleted > 1) needs_split = true;

      comp_hi += 1u;
    }

    size_t cut_lo = 0;
    size_t comp_cuts = needs_split ? component_cuts(state, author, comp_start,
                                                    comp_last, &cut_lo)
                                   : 0;

    if (comp_cuts > 0) {
      rm_status status =
          split_component(state, comp_lo, comp_hi, cut_lo, comp_cuts);

      if (status != RM_OK) return status;
    }

    comp_lo = comp_hi;
  }

  return RM_OK;
}

/* Replace the scene's items with the expansion: each item in its original
 * file order, as its pieces when it was split, so queries like
 * rm_highlighter_items stay order-preserving across unrelated tombstones. */
static rm_status reassemble(split_state* state) {
  rm_vec expanded;
  rm_vec_init(&expanded, sizeof(rmi_scene_item));
  const rmi_scene_item* pool = state->pool.data;

  for (size_t orig = 0; orig < state->count; ++orig) {
    if (state->part_count[orig] == 0) {
      if (!rm_vec_push(&expanded, &state->items[orig])) goto oom;
    } else {
      for (uint32_t k = 0; k < state->part_count[orig]; ++k) {
        if (!rm_vec_push(&expanded, &pool[state->first_part[orig] + k]))
          goto oom;
      }
    }
  }

  rm_vec_free(&state->scene->items);
  state->scene->items = expanded;
#ifdef RMLINES_TESTING
  rm_test_set_split_output_count(state->scene->items.count);
#endif
  return RM_OK;

oom:
  rm_vec_free(&expanded);
  return RM_ERR_OUT_OF_MEMORY;
}

/* A scene tombstone also reserves consecutive scalar IDs. Introduce virtual
 * tombstones only at the boundaries other items actually name. */
rm_status rmi_scene_split_tombstones(rmi_scene* ctx) {
  const rmi_scene_item* items = ctx->items.data;
  size_t count = ctx->items.count;
  size_t i = 0;

  while (i < count && items[i].deleted <= 1) ++i;

  if (i == count) return RM_OK;

  split_state state = {.scene = ctx, .items = items, .count = count};
  rm_vec_init(&state.cuts, sizeof(rm_crdt_id));
  rm_vec_init(&state.rows, sizeof(text_item));
  rm_vec_init(&state.parts, sizeof(text_item));
  rm_vec_init(&state.pool, sizeof(rmi_scene_item));
  rm_status status = collect_cuts(&state);

  if (status == RM_OK && state.cuts.count > 0) status = expand_items(&state);
  if (status == RM_OK && state.cuts.count > 0) status = reassemble(&state);

  split_state_free(&state);
  return status;
}

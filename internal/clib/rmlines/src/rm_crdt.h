/* Copyright 2026 ALTESSA SOLUTIONS INC.
 * Use of this source code is governed by an MIT-style license that can be
 * found in the LICENSE file. */

/* CRDT sequence ordering, run splitting, and scene tree state. */

#ifndef RM_CRDT_H
#define RM_CRDT_H

#include "rm_support.h"

/* ------------------------------------------------------------------ */
/* Text CRDT records                                                   */
/* ------------------------------------------------------------------ */

/* One item of text: its own identifier, its neighbours in the CRDT list and
 * the characters themselves. The characters get identifiers running on from
 * the item's identifier. */
typedef struct text_item {
  /* Physical root index before splitting, original row index afterwards. */
  size_t source;
  /* Whether this item is a piece split off a longer row. */
  bool fragment;
  bool shared; /* This fragment also occurs in another RootText. */
  rm_crdt_id id;
  /* Id of the item this one was inserted after. */
  rm_crdt_id left;
  /* Id of the item this one was inserted before. */
  rm_crdt_id right;
  /* The item's characters, or the marker's string. */
  rm_str text;

  /* How many characters this record deletes. Deleted characters keep their
   * identifiers, so the next record's `left` counts past them. */
  uint32_t deleted;
  /* Number of consecutive counters the row spans, when it is a compact run. */
  uint64_t opaque_span;

  /* The code a record carries when it is not text but a marker — any value
   * but nought; absent for text. 1 bold on, 2 bold off, 3 italic on, 4 italic
   * off: odd switches on and even switches off — but not one pair for every
   * purpose, or italic would use the same two numbers as bold. 5 and 6 open
   * and close a link, and the opening record's string is the address.
   * 0xFFFFFFFF is an image in the flow of the text, and its string is the
   * `{UUID}` key of the image's row in block 0x0E.
   *
   * Whatever its string, a marker takes exactly one identifier: the address
   * of a link adds no characters to the text. */
  bool has_marker;
  /* The marker code, valid when has_marker is set. */
  uint32_t marker;
} text_item;

/* A compact row can own several consecutive counters. Split where another
 * item names an interior position before resolving the neighbours. */
uint64_t rmi_text_item_span(const text_item* item);
/* Split rows at the given cut ids into at most max_parts pieces. */
rm_status rm_split_text_runs_with_cuts(const text_item* rows, size_t count,
                                       const rm_crdt_id* cuts, size_t cut_count,
                                       size_t max_parts, rm_vec* parts);
/* Supply count slots for row_ends to align overlapping roots and cache
 * the final counter of each original row for cross-root links. */
rm_status rmi_split_root_runs(const text_item* rows, size_t count,
                              uint64_t* row_ends, rm_vec* parts);
/* Split rows into runs and check the result for consistency. */
rm_status rm_split_text_runs_checked(const text_item* rows, size_t count,
                                     rm_vec* parts);
/* Split rows into runs, returning false on allocation failure. */
bool rm_split_text_runs(const text_item* rows, size_t count, rm_vec* parts);
/* Fills *out with the indices of items in reading order. Sets *cycle, when
 * given, if the neighbour links loop. Returns false on allocation failure. */
bool rm_text_record_order(const text_item* items, size_t count, uint32_t** out,
                          bool* cycle);

/* The id of the root of every CRDT tree. */
constexpr rm_crdt_id RM_CRDT_ROOT = {.counter = 1, .author = 0};

/* ------------------------------------------------------------------ */
/* Scene CRDT items & tree state                                       */
/* ------------------------------------------------------------------ */

/* What kind of thing a scene item is. */
typedef enum : int {
  /* An item that was deleted and only keeps its place. */
  ITEM_TOMBSTONE,
  /* A pen stroke. */
  ITEM_STROKE,
  /* A group node. */
  ITEM_GROUP,
  /* A placed image. */
  ITEM_IMAGE,
  /* A highlighter mark. */
  ITEM_GLYPH
} rmi_item_kind;

/* One item of a node's list of children. Strokes, images, highlights and
 * child groups share the list. Keep the tombstones while ordering it because
 * a later record may hang its left link on one. */
typedef struct rmi_scene_item {
  /* The node whose child list holds the item. */
  rm_crdt_id parent;
  /* The item's own id. */
  rm_crdt_id id;
  /* Ids of the neighbours the item was inserted between. */
  rm_crdt_id left, right;

  /* The number of records deleted here. A zero leaves the chain position
   * intact even when the block carries no drawable value. */
  uint32_t deleted;
  /* What the item is. */
  rmi_item_kind kind;
  /* Whether the item only fixes a position and draws nothing. */
  bool placement_only;
  /* Offset of the item's block in the file. */
  size_t block_start;
  /* The payload that goes with the kind. */
  union {
    /* The stroke, for ITEM_STROKE. */
    rm_stroke stroke;
    /* The highlight, for ITEM_GLYPH. */
    rm_highlight glyph;
  };
  /* The group node the item names, for ITEM_GROUP. */
  rm_crdt_id group;

  /* The opaque key of an image's attachment, pointing into the file's own
   * bytes, and the four vertices. */
  const uint8_t* image_key;
  /* The four corners of a placed image. */
  rm_image_vertex vertices[4];
} rmi_scene_item;

/* One record of the scene tree (0x01): a node entering or leaving. Applied in
 * file order, these are the one authority on which layers exist — 0x02 and
 * 0x04 both survive a layer's deletion. */
typedef struct rmi_tree_event {
  /* The node the record concerns. */
  rm_crdt_id node;
  /* Whether the record puts the node into the tree. */
  bool in_tree;

  /* Where the record puts the node (tag 4) — read only for a node going in;
   * `has_parent` false when the record names no parent. */
  bool has_parent;
  /* The node's parent, valid when has_parent is set. */
  rm_crdt_id parent;
} rmi_tree_event;

/* The scene tree as its records leave it, applied in file order: the nodes
 * taken out, and the parent each node in the tree was last put under. */
typedef struct rmi_tree_state {
  /* At first the table records explicit removals, including placement under
   * (0, 0). The tree walk extends it to descendants and stale root links. A
   * page with no placement records can still draw its groups. */
  rm_idmap removed;

  /* node -> index into `events` of the record that last put it under a
   * parent. The record's place and not the parent itself: an identifier is
   * wider than the map's value. */
  rm_idmap placed_by;
  /* The records the state was built from. */
  const rmi_tree_event* events;
  /* Whether some record places a node directly under the root. */
  bool has_root_placements;
} rmi_tree_state;

/* Replay tree records before following group links. Old links can survive a
 * move or a deletion. */
bool rmi_tree_state_build(const rmi_tree_event* events, size_t event_count,
                          rmi_tree_state* out);
/* Release the memory held by the tree state. */
void rmi_tree_state_free(rmi_tree_state* tree);
/* Look up the parent a node was last placed under. */
bool rmi_tree_parent_of(const rmi_tree_state* tree, rm_crdt_id node,
                        rm_crdt_id* out);
/* Whether a node is currently placed under the given parent. */
bool rmi_tree_links(const rmi_tree_state* tree, rm_crdt_id parent,
                    rm_crdt_id child);
/* Collect the items that are reachable from the root through live links. */
bool rmi_tree_reachable_from_root(const rmi_scene_item* items,
                                  size_t item_count, const rmi_tree_state* tree,
                                  rm_idmap* out_reachable);
/* Mark the subtrees below removed nodes as removed too. */
bool rmi_removed_subtrees(const rmi_scene_item* items, size_t item_count,
                          rmi_tree_state* tree);
/* Order the items at the given indices as the CRDT chain of siblings. */
uint32_t* rmi_chain_order(const uint32_t* indices, size_t count,
                          const rmi_scene_item* items, size_t* out_count);

/* Count visits and generated fragments so tests can check work on long runs
 * without timing a parse. */
#ifdef RMLINES_TESTING
/* Reset the count of chain ordering calls. */
void rm_test_reset_chain_order_calls(void);
/* Return the number of chain ordering calls since the reset. */
size_t rm_test_chain_order_calls(void);
/* Return the number of fragments the last split produced. */
size_t rm_test_split_output_count(void);
/* Set the limit on fragments a split may produce. */
void rm_test_set_split_output_count(size_t count);
/* Return the number of visits the last run split made. */
size_t rm_test_run_split_visits(void);
#endif

#endif /* RM_CRDT_H */

// Copyright (C) 2020-2026 Andy Kurnia.

// usage:
// define XWG_NODE_T KwgNode
// define XWG_NAME kwg
// include
// undef XWG_NAME
// undef XWG_NODE_T

#include "generic_xwg_check.c"

#define XWG_DUMP GENERIC_CONCAT(dump_, XWG_NAME)
#define XWG_HOLDS_TILE_0 GENERIC_CONCAT(holds_tile_0_, XWG_NAME)
#define XWG_CHECK GENERIC_CONCAT(check_, XWG_NAME)
#define XWG_DO_LANG GENERIC_CONCAT(do_lang_r, XWG_NAME)

// tile 0 is written zero_label: under the gaddag's root it is the turnaround,
// "@" as read writes it; under the dawg's root it is the blank, by its label.
// a list is taken in tile order, as read takes it, whatever order a reordered
// graph holds it in, and one of no words by word_counts is skipped
void XWG_DUMP(XWG_NODE_T *nodes, const uint32_t word_counts[static 1], VecChar *word, uint32_t root_p, Tile tileset[static 1], const char *zero_label) {
  VecDumpList lists = vecDumpList_new(); // those the word is inside
  if (root_p) vecDumpList_push(&lists, &(DumpList){ .p = root_p, .prev_tile = -1, .word_len = word->len });
  while (lists.len) {
    DumpList *list = &lists.ptr[lists.len - 1];
    word->len = list->word_len;
    uint32_t p = 0;
    for (uint32_t q = list->p; ; ++q) {
      if (nodes[q].c > list->prev_tile && (!p || nodes[q].c < nodes[p].c)) p = q;
      if (nodes[q].e) break;
    }
    if (!p) {
      --lists.len;
      continue;
    }
    list->prev_tile = nodes[p].c;
    const char *label = tileset[nodes[p].c].label;
    if (!nodes[p].c) label = zero_label;
    size_t label_len = strlen(label);
    size_t len = word->len + label_len;
    vecChar_ensure_cap(word, len);
    memcpy(word->ptr + word->len, label, label_len);
    word->len = len;
    if (nodes[p].d) printf("%.*s\n", (int)len, word->ptr);
    if (nodes[p].p && word_counts[nodes[p].p]) vecDumpList_push(&lists, &(DumpList){ .p = nodes[p].p, .prev_tile = -1, .word_len = len });
  }
  vecDumpList_free(&lists);
}

// whether the list at p, or one under it, holds tile 0; each list once
static bool XWG_HOLDS_TILE_0(XWG_NODE_T *nodes, uint32_t p, bool seen[static 1]) {
  VecU32 lists = vecU32_new(); // still to look in
  vecU32_push(&lists, &p);
  bool holds = false;
  while (lists.len && !holds) {
    p = lists.ptr[--lists.len];
    if (seen[p]) continue;
    seen[p] = true;
    for (; ; ++p) {
      if (!nodes[p].c) holds = true;
      uint32_t arc = nodes[p].p;
      if (arc && !seen[arc]) vecU32_push(&lists, &arc);
      if (nodes[p].e) break;
    }
  }
  vecU32_free(&lists);
  return holds;
}

bool XWG_DO_LANG(const char *in, Tile tileset[static 1], size_t tileset_len, ptrdiff_t root, bool blanks) {
  bool errored = false;
  bool defer_free_file_content = false;
  bool defer_free_word_counts = false;
  bool defer_free_seen = false;
  bool defer_free_word = false;
  size_t file_size;
  uint8_t *file_content = read_all(in, &file_size, 0); if (!file_content) goto errored; defer_free_file_content = true;
  if (is_big_endian()) swap_bytes_32(file_content, file_size);
  XWG_NODE_T *nodes = (XWG_NODE_T *)file_content;
  uint32_t *word_counts;
  if (!XWG_CHECK(nodes, file_size, &word_counts)) goto errored;
  defer_free_word_counts = true;
  size_t num_nodes = file_size / sizeof(XWG_NODE_T);
  // a tile past these tiles has no label to write
  for (size_t i = 0; i < num_nodes; ++i) {
    if (nodes[i].c >= tileset_len) {
      fprintf(stderr, "the word graph has tile %u, past these %zu tiles\n", (unsigned)nodes[i].c, tileset_len);
      goto errored;
    }
  }
  // a graph of one node (an empty dawg) has no node 1, so no gaddag; read
  // refuses to read one too
  if ((size_t)root >= num_nodes) {
    fputs("the word graph has no gaddag: it is one node\n", stderr);
    goto errored;
  }
  // under the dawg's root tile 0 is a blank, read only with --blanks (read's
  // rule), so it is refused before a word is written
  bool *seen = NULL;
  if (!root && !blanks && nodes[0].p) {
    seen = malloc_or_die(num_nodes * sizeof(bool)); defer_free_seen = true;
    memset(seen, 0, num_nodes * sizeof(bool));
    if (XWG_HOLDS_TILE_0(nodes, nodes[0].p, seen)) {
      fputs("the dawg holds a blank (tile 0): read it with --blanks\n", stderr);
      goto errored;
    }
  }
  VecChar word = vecChar_new(); defer_free_word = true;
  XWG_DUMP(nodes, word_counts, &word, nodes[root].p, tileset, root ? "@" : tileset[0].label);
  goto cleanup;
errored: errored = true;
cleanup:
  if (defer_free_word) vecChar_free(&word);
  if (defer_free_seen) free(seen);
  if (defer_free_word_counts) free(word_counts);
  if (defer_free_file_content) free(file_content);
  return !errored;
}

#undef XWG_DO_LANG
#undef XWG_CHECK
#undef XWG_HOLDS_TILE_0
#undef XWG_DUMP

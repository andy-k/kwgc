// Copyright (C) 2020-2026 Andy Kurnia.

// usage:
// define XWG_NODE_T KwgNode
// define XWG_NAME kwg
// include
// undef XWG_NAME
// undef XWG_NODE_T

#define XWG_COUNT_WORDS_AT GENERIC_CONCAT(count_words_at_, XWG_NAME)
#define XWG_CHECK GENERIC_CONCAT(check_, XWG_NAME)

// the words from p, as wolges counts them (kwg.rs count_words): each node
// once, and a node met again while it is being counted is a loop. the nodes
// begun wait in begun, however long the words
#define XWG_COUNTING ((uint32_t)~0)
#define XWG_NO_WORDS ((uint32_t)~1)
static bool XWG_COUNT_WORDS_AT(XWG_NODE_T *nodes, uint32_t word_counts[static 1], VecU32 begun[static 1], uint32_t p) {
  if (word_counts[p]) return true;
  word_counts[p] = XWG_COUNTING;
  vecU32_push(begun, &p);
  while (begun->len) {
    p = begun->ptr[begun->len - 1];
    uint32_t below[2] = { nodes[p].p, nodes[p].e ? 0 : p + 1 };
    uint64_t sum = nodes[p].d;
    bool waits = false;
    for (int i = 0; i < 2 && !waits; ++i) {
      uint32_t q = below[i];
      if (!q) continue;
      if (word_counts[q] == XWG_COUNTING) {
        fprintf(stderr, "the word graph loops back to node %u\n", q);
        return false;
      }
      if (!word_counts[q]) {
        word_counts[q] = XWG_COUNTING;
        vecU32_push(begun, &q);
        waits = true;
      } else if (word_counts[q] != XWG_NO_WORDS) {
        sum += word_counts[q];
      }
    }
    if (waits) continue;
    if (sum >= XWG_NO_WORDS) {
      fputs("the word graph holds too many words to count\n", stderr);
      return false;
    }
    word_counts[p] = sum ? (uint32_t)sum : XWG_NO_WORDS;
    --begun->len;
  }
  return true;
}

// a word graph as wolges loads one before read reads it (kwg.rs
// from_bytes_alloc, count_words_alloc): whole nodes, at least one; every arc
// inside; the last node ends its run; no walk loops. its word counts go to
// *counts if counts is not NULL, for the caller to free.
static bool XWG_CHECK(XWG_NODE_T *nodes, size_t file_size, uint32_t **counts) {
  if (!file_size || file_size % sizeof(XWG_NODE_T)) {
    fprintf(stderr, "a word graph of %zu bytes is not whole nodes\n", file_size);
    return false;
  }
  size_t num_nodes = file_size / sizeof(XWG_NODE_T);
  uint32_t max_arc_index = 0;
  for (size_t p = 0; p < num_nodes; ++p) {
    if (nodes[p].p > max_arc_index) max_arc_index = nodes[p].p;
  }
  if (max_arc_index >= num_nodes) {
    fprintf(stderr, "the word graph points to node %u, past its %zu nodes\n", max_arc_index, num_nodes);
    return false;
  }
  if (!nodes[num_nodes - 1].e) {
    fputs("the word graph's last node does not end its run\n", stderr);
    return false;
  }
  uint32_t *word_counts = malloc_or_die(num_nodes * sizeof(uint32_t));
  memset(word_counts, 0, num_nodes * sizeof(uint32_t));
  bool ok = true;
  VecU32 begun = vecU32_new();
  for (size_t p = num_nodes; ok && p-- > 0; ) ok = XWG_COUNT_WORDS_AT(nodes, word_counts, &begun, (uint32_t)p);
  vecU32_free(&begun);
  for (size_t p = 0; p < num_nodes; ++p) {
    if (word_counts[p] == XWG_NO_WORDS) word_counts[p] = 0;
  }
  if (ok && counts) {
    *counts = word_counts;
  } else {
    free(word_counts);
  }
  return ok;
}

#undef XWG_NO_WORDS
#undef XWG_COUNTING
#undef XWG_CHECK
#undef XWG_COUNT_WORDS_AT

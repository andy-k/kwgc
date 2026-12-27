// Copyright (C) 2020-2027 Andy Kurnia.

#include <arpa/inet.h>
#include <getopt.h>
#include <inttypes.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

typedef enum {
    BuildLayout_Legacy,
    BuildLayout_Magpie,
    BuildLayout_MagpieMerged,
    BuildLayout_Experimental,
    BuildLayout_Wolges,
} BuildLayout;

// endian helpers

bool is_big_endian(void) {
  return htons(1) == 1;
}

void swap_bytes_32(uint8_t *p, size_t size_in_bytes) {
  uint8_t t;
  for (size_t i = 3; i < size_in_bytes; i += 4) {
    t = p[i], p[i] = p[i - 3], p[i - 3] = t;
    t = p[i - 1], p[i - 1] = p[i - 2], p[i - 2] = t;
  }
}

// time helpers

bool time_goes_to_stderr = false;

struct timeval now(void) {
  struct timeval tv;
  if (!gettimeofday(&tv, NULL)) return tv;
  return (struct timeval){
    .tv_sec = 0,
    .tv_usec = 0,
  };
}

int fprint_dur_us(FILE *fp, struct timeval tv_end, struct timeval tv_start) {
  int64_t dur_sec = tv_end.tv_sec - tv_start.tv_sec;
  int32_t dur_usec = tv_end.tv_usec - tv_start.tv_usec;
  if (dur_usec < 0) {
    dur_usec += 1000000;
    --dur_sec;
  }
  return fprintf(fp, "%" PRId64 ".%06d", dur_sec, dur_usec);
}

// malloc helpers

#include "alloc.c"

// generic vec types

#define VEC_ELT_NAME Byte
#define VEC_ELT_T uint8_t
#include "generic_vec.c"
#undef VEC_ELT_T
#undef VEC_ELT_NAME

#define VEC_ELT_NAME U32
#define VEC_ELT_T uint32_t
#include "generic_vec.c"
#undef VEC_ELT_T
#undef VEC_ELT_NAME

#define VEC_ELT_NAME Char
#define VEC_ELT_T char
#include "generic_vec.c"
#undef VEC_ELT_T
#undef VEC_ELT_NAME

// tile-label-specific

#include "tiles.c"

// parser

typedef struct {
  uint32_t ofs; // assume no overflow.
  uint32_t len;
} OfsLen;

#define VEC_ELT_NAME OfsLen
#define VEC_ELT_T OfsLen
#include "generic_vec.c"
#undef VEC_ELT_T
#undef VEC_ELT_NAME

// a key to sort by and what it carries.
typedef struct {
  uint64_t key;
  uint32_t index;
  uint32_t aux;
} Keyed;

#define KEYED_DIGIT_BITS 8
#define KEYED_NUM_DIGITS ((int)(sizeof(uint64_t) * CHAR_BIT / KEYED_DIGIT_BITS))
#define KEYED_RADIX (1 << KEYED_DIGIT_BITS)

// sort by key, ascending, keeping the order of equal keys: a radix sort, a
// digit a pass from the lowest, skipping a digit all the keys share. scratch
// holds as many.
static void keyed_sort(Keyed v[static 1], Keyed scratch[static 1], size_t n) {
  size_t (*counts)[KEYED_RADIX] = malloc_or_die(KEYED_NUM_DIGITS * sizeof(*counts));
  memset(counts, 0, KEYED_NUM_DIGITS * sizeof(*counts));
  for (size_t i = 0; i < n; ++i) {
    uint64_t key = v[i].key;
    for (int d = 0; d < KEYED_NUM_DIGITS; ++d) {
      ++counts[d][(key >> (d * KEYED_DIGIT_BITS)) & (KEYED_RADIX - 1)];
    }
  }
  Keyed *src = v;
  Keyed *dst = scratch;
  for (int d = 0; d < KEYED_NUM_DIGITS; ++d) {
    size_t *count = counts[d];
    if (n && count[(src[0].key >> (d * KEYED_DIGIT_BITS)) & (KEYED_RADIX - 1)] == n) continue;
    size_t start = 0;
    for (size_t b = 0; b < KEYED_RADIX; ++b) {
      size_t c = count[b];
      count[b] = start;
      start += c;
    }
    for (size_t i = 0; i < n; ++i) {
      dst[count[(src[i].key >> (d * KEYED_DIGIT_BITS)) & (KEYED_RADIX - 1)]++] = src[i];
    }
    Keyed *t = src;
    src = dst;
    dst = t;
  }
  if (src != v) memcpy(v, src, n * sizeof(Keyed));
  free(counts);
}

// qc = qsort comparator

// a word's tiles, ascending, by insertion: a word has few.
static inline void sort_tiles(uint8_t tiles[], uint32_t len) {
  for (uint32_t i = 1; i < len; ++i) {
    uint8_t t = tiles[i];
    uint32_t j = i;
    for (; j > 0 && tiles[j - 1] > t; --j) tiles[j] = tiles[j - 1];
    tiles[j] = t;
  }
}

uint8_t *qc_ref_tiles_bytes; // temp global, do not free().
int qc_tiles_slices(const void *a, const void *b) {
  OfsLen aol = *(OfsLen *)a;
  OfsLen bol = *(OfsLen *)b;
  uint32_t min_len = aol.len < bol.len ? aol.len : bol.len;
  int mc = memcmp(qc_ref_tiles_bytes + aol.ofs, qc_ref_tiles_bytes + bol.ofs, min_len);
  if (mc) return mc;
  if (min_len < bol.len) return -1;
  if (min_len < aol.len) return 1;
  return 0;
}

static inline bool eql_tiles_slices(OfsLen *a, OfsLen *b) {
  return a->len == b->len && !memcmp(qc_ref_tiles_bytes + a->ofs, qc_ref_tiles_bytes + b->ofs, a->len);
}

// append-only list of words.

typedef struct {
  VecOfsLen tiles_slices;
  VecByte tiles_bytes;
} Wordlist;

static inline Wordlist wordlist_new(void) {
  return (Wordlist){
      .tiles_slices = vecOfsLen_new(),
      .tiles_bytes = vecByte_new(),
    };
}

static inline void wordlist_free(Wordlist self[static 1]) {
  vecByte_free(&self->tiles_bytes);
  vecOfsLen_free(&self->tiles_slices);
}

// whether an OfsLen can say where a word is, in the words' bytes and in
// other_len more
static bool offsets_fit(Wordlist self[static 1], uint64_t other_len) {
  if (self->tiles_bytes.len <= UINT32_MAX && other_len <= UINT32_MAX && self->tiles_slices.len < UINT32_MAX) return true;
  fputs("the words have too many tiles in all\n", stderr);
  return false;
}

#define WORD_KEY_LEN ((uint32_t)sizeof(uint64_t))

// a word's first tiles, big-endian, 0 past its last: keys in this order
// are in the words' order, and words of equal keys are told apart by
// qc_tiles_slices.
static inline uint64_t word_key(uint8_t tiles[static 1], uint32_t len) {
  uint64_t key = 0;
  for (uint32_t i = 0; i < WORD_KEY_LEN; ++i) key = (key << CHAR_BIT) | (i < len ? tiles[i] : 0);
  return key;
}

static inline void wordlist_sort(Wordlist self[static 1]) {
  qc_ref_tiles_bytes = self->tiles_bytes.ptr;
  size_t n = self->tiles_slices.len;
  OfsLen *slices = self->tiles_slices.ptr;
  Keyed *keyed = malloc_or_die((n + 1) * sizeof(Keyed));
  bool is_sorted = true;
  for (size_t i = 0; i < n; ++i) {
    keyed[i] = (Keyed){
        .key = word_key(self->tiles_bytes.ptr + slices[i].ofs, slices[i].len),
        .index = slices[i].ofs,
        .aux = slices[i].len,
      };
    if (i > 0 && is_sorted && (keyed[i].key < keyed[i - 1].key ||
          (keyed[i].key == keyed[i - 1].key && qc_tiles_slices(&slices[i - 1], &slices[i]) > 0))) {
      is_sorted = false;
    }
  }
  if (!is_sorted) {
    Keyed *scratch = malloc_or_die((n + 1) * sizeof(Keyed));
    keyed_sort(keyed, scratch, n);
    free(scratch);
    for (size_t i = 0; i < n; ++i) {
      slices[i] = (OfsLen){
          .ofs = keyed[i].index,
          .len = keyed[i].aux,
        };
    }
    // words of equal keys, by their tiles.
    for (size_t i = 0; i < n; ) {
      size_t j = i + 1;
      while (j < n && keyed[j].key == keyed[i].key) ++j;
      if (j - i > 1) qsort(slices + i, j - i, sizeof(OfsLen), qc_tiles_slices);
      i = j;
    }
  }
  free(keyed);
}

static inline void wordlist_dedup(Wordlist self[static 1]) {
  size_t r = 1;
  while (r < self->tiles_slices.len && !eql_tiles_slices(&self->tiles_slices.ptr[r], &self->tiles_slices.ptr[r - 1])) ++r;
  if (r < self->tiles_slices.len) {
    // [r] == [r-1]
    size_t w = r;
    while (++r < self->tiles_slices.len) {
      if (!eql_tiles_slices(&self->tiles_slices.ptr[r], &self->tiles_slices.ptr[w - 1])) {
        memcpy(&self->tiles_slices.ptr[w], &self->tiles_slices.ptr[r], sizeof(OfsLen));
        ++w;
      }
    }
    self->tiles_slices.len = w;
  }
}

// kwg builder

// unconfirmed entries.
typedef struct {
   uint32_t arc_index; // refers to states. should only need 22 bits.
   uint8_t tile;
   bool accepts;
} KwgcTransition;

#define VEC_ELT_NAME KwgcTransition
#define VEC_ELT_T KwgcTransition
#include "generic_vec.c"
#undef VEC_ELT_T
#undef VEC_ELT_NAME

typedef struct {
  VecKwgcTransition transitions; // Vec<kwgc_transition>
  VecU32 indexes; // Vec<uint32_t>
} KwgcTransitionStack;

static inline KwgcTransitionStack kwgc_transition_stack_new(void) {
  return (KwgcTransitionStack){
    .transitions = vecKwgcTransition_new(),
    .indexes = vecU32_new(),
  };
}

static inline void kwgc_transition_stack_free(KwgcTransitionStack self[static 1]) {
  vecU32_free(&self->indexes);
  vecKwgcTransition_free(&self->transitions);
}

static inline void kwgc_transition_stack_push(KwgcTransitionStack self[static 1], uint8_t tile) {
  vecKwgcTransition_push(&self->transitions, &(KwgcTransition){
      .arc_index = 0, // filled up later
      .tile = tile,
      .accepts = false,
    });
  uint32_t len = self->transitions.len;
  vecU32_push(&self->indexes, &len);
}

typedef struct {
  uint32_t arc_index; // refers to states.
  uint32_t next_index; // refers to states.
  uint8_t tile;
  bool accepts;
} KwgcState;

#define VEC_ELT_NAME KwgcState
#define VEC_ELT_T KwgcState
#include "generic_vec.c"
#undef VEC_ELT_T
#undef VEC_ELT_NAME

// the whole state in one u64: the table's Fibonacci hashing mixes it.
static inline uint64_t kwgc_state_hash(KwgcState self[static 1]) {
  uint64_t tile_accepts = ((uint64_t)self->tile << 1) | self->accepts;
  return ((uint64_t)self->arc_index | ((uint64_t)self->next_index << 32)) ^
    ((tile_accepts >> 8) | (tile_accepts << 56));
}

static inline bool kwgc_state_eql(KwgcState a[static 1], KwgcState b[static 1]) {
#ifndef __clang__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
#endif
  return a->tile == b->tile &&
    a->accepts == b->accepts &&
    a->arc_index == b->arc_index &&
    a->next_index == b->next_index;
#ifndef __clang__
#pragma GCC diagnostic pop
#endif
}

#define KHM_K_NAME KwgcState
#define KHM_K_T KwgcState
#define KHM_K_HASHFUNC kwgc_state_hash
#define KHM_K_EQLFUNC kwgc_state_eql
#define KHM_V_NAME U32
#define KHM_V_T uint32_t
#include "generic_khm.c"
#undef KHM_V_T
#undef KHM_V_NAME
#undef KHM_K_EQLFUNC
#undef KHM_K_HASHFUNC
#undef KHM_K_T
#undef KHM_K_NAME

// for each i > 0, states[i].arc_index < i and states[i].next_index < i.
// this ensures states is already a topologically sorted DAG.
typedef struct {
  VecKwgcState states;
  KhmKwgcStateU32 states_finder;
} KwgcStateMaker;

// room for expected_len states before the finder grows.
static inline KwgcStateMaker kwgc_state_maker_new(size_t expected_len) {
  return (KwgcStateMaker){
      .states = vecKwgcState_new(),
      .states_finder = khmKwgcStateU32_new_for_len(expected_len),
    };
}

static inline void kwgc_state_maker_free(KwgcStateMaker self[static 1]) {
  khmKwgcStateU32_free(&self->states_finder);
  vecKwgcState_free(&self->states);
}

static inline uint32_t kwgc_state_maker_make_state(KwgcStateMaker self[static 1], VecKwgcTransition node_transitions[static 1], size_t target_len) {
  uint32_t ret = 0;
  for (size_t i = node_transitions->len; i-- > target_len; ) {
    KwgcTransition *node_transition = &node_transitions->ptr[i];
    KwgcState state = {
        .arc_index = node_transition->arc_index,
        .next_index = ret,
        .tile = node_transition->tile,
        .accepts = node_transition->accepts,
      };
    uint32_t new_index = (uint32_t)self->states.len;
    ret = *khmKwgcStateU32_get_or_set(&self->states_finder, &state, &new_index);
    if (ret == new_index) vecKwgcState_push(&self->states, &state);
  }
  return ret;
}

static inline void kwgc_transition_stack_pop(KwgcTransitionStack self[static 1], KwgcStateMaker state_maker[static 1]) {
  size_t start_of_batch = (size_t)self->indexes.ptr[--self->indexes.len];
  uint32_t new_arc_index = kwgc_state_maker_make_state(state_maker, &self->transitions, start_of_batch);
  self->transitions.ptr[start_of_batch - 1].arc_index = new_arc_index;
  self->transitions.len = start_of_batch;
}

// in the gaddag phase, a word that ends at a turnaround (tile 0) is followed,
// past its len, by the index of the dawg's node it points to.
static inline uint32_t kwgc_state_maker_make_dawg(KwgcStateMaker self[static 1], Wordlist sorted_machine_words[static 1], bool is_gaddag_phase) {
  KwgcTransitionStack transition_stack = kwgc_transition_stack_new();
  for (size_t machine_word_index = 0; machine_word_index < sorted_machine_words->tiles_slices.len; ++machine_word_index) {
    OfsLen *this_word = &sorted_machine_words->tiles_slices.ptr[machine_word_index];
    uint32_t prefix_len = 0;
    if (machine_word_index > 0) {
      OfsLen *prev_word = &sorted_machine_words->tiles_slices.ptr[machine_word_index - 1];
      uint32_t prev_word_len = transition_stack.indexes.len; // this can be one less than prev_word->len for gaddag.
      uint32_t min_word_len = prev_word_len < this_word->len ? prev_word_len : this_word->len;
      while (prefix_len < min_word_len &&
          sorted_machine_words->tiles_bytes.ptr[prev_word->ofs + prefix_len] ==
          sorted_machine_words->tiles_bytes.ptr[this_word->ofs + prefix_len])
        ++prefix_len;
      for (uint32_t i = prefix_len; i < prev_word_len; ++i) {
        kwgc_transition_stack_pop(&transition_stack, self);
      }
    }
    for (uint32_t i = prefix_len; i < this_word->len; ++i) {
      kwgc_transition_stack_push(&transition_stack, sorted_machine_words->tiles_bytes.ptr[this_word->ofs + i]);
    }
    if (is_gaddag_phase && !sorted_machine_words->tiles_bytes.ptr[this_word->ofs + this_word->len - 1]) {
      --transition_stack.indexes.len;
      // gaddag["AC@"] points to dawg["CA"], found as the drowword was made.
      uint32_t p;
      memcpy(&p, sorted_machine_words->tiles_bytes.ptr + this_word->ofs + this_word->len, sizeof(uint32_t));
      transition_stack.transitions.ptr[transition_stack.transitions.len - 1].arc_index = p;
    } else {
      transition_stack.transitions.ptr[transition_stack.transitions.len - 1].accepts = true;
    }
  }
  while (transition_stack.indexes.len) kwgc_transition_stack_pop(&transition_stack, self);
  uint32_t ret = kwgc_state_maker_make_state(self, &transition_stack.transitions, 0);
  kwgc_transition_stack_free(&transition_stack);
  return ret;
}

// a list whose nodes' arcs are being placed: its head, the node it is at, and
// where the list goes
typedef struct {
  uint32_t head, at, place;
} KwgcOpenList;

#define VEC_ELT_NAME KwgcOpenList
#define VEC_ELT_T KwgcOpenList
#include "generic_vec.c"
#undef VEC_ELT_T
#undef VEC_ELT_NAME

typedef struct {
  KwgcState *states;
  uint32_t states_len;
  uint32_t *head_indexes;
  uint32_t *to_end_lens; // using uint8_t costs runtime.
  uint32_t *destination;
  uint32_t num_written;
  VecKwgcOpenList open; // the lists begun, however long the words
} KwgcStatesDefragger;

// the head of the next list, not yet placed, that an arc of the innermost list
// begun leads to, or 0 once there is none
static inline uint32_t kwgc_states_defragger_next_list(KwgcStatesDefragger self[static 1]) {
  KwgcOpenList *list = &self->open.ptr[self->open.len - 1];
  uint32_t at = list->at, next = 0;
  while (at && !next) {
    KwgcState *state = &self->states[at];
    at = state->next_index;
    uint32_t arc = state->arc_index;
    if (arc) {
      arc = self->head_indexes[arc];
      if (!self->destination[arc]) next = arc;
    }
  }
  list->at = at;
  return next;
}

// the innermost list ends, its nodes at place on
static inline void kwgc_states_defragger_close(KwgcStatesDefragger self[static 1], uint32_t place) {
  uint32_t write_p = self->open.ptr[--self->open.len].head;
  uint32_t num = self->to_end_lens[write_p];
  self->destination[write_p] = 0;
  for (uint32_t ofs = 0; ofs < num; ++ofs) {
    // prefer earlier index, so dawg part does not point to gaddag part.
    uint32_t *dp = self->destination + write_p;
    if (*dp) break;
    *dp = place + ofs;
    write_p = self->states[write_p].next_index;
  }
}

void kwgc_states_defragger_defrag_legacy(KwgcStatesDefragger self[static 1], uint32_t p) {
  p = self->head_indexes[p];
  if (self->destination[p]) return;
  do {
    // temp value to break self-cycles.
    self->destination[p] = (uint32_t)~0;
    vecKwgcOpenList_push(&self->open, &(KwgcOpenList){ .head = p, .at = p, .place = 0 });
    while (self->open.len && !(p = kwgc_states_defragger_next_list(self))) {
      // Always += num even if some nodes are necessarily duplicated due to sharing by different prev_nodes.
      uint32_t num = self->to_end_lens[self->open.ptr[self->open.len - 1].head];
      kwgc_states_defragger_close(self, self->num_written);
      self->num_written += num;
    }
  } while (self->open.len);
}

void kwgc_states_defragger_defrag_magpie(KwgcStatesDefragger self[static 1], uint32_t p) {
  if (self->destination[p]) return;
  do {
    self->destination[p] = self->num_written;
    // non-legacy mode reserves the space first.
    self->num_written += self->to_end_lens[p];
    uint32_t at = p;
    p = 0;
    while (true) {
      while (at && !p) {
        KwgcState *state = &self->states[at];
        at = state->next_index;
        if (state->arc_index && !self->destination[state->arc_index]) p = state->arc_index;
      }
      if (p || !self->open.len) break;
      at = self->open.ptr[--self->open.len].at;
    }
    // the rest of the list waits until the one it leads to is done
    if (at) vecKwgcOpenList_push(&self->open, &(KwgcOpenList){ .head = 0, .at = at, .place = 0 });
  } while (p);
}

void kwgc_states_defragger_defrag_magpie_merged(KwgcStatesDefragger self[static 1], uint32_t p) {
  p = self->head_indexes[p];
  if (self->destination[p]) return;
  do {
    // temp value to break self-cycles.
    self->destination[p] = (uint32_t)~0;
    vecKwgcOpenList_push(&self->open, &(KwgcOpenList){ .head = p, .at = p, .place = self->num_written });
    // non-legacy mode reserves the space first.
    self->num_written += self->to_end_lens[p];
    while (self->open.len && !(p = kwgc_states_defragger_next_list(self))) {
      kwgc_states_defragger_close(self, self->open.ptr[self->open.len - 1].place);
    }
  } while (self->open.len);
}

// Each block has 16 entries (hardcoded).
// 16 entries of u32 make 64 bytes, which is a common cache line size.
// 0 <= block_len[i] <= 16, from (i << 4) the first block_len[i] are occupied.
// If block_len[i] < 16, blocks_with_len[block_len[i]] stack includes i.
typedef struct {
  VecByte block_len;
  VecU32 blocks_with_len[16];
} KwgcStatesDefraggerExperimentalParams;

// a cache-friendly page to place num nodes in
static inline uint32_t kwgc_states_defragger_page(KwgcStatesDefraggerExperimentalParams params[static 1], uint32_t num) {
  uint32_t num_blocks = params->block_len.len;
  uint32_t initial_num_written = 0;
  if (num > 16) {
    uint8_t tmp_u8 = 0;
    // always even-align for 128 byte cache line machines.
    if ((num_blocks & 1) == 1) {
      vecU32_push(&params->blocks_with_len[0], &num_blocks);
      vecByte_push(&params->block_len, &tmp_u8);
      ++num_blocks;
    }
    initial_num_written = num_blocks << 4;
    uint32_t inner_num = num;
    tmp_u8 = 16;
    while (inner_num > 16) {
      vecByte_push(&params->block_len, &tmp_u8);
      inner_num -= 16;
    }
    // this can be between 1 to 16.
    if (inner_num < 16) {
      uint32_t tmp_u32 = params->block_len.len;
      vecU32_push(&params->blocks_with_len[inner_num], &tmp_u32);
    }
    tmp_u8 = inner_num;
    vecByte_push(&params->block_len, &tmp_u8);
  } else {
    // 1 <= num <= 16
    for (uint8_t required_gap = 16 - (uint8_t)num; ; --required_gap) { // 0 <= required_gap <= 15
      // if found, use it
      if (params->blocks_with_len[required_gap].len) {
        uint32_t place = params->blocks_with_len[required_gap].ptr[--params->blocks_with_len[required_gap].len];
        // use | instead of + because it cannot overflow
        initial_num_written = (place << 4) | required_gap;
        // repurpose this variable.
        required_gap += num; // 1 <= required_gap <= 16
        if (required_gap < 16) vecU32_push(&params->blocks_with_len[required_gap], &place);
        params->block_len.ptr[place] = required_gap;
        break;
      }
      // if 0, add new row.
      if (!required_gap) {
        initial_num_written = num_blocks << 4;
        if (num < 16) vecU32_push(&params->blocks_with_len[num], &num_blocks);
        uint8_t tmp_u8 = num;
        vecByte_push(&params->block_len, &tmp_u8);
        break;
      }
    }
  }
  return initial_num_written;
}

static inline void kwgc_states_defragger_defrag_cache_friendly(KwgcStatesDefragger self[static 1], KwgcStatesDefraggerExperimentalParams params[static 1], uint32_t p) {
  p = self->head_indexes[p];
  if (self->destination[p]) return;
  do {
    // temp value to break self-cycles.
    self->destination[p] = (uint32_t)~0;
    // non-legacy mode reserves the space first.
    uint32_t place = kwgc_states_defragger_page(params, self->to_end_lens[p]);
    vecKwgcOpenList_push(&self->open, &(KwgcOpenList){ .head = p, .at = p, .place = place });
    while (self->open.len && !(p = kwgc_states_defragger_next_list(self))) {
      kwgc_states_defragger_close(self, self->open.ptr[self->open.len - 1].place);
    }
  } while (self->open.len);
}

// into idxs: every state but the sink, those used_in_dawg (if not NULL) says
// first, then those with more ways, then longer to the end of their list,
// then in index order. each is keyed by its ways and length as a number
// that ascends in that order, so that the sort reads nothing else.
static void kwgc_states_defragger_order_by_ways(KwgcStatesDefragger self[static 1], const uint32_t *num_ways, bool *used_in_dawg, uint32_t idxs[static 1]) {
  uint32_t states_len_minus_one = self->states_len - 1;
  Keyed *keyed = malloc_or_die((states_len_minus_one + 1) * sizeof(Keyed));
  Keyed *scratch = malloc_or_die((states_len_minus_one + 1) * sizeof(Keyed));
  for (uint32_t p = 1; p < self->states_len; ++p) {
    keyed[p - 1] = (Keyed){
        .key = ((uint64_t)~num_ways[p] << 32) | (uint32_t)~self->to_end_lens[p],
        .index = p,
        .aux = used_in_dawg && used_in_dawg[p],
      };
  }
  keyed_sort(keyed, scratch, states_len_minus_one);
  uint32_t num_idxs = 0;
  if (used_in_dawg) {
    for (uint32_t i = 0; i < states_len_minus_one; ++i) {
      if (keyed[i].aux) idxs[num_idxs++] = keyed[i].index;
    }
  }
  for (uint32_t i = 0; i < states_len_minus_one; ++i) {
    if (!keyed[i].aux) idxs[num_idxs++] = keyed[i].index;
  }
  free(scratch);
  free(keyed);
}

void kwgc_states_defragger_build_experimental(KwgcStatesDefragger self[static 1], const uint32_t *num_ways, uint32_t top_indexes[static 1]) {
  uint32_t states_len_minus_one = self->states_len - 1;
  uint32_t *idxs = malloc_or_die((states_len_minus_one + 1) * sizeof(uint32_t));
  kwgc_states_defragger_order_by_ways(self, num_ways, NULL, idxs);

  KwgcStatesDefraggerExperimentalParams params = {
      .block_len = vecByte_new(),
      .blocks_with_len = {
        vecU32_new(), vecU32_new(), vecU32_new(), vecU32_new(),
        vecU32_new(), vecU32_new(), vecU32_new(), vecU32_new(),
        vecU32_new(), vecU32_new(), vecU32_new(), vecU32_new(),
        vecU32_new(), vecU32_new(), vecU32_new(), vecU32_new(),
      },
    };
  {
    // num_written is either 1 or 2, both are < 16.
    uint8_t num_written_as_byte = (uint8_t)self->num_written;
    vecByte_push(&params.block_len, &num_written_as_byte);
  }
  {
    uint32_t zero = 0;
    vecU32_push(&params.blocks_with_len[self->num_written], &zero);
  }
  for (uint32_t i = 0; i < states_len_minus_one; ++i) {
    kwgc_states_defragger_defrag_cache_friendly(self, &params, top_indexes[idxs[i]]);
  }
  self->num_written = ((params.block_len.len - 1) << 4) + params.block_len.ptr[params.block_len.len - 1];

  for (uint32_t i = 16; i-- > 0; ) vecU32_free(&params.blocks_with_len[i]);
  vecByte_free(&params.block_len);
  free(idxs);
}

void kwgc_states_defragger_build_wolges(KwgcStatesDefragger self[static 1], const uint32_t *num_ways, bool is_gaddag, uint32_t dawg_start_state) {
  uint32_t states_len_minus_one = self->states_len - 1;
  uint32_t *idxs = malloc_or_die((states_len_minus_one + 1) * sizeof(uint32_t));
  if (is_gaddag) {
    // Check which nodes are used in dawg.
    bool *used_in_dawg = malloc_or_die(self->states_len * sizeof(bool));
    used_in_dawg[0] = false;
    uint32_t p = 1;
    for (; p <= dawg_start_state; ++p) used_in_dawg[p] = true;
    for (; p < self->states_len; ++p) used_in_dawg[p] = used_in_dawg[self->states[p].next_index];
    kwgc_states_defragger_order_by_ways(self, num_ways, used_in_dawg, idxs);
    free(used_in_dawg);
  } else {
    // All nodes are dawg nodes.
    kwgc_states_defragger_order_by_ways(self, num_ways, NULL, idxs);
  }

  KwgcStatesDefraggerExperimentalParams params = {
      .block_len = vecByte_new(),
      .blocks_with_len = {
        vecU32_new(), vecU32_new(), vecU32_new(), vecU32_new(),
        vecU32_new(), vecU32_new(), vecU32_new(), vecU32_new(),
        vecU32_new(), vecU32_new(), vecU32_new(), vecU32_new(),
        vecU32_new(), vecU32_new(), vecU32_new(), vecU32_new(),
      },
    };
  {
    // num_written is either 1 or 2, both are < 16.
    uint8_t num_written_as_byte = (uint8_t)self->num_written;
    vecByte_push(&params.block_len, &num_written_as_byte);
  }
  {
    uint32_t zero = 0;
    vecU32_push(&params.blocks_with_len[self->num_written], &zero);
  }
  for (uint32_t i = 0; i < states_len_minus_one; ++i) {
    kwgc_states_defragger_defrag_cache_friendly(self, &params, idxs[i]);
  }
  self->num_written = ((params.block_len.len - 1) << 4) + params.block_len.ptr[params.block_len.len - 1];

  for (uint32_t i = 16; i-- > 0; ) vecU32_free(&params.blocks_with_len[i]);
  vecByte_free(&params.block_len);
  free(idxs);
}

// buildlex's --reordered (wolges build.rs reorder_states): a list that is a
// sublist of a longer one takes an order that puts it at that list's tail,
// so the two share nodes, and the states are made again in those orders. a
// list the dawg reaches in a gaddawg keeps its tile order.

static bool kwgc_is_sublist(KwgcState *states, uint32_t a, uint32_t b) {
  while (a) {
    KwgcState *a_state = &states[a];
    while (true) {
      if (!b) return false;
      KwgcState *b_state = &states[b];
      if (b_state->tile > a_state->tile) return false;
      b = b_state->next_index;
      if (b_state->tile == a_state->tile) {
        if (b_state->accepts != a_state->accepts || b_state->arc_index != a_state->arc_index) return false;
        break;
      }
    }
    a = a_state->next_index;
  }
  return true;
}

// a list to place at another's tail: the next of its postings to try, and the
// list whose tail it waits on
typedef struct {
  uint32_t list, next_posting, host;
} KwgcAbsorbing;

#define VEC_ELT_NAME KwgcAbsorbing
#define VEC_ELT_T KwgcAbsorbing
#include "generic_vec.c"
#undef VEC_ELT_T
#undef VEC_ELT_NAME

typedef struct {
  KwgcState *states;
  uint32_t *movable;
  uint32_t *to_end_lens;
  uint32_t *postings;
  uint32_t *postings_starts;
  uint32_t *rarest_entries;
  uint32_t *tried; // stamped with the list being placed
  uint32_t stamp;
  VecKwgcAbsorbing path;
} KwgcAbsorber;

static void kwgc_absorb(KwgcAbsorber self[static 1], uint32_t tails[static 1], uint32_t i) {
  self->path.len = 0;
  while (true) {
    vecKwgcAbsorbing_push(&self->path, &(KwgcAbsorbing){ .list = i, .next_posting = self->postings_starts[self->rarest_entries[i]], .host = (uint32_t)~0 });
    KwgcAbsorbing *top;
    while (true) {
      top = &self->path.ptr[self->path.len - 1];
      uint32_t head = self->movable[top->list];
      uint32_t len = self->to_end_lens[head];
      uint32_t postings_end = self->postings_starts[self->rarest_entries[top->list] + 1];
      bool found = false;
      while (!found && top->next_posting < postings_end) {
        uint32_t j = self->postings[top->next_posting++];
        if (j == top->list || self->tried[j] == self->stamp) continue;
        uint32_t host = self->movable[j];
        if (self->to_end_lens[host] <= len || !kwgc_is_sublist(self->states, head, host)) continue;
        self->tried[j] = self->stamp;
        top->host = j;
        found = true;
      }
      if (found) break;
      if (!--self->path.len) return;
    }
    i = tails[top->host];
    if (i == (uint32_t)~0) {
      for (size_t k = 0; k < self->path.len; ++k) tails[self->path.ptr[k].host] = self->path.ptr[k].list;
      return;
    }
  }
}

// an entry is a node's tile, accepts and arc, keyed as a state with no next
static inline KwgcState kwgc_entry_key(KwgcState state[static 1]) {
  return (KwgcState){
      .arc_index = state->arc_index,
      .next_index = 0,
      .tile = state->tile,
      .accepts = state->accepts,
    };
}

static inline void kwgc_push_remade_transition(VecKwgcTransition transitions[static 1], KwgcState state[static 1], uint32_t new_heads[static 1]) {
  vecKwgcTransition_push(transitions, &(KwgcTransition){
      .arc_index = new_heads[state->arc_index],
      .tile = state->tile,
      .accepts = state->accepts,
    });
}

static void kwgc_reorder_states(KwgcStateMaker state_maker[static 1], bool is_gaddag, uint32_t dawg_start_state[static 1], uint32_t gaddag_start_state[static 1]) {
  KwgcState *states = state_maker->states.ptr;
  uint32_t states_len = (uint32_t)state_maker->states.len;
  uint32_t *to_end_lens = malloc_or_die(states_len * sizeof(uint32_t));
  for (uint32_t p = 0; p < states_len; ++p) {
    to_end_lens[p] = 1;
    uint32_t next = states[p].next_index;
    if (next) to_end_lens[p] += to_end_lens[next];
  }

  bool *is_head = malloc_or_die(states_len * sizeof(bool));
  memset(is_head, 0, states_len * sizeof(bool));
  for (uint32_t p = 1; p < states_len; ++p) is_head[states[p].arc_index] = true;
  is_head[*dawg_start_state] = true;
  is_head[*gaddag_start_state] = true;
  is_head[0] = false;

  bool *has_dawg = malloc_or_die(states_len * sizeof(bool));
  memset(has_dawg, 0, states_len * sizeof(bool));
  if (is_gaddag) {
    bool *in_dawg = malloc_or_die(states_len * sizeof(bool));
    memset(in_dawg, 0, states_len * sizeof(bool));
    in_dawg[*dawg_start_state] = true;
    for (uint32_t p = states_len - 1; p > 0; --p) {
      if (in_dawg[p]) {
        in_dawg[states[p].arc_index] = true;
        in_dawg[states[p].next_index] = true;
      }
    }
    for (uint32_t p = 1; p < states_len; ++p) has_dawg[p] = in_dawg[p] || has_dawg[states[p].next_index];
    free(in_dawg);
  }

  VecU32 movable = vecU32_new();
  for (uint32_t p = 1; p < states_len; ++p) {
    if (is_head[p] && !has_dawg[p]) vecU32_push(&movable, &p);
  }
  uint32_t num_movable = (uint32_t)movable.len;

  // room for an entry a list, before it grows.
  KhmKwgcStateU32 entry_indexes = khmKwgcStateU32_new_for_len(num_movable);
  VecU32 entry_counts = vecU32_new();
  // each list's entries, in list order, as they are counted.
  VecU32 list_entries = vecU32_new();
  for (uint32_t i = 0; i < num_movable; ++i) {
    for (uint32_t p = movable.ptr[i]; p; p = states[p].next_index) {
      KwgcState key = kwgc_entry_key(&states[p]);
      uint32_t new_entry_index = (uint32_t)entry_counts.len;
      uint32_t entry_index = *khmKwgcStateU32_get_or_set(&entry_indexes, &key, &new_entry_index);
      if (entry_index == new_entry_index) {
        uint32_t zero = 0;
        vecU32_push(&entry_counts, &zero);
      }
      ++entry_counts.ptr[entry_index];
      vecU32_push(&list_entries, &entry_index);
    }
  }
  uint32_t num_entries = (uint32_t)entry_counts.len;
  uint32_t *postings_starts = malloc_or_die((num_entries + 1) * sizeof(uint32_t));
  uint32_t num_postings = 0;
  for (uint32_t e = 0; e < num_entries; ++e) {
    postings_starts[e] = num_postings;
    num_postings += entry_counts.ptr[e];
  }
  postings_starts[num_entries] = num_postings;
  uint32_t *postings = malloc_or_die((num_postings + 1) * sizeof(uint32_t));
  uint32_t *postings_fill = malloc_or_die((num_entries + 1) * sizeof(uint32_t));
  memcpy(postings_fill, postings_starts, (num_entries + 1) * sizeof(uint32_t));
  uint32_t *rarest_entries = malloc_or_die((num_movable + 1) * sizeof(uint32_t));
  uint32_t *next_list_entry = list_entries.ptr;
  for (uint32_t i = 0; i < num_movable; ++i) {
    uint32_t rarest_entry = 0;
    uint32_t rarest_count = (uint32_t)~0;
    for (uint32_t p = movable.ptr[i]; p; p = states[p].next_index) {
      uint32_t entry_index = *next_list_entry++;
      postings[postings_fill[entry_index]++] = i;
      uint32_t entry_count = entry_counts.ptr[entry_index];
      if (entry_count < rarest_count) {
        rarest_count = entry_count;
        rarest_entry = entry_index;
      }
    }
    rarest_entries[i] = rarest_entry;
  }
  vecU32_free(&list_entries);
  vecU32_free(&entry_counts);
  khmKwgcStateU32_free(&entry_indexes);

  // the longest list first, then the earliest: movable is in index order,
  // which a sort keyed by length alone keeps among equal lengths.
  // the posting cursors are done; use their storage for the ordering.
  uint32_t *by_len = postings_fill;
  if (num_movable > num_entries) {
    free(by_len);
    by_len = malloc_or_die((num_movable + 1) * sizeof(uint32_t));
  }
  {
    Keyed *keyed = malloc_or_die((num_movable + 1) * sizeof(Keyed));
    Keyed *scratch = malloc_or_die((num_movable + 1) * sizeof(Keyed));
    for (uint32_t i = 0; i < num_movable; ++i) {
      keyed[i] = (Keyed){
          .key = (uint32_t)~to_end_lens[movable.ptr[i]],
          .index = i,
          .aux = 0,
        };
    }
    keyed_sort(keyed, scratch, num_movable);
    for (uint32_t i = 0; i < num_movable; ++i) by_len[i] = keyed[i].index;
    free(scratch);
    free(keyed);
  }

  uint32_t *tails = malloc_or_die((num_movable + 1) * sizeof(uint32_t));
  uint32_t *tried = malloc_or_die((num_movable + 1) * sizeof(uint32_t));
  for (uint32_t i = 0; i < num_movable; ++i) tails[i] = tried[i] = (uint32_t)~0;
  KwgcAbsorber absorber = {
      .states = states,
      .movable = movable.ptr,
      .to_end_lens = to_end_lens,
      .postings = postings,
      .postings_starts = postings_starts,
      .rarest_entries = rarest_entries,
      .tried = tried,
      .stamp = 0,
      .path = vecKwgcAbsorbing_new(),
    };
  for (uint32_t k = 0; k < num_movable; ++k) {
    absorber.stamp = by_len[k];
    kwgc_absorb(&absorber, tails, by_len[k]);
  }
  vecKwgcAbsorbing_free(&absorber.path);

  uint32_t *order_starts = malloc_or_die(states_len * sizeof(uint32_t)); // 0 = keep the order it has.
  memset(order_starts, 0, states_len * sizeof(uint32_t));
  VecU32 order_cells = vecU32_new(); // index 0 stands for "no order of its own".
  {
    uint32_t zero = 0;
    vecU32_push(&order_cells, &zero);
  }
  for (uint32_t k = num_movable; k-- > 0; ) {
    uint32_t i = by_len[k];
    uint32_t tail = tails[i];
    if (tail == (uint32_t)~0) continue;
    uint32_t head = movable.ptr[i];
    uint32_t tail_head = movable.ptr[tail];
    order_starts[head] = (uint32_t)order_cells.len;
    uint32_t q = tail_head;
    for (uint32_t p = head; p; p = states[p].next_index) {
      while (q && states[q].tile < states[p].tile) q = states[q].next_index;
      if (q && states[q].tile == states[p].tile) {
        q = states[q].next_index;
      } else {
        vecU32_push(&order_cells, &p);
      }
    }
    uint32_t tail_order_start = order_starts[tail_head];
    if (tail_order_start) {
      uint32_t n = to_end_lens[tail_head];
      vecU32_ensure_cap(&order_cells, order_cells.len + n);
      memcpy(order_cells.ptr + order_cells.len, order_cells.ptr + tail_order_start, n * sizeof(uint32_t));
      order_cells.len += n;
    } else {
      for (uint32_t p = tail_head; p; p = states[p].next_index) vecU32_push(&order_cells, &p);
    }
  }

  KwgcStateMaker new_state_maker = kwgc_state_maker_new(states_len);
  vecKwgcState_push(&new_state_maker.states, &states[0]);
  {
    uint32_t zero = 0;
    khmKwgcStateU32_set(&new_state_maker.states_finder, new_state_maker.states.ptr, &zero);
  }
  uint32_t *new_heads = malloc_or_die(states_len * sizeof(uint32_t));
  memset(new_heads, 0, states_len * sizeof(uint32_t));
  VecKwgcTransition transitions = vecKwgcTransition_new();
  for (uint32_t p = 1; p < states_len; ++p) {
    if (!is_head[p]) continue;
    transitions.len = 0;
    uint32_t order_start = order_starts[p];
    if (order_start) {
      for (uint32_t c = 0; c < to_end_lens[p]; ++c) {
        kwgc_push_remade_transition(&transitions, &states[order_cells.ptr[order_start + c]], new_heads);
      }
    } else {
      for (uint32_t q = p; q; q = states[q].next_index) {
        kwgc_push_remade_transition(&transitions, &states[q], new_heads);
      }
    }
    new_heads[p] = kwgc_state_maker_make_state(&new_state_maker, &transitions, 0);
  }
  *dawg_start_state = new_heads[*dawg_start_state];
  *gaddag_start_state = new_heads[*gaddag_start_state];

  vecKwgcTransition_free(&transitions);
  free(new_heads);
  vecU32_free(&order_cells);
  free(order_starts);
  free(tried);
  free(tails);
  free(by_len);
  free(rarest_entries);
  free(postings);
  free(postings_starts);
  vecU32_free(&movable);
  free(has_dawg);
  free(is_head);
  free(to_end_lens);
  kwgc_state_maker_free(state_maker);
  *state_maker = new_state_maker;
}

// at most this many bytes hold the gaddag's words: CARE is ERAC, RAC@, AC@,
// C@, each past the first with a node's index after it.
static uint64_t gaddag_len(Wordlist self[static 1], uint32_t longest) {
  // each word taken as the longest: no word is read where that fits
  uint64_t len = (uint64_t)self->tiles_bytes.len * (longest / 2 + 2 + sizeof(uint32_t));
  if (len <= UINT32_MAX) return len;
  len = 0;
  for (size_t i = 0; i < self->tiles_slices.len; ++i) {
    uint64_t n = self->tiles_slices.ptr[i].len;
    len += n + n * (n - 1) / 2 + (n - 1) * (1 + sizeof(uint32_t));
  }
  return len;
}

typedef void (*WriteNodeFn)(uint8_t *, uint32_t, bool, bool, uint8_t);

static inline void kwgc_write_node(uint8_t *pout, uint32_t defragged_arc_index, bool is_end, bool accepts, uint8_t tile) {
  pout[0] = defragged_arc_index;
  pout[1] = defragged_arc_index >> 8;
  pout[2] = ((defragged_arc_index >> 16) & 0x3f) | (uint8_t)(is_end << 6) | (uint8_t)(accepts << 7);
  pout[3] = tile;
}

// ret must initially be empty.
static void xwgc_build(VecU32 *ret, Wordlist sorted_machine_words[static 1], bool is_gaddag, BuildLayout build_layout, bool reordered, WriteNodeFn write_node, uint32_t max_nodes) {
  // room for a state a word.
  KwgcStateMaker state_maker = kwgc_state_maker_new(sorted_machine_words->tiles_slices.len);
  // The sink state always exists.
  vecKwgcState_push(&state_maker.states, &(KwgcState){
      .arc_index = 0,
      .next_index = 0,
      .tile = 0,
      .accepts = false,
    });
  uint32_t gaddag_start_state = 0;
  khmKwgcStateU32_set(&state_maker.states_finder, state_maker.states.ptr, &gaddag_start_state);
  uint32_t dawg_start_state = kwgc_state_maker_make_dawg(&state_maker, sorted_machine_words, false);
  if (is_gaddag) {
    OfsLen cur_ofs_len = { .ofs = 0, .len = 0 };
    Wordlist gaddag_wl = wordlist_new();
    // the dawg's nodes along path_tiles, followed one at a time: [0] is the
    // start state, [i + 1] the node path_tiles[i] leads to. each word walks
    // on only from the prefix it shares with the last one walked.
    VecU32 path = vecU32_new();
    VecByte path_tiles = vecByte_new();
    vecU32_push(&path, &dawg_start_state);
    for (size_t machine_word_index = 0; machine_word_index < sorted_machine_words->tiles_slices.len; ++machine_word_index) {
      OfsLen *this_word = &sorted_machine_words->tiles_slices.ptr[machine_word_index];
      uint32_t prefix_len = 0;
      if (machine_word_index > 0) {
        OfsLen *prev_word = &sorted_machine_words->tiles_slices.ptr[machine_word_index - 1];
        uint32_t max_prefix_len = prev_word->len - 1; // - 1 because CAR -> CARE means we still need to emit RAC@.
        if (this_word->len < max_prefix_len) max_prefix_len = this_word->len;
        while (prefix_len < max_prefix_len &&
            sorted_machine_words->tiles_bytes.ptr[prev_word->ofs + prefix_len] ==
            sorted_machine_words->tiles_bytes.ptr[this_word->ofs + prefix_len])
          ++prefix_len;
      }
      // CARE = ERAC, RAC@, AC@, C@
      for (size_t i = this_word->len; i > 0; --i) {
        vecByte_push(&gaddag_wl.tiles_bytes, &sorted_machine_words->tiles_bytes.ptr[this_word->ofs + i - 1]);
      }
      cur_ofs_len.len = this_word->len;
      vecOfsLen_push(&gaddag_wl.tiles_slices, &cur_ofs_len);
      cur_ofs_len.ofs += cur_ofs_len.len;
      if (this_word->len - 1 > prefix_len) {
        // keep the walk's prefix it shares with this word, and go on to the
        // prefix one tile short of it.
        uint8_t *this_tiles = sorted_machine_words->tiles_bytes.ptr + this_word->ofs;
        size_t num_kept = 0;
        size_t max_kept = path_tiles.len < this_word->len - 1 ? path_tiles.len : this_word->len - 1;
        while (num_kept < max_kept && path_tiles.ptr[num_kept] == this_tiles[num_kept]) ++num_kept;
        path.len = num_kept + 1;
        path_tiles.len = num_kept;
        for (size_t i = num_kept; i < this_word->len - 1; ++i) {
          uint8_t sought_tile = this_tiles[i];
          uint32_t p = path.ptr[path.len - 1];
          while (true) {
            KwgcState *pstate = &state_maker.states.ptr[p];
            if (pstate->tile == sought_tile) {
              p = pstate->arc_index;
              break;
            }
            p = pstate->next_index;
          }
          vecU32_push(&path, &p);
          vecByte_push(&path_tiles, &this_tiles[i]);
        }
      }
      uint8_t zero = 0;
      for (size_t j = this_word->len - 1; j > prefix_len; --j) {
        for (size_t i = j; i > 0; --i) {
          vecByte_push(&gaddag_wl.tiles_bytes, &sorted_machine_words->tiles_bytes.ptr[this_word->ofs + i - 1]);
        }
        vecByte_push(&gaddag_wl.tiles_bytes, &zero);
        // gaddag["AC@"] points to dawg["CA"], kept past the word's len.
        vecByte_ensure_cap(&gaddag_wl.tiles_bytes, gaddag_wl.tiles_bytes.len + sizeof(uint32_t));
        memcpy(gaddag_wl.tiles_bytes.ptr + gaddag_wl.tiles_bytes.len, &path.ptr[j], sizeof(uint32_t));
        gaddag_wl.tiles_bytes.len += sizeof(uint32_t);
        cur_ofs_len.len = (uint32_t)j + 1;
        vecOfsLen_push(&gaddag_wl.tiles_slices, &cur_ofs_len);
        cur_ofs_len.ofs += cur_ofs_len.len + (uint32_t)sizeof(uint32_t);
      }
    }
    vecByte_free(&path_tiles);
    vecU32_free(&path);
    wordlist_sort(&gaddag_wl);
    gaddag_start_state = kwgc_state_maker_make_dawg(&state_maker, &gaddag_wl, true);
    wordlist_free(&gaddag_wl);
  }
  if (reordered) kwgc_reorder_states(&state_maker, is_gaddag, &dawg_start_state, &gaddag_start_state);
  uint32_t *head_indexes = NULL;
  switch (build_layout) {
    case BuildLayout_Magpie:
      break;
    case BuildLayout_Legacy:
    case BuildLayout_MagpieMerged:
    case BuildLayout_Experimental:
    case BuildLayout_Wolges:
      head_indexes = malloc_or_die(state_maker.states.len * sizeof(uint32_t));
      for (uint32_t p = 0; p < state_maker.states.len; ++p) head_indexes[p] = p;
      // point to immediate prev.
      for (uint32_t p = state_maker.states.len - 1; p > 0; --p) {
        head_indexes[state_maker.states.ptr[p].next_index] = p;
      }
      // head_indexes[0] is garbage, does not matter.
      // adjust to point to prev heads instead.
      for (uint32_t p = state_maker.states.len - 1; p > 0; --p) {
        head_indexes[p] = head_indexes[head_indexes[p]];
      }
  }
  uint32_t *to_end_lens = malloc_or_die(state_maker.states.len * sizeof(uint32_t));
  for (uint32_t p = 0; p < state_maker.states.len; ++p) {
    to_end_lens[p] = 1;
    uint32_t next = state_maker.states.ptr[p].next_index;
    if (next) to_end_lens[p] += to_end_lens[next];
  }
  uint32_t *destination = malloc_or_die(state_maker.states.len * sizeof(uint32_t));
  memset(destination, 0, state_maker.states.len * sizeof(uint32_t));
  uint32_t *num_ways = NULL;
  switch (build_layout) {
    case BuildLayout_Experimental:
    case BuildLayout_Wolges:
      num_ways = malloc_or_die(state_maker.states.len * sizeof(uint32_t));
      memset(num_ways, 0, state_maker.states.len * sizeof(uint32_t));
      num_ways[dawg_start_state] = 1;
      if (is_gaddag) num_ways[gaddag_start_state] = 1;
      for (uint32_t p = state_maker.states.len - 1; p > 0; --p) {
        uint32_t this_num_ways = num_ways[p];
        // saturating add using cmov.
        uint32_t *pp_dest = num_ways + state_maker.states.ptr[p].next_index;
        if ((*pp_dest += this_num_ways) < this_num_ways) *pp_dest = (uint32_t)~0;
        pp_dest = num_ways + state_maker.states.ptr[p].arc_index;
        if ((*pp_dest += this_num_ways) < this_num_ways) *pp_dest = (uint32_t)~0;
      }
      break;
    case BuildLayout_Legacy:
    case BuildLayout_Magpie:
    case BuildLayout_MagpieMerged:
      break;
  }
  uint32_t *top_indexes = NULL;
  switch (build_layout) {
    case BuildLayout_Experimental:
      top_indexes = malloc_or_die(state_maker.states.len * sizeof(uint32_t));
      memset(top_indexes, 0, state_maker.states.len * sizeof(uint32_t));
      for (uint32_t p = 1; p < state_maker.states.len; ++p) {
        uint32_t *pp_dest = top_indexes + state_maker.states.ptr[p].arc_index;
        *pp_dest = p | (uint32_t)-!!*pp_dest;
      }
      // [p] = 0 (no parent), parent_index, or !0 if > 1 parents.
      // if not unique, set [p] = p.
      for (uint32_t p = 0; p < state_maker.states.len; ++p) {
        uint32_t *pp_dest = top_indexes + p;
        if (*pp_dest == 0 || *pp_dest == (uint32_t)~0) *pp_dest = p;
      }
      // adjust to point to prev tops's heads instead.
      for (uint32_t p = state_maker.states.len - 1; p > 0; --p) {
        top_indexes[p] = head_indexes[top_indexes[top_indexes[p]]];
      }
      break;
    case BuildLayout_Legacy:
    case BuildLayout_Magpie:
    case BuildLayout_MagpieMerged:
    case BuildLayout_Wolges:
      break;
  }
  KwgcStatesDefragger states_defragger = {
      .states = (KwgcState *)state_maker.states.ptr,
      .states_len = state_maker.states.len,
      .head_indexes = head_indexes,
      .to_end_lens = to_end_lens,
      .destination = destination,
      .num_written = is_gaddag ? 2 : 1,
      .open = vecKwgcOpenList_new(),
    };
  destination[0] = (uint32_t)~0; // useful for empty lexicon.
  switch (build_layout) {
    case BuildLayout_Legacy:
      kwgc_states_defragger_defrag_legacy(&states_defragger, dawg_start_state);
      if (is_gaddag) kwgc_states_defragger_defrag_legacy(&states_defragger, gaddag_start_state);
      break;
    case BuildLayout_Magpie:
      kwgc_states_defragger_defrag_magpie(&states_defragger, dawg_start_state);
      if (is_gaddag) kwgc_states_defragger_defrag_magpie(&states_defragger, gaddag_start_state);
      break;
    case BuildLayout_MagpieMerged:
      kwgc_states_defragger_defrag_magpie_merged(&states_defragger, dawg_start_state);
      if (is_gaddag) kwgc_states_defragger_defrag_magpie_merged(&states_defragger, gaddag_start_state);
      break;
    case BuildLayout_Experimental:
      kwgc_states_defragger_build_experimental(&states_defragger, num_ways, top_indexes);
      break;
    case BuildLayout_Wolges:
      kwgc_states_defragger_build_wolges(&states_defragger, num_ways, is_gaddag, dawg_start_state);
      break;
  }
  vecKwgcOpenList_free(&states_defragger.open);
  destination[0] = 0; // useful for empty lexicon.
  if (states_defragger.num_written > max_nodes) {
    fprintf(stderr, "this format cannot have %u nodes\n", states_defragger.num_written);
    free(destination);
    free(to_end_lens);
    free(head_indexes);
    kwgc_state_maker_free(&state_maker);
    return;
  }
  vecU32_ensure_cap_exact(ret, ret->len = states_defragger.num_written);
  memset(ret->ptr, 0, ret->len * sizeof(uint32_t)); // initialize gaps to 0 for determinism.
  write_node((uint8_t *)ret->ptr, destination[dawg_start_state], true, false, 0);
  if (is_gaddag) write_node((uint8_t *)(ret->ptr + 1), destination[gaddag_start_state], true, false, 0);
  for (uint32_t outer_p = 1; outer_p < state_maker.states.len; ++outer_p) {
    uint32_t dp = destination[outer_p];
    if (dp) {
      for (uint32_t p = outer_p; ; ++dp) {
        KwgcState *state = states_defragger.states + p;
        write_node((uint8_t *)(ret->ptr + dp), destination[state->arc_index], !state->next_index, state->accepts, state->tile);
        if (!state->next_index) break;
        p = state->next_index;
      }
    }
  }
  free(top_indexes);
  free(num_ways);
  free(destination);
  free(to_end_lens);
  free(head_indexes);
  kwgc_state_maker_free(&state_maker);
}

static inline void kbwgc_write_node(uint8_t *pout, uint32_t defragged_arc_index, bool is_end, bool accepts, uint8_t tile) {
  pout[0] = (tile & 0x3f) | (uint8_t)(is_end << 6) | (uint8_t)(accepts << 7);
  pout[1] = defragged_arc_index;
  pout[2] = defragged_arc_index >> 8;
  pout[3] = defragged_arc_index >> 16;
}

// commands

// the whole of a file, or of stdin for "-", with room for extra more bytes
uint8_t *read_all(const char *path, size_t len[static 1], size_t extra) {
  bool is_stdin = !strcmp(path, "-");
  FILE *f = is_stdin ? stdin : fopen(path, "rb");
  if (!f) { perror(path); return NULL; }
  size_t cap = (size_t)1 << 16, n = 0;
  uint8_t *buf = malloc_or_die(cap + extra);
  while (true) {
    n += fread(buf + n, 1, cap - n, f);
    if (n < cap) break;
    cap *= 2;
    buf = realloc_or_die(buf, cap + extra);
  }
  bool bad = ferror(f);
  if (!is_stdin && fclose(f)) bad = true;
  if (bad) { perror(path); free(buf); return NULL; }
  *len = n;
  return buf;
}

// to a file, or to stdout for "-"
bool write_all(const char *path, const void *ptr, size_t len) {
  bool is_stdout = !strcmp(path, "-");
  FILE *f = is_stdout ? stdout : fopen(path, "wb");
  if (!f) { perror(path); return false; }
  bool ok = fwrite(ptr, 1, len, f) == len;
  if (is_stdout) ok = !fflush(f) && ok;
  else if (fclose(f)) ok = false;
  if (!ok) perror(path);
  return ok;
}

// as Rust's str::from_utf8: no stray continuation byte, no overlong form, no
// surrogate, nothing past U+10FFFF; buildlex reads every input as UTF-8 text
static bool is_utf8(const uint8_t *s, size_t len) {
  for (size_t i = 0; i < len; ) {
    uint8_t c = s[i];
    size_t n;
    uint32_t min, cp;
    if (c < 0x80) {
      ++i;
      continue;
    } else if ((c & 0xe0) == 0xc0) {
      n = 1; min = 0x80; cp = (uint32_t)(c & 0x1f);
    } else if ((c & 0xf0) == 0xe0) {
      n = 2; min = 0x800; cp = (uint32_t)(c & 0x0f);
    } else if ((c & 0xf8) == 0xf0) {
      n = 3; min = 0x10000; cp = (uint32_t)(c & 0x07);
    } else {
      return false;
    }
    if (len - i <= n) return false;
    for (size_t k = 1; k <= n; ++k) {
      if ((s[i + k] & 0xc0) != 0x80) return false;
      cp = (cp << 6) | (uint32_t)(s[i + k] & 0x3f);
    }
    if (cp < min || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff)) return false;
    i += n + 1;
  }
  return true;
}

bool do_kwg(const char *in, const char *out, ParsedTile tileset_parse(uint8_t *), BuildLayout build_layout, bool reordered, bool alphagrams, bool is_gaddag, bool is_kbwg, bool blanks) {
  bool errored = false;
  bool defer_free_file_content = false;
  bool defer_free_wl = false;
  bool defer_free_ret = false;
  size_t file_size;
  uint8_t *file_content = read_all(in, &file_size, 1); if (!file_content) goto errored; defer_free_file_content = true;
  if (!is_utf8(file_content, file_size)) { fprintf(stderr, "%s: not UTF-8\n", in); goto errored; }
  file_content[file_size++] = '\n'; // sentinel
  OfsLen cur_ofs_len = { .ofs = 0, .len = 0 };
  uint32_t longest = 0; // a word's most tiles
  Wordlist wl = wordlist_new(); defer_free_wl = true;
  for (size_t i = 0; i < file_size; ) {
    ParsedTile parsed_tile = tileset_parse(file_content + i);
    if (parsed_tile.len && (parsed_tile.index > 0 || blanks)) { // a blank only with --blanks
      vecByte_push(&wl.tiles_bytes, &parsed_tile.index);
      i += parsed_tile.len;
      ++cur_ofs_len.len;
    } else if (file_content[i] <= ' ' && (cur_ofs_len.len > 0 || file_content[i] == '\n' || (file_content[i] == '\r' && i + 2 < file_size && file_content[i + 1] == '\n'))) {
      // a word ends at its first blank; a line may be empty (\r\n too, but
      // not a \r the file ends with) but may not start with a blank, as
      // buildlex reads a word list
      while (file_content[i] != '\n') ++i;
      ++i; // skip the newline
      if (cur_ofs_len.len > 0) {
        if (alphagrams) sort_tiles(wl.tiles_bytes.ptr + cur_ofs_len.ofs, cur_ofs_len.len);
        vecOfsLen_push(&wl.tiles_slices, &cur_ofs_len);
        if (cur_ofs_len.len > longest) longest = cur_ofs_len.len;
        cur_ofs_len.ofs += cur_ofs_len.len;
        cur_ofs_len.len = 0;
      }
    } else {
      fprintf(stderr, "bad tile at offset %zu\n", i);
      goto errored;
    }
  }
  defer_free_file_content = false; free(file_content);
  if (!offsets_fit(&wl, 0)) goto errored;
  wordlist_sort(&wl);
  wordlist_dedup(&wl);
  if (is_gaddag && !offsets_fit(&wl, gaddag_len(&wl, longest))) goto errored;
  VecU32 ret = vecU32_new(); defer_free_ret = true;
  xwgc_build(&ret, &wl, is_gaddag, build_layout, reordered, is_kbwg ? kbwgc_write_node : kwgc_write_node, is_kbwg ? 0x1000000 : 0x400000);
  if (!ret.len) goto errored;
  if (!write_all(out, ret.ptr, ret.len * sizeof(uint32_t))) goto errored;
  goto cleanup;
errored: errored = true;
cleanup:
  if (defer_free_ret) vecU32_free(&ret);
  if (defer_free_wl) wordlist_free(&wl);
  if (defer_free_file_content) free(file_content);
  return !errored;
}

// a leave's value as wolges's buildlex takes it: an optional sign, digits with
// at most one point, an optional exponent, and nothing else (no hex, nan, inf
// or space); then v * 1000, a float, from -2^31 up to but not 2^31, which a
// load rounds into an i32.
bool parse_leave_value(const char *s, float *val) {
  const char *p = s;
  bool digits = false;
  if (*p == '+' || *p == '-') ++p;
  while (*p >= '0' && *p <= '9') { ++p; digits = true; }
  if (*p == '.') for (++p; *p >= '0' && *p <= '9'; ++p) digits = true;
  if (!digits) return false;
  if (*p == 'e' || *p == 'E') {
    ++p;
    if (*p == '+' || *p == '-') ++p;
    if (!(*p >= '0' && *p <= '9')) return false;
    while (*p >= '0' && *p <= '9') ++p;
  }
  if (*p) return false;
  char *end;
  float v = strtof(s, &end);
  if (end != p) return false;
  float milli = v * 1000.0f;
  if (!(milli >= -2147483648.0f && milli < 2147483648.0f)) return false;
  *val = v;
  return true;
}

// a record of a csv as the csv crate reads one by default, which is how
// buildlex reads a leave file: fields split at ',', a field that starts with
// '"' quoted until the next lone '"' ("" is a '"') and anything after that
// quote still the field's; '\r', '\n' or "\r\n" ends a record, a record never
// starts at one (so blank lines are skipped), and an open quote runs to the
// end. Each field lands in buf unquoted with a '\0' after it, from starts[k].
typedef struct {
  uint8_t *buf;
  size_t len, cap;
  size_t *starts;
  size_t num_fields, cap_fields;
} CsvRecord;

static void csv_push(CsvRecord *r, uint8_t b) {
  if (r->len == r->cap) {
    r->cap = r->cap ? r->cap * 2 : 256;
    r->buf = realloc_or_die(r->buf, r->cap);
  }
  r->buf[r->len++] = b;
}

static bool csv_next_record(const uint8_t *s, size_t len, size_t pos[static 1], CsvRecord *r) {
  size_t i = *pos;
  while (i < len && (s[i] == '\r' || s[i] == '\n')) ++i;
  if (i == len) {
    *pos = i;
    return false;
  }
  r->len = 0;
  r->num_fields = 0;
  while (true) {
    if (r->num_fields == r->cap_fields) {
      r->cap_fields = r->cap_fields ? r->cap_fields * 2 : 8;
      r->starts = realloc_or_die(r->starts, r->cap_fields * sizeof(size_t));
    }
    r->starts[r->num_fields++] = r->len;
    if (i < len && s[i] == '"') {
      for (++i; i < len; ++i) {
        if (s[i] != '"') {
          csv_push(r, s[i]);
        } else if (i + 1 < len && s[i + 1] == '"') {
          csv_push(r, '"');
          ++i;
        } else {
          ++i;
          break;
        }
      }
    }
    while (i < len && s[i] != ',' && s[i] != '\r' && s[i] != '\n') csv_push(r, s[i++]);
    csv_push(r, '\0');
    if (i < len && s[i] == ',') {
      ++i;
      continue;
    }
    break; // at a '\r', a '\n' or the end: the next record skips them
  }
  *pos = i;
  return true;
}

// leave,value records, as buildlex reads a leave file: UTF-8, a leading BOM
// dropped, every record as many fields as the first and at least two, the
// leave in the first (every byte a tile, ? included) and its value in the
// second; a leave of no tiles, or one listed twice, is refused
bool do_klv(const char *in, const char *out_path, ParsedTile tileset_parse(uint8_t *), BuildLayout build_layout) {
  bool errored = false;
  bool defer_free_file_content = false;
  bool defer_free_record = false;
  bool defer_free_wl = false;
  bool defer_free_ret = false;
  bool defer_free_out = false;
  size_t file_size;
  uint8_t *file_content = read_all(in, &file_size, 0); if (!file_content) goto errored; defer_free_file_content = true;
  if (!is_utf8(file_content, file_size)) { fprintf(stderr, "%s: not UTF-8\n", in); goto errored; }
  CsvRecord record = { .buf = NULL, .len = 0, .cap = 0, .starts = NULL, .num_fields = 0, .cap_fields = 0 }; defer_free_record = true;
  Wordlist wl = wordlist_new(); defer_free_wl = true;
  bool this_is_big_endian = is_big_endian();
  size_t pos = file_size >= 3 && !memcmp(file_content, "\xef\xbb\xbf", 3) ? 3 : 0;
  size_t num_fields = 0;
  for (size_t record_no = 1; csv_next_record(file_content, file_size, &pos, &record); ++record_no) {
    if (record_no == 1) num_fields = record.num_fields;
    if (record.num_fields != num_fields) {
      fprintf(stderr, "record %zu has %zu fields, the first had %zu\n", record_no, record.num_fields, num_fields);
      goto errored;
    }
    if (record.num_fields < 2) {
      fprintf(stderr, "record %zu is not a leave and a value\n", record_no);
      goto errored;
    }
    uint8_t *leave = record.buf + record.starts[0];
    size_t leave_len = record.starts[1] - record.starts[0] - 1;
    char *value = (char *)(record.buf + record.starts[1]);
    size_t value_len = (record.num_fields > 2 ? record.starts[2] : record.len) - record.starts[1] - 1;
    if (!leave_len) {
      fprintf(stderr, "record %zu has a leave of no tiles\n", record_no);
      goto errored;
    }
    OfsLen cur_ofs_len = { .ofs = (uint32_t)wl.tiles_bytes.len, .len = 0 }; // assume no overflow.
    for (size_t i = 0; i < leave_len; ) {
      ParsedTile parsed_tile = tileset_parse(leave + i);
      if (!parsed_tile.len) {
        fprintf(stderr, "record %zu: bad tile at offset %zu of its leave\n", record_no, i);
        goto errored;
      }
      vecByte_push(&wl.tiles_bytes, &parsed_tile.index);
      i += parsed_tile.len;
      ++cur_ofs_len.len;
    }
    float val;
    if (memchr(value, '\0', value_len) || !parse_leave_value(value, &val)) {
      fprintf(stderr, "record %zu: bad value\n", record_no);
      goto errored;
    }
    sort_tiles(wl.tiles_bytes.ptr + cur_ofs_len.ofs, cur_ofs_len.len);
    if (this_is_big_endian) {
      vecByte_push(&wl.tiles_bytes, ((uint8_t *)&val) + 3);
      vecByte_push(&wl.tiles_bytes, ((uint8_t *)&val) + 2);
      vecByte_push(&wl.tiles_bytes, ((uint8_t *)&val) + 1);
      vecByte_push(&wl.tiles_bytes, (uint8_t *)&val);
    } else {
      vecByte_push(&wl.tiles_bytes, (uint8_t *)&val);
      vecByte_push(&wl.tiles_bytes, ((uint8_t *)&val) + 1);
      vecByte_push(&wl.tiles_bytes, ((uint8_t *)&val) + 2);
      vecByte_push(&wl.tiles_bytes, ((uint8_t *)&val) + 3);
    }
    vecOfsLen_push(&wl.tiles_slices, &cur_ofs_len);
  }
  defer_free_file_content = false; free(file_content);
  if (!offsets_fit(&wl, 0)) goto errored;
  wordlist_sort(&wl);
  for (size_t r = 1; r < wl.tiles_slices.len; ++r) {
    if (eql_tiles_slices(&wl.tiles_slices.ptr[r], &wl.tiles_slices.ptr[r - 1])) {
      fputs("a leave is listed twice\n", stderr);
      goto errored;
    }
  }
  VecU32 ret = vecU32_new(); defer_free_ret = true;
  xwgc_build(&ret, &wl, false, build_layout, false, kwgc_write_node, 0x400000);
  if (!ret.len) goto errored;
  size_t out_len = ret.len + wl.tiles_slices.len + 2;
  uint8_t *out = malloc_or_die(out_len * sizeof(uint32_t)); defer_free_out = true;
  uint8_t *pout = out;
  *pout++ = ret.len;
  *pout++ = ret.len >> 8;
  *pout++ = ret.len >> 16;
  *pout++ = ret.len >> 24;
  memcpy(pout, ret.ptr, ret.len * sizeof(uint32_t));
  pout += ret.len * sizeof(uint32_t);
  *pout++ = wl.tiles_slices.len;
  *pout++ = wl.tiles_slices.len >> 8;
  *pout++ = wl.tiles_slices.len >> 16;
  *pout++ = wl.tiles_slices.len >> 24;
  for (size_t i = 0; i < wl.tiles_slices.len; ++i) {
    OfsLen *this_word = &wl.tiles_slices.ptr[i];
    uint8_t *p = &wl.tiles_bytes.ptr[this_word->ofs + this_word->len];
    *pout++ = *p++;
    *pout++ = *p++;
    *pout++ = *p++;
    *pout++ = *p++;
  }
  if (!write_all(out_path, out, out_len * sizeof(uint32_t))) goto errored;
  goto cleanup;
errored: errored = true;
cleanup:
  if (defer_free_out) free(out);
  if (defer_free_ret) vecU32_free(&ret);
  if (defer_free_wl) wordlist_free(&wl);
  if (defer_free_record) { free(record.buf); free(record.starts); }
  if (defer_free_file_content) free(file_content);
  return !errored;
}

// a list of nodes a dump is inside: its first node, or the next for a klv,
// the last tile taken from it, and the length of the word before it
typedef struct {
  uint32_t p;
  int prev_tile;
  size_t word_len;
} DumpList;

#define VEC_ELT_NAME DumpList
#define VEC_ELT_T DumpList
#include "generic_vec.c"
#undef VEC_ELT_T
#undef VEC_ELT_NAME

typedef struct { uint32_t p : 22; bool e : 1, d : 1; uint8_t c : 8; } KwgNode; // compiler-specific UB.

#define XWG_NODE_T KwgNode
#define XWG_NAME kwg
#include "generic_xwg_read.c"
#undef XWG_NAME
#undef XWG_NODE_T

typedef struct { uint8_t c : 6; bool e : 1, d : 1; uint32_t p : 24; } KbwgNode; // compiler-specific UB.

#define XWG_NODE_T KbwgNode
#define XWG_NAME kbwg
#include "generic_xwg_read.c"
#undef XWG_NAME
#undef XWG_NODE_T

void dump_klv2(KwgNode *kwg, const uint32_t word_counts[static 1], VecChar *word, uint32_t root_p, Tile tileset[static 1], float **klv_ptr) {
  VecDumpList lists = vecDumpList_new(); // those the word is inside
  vecDumpList_push(&lists, &(DumpList){ .p = root_p, .prev_tile = -1, .word_len = word->len });
  while (lists.len) {
    DumpList *list = &lists.ptr[lists.len - 1];
    word->len = list->word_len;
    uint32_t p = list->p;
    if (!p) {
      --lists.len;
      continue;
    }
    list->p = kwg[p].e ? 0 : p + 1;
    size_t label_len = strlen(tileset[kwg[p].c].label);
    size_t len = word->len + label_len;
    vecChar_ensure_cap(word, len);
    memcpy(word->ptr + word->len, tileset[kwg[p].c].label, label_len);
    word->len = len;
    if (kwg[p].d) {
      // find the required precision between 1 and 16.
      char s[128];
      float check;
#define precision_le(n, t, f) (((snprintf(s, sizeof(s), "%." #n "f", **klv_ptr), sscanf(s, "%f", &check)) == 1 && check == **klv_ptr) ? t : f)
      int precision = precision_le(8,
        precision_le(4,
          precision_le(2, precision_le(1, 1, 2), precision_le(3, 3, 4)),
          precision_le(6, precision_le(5, 5, 6), precision_le(7, 7, 8))),
        precision_le(12,
          precision_le(10, precision_le(9, 9, 10), precision_le(11, 11, 12)),
          precision_le(14, precision_le(13, 13, 14), precision_le(15, 15, 16))));
      printf("%.*s,%.*f\n", (int)len, word->ptr, precision, *(*klv_ptr)++);
    }
    if (kwg[p].p && word_counts[kwg[p].p]) vecDumpList_push(&lists, &(DumpList){ .p = kwg[p].p, .prev_tile = -1, .word_len = len });
  }
  vecDumpList_free(&lists);
}

bool do_read_klv(const char *in, Tile tileset[static 1], size_t tileset_len) {
  bool errored = false;
  bool defer_free_file_content = false;
  bool defer_free_word_counts = false;
  bool defer_free_klv1_values = false;
  bool defer_free_word = false;
  size_t file_size;
  uint8_t *file_content = read_all(in, &file_size, 0); if (!file_content) goto errored; defer_free_file_content = true;
  if (is_big_endian()) swap_bytes_32(file_content, file_size);
  // a leave table as wolges loads one before read reads it (klv.rs split_klv,
  // load_leaves_graph): its header, the kwg it declares, the leaves' count,
  // values all of one width, a sound kwg, and one value a leave
  if (file_size < sizeof(uint32_t)) {
    fputs("klv is too short for its header\n", stderr);
    goto errored;
  }
  uint32_t num_kwg_nodes = *(uint32_t *)file_content;
  size_t kwg_len = (size_t)num_kwg_nodes * sizeof(uint32_t);
  if (file_size - sizeof(uint32_t) < kwg_len || file_size - sizeof(uint32_t) - kwg_len < sizeof(uint32_t)) {
    fputs("klv is too short for the kwg it declares\n", stderr);
    goto errored;
  }
  KwgNode *kwg = (KwgNode *)(file_content + sizeof(uint32_t));
  uint32_t num_leaves = *(uint32_t *)(file_content + sizeof(uint32_t) + kwg_len);
  uint8_t *values = file_content + 2 * sizeof(uint32_t) + kwg_len;
  size_t values_len = file_size - 2 * sizeof(uint32_t) - kwg_len;
  // a klv's values are 16 bits, in 256ths, where a klv2's are f32; the size
  // tells them apart, as read tells them
  bool is_klv2 = (size_t)num_leaves * 4 == values_len;
  if (!is_klv2 && (size_t)num_leaves * 2 != values_len) {
    fprintf(stderr, "klv has %zu bytes for its %u leave values\n", values_len, num_leaves);
    goto errored;
  }
  uint32_t *word_counts;
  if (!check_kwg(kwg, kwg_len, &word_counts)) goto errored;
  defer_free_word_counts = true;
  uint32_t num_words = kwg[0].p ? word_counts[kwg[0].p] : 0;
  if (num_words != num_leaves) {
    fprintf(stderr, "klv has %u leave values for %u leaves\n", num_leaves, num_words);
    goto errored;
  }
  // a tile past these tiles has no label to write
  for (uint32_t i = 0; i < num_kwg_nodes; ++i) {
    if (kwg[i].c >= tileset_len) {
      fprintf(stderr, "klv has tile %u, past these %zu tiles\n", (unsigned)kwg[i].c, tileset_len);
      goto errored;
    }
  }
  float *klv_values = (float *)values;
  // a klv2 value is refused as a load refuses it, and as a leave file's value
  // is (parse_leave_value): not a number, or v * 1000 outside -2^31 .. 2^31
  for (uint32_t i = 0; is_klv2 && i < num_leaves; ++i) {
    float milli = klv_values[i] * 1000.0f;
    if (!(milli >= -2147483648.0f && milli < 2147483648.0f)) {
      fprintf(stderr, "klv's leave %u has the value %g, which a leave cannot hold\n", i, (double)klv_values[i]);
      goto errored;
    }
  }
  float *klv1_values = NULL;
  if (!is_klv2) {
    klv1_values = malloc_or_die(((size_t)num_leaves + 1) * sizeof(float)); defer_free_klv1_values = true;
    for (uint32_t i = 0; i < num_leaves; ++i) {
      int16_t v;
      memcpy(&v, values + 2 * (size_t)i, sizeof(v));
      klv1_values[i] = (float)v * (1.0f / 256.0f);
    }
    klv_values = klv1_values;
  }
  VecChar word = vecChar_new(); defer_free_word = true;
  dump_klv2(kwg, word_counts, &word, kwg[0].p, tileset, &klv_values);
  goto cleanup;
errored: errored = true;
cleanup:
  if (defer_free_word) vecChar_free(&word);
  if (defer_free_klv1_values) free(klv1_values);
  if (defer_free_word_counts) free(word_counts);
  if (defer_free_file_content) free(file_content);
  return !errored;
}

// --tiles: an alphabet wolges bundles, by the name its buildlex takes; or
// --tiles-file: an alphabet file read as buildlex reads one (alphabet.rs
// new_static_from_text): UTF-8 text, a tile a line -- label, blank label,
// count (0 to 255), score (-32 to 32), vowel (0 or 1), the number of alias
// labels and those, the number of alias blank labels and those; 1 to 64 tiles

bool tiles_by_name(const char *name, Tile **tileset, size_t *tileset_len, ParsedTile (**tileset_parse)(uint8_t *)) {
  const struct {
    const char *name;
    Tile *tileset;
    size_t tileset_len;
    ParsedTile (*tileset_parse)(uint8_t *);
  } named[] = {
    { "catalan", catalan_tileset, catalan_tileset_len, catalan_tileset_parse },
    { "decimal", decimal_tileset, decimal_tileset_len, decimal_tileset_parse },
    { "dutch", dutch_tileset, dutch_tileset_len, dutch_tileset_parse },
    { "english", english_tileset, english_tileset_len, english_tileset_parse },
    { "french", french_tileset, french_tileset_len, french_tileset_parse },
    { "german", german_tileset, german_tileset_len, german_tileset_parse },
    { "hex", hex_tileset, hex_tileset_len, hex_tileset_parse },
    { "hong-kong-english", hong_kong_english_tileset, hong_kong_english_tileset_len, hong_kong_english_tileset_parse },
    { "italian", italian_tileset, italian_tileset_len, italian_tileset_parse },
    { "norwegian", norwegian_tileset, norwegian_tileset_len, norwegian_tileset_parse },
    { "polish", polish_tileset, polish_tileset_len, polish_tileset_parse },
    { "slovene", slovene_tileset, slovene_tileset_len, slovene_tileset_parse },
    { "spanish", spanish_tileset, spanish_tileset_len, spanish_tileset_parse },
    { "super-catalan", super_catalan_tileset, super_catalan_tileset_len, super_catalan_tileset_parse },
    { "super-english", super_english_tileset, super_english_tileset_len, super_english_tileset_parse },
    { "super-german", super_german_tileset, super_german_tileset_len, super_german_tileset_parse },
    { "swedish", swedish_tileset, swedish_tileset_len, swedish_tileset_parse },
  };
  for (size_t i = 0; i < sizeof(named) / sizeof(named[0]); ++i) {
    if (!strcmp(name, named[i].name)) {
      *tileset = named[i].tileset;
      *tileset_len = named[i].tileset_len;
      *tileset_parse = named[i].tileset_parse;
      return true;
    }
  }
  fprintf(stderr, "\"%s\" is not bundled tiles:", name);
  for (size_t i = 0; i < sizeof(named) / sizeof(named[0]); ++i) fprintf(stderr, "%s %s", i ? "," : "", named[i].name);
  fputc('\n', stderr);
  return false;
}

// the length of the whitespace character at p, as Rust's char::is_whitespace
// takes it (U+0009 to U+000D, U+0020, U+0085, U+00A0, U+1680, U+2000 to
// U+200A, U+2028, U+2029, U+202F, U+205F, U+3000), else 0; p is in UTF-8 text
static size_t ws_len(const uint8_t *p) {
  if ((p[0] >= 0x09 && p[0] <= 0x0d) || p[0] == 0x20) return 1;
  if (p[0] == 0xc2 && (p[1] == 0x85 || p[1] == 0xa0)) return 2;
  if (p[0] == 0xe1 && p[1] == 0x9a && p[2] == 0x80) return 3;
  if (p[0] == 0xe2 && p[1] == 0x80 && ((p[2] >= 0x80 && p[2] <= 0x8a) || p[2] == 0xa8 || p[2] == 0xa9 || p[2] == 0xaf)) return 3;
  if (p[0] == 0xe2 && p[1] == 0x81 && p[2] == 0x9f) return 3;
  if (p[0] == 0xe3 && p[1] == 0x80 && p[2] == 0x80) return 3;
  return 0;
}

// the next token of the line [*p, end), past whitespace
static bool next_token(const uint8_t **p, const uint8_t *end, const uint8_t **tok, size_t len[static 1]) {
  size_t w;
  while (*p < end && (w = ws_len(*p))) *p += w;
  if (*p == end) return false;
  *tok = *p;
  while (*p < end && !ws_len(*p)) ++*p;
  *len = (size_t)(*p - *tok);
  return true;
}

// a token as Rust's from_str reads an integer: an optional '+' (or '-' when
// signed) and decimal digits, nothing else; then within [lo, hi]
static bool token_int(const uint8_t *tok, size_t len, bool is_signed, long long lo, long long hi, long long v[static 1]) {
  size_t i = 0;
  bool neg = false;
  if (i < len && (tok[i] == '+' || (is_signed && tok[i] == '-'))) neg = tok[i++] == '-';
  if (i == len) return false;
  long long x = 0;
  for (; i < len; ++i) {
    if (tok[i] < '0' || tok[i] > '9') return false;
    if (x > (LLONG_MAX - 9) / 10) return false;
    x = x * 10 + (tok[i] - '0');
  }
  if (neg) x = -x;
  if (x < lo || x > hi) return false;
  *v = x;
  return true;
}

typedef struct {
  const uint8_t *bytes;
  size_t len;
  uint8_t index;
} FileLabel;

typedef struct {
  FileLabel *labels;
  size_t num_labels, cap_labels;
  size_t start[257]; // labels by first byte: [start[b], start[b + 1])
} FileReader;

// as buildlex's readers: a word takes every tile but 0 by its labels, its
// blank labels and their aliases; a leave also takes tile 0 by its label and
// that label's aliases, and no blank label that begins with one of those
// (alphabet.rs new_for_words, new_for_racks)
FileReader file_words, file_racks; // global: a tileset's parse takes only the text

static void file_reader_push(FileReader *r, const char *label, size_t index) {
  if (r->num_labels == r->cap_labels) {
    r->cap_labels = r->cap_labels ? r->cap_labels * 2 : 128;
    r->labels = realloc_or_die(r->labels, r->cap_labels * sizeof(FileLabel));
  }
  r->labels[r->num_labels++] = (FileLabel){ .bytes = (const uint8_t *)label, .len = strlen(label), .index = (uint8_t)index };
}

// by first byte, then the longer first, then the lower tile (alphabet.rs
// new_for_tiles), so the first label that matches is the greedy match
static int qc_file_labels(const void *a, const void *b) {
  const FileLabel *la = a, *lb = b;
  if (la->bytes[0] != lb->bytes[0]) return la->bytes[0] < lb->bytes[0] ? -1 : 1;
  if (la->len != lb->len) return la->len > lb->len ? -1 : 1;
  return (la->index > lb->index) - (la->index < lb->index);
}

static void file_reader_index(FileReader *r) {
  qsort(r->labels, r->num_labels, sizeof(FileLabel), qc_file_labels);
  size_t i = 0;
  for (size_t b = 0; b < 256; ++b) {
    r->start[b] = i;
    while (i < r->num_labels && (size_t)r->labels[i].bytes[0] == b) ++i;
  }
  r->start[256] = i;
}

// a label holds no whitespace, so the text's line end stops every compare
static ParsedTile file_parse(const FileReader *r, const uint8_t *ptr) {
  for (size_t i = r->start[*ptr]; i < r->start[*ptr + 1]; ++i) {
    const FileLabel *l = &r->labels[i];
    size_t n = 0;
    while (n < l->len && ptr[n] == l->bytes[n]) ++n;
    if (n == l->len) return (ParsedTile){ .len = n, .index = l->index };
  }
  return (ParsedTile){ .len = 0, .index = 0 };
}

ParsedTile file_words_parse(uint8_t *ptr) { return file_parse(&file_words, ptr); }
ParsedTile file_racks_parse(uint8_t *ptr) { return file_parse(&file_racks, ptr); }

typedef enum { Label_Main, Label_Alias, Label_Blank, Label_BlankAlias } LabelKind;

typedef struct {
  char *s;
  size_t tile;
  LabelKind kind;
} FileEntry;

static bool begins_with_tile_0(const FileEntry entries[], size_t num_entries, const char *s) {
  for (size_t i = 0; i < num_entries && !entries[i].tile; ++i) {
    if (entries[i].kind != Label_Main && entries[i].kind != Label_Alias) continue;
    if (!strncmp(s, entries[i].s, strlen(entries[i].s))) return true;
  }
  return false;
}

bool tiles_from_file(const char *path, Tile **tileset, size_t *tileset_len) {
  size_t len;
  uint8_t *text = read_all(path, &len, 0);
  if (!text) {
    fprintf(stderr, "\"%s\" is not a readable file\n", path);
    return false;
  }
  if (!is_utf8(text, len)) {
    fprintf(stderr, "\"%s\" is not a readable file: not UTF-8\n", path);
    return false;
  }
  FileEntry *entries = NULL;
  size_t num_entries = 0, cap_entries = 0, num_tiles = 0, line_no = 0;
  const char *why = NULL;
  const uint8_t *end_of_text = text + len;
  // lines as Rust's str::lines: split at '\n', and a final '\n' ends the last
  // line rather than starting an empty one; a '\r' is whitespace to a token
  for (const uint8_t *line = text; line < end_of_text; ) {
    const uint8_t *eol = memchr(line, '\n', (size_t)(end_of_text - line));
    if (!eol) eol = end_of_text;
    ++line_no;
    const uint8_t *p = line;
    // each token in turn: the labels, then the five numbers between them
    long long freq, score, vowel, count[2];
    for (int field = 0; field < 7 && !why; ++field) {
      const uint8_t *tok;
      size_t tok_len;
      if (!next_token(&p, eol, &tok, &tok_len)) { why = "not enough tokens"; break; }
      switch (field) {
      case 0: case 1:
        if (memchr(tok, '\0', tok_len)) { why = "a label holds a nul byte"; break; }
        if (num_entries == cap_entries) {
          cap_entries = cap_entries ? cap_entries * 2 : 256;
          entries = realloc_or_die(entries, cap_entries * sizeof(FileEntry));
        }
        entries[num_entries] = (FileEntry){ .s = malloc_or_die(tok_len + 1), .tile = num_tiles, .kind = field ? Label_Blank : Label_Main };
        memcpy(entries[num_entries].s, tok, tok_len);
        entries[num_entries++].s[tok_len] = '\0';
        break;
      case 2:
        if (!token_int(tok, tok_len, false, 0, 255, &freq)) why = "a count is a number from 0 to 255";
        break;
      case 3:
        if (!token_int(tok, tok_len, true, -128, 127, &score)) why = "a score is a number from -128 to 127";
        else if (score < -32 || score > 32) why = "a tile scores from -32 to 32";
        break;
      case 4:
        if (!token_int(tok, tok_len, false, 0, 255, &vowel)) why = "a vowel flag is a number from 0 to 255";
        else if (vowel > 1) why = "invalid bool";
        break;
      case 5: case 6:
        if (!token_int(tok, tok_len, false, 0, LLONG_MAX, &count[field - 5])) { why = "an alias count is a number"; break; }
        for (long long a = 0; a < count[field - 5]; ++a) {
          if (!next_token(&p, eol, &tok, &tok_len)) { why = "not enough tokens"; break; }
          if (memchr(tok, '\0', tok_len)) { why = "a label holds a nul byte"; break; }
          if (num_entries == cap_entries) {
            cap_entries = cap_entries ? cap_entries * 2 : 256;
            entries = realloc_or_die(entries, cap_entries * sizeof(FileEntry));
          }
          entries[num_entries] = (FileEntry){ .s = malloc_or_die(tok_len + 1), .tile = num_tiles, .kind = field == 5 ? Label_Alias : Label_BlankAlias };
          memcpy(entries[num_entries].s, tok, tok_len);
          entries[num_entries++].s[tok_len] = '\0';
        }
        break;
      }
    }
    if (why) break;
    const uint8_t *extra;
    size_t extra_len;
    if (next_token(&p, eol, &extra, &extra_len)) { why = "too many tokens"; break; }
    ++num_tiles;
    line = eol < end_of_text ? eol + 1 : eol;
  }
  if (why) {
    fprintf(stderr, "%s: line %zu: %s\n", path, line_no, why);
    return false;
  }
  if (num_tiles < 1 || num_tiles > 64) {
    fprintf(stderr, "%s: a tiles file has from 1 to 64 tiles\n", path);
    return false;
  }
  Tile *out = malloc_or_die(num_tiles * sizeof(Tile));
  for (size_t i = 0; i < num_entries; ++i) {
    FileEntry *e = &entries[i];
    if (e->kind == Label_Main) out[e->tile].label = e->s;
    if (e->kind == Label_Blank) out[e->tile].blank_label = e->s;
    bool is_blank = e->kind == Label_Blank || e->kind == Label_BlankAlias;
    if (!is_blank || (e->tile > 0 && !begins_with_tile_0(entries, num_entries, e->s))) file_reader_push(&file_racks, e->s, e->tile);
    if (e->tile > 0) file_reader_push(&file_words, e->s, e->tile);
  }
  file_reader_index(&file_words);
  file_reader_index(&file_racks);
  *tileset = out;
  *tileset_len = num_tiles;
  return true;
}

// getopt_long from the start of another argv
static void reset_getopt(void) {
#ifdef __GLIBC__
  optind = 0;
#else
  optreset = 1;
  optind = 1;
#endif
}

static bool pick(const char *opt, const char *val, const char *const names[], int num_names, int index[static 1]) {
  for (int i = 0; i < num_names; ++i) {
    if (!strcmp(val, names[i])) {
      *index = i;
      return true;
    }
  }
  fprintf(stderr, "--%s cannot be \"%s\"\n", opt, val);
  return false;
}

static const char *const layout_names[] = { "wolges", "magpie", "magpiemerged", "legacy", "experimental" };
static const BuildLayout layouts[] = { BuildLayout_Wolges, BuildLayout_Magpie, BuildLayout_MagpieMerged, BuildLayout_Legacy, BuildLayout_Experimental };

static bool positionals(int argc, char **argv, int want, const char *what) {
  if (argc - optind == want) return true;
  fprintf(stderr, "%s takes %s\n", argv[0], what);
  return false;
}

bool run_kwg(int argc, char **argv, ParsedTile words_parse(uint8_t *), ParsedTile racks_parse(uint8_t *)) {
  static const struct option opts[] = {
    { "graph", required_argument, NULL, 'g' },
    { "words", required_argument, NULL, 'w' },
    { "layout", required_argument, NULL, 'l' },
    { "kbwg", no_argument, NULL, 'b' },
    { "blanks", no_argument, NULL, 'z' },
    { "reordered", no_argument, NULL, 'r' },
    { NULL, 0, NULL, 0 },
  };
  int graph = -1, words = 0, layout = 0;
  bool kbwg = false, blanks = false, reordered = false;
  for (int c; (c = getopt_long(argc, argv, "", opts, NULL)) != -1; ) {
    switch (c) {
    case 'g': if (!pick("graph", optarg, (const char *const[]){ "gaddawg", "dawg" }, 2, &graph)) return false; break;
    case 'w': if (!pick("words", optarg, (const char *const[]){ "plain", "alphagrams" }, 2, &words)) return false; break;
    case 'l': if (!pick("layout", optarg, layout_names, 5, &layout)) return false; break;
    case 'b': kbwg = true; break;
    case 'z': blanks = true; break;
    case 'r': reordered = true; break;
    default: return false;
    }
  }
  if (!positionals(argc, argv, 2, "the words, one a line, and the word graph to write")) return false;
  if (blanks && graph == 0) {
    fputs("--blanks makes a dawg: tile 0 is the gaddag's separator\n", stderr);
    return false;
  }
  bool alphagrams = words == 1;
  if (reordered && alphagrams) {
    fputs("alphagrams cannot be reordered: an alpha dawg is walked in tile order\n", stderr);
    return false;
  }
  // gaddawg, or a dawg for alphagrams or --blanks, unless --graph says
  bool is_gaddag = graph == -1 ? !alphagrams && !blanks : graph == 0;
  if (!strcmp(argv[optind + 1], "-")) time_goes_to_stderr = true;
  // a word holding tile 0 reads it as a leave does
  return do_kwg(argv[optind], argv[optind + 1], blanks ? racks_parse : words_parse, layouts[layout], reordered, alphagrams, is_gaddag, kbwg, blanks);
}

bool run_klv(int argc, char **argv, ParsedTile tileset_parse(uint8_t *)) {
  static const struct option opts[] = {
    { "klv-format", required_argument, NULL, 'k' },
    { "layout", required_argument, NULL, 'l' },
    { NULL, 0, NULL, 0 },
  };
  int klv = 0, layout = 0;
  for (int c; (c = getopt_long(argc, argv, "", opts, NULL)) != -1; ) {
    switch (c) {
    case 'k': if (!pick("klv-format", optarg, (const char *const[]){ "2" }, 1, &klv)) return false; break;
    case 'l': if (!pick("layout", optarg, layout_names, 5, &layout)) return false; break;
    default: return false;
    }
  }
  if (!positionals(argc, argv, 2, "the leaves and their values, leave,value a line, and the leave table to write")) return false;
  if (!strcmp(argv[optind + 1], "-")) time_goes_to_stderr = true;
  return do_klv(argv[optind], argv[optind + 1], tileset_parse, layouts[layout]);
}

// the reader's output: stdout, or the file stdout becomes
static bool output_to(const char *out) {
  time_goes_to_stderr = true;
  if (!strcmp(out, "-")) return true;
  if (freopen(out, "w", stdout)) return true;
  perror(out);
  return false;
}

bool run_read_kwg(int argc, char **argv, Tile tileset[static 1], size_t tileset_len) {
  static const struct option opts[] = {
    { "graph", required_argument, NULL, 'g' },
    { "kbwg", no_argument, NULL, 'b' },
    { "blanks", no_argument, NULL, 'z' },
    { NULL, 0, NULL, 0 },
  };
  int graph = 0;
  bool kbwg = false, blanks = false;
  for (int c; (c = getopt_long(argc, argv, "", opts, NULL)) != -1; ) {
    switch (c) {
    case 'g': if (!pick("graph", optarg, (const char *const[]){ "dawg", "gaddag" }, 2, &graph)) return false; break;
    case 'b': kbwg = true; break;
    case 'z': blanks = true; break;
    default: return false;
    }
  }
  if (!positionals(argc, argv, 2, "the word graph and the words to write")) return false;
  if (blanks && graph == 1) {
    fputs("--blanks reads a dawg: tile 0 is the gaddag's separator\n", stderr);
    return false;
  }
  if (!output_to(argv[optind + 1])) return false;
  return kbwg ? do_lang_rkbwg(argv[optind], tileset, tileset_len, graph, blanks)
              : do_lang_rkwg(argv[optind], tileset, tileset_len, graph, blanks);
}

bool run_read_klv(int argc, char **argv, Tile tileset[static 1], size_t tileset_len) {
  static const struct option opts[] = {
    { NULL, 0, NULL, 0 },
  };
  if (getopt_long(argc, argv, "", opts, NULL) != -1) return false;
  if (!positionals(argc, argv, 2, "the leave table and the leave,value lines to write")) return false;
  if (!output_to(argv[optind + 1])) return false;
  return do_read_klv(argv[optind], tileset, tileset_len);
}

void usage(FILE *f) {
  fputs(
    "usage: kwgc (--tiles NAME | --tiles-file FILE) <task> ...\n"
    "build word graphs and leave tables\n"
    "\n"
    "  --tiles NAME       bundled tiles:\n"
    "                     catalan, decimal, dutch, english, french, german, hex,\n"
    "                     hong-kong-english, italian, norwegian, polish, slovene,\n"
    "                     spanish, super-catalan, super-english, super-german,\n"
    "                     swedish\n"
    "  --tiles-file FILE  a tiles file instead\n"
    "\n"
    "  kwg [--graph gaddawg|dawg] [--words plain|alphagrams] [--layout L] [--reordered] [--kbwg] [--blanks] WORDS OUT\n"
    "    generate a word graph from a word list [default: gaddawg; dawg for --words alphagrams or --blanks]\n"
    "    --reordered: a smaller graph: each node's children in whatever order shares the most\n"
    "      nodes, instead of in tile order (not for alphagrams)\n"
    "    --blanks: a word may hold ? (tile 0); the graph is then a dawg\n"
    "  klv [--klv-format 2] [--layout L] LEAVES OUT\n"
    "    generate a leave table from leave,value lines\n"
    "  read-kwg [--graph dawg|gaddag] [--kbwg] [--blanks] KWG OUT\n"
    "    read a word graph's words, on a little-endian system\n"
    "    --blanks: the dawg may hold ? (tile 0), as kwg --blanks writes it\n"
    "  read-klv KLV OUT\n"
    "    read a leave table's leave,value lines, on a little-endian system\n"
    "\n"
    "  --layout: wolges (default), magpie, magpiemerged, legacy, experimental\n"
    "  input/output files can be \"-\" (not advisable for binary files)\n",
    f);
}

int main(int argc, char **argv) {
  struct timeval tv_start = now();
  static const struct option opts[] = {
    { "tiles", required_argument, NULL, 't' },
    { "tiles-file", required_argument, NULL, 'f' },
    { "help", no_argument, NULL, 'h' },
    { NULL, 0, NULL, 0 },
  };
  const char *tiles = NULL, *tiles_file = NULL;
  for (int c; (c = getopt_long(argc, argv, "+h", opts, NULL)) != -1; ) {
    if (c == 't') {
      tiles = optarg;
    } else if (c == 'f') {
      tiles_file = optarg;
    } else if (c == 'h') {
      usage(stdout);
      return 0;
    } else {
      usage(stderr);
      return 2;
    }
  }
  if (optind >= argc) {
    usage(stderr);
    return 2;
  }
  if (!tiles == !tiles_file) {
    usage(stderr);
    return 2;
  }
  Tile *tileset;
  size_t tileset_len;
  ParsedTile (*words_parse)(uint8_t *);
  ParsedTile (*racks_parse)(uint8_t *);
  if (tiles_file) {
    if (!tiles_from_file(tiles_file, &tileset, &tileset_len)) return 1;
    words_parse = file_words_parse;
    racks_parse = file_racks_parse;
  } else {
    if (!tiles_by_name(tiles, &tileset, &tileset_len, &words_parse)) return 1;
    racks_parse = words_parse;
  }
  const char *task = argv[optind];
  int task_argc = argc - optind;
  char **task_argv = argv + optind;
  reset_getopt();
  bool ok;
  if (!strcmp(task, "kwg")) {
    ok = run_kwg(task_argc, task_argv, words_parse, racks_parse);
  } else if (!strcmp(task, "klv")) {
    ok = run_klv(task_argc, task_argv, racks_parse);
  } else if (!strcmp(task, "read-kwg")) {
    ok = run_read_kwg(task_argc, task_argv, tileset, tileset_len);
  } else if (!strcmp(task, "read-klv")) {
    ok = run_read_klv(task_argc, task_argv, tileset, tileset_len);
  } else {
    fprintf(stderr, "no task \"%s\"\n", task);
    usage(stderr);
    return 2;
  }
  if (fflush(stdout) || ferror(stdout)) {
    perror("the output is not whole");
    return 1;
  }
  if (!ok) return 1;
  struct timeval tv_end = now();
  FILE *time_stream = time_goes_to_stderr ? stderr : stdout;
  fputs("time taken: ", time_stream);
  fprint_dur_us(time_stream, tv_end, tv_start);
  fputs("s\n", time_stream);
  return 0;
}

/* Copyright (c) 2026 Huawei Technologies Co., Ltd. */
#include "ms_hash.h"
#include "ms_allocator.h"
#include <stddef.h>
#include <string.h>
#if defined(__aarch64__)
#include <arm_neon.h>
#elif defined(__SSE2__)
#include <emmintrin.h>
#endif

#define GROUP_SLOTS 16u

typedef struct {
  uint64_t lo, hi;
  uint32_t alias;
  uint32_t reserved;
} compact_entry;
_Static_assert(sizeof(compact_entry) == 24u, "compact entry layout changed");

struct ms_hash_compact {
  uint16_t *tags; /* Zero means empty. Groups contain 16 adjacent tags. */
  compact_entry *entries;
  uint64_t capacity;
  uint32_t group_mask;
};

typedef struct { uint32_t matches; int has_empty; } group_result;

#if defined(__SSE2__) && !defined(__aarch64__)
static inline uint32_t compress_mask(uint32_t x) {
  x &= 0x5555u;
  x = (x | (x >> 1)) & 0x3333u;
  x = (x | (x >> 2)) & 0x0f0fu;
  return (x | (x >> 4)) & 0xffu;
}
#endif

static inline group_result compare_group(const uint16_t *tags, uint16_t tag) {
  group_result r;
#if defined(__aarch64__)
  static const uint8_t bit_values[8] = {1,2,4,8,16,32,64,128};
  uint16x8_t a = vld1q_u16(tags), b = vld1q_u16(tags + 8);
  uint16x8_t target = vdupq_n_u16(tag);
  uint8x8_t weights = vld1_u8(bit_values);
  uint8x8_t ma = vmovn_u16(vceqq_u16(a, target));
  uint8x8_t mb = vmovn_u16(vceqq_u16(b, target));
  r.matches = (uint32_t)vaddv_u8(vand_u8(ma, weights)) |
              ((uint32_t)vaddv_u8(vand_u8(mb, weights)) << 8);
  r.has_empty = vminvq_u16(vminq_u16(a, b)) == 0u;
#elif defined(__SSE2__)
  __m128i a = _mm_loadu_si128((const __m128i *)(const void *)tags);
  __m128i b = _mm_loadu_si128((const __m128i *)(const void *)(tags + 8));
  __m128i target = _mm_set1_epi16((short)tag), zero = _mm_setzero_si128();
  r.matches = compress_mask((uint32_t)_mm_movemask_epi8(_mm_cmpeq_epi16(a, target))) |
      (compress_mask((uint32_t)_mm_movemask_epi8(_mm_cmpeq_epi16(b, target))) << 8);
  r.has_empty = _mm_movemask_epi8(_mm_or_si128(_mm_cmpeq_epi16(a, zero),
                                               _mm_cmpeq_epi16(b, zero))) != 0;
#else
  r.matches = 0u; r.has_empty = 0;
  for (uint32_t s = 0; s < GROUP_SLOTS; s++) {
    if (tags[s] == tag) r.matches |= 1u << s;
    r.has_empty |= tags[s] == 0u;
  }
#endif
  return r;
}

static inline uint16_t short_tag(uint32_t hash) {
  uint16_t tag = (uint16_t)(hash >> 16);
  return tag != 0u ? tag : 1u;
}

static inline int find_hashed(const ms_hash *table, const uint8_t *key,
                               uint32_t hash, uint32_t *alias) {
  const struct ms_hash_compact *c = table->compact;
  uint32_t group = hash & c->group_mask;
  uint16_t tag = short_tag(hash);
  uint64_t lo, hi;
  memcpy(&lo, key, 8); memcpy(&hi, key + 8, 8);
  /* At most 75% of the slots are occupied. The bound also makes termination
   * explicit if an invalid/corrupt table is encountered. */
  for (uint32_t probe = 0; probe <= c->group_mask; probe++) {
    uint64_t base = (uint64_t)group * GROUP_SLOTS;
    group_result r = compare_group(c->tags + base, tag);
    while (r.matches != 0u) {
      uint32_t s = (uint32_t)__builtin_ctz(r.matches);
      const compact_entry *entry = c->entries + base + s;
      if (entry->lo == lo && entry->hi == hi) {
        *alias = entry->alias;
        return MS_SUCCESS;
      }
      r.matches &= r.matches - 1u;
    }
    if (r.has_empty) return MS_FIND_FAIL;
    group = (group + 1u) & c->group_mask;
  }
  return MS_FIND_FAIL;
}

int hash_compact_find(const ms_hash *table, const uint8_t *key, uint32_t *alias) {
  return find_hashed(table, key, table->hash_func(key, 16u), alias);
}

int hash_compact_build(ms_hash **out, const void *keys, const uint32_t *aliases,
                        uint32_t count, ms_hash_function_t function) {
  ms_hash *table;
  struct ms_hash_compact *c;
  uint64_t capacity = GROUP_SLOTS;
  uint64_t wanted = ((uint64_t)count * 4u + 2u) / 3u;
  int ret;
  *out = NULL;
  while (capacity < wanted) capacity <<= 1;
  if (capacity > SIZE_MAX / sizeof(compact_entry)) return MS_MALLOC_FAIL;
  table = ms_database_aligned_alloc(sizeof(*table), 64u);
  if (table == NULL) return MS_MALLOC_FAIL;
  memset(table, 0, sizeof(*table));
  table->key_size = 16u;
  ret = hash_table_select_function(table, function);
  if (ret != MS_SUCCESS) {
    ms_database_aligned_free(table);
    return ret;
  }
  c = ms_database_malloc(sizeof(*c));
  if (c == NULL) { ms_database_aligned_free(table); return MS_MALLOC_FAIL; }
  memset(c, 0, sizeof(*c));
  table->compact = c;
  c->capacity = capacity;
  c->group_mask = (uint32_t)(capacity / GROUP_SLOTS - 1u);
  c->tags = ms_database_aligned_alloc((size_t)capacity * sizeof(uint16_t), 64u);
  c->entries = ms_database_aligned_alloc((size_t)capacity * sizeof(compact_entry), 64u);
  if (c->tags == NULL || c->entries == NULL) {
    hash_compact_free(table); ms_database_aligned_free(table);
    return MS_MALLOC_FAIL;
  }
  memset(c->tags, 0, (size_t)capacity * sizeof(uint16_t));
  for (uint32_t i = 0; i < count; i++) {
    const uint8_t *key = (const uint8_t *)keys + (size_t)i * 16u;
    uint32_t hash = table->hash_func(key, 16u);
    uint32_t group = hash & c->group_mask;
    uint32_t alias = aliases != NULL ? aliases[i] : i + 1u;
    uint16_t tag = short_tag(hash);
    uint64_t lo, hi;
    memcpy(&lo, key, 8); memcpy(&hi, key + 8, 8);
    for (;;) {
      uint64_t base = (uint64_t)group * GROUP_SLOTS;
      group_result r = compare_group(c->tags + base, tag);
      int updated = 0;
      while (r.matches != 0u) {
        uint32_t s = (uint32_t)__builtin_ctz(r.matches);
        compact_entry *entry = c->entries + base + s;
        if (entry->lo == lo && entry->hi == hi) {
          entry->alias = alias; updated = 1; break;
        }
        r.matches &= r.matches - 1u;
      }
      if (updated) break;
      if (r.has_empty) {
        uint32_t s = 0u;
        while (c->tags[base + s] != 0u) s++;
        c->entries[base + s] = (compact_entry){lo, hi, alias, 0u};
        c->tags[base + s] = tag;
        table->rule_count++;
        break;
      }
      group = (group + 1u) & c->group_mask;
    }
  }
  table->build_ok = 1;
  table->read_only = 1;
  *out = table;
  return MS_SUCCESS;
}

void hash_compact_free(ms_hash *table) {
  struct ms_hash_compact *c = table->compact;
  if (c != NULL) {
    ms_database_aligned_free(c->entries);
    ms_database_aligned_free(c->tags);
    ms_database_free(c);
    table->compact = NULL;
  }
}

uint64_t hash_compact_capacity(const ms_hash *table) {
  return table->compact->capacity;
}
uint64_t hash_compact_bytes(const ms_hash *table) {
  return sizeof(*table) + sizeof(*table->compact) +
      table->compact->capacity * (sizeof(uint16_t) + sizeof(compact_entry));
}

int hash_compact_bulk(const ms_hash *table, const void *const *keys,
                       uint32_t count, uint32_t *aliases, uint64_t *hit_mask) {
  uint32_t hashes[64];
  uint64_t mask = 0u;
  for (uint32_t i = 0; i < count; i++) {
    hashes[i] = table->hash_func(keys[i], 16u);
    __builtin_prefetch(table->compact->tags +
        (uint64_t)(hashes[i] & table->compact->group_mask) * GROUP_SLOTS, 0, 3);
  }
  for (uint32_t i = 0; i < count; i++) {
    aliases[i] = 0u;
    if (find_hashed(table, keys[i], hashes[i], &aliases[i]) == MS_SUCCESS)
      mask |= UINT64_C(1) << i;
  }
  *hit_mask = mask;
  return MS_SUCCESS;
}

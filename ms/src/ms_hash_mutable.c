/* Copyright (c) 2026 Huawei Technologies Co., Ltd. */
#include "ms_hash_internal.h"
#include "ms_allocator.h"
#include <limits.h>
#include <stddef.h>
#include <string.h>
#if defined(__aarch64__)
#include <arm_neon.h>
#elif defined(__SSE2__)
#include <emmintrin.h>
#endif

#ifndef MS_HASH_MUTABLE_SHARD_BITS
#define MS_HASH_MUTABLE_SHARD_BITS 12u
#endif
#if MS_HASH_MUTABLE_SHARD_BITS < 1 || MS_HASH_MUTABLE_SHARD_BITS > 16
#error Invalid mutable HASH shard count
#endif

#define SHARDS (1u << MS_HASH_MUTABLE_SHARD_BITS)
#define GROUP 16u
#define EMPTY 0u
#define DELETED UINT16_MAX
#define MAX_CAPACITY UINT32_C(0x80000000)

typedef struct __attribute__((aligned(64))) {
  pthread_rwlock_t lock;
  uint16_t *tags;
  ms_hash_compact_entry *entries;
  uint32_t capacity, size, deleted;
} mutable_shard;

struct ms_hash_mutable {
  mutable_shard shards[SHARDS];
  int reserve_attempted;
};

_Static_assert(sizeof(ms_hash_compact_entry) == 24u, "compact entry layout");
_Static_assert(sizeof(mutable_shard) % 64u == 0u, "shard lock alignment");

/* Spread all callback bits before splitting shard/index/fingerprint fields.
 * This is a deterministic mixer, not a claim of 64 bits of entropy: collisions
 * in the public 32-bit callback are still resolved by full key/length equality. */
static inline uint64_t spread(uint32_t hash) {
  uint64_t x = (uint64_t)hash + UINT64_C(0x9e3779b97f4a7c15);
  x = (x ^ (x >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
  x = (x ^ (x >> 27)) * UINT64_C(0x94d049bb133111eb);
  return x ^ (x >> 31);
}

static inline uint16_t fingerprint(uint64_t hash) {
  uint16_t tag = (uint16_t)(hash >> 48);
  if (tag == EMPTY) return 1u;
  return tag == DELETED ? (uint16_t)(DELETED - 1u) : tag;
}

static inline uint32_t initial_group(uint64_t hash, uint32_t capacity) {
  return (uint32_t)(hash >> MS_HASH_MUTABLE_SHARD_BITS) &
      (capacity / GROUP - 1u);
}

static inline uint32_t match_group(const uint16_t *tags, uint16_t tag,
                                    int *has_empty) {
#if defined(__aarch64__)
  static const uint8_t weights_bytes[8] = {1,2,4,8,16,32,64,128};
  uint16x8_t a = vld1q_u16(tags), b = vld1q_u16(tags + 8);
  uint16x8_t target = vdupq_n_u16(tag);
  uint8x8_t weights = vld1_u8(weights_bytes);
  *has_empty = vminvq_u16(vminq_u16(a, b)) == 0u;
  return (uint32_t)vaddv_u8(vand_u8(vmovn_u16(vceqq_u16(a,target)),weights)) |
      ((uint32_t)vaddv_u8(vand_u8(vmovn_u16(vceqq_u16(b,target)),weights)) << 8);
#elif defined(__SSE2__)
  __m128i a = _mm_loadu_si128((const __m128i *)(const void *)tags);
  __m128i b = _mm_loadu_si128((const __m128i *)(const void *)(tags + 8));
  __m128i target = _mm_set1_epi16((short)tag), zero = _mm_setzero_si128();
  uint32_t bits = (uint32_t)_mm_movemask_epi8(_mm_cmpeq_epi16(a,target)) |
      ((uint32_t)_mm_movemask_epi8(_mm_cmpeq_epi16(b,target)) << 16);
  *has_empty = _mm_movemask_epi8(_mm_or_si128(_mm_cmpeq_epi16(a,zero),
                                              _mm_cmpeq_epi16(b,zero))) != 0;
  bits &= UINT32_C(0x55555555);
  bits = (bits | (bits >> 1)) & UINT32_C(0x33333333);
  bits = (bits | (bits >> 2)) & UINT32_C(0x0f0f0f0f);
  bits = (bits | (bits >> 4)) & UINT32_C(0x00ff00ff);
  return (bits | (bits >> 8)) & UINT32_C(0xffff);
#else
  uint32_t mask = 0u;
  *has_empty = 0;
  for (uint32_t i = 0; i < GROUP; i++) {
    if (tags[i] == tag) mask |= 1u << i;
    *has_empty |= tags[i] == EMPTY;
  }
  return mask;
#endif
}

static inline ms_hash_compact_entry make_entry(const uint8_t *key,
                                                 uint32_t length,
                                                 uint32_t alias) {
  ms_hash_compact_entry e = {0,0,alias,length};
  /* Copy exactly length bytes, including for buffers next to a guard page. */
  if (length == 16u) {
    memcpy(&e.lo,key,8); memcpy(&e.hi,key + 8,8);
  } else {
    memcpy(&e,key,length);
  }
  return e;
}

/* Must hold this shard's lock, or have an explicitly frozen table.
 * An empty group terminates a miss; deleted slots never terminate probing.
 * A remembered tombstone is used only after ruling out an existing key. */
static int locate(const mutable_shard *s, uint64_t hash,
                    const ms_hash_compact_entry *key, uint32_t *slot,
                    int vacancy) {
  uint32_t first_deleted = UINT32_MAX;
  uint16_t tag = fingerprint(hash);
  if (s->capacity == 0u) { *slot = UINT32_MAX; return MS_FIND_FAIL; }
  uint32_t group = initial_group(hash,s->capacity);
  uint32_t mask = s->capacity / GROUP - 1u;
  for (uint32_t probe = 0; probe <= mask; probe++) {
    uint32_t base = group * GROUP;
    int has_empty;
    uint32_t matches = match_group(s->tags + base,tag,&has_empty);
    while (matches != 0u) {
      uint32_t at = base + (uint32_t)__builtin_ctz(matches);
      const ms_hash_compact_entry *e = s->entries + at;
      if (e->reserved == key->reserved && e->lo == key->lo && e->hi == key->hi) {
        *slot = at;
        return MS_SUCCESS;
      }
      matches &= matches - 1u;
    }
    /* Writes need a vacancy; readers don't scan these slots individually. */
    if (vacancy) {
      uint32_t empty = UINT32_MAX;
      for (uint32_t i = 0; i < GROUP; i++) {
        if (s->tags[base+i] == DELETED && first_deleted == UINT32_MAX)
          first_deleted = base+i;
        if (s->tags[base+i] == EMPTY && empty == UINT32_MAX) empty = base+i;
      }
      if (has_empty) {
        *slot = first_deleted != UINT32_MAX ? first_deleted : empty;
        return MS_FIND_FAIL;
      }
    } else if (has_empty) {
      return MS_FIND_FAIL;
    }
    group = (group + 1u) & mask;
  }
  *slot = first_deleted;
  return MS_FIND_FAIL;
}

static int rehash(ms_hash *table, mutable_shard *s, uint32_t capacity) {
  mutable_shard next = {0};
  if ((uint64_t)capacity * sizeof(*next.entries) > SIZE_MAX)
    return MS_MALLOC_FAIL;
  next.capacity = capacity;
  next.tags = ms_database_aligned_alloc((size_t)capacity * sizeof(uint16_t),64u);
  if (next.tags == NULL) return MS_MALLOC_FAIL;
  next.entries = ms_database_aligned_alloc((size_t)capacity * sizeof(*next.entries),64u);
  if (next.entries == NULL) {
    ms_database_aligned_free(next.tags);
    return MS_MALLOC_FAIL;
  }
  memset(next.tags,0,(size_t)capacity * sizeof(uint16_t));
  for (uint32_t i = 0; i < s->capacity; i++) {
    if (s->tags[i] == EMPTY || s->tags[i] == DELETED) continue;
    const ms_hash_compact_entry *e = s->entries + i;
    uint64_t hash = spread(table->hash_func((const uint8_t *)&e->lo,e->reserved));
    uint32_t group = initial_group(hash,capacity);
    uint32_t mask = capacity / GROUP - 1u;
    while (1) {
      uint32_t base = group * GROUP, at = base;
      while (at < base + GROUP && next.tags[at] != EMPTY) at++;
      if (at < base + GROUP) {
        next.entries[at] = *e;
        next.tags[at] = fingerprint(hash);
        break;
      }
      group = (group + 1u) & mask;
    }
  }
  /* Publish only a complete replacement. The write lock excludes every old
   * array reader; allocation failure above leaves the original arrays intact. */
  ms_database_aligned_free(s->tags);
  ms_database_aligned_free(s->entries);
  s->tags = next.tags; s->entries = next.entries;
  s->capacity = capacity; s->deleted = 0u;
  return MS_SUCCESS;
}

static int ensure_space(ms_hash *table, mutable_shard *s, uint64_t count) {
  uint32_t capacity = s->capacity != 0u ? s->capacity : GROUP;
  while (count > capacity - capacity / 4u) {
    if (capacity == MAX_CAPACITY) return MS_MALLOC_FAIL;
    capacity *= 2u;
  }
  /* Live entries stay below 75%, while nonempty slots may reach 87.5%.
   * Using the live limit for tombstones can rehash a nearly full shard after
   * every erase/insert pair. Leave at least one eighth of the table as a
   * tombstone budget, so same-capacity cleanup remains amortized. */
  if (capacity != s->capacity ||
      (uint64_t)s->size + s->deleted + 1u > capacity - capacity / 8u ||
      (s->deleted > capacity / 4u && s->deleted > s->size))
    return rehash(table,s,capacity);
  return MS_SUCCESS;
}

int hash_mutable_create(ms_hash **out) {
  ms_hash *table;
  struct ms_hash_compact *compact;
  struct ms_hash_mutable *mutable;
  uint32_t initialized = 0u;
  int ret;
  *out = NULL;
  table = ms_database_aligned_alloc(sizeof(*table),64u);
  if (table == NULL) return MS_MALLOC_FAIL;
  memset(table,0,sizeof(*table));
  table->key_size = 16u;
  ret = hash_table_select_function(table,MS_HASH_AUTO);
  if (ret != MS_SUCCESS) { ms_database_aligned_free(table); return ret; }
  compact = ms_database_calloc(1,sizeof(*compact));
  if (compact == NULL) { ms_database_aligned_free(table); return MS_MALLOC_FAIL; }
  mutable = ms_database_aligned_alloc(sizeof(*mutable),64u);
  if (mutable == NULL) {
    ms_database_free(compact); ms_database_aligned_free(table);
    return MS_MALLOC_FAIL;
  }
  memset(mutable,0,sizeof(*mutable));
  for (; initialized < SHARDS; initialized++) {
    if (pthread_rwlock_init(&mutable->shards[initialized].lock,NULL) != 0) {
      for (uint32_t i = 0; i < initialized; i++)
        (void)pthread_rwlock_destroy(&mutable->shards[i].lock);
      ms_database_aligned_free(mutable); ms_database_free(compact);
      ms_database_aligned_free(table);
      return MS_INIT_RWLOCK_FAIL;
    }
  }
  compact->mutable = mutable; table->compact = compact;
  table->build_ok = 1;
  *out = table;
  return MS_SUCCESS;
}

int hash_mutable_add(ms_hash *table, uint32_t alias, const uint8_t *key,
                       uint32_t length) {
  uint64_t hash = spread(table->hash_func(key,length));
  mutable_shard *s = &table->compact->mutable->shards[hash & (SHARDS - 1u)];
  ms_hash_compact_entry entry = make_entry(key,length,alias);
  uint32_t slot;
  (void)pthread_rwlock_wrlock(&s->lock);
  if (locate(s,hash,&entry,&slot,1) == MS_SUCCESS) {
    s->entries[slot].alias = alias;
    (void)pthread_rwlock_unlock(&s->lock);
    return MS_SUCCESS;
  }
  uint32_t previous_capacity = s->capacity, previous_deleted = s->deleted;
  int ret = ensure_space(table,s,(uint64_t)s->size + 1u);
  if (ret == MS_SUCCESS) {
    if (s->capacity != previous_capacity || s->deleted != previous_deleted)
      (void)locate(s,hash,&entry,&slot,1);
    if (slot == UINT32_MAX) ret = MS_MALLOC_FAIL;
    else {
      if (s->tags[slot] == DELETED) s->deleted--;
      s->entries[slot] = entry; s->tags[slot] = fingerprint(hash);
      s->size++;
    }
  }
  (void)pthread_rwlock_unlock(&s->lock);
  return ret;
}

int hash_mutable_add_rules(ms_hash *table, const ms_rule_t *rules, uint32_t count) {
  /* The old API already supplies a batch length. Pre-size an empty table by
   * shard, without requiring another public capacity API. Reservations are
   * advisory: on failure the ordinary insertion path retains its prefix/error
   * semantics. Repeated updates of a populated table don't reserve extra slots. */
  int not_reserved = 0;
  if (count >= 1024u && __atomic_compare_exchange_n(
        &table->compact->mutable->reserve_attempted,&not_reserved,1,0,
        __ATOMIC_RELAXED,__ATOMIC_RELAXED)) {
    uint32_t sizes[SHARDS] = {0};
    for (uint32_t i = 0; i < count; i++) {
      if (rules[i].key == NULL || rules[i].key_len == 0u || rules[i].key_len > 16u)
        break;
      uint64_t hash = spread(table->hash_func(rules[i].key,rules[i].key_len));
      sizes[hash & (SHARDS - 1u)]++;
    }
    for (uint32_t i = 0; i < SHARDS; i++) {
      if (sizes[i] == 0u) continue;
      mutable_shard *s = &table->compact->mutable->shards[i];
      (void)pthread_rwlock_wrlock(&s->lock);
      if (s->size == 0u) (void)ensure_space(table,s,sizes[i]);
      (void)pthread_rwlock_unlock(&s->lock);
    }
  }
  for (uint32_t i = 0; i < count; i++) {
    int ret = hash_table_add(table,rules[i].alias,rules[i].key,rules[i].key_len);
    if (ret != MS_SUCCESS) return ret;
  }
  return MS_SUCCESS;
}

int hash_mutable_find(const ms_hash *table, const uint8_t *key, uint32_t length,
                        uint32_t *alias) {
  uint64_t hash = spread(table->hash_func(key,length));
  mutable_shard *s = &table->compact->mutable->shards[hash & (SHARDS - 1u)];
  ms_hash_compact_entry entry = make_entry(key,length,0u);
  uint32_t slot;
  if (!table->read_only) (void)pthread_rwlock_rdlock(&s->lock);
  /* The array pointer and its lifetime are protected before any access. */
  int ret = locate(s,hash,&entry,&slot,0);
  if (ret == MS_SUCCESS) *alias = s->entries[slot].alias;
  if (!table->read_only) (void)pthread_rwlock_unlock(&s->lock);
  return ret;
}

int hash_mutable_remove(ms_hash *table, const uint8_t *key, uint32_t length) {
  if (key == NULL || length == 0u || length > 16u) return MS_SUCCESS;
  uint64_t hash = spread(table->hash_func(key,length));
  mutable_shard *s = &table->compact->mutable->shards[hash & (SHARDS - 1u)];
  ms_hash_compact_entry entry = make_entry(key,length,0u);
  uint32_t slot;
  (void)pthread_rwlock_wrlock(&s->lock);
  if (locate(s,hash,&entry,&slot,0) == MS_SUCCESS) {
    int has_empty;
    (void)match_group(s->tags + (slot & ~(GROUP - 1u)),EMPTY,&has_empty);
    /* Probing terminates per group, after checking every candidate. If this
     * group already has an empty slot, another empty slot cannot hide keys
     * in later groups. Full groups keep tombstones to preserve probe chains. */
    s->tags[slot] = has_empty ? EMPTY : DELETED;
    s->size--;
    if (!has_empty) s->deleted++;
    if (s->size == 0u) {
      memset(s->tags,0,(size_t)s->capacity * sizeof(uint16_t));
      s->deleted = 0u;
    }
  }
  (void)pthread_rwlock_unlock(&s->lock);
  return MS_SUCCESS;
}

void hash_mutable_free(ms_hash *table) {
  struct ms_hash_mutable *m = table->compact->mutable;
  for (uint32_t i = 0; i < SHARDS; i++) {
    mutable_shard *s = m->shards + i;
    ms_database_aligned_free(s->tags);
    ms_database_aligned_free(s->entries);
    (void)pthread_rwlock_destroy(&s->lock);
  }
  ms_database_aligned_free(m);
  table->compact->mutable = NULL;
}

void hash_mutable_info(const ms_hash *table, ms_hash_info_t *info) {
  info->rule_count = 0u;
  info->capacity = 0u;
  info->table_bytes = sizeof(*table) + sizeof(*table->compact) +
      sizeof(*table->compact->mutable);
  for (uint32_t i = 0; i < SHARDS; i++) {
    mutable_shard *s = table->compact->mutable->shards + i;
    if (!table->read_only) (void)pthread_rwlock_rdlock(&s->lock);
    info->capacity += s->capacity;
    info->rule_count += s->size;
    info->table_bytes += (uint64_t)s->capacity *
        (sizeof(uint16_t) + sizeof(ms_hash_compact_entry));
    if (!table->read_only) (void)pthread_rwlock_unlock(&s->lock);
  }
}

uint64_t hash_mutable_rule_count(const ms_hash *table) {
  uint64_t count = 0u;
  for (uint32_t i = 0; i < SHARDS; i++) {
    mutable_shard *s = table->compact->mutable->shards + i;
    if (!table->read_only) (void)pthread_rwlock_rdlock(&s->lock);
    count += s->size;
    if (!table->read_only) (void)pthread_rwlock_unlock(&s->lock);
  }
  return count;
}

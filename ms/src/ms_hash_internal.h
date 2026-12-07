/* Copyright (c) 2026 Huawei Technologies Co., Ltd. */
#ifndef MS_HASH_INTERNAL_H
#define MS_HASH_INTERNAL_H

#include "ms_hash.h"

/* Private storage shared by the immutable and mutable compact backends.
 * The public ms_hash/handler/rule layouts and exported signatures do not change. */
typedef struct {
  uint64_t lo, hi;
  uint32_t alias;
  uint32_t reserved; /* Mutable tables store the actual key length here. */
} ms_hash_compact_entry;

struct ms_hash_mutable;
struct ms_hash_compact {
  uint16_t *tags;
  ms_hash_compact_entry *entries;
  uint64_t capacity;
  uint32_t group_mask;
  struct ms_hash_mutable *mutable;
};

static inline int hash_table_is_mutable_compact(const ms_hash *table) {
  return table->compact != NULL && table->compact->mutable != NULL;
}

int hash_table_init_backend(ms_hash **out, uint32_t buckets,
                            uint32_t secondary_buckets);
int hash_table_add_rules(ms_hash *table, const ms_rule_t *rules, uint32_t count);
int hash_mutable_create(ms_hash **out);
int hash_mutable_add(ms_hash *table, uint32_t alias, const uint8_t *key,
                       uint32_t length);
int hash_mutable_add_rules(ms_hash *table, const ms_rule_t *rules, uint32_t count);
int hash_mutable_find(const ms_hash *table, const uint8_t *key, uint32_t length,
                        uint32_t *alias);
int hash_mutable_remove(ms_hash *table, const uint8_t *key, uint32_t length);
void hash_mutable_free(ms_hash *table);
void hash_mutable_info(const ms_hash *table, ms_hash_info_t *info);
uint64_t hash_mutable_rule_count(const ms_hash *table);

static inline uint64_t hash_table_rule_count(const ms_hash *table) {
  return hash_table_is_mutable_compact(table) ? hash_mutable_rule_count(table) :
      __atomic_load_n(&table->rule_count,__ATOMIC_RELAXED);
}

#endif

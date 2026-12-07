/*
 * Copyright (c) 2026 Huawei Technologies Co., Ltd.
 * Megascan is licensed under Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan
 * PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 * http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY
 */
#include "ms_hash.h"
#include "ms_hash_internal.h"
#include "ms_allocator.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ALIGN_SIZE 64

#define DEFAULT_SUBBUCKET_NUM 96
#define DJB2_HASH_SEED 5381
#define DJB2_HASH_SHIFT 5

/* Zero geometry selects the adaptive mutable backend. Explicit geometry keeps
 * its legacy meaning and allocation behavior. Used by both public lifecycles. */
int hash_table_init_backend(ms_hash **out, uint32_t buckets,
                            uint32_t secondary_buckets) {
  int ret;
  if (out == NULL) return MS_INVALID_PARA;
  if (buckets == 0u && secondary_buckets == 0u) return hash_mutable_create(out);
  ret = hash_table_create(out,buckets != 0u ? buckets : 100000u,16u);
  if (ret != MS_SUCCESS) return ret;
  ret = hash_table_build(*out,secondary_buckets);
  if (ret != MS_SUCCESS) { (void)hash_table_destroy(*out); *out = NULL; }
  return ret;
}

int hash_table_add_rules(ms_hash *table, const ms_rule_t *rules, uint32_t count) {
  if (table == NULL || rules == NULL || !table->build_ok) return MS_INVALID_PARA;
  if (count == 0u) return MS_SUCCESS;
  if (table->read_only) return MS_READ_ONLY;
  if (hash_table_is_mutable_compact(table))
    return hash_mutable_add_rules(table,rules,count);
  for (uint32_t i = 0; i < count; i++) {
    int ret = hash_table_add(table,rules[i].alias,rules[i].key,rules[i].key_len);
    if (ret != MS_SUCCESS) return ret;
  }
  return MS_SUCCESS;
}

uint32_t hash_func_djb2_hash32(const uint8_t *key, uint32_t key_len) {
  uint32_t hash = DJB2_HASH_SEED;

  for (uint32_t i = 0; i < key_len; i++) {
    hash = ((hash << DJB2_HASH_SHIFT) + hash) + key[i];
  }

  return hash;
}

int hash_table_create(ms_hash **hash_table, uint32_t buckets,
                      uint16_t key_size) {
  ms_hash *table = NULL;

  if (hash_table == NULL || buckets == 0) {
    return MS_INVALID_PARA;
  }

  *hash_table = NULL;

  table = (ms_hash *)ms_database_aligned_alloc(sizeof(ms_hash), ALIGN_SIZE);
  if (table == NULL) {
    return MS_MALLOC_FAIL;
  }

  memset(table, 0, sizeof(ms_hash));
  table->bucket_num = buckets;
  table->key_size = key_size;
  table->build_ok = 0;

  *hash_table = table;

  return 0;
}

int hash_table_build(ms_hash *hash_table, uint32_t secondary_buckets) {
  uint32_t buckets_cnt, subbuckets_cnt;
  size_t bucket_count_size, subbucket_count_size;
  size_t bucket_bytes, subbucket_count, subbucket_bytes;
  size_t aligned_bucket_bytes, aligned_subbucket_bytes;
  size_t malloc_size = 0;
  uint8_t *malloc_ptr = NULL;
  uint32_t i, j;
  int ret;

  if (hash_table == NULL) {
    return MS_INVALID_PARA;
  }

  if (hash_table->build_ok) {
    return MS_BUILT_ALREADY;
  }

  buckets_cnt = hash_table->bucket_num;
  subbuckets_cnt =
      secondary_buckets ? secondary_buckets : DEFAULT_SUBBUCKET_NUM;
  bucket_count_size = (size_t)buckets_cnt;
  subbucket_count_size = (size_t)subbuckets_cnt;

  if (bucket_count_size > SIZE_MAX / sizeof(ms_hash_bucket)) {
    return MS_MALLOC_FAIL;
  }
  bucket_bytes = sizeof(ms_hash_bucket) * bucket_count_size;
  if (bucket_bytes > SIZE_MAX - (ALIGN_SIZE - 1u)) {
    return MS_MALLOC_FAIL;
  }
  aligned_bucket_bytes =
      (bucket_bytes + ALIGN_SIZE - 1u) & ~((size_t)ALIGN_SIZE - 1u);

  if (bucket_count_size != 0 &&
      subbucket_count_size > SIZE_MAX / bucket_count_size) {
    return MS_MALLOC_FAIL;
  }
  subbucket_count = bucket_count_size * subbucket_count_size;
  if (subbucket_count > SIZE_MAX / sizeof(ms_hash_subbucket)) {
    return MS_MALLOC_FAIL;
  }
  subbucket_bytes = sizeof(ms_hash_subbucket) * subbucket_count;
  if (subbucket_bytes > SIZE_MAX - (ALIGN_SIZE - 1u)) {
    return MS_MALLOC_FAIL;
  }
  aligned_subbucket_bytes =
      (subbucket_bytes + ALIGN_SIZE - 1u) & ~((size_t)ALIGN_SIZE - 1u);
  if (aligned_bucket_bytes > SIZE_MAX - aligned_subbucket_bytes) {
    return MS_MALLOC_FAIL;
  }
  malloc_size = aligned_bucket_bytes + aligned_subbucket_bytes;

  malloc_ptr = (uint8_t *)ms_database_aligned_alloc(malloc_size, ALIGN_SIZE);
  if (malloc_ptr == NULL) {
    return MS_MALLOC_FAIL;
  }

  memset(malloc_ptr, 0, malloc_size);
  hash_table->buckets = (ms_hash_bucket *)malloc_ptr;

  malloc_ptr += aligned_bucket_bytes;
  for (i = 0; i < buckets_cnt; i++) {
    hash_table->buckets[i].subbuckets =
        (ms_hash_subbucket *)(malloc_ptr +
                              i * (sizeof(ms_hash_subbucket) * subbuckets_cnt));
    hash_table->buckets[i].subbucket_num = subbuckets_cnt;
    for (j = 0; j < subbuckets_cnt; j++) {
      ret = pthread_rwlock_init(&hash_table->buckets[i].subbuckets[j].rwlock,
                                NULL);
      if (ret) {
        ret = MS_INIT_RWLOCK_FAIL;
        goto error;
      }
    }
  }

  hash_table->hash_func = hash_func_djb2_hash32;
  hash_table->function = MS_HASH_DJB2;
  hash_table->build_ok = 1;

  return 0;
error:
  for (uint32_t k = 0; k <= i; k++) {
    uint32_t max_sub = (k == i) ? j : hash_table->buckets[k].subbucket_num;
    for (uint32_t l = 0; l < max_sub; l++) {
      pthread_rwlock_destroy(&hash_table->buckets[k].subbuckets[l].rwlock);
    }
  }
  ms_database_aligned_free(hash_table->buckets);
  hash_table->buckets = NULL;
  return ret;
}

static ms_hash_node *hash_table_match_node(ms_hash_node *node,
                                           const uint8_t *key,
                                           uint32_t key_len) {
  while (node) {
    if (key_len != node->key_len || memcmp(key, node->content, key_len) != 0) {
      node = node->link_next;
      continue;
    }
    return node;
  }
  return NULL;
}

/* Quotient and remainder retain distinct information, including when the
 * primary count is a power of two. h ^ rotate16(h) made most subbuckets
 * unreachable for large power-of-two primary counts. */
static uint32_t secondary_index(uint32_t hash, const ms_hash *table,
                                uint32_t bucket) {
  return (hash / table->bucket_num) % table->buckets[bucket].subbucket_num;
}

int hash_table_add(ms_hash *hash_table, uint32_t alias, const uint8_t *key,
                   uint32_t key_len) {
  uint32_t hash, bucket_idx, subbucket_idx;
  ms_hash_node *node = NULL;

  if (hash_table == NULL || !hash_table->build_ok ||
      hash_table->hash_func == NULL ||
      key == NULL || key_len == 0 || key_len > hash_table->key_size) {
    return MS_INVALID_PARA;
  }

  if (hash_table->read_only) {
    return MS_READ_ONLY;
  }
  if (hash_table_is_mutable_compact(hash_table))
    return hash_mutable_add(hash_table,alias,key,key_len);
  if (hash_table->buckets == NULL) {
    return MS_INVALID_PARA;
  }
  hash = hash_table->hash_func(key, key_len);
  bucket_idx = hash % hash_table->bucket_num;
  subbucket_idx =
      secondary_index(hash, hash_table, bucket_idx);

  pthread_rwlock_wrlock(
      &hash_table->buckets[bucket_idx].subbuckets[subbucket_idx].rwlock);
  node = hash_table->buckets[bucket_idx].subbuckets[subbucket_idx].nodes;
  node = hash_table_match_node(node, key, key_len);
  if (node) {
    node->alias = alias;
    pthread_rwlock_unlock(
        &hash_table->buckets[bucket_idx].subbuckets[subbucket_idx].rwlock);
    return MS_SUCCESS;
  }
  node = (ms_hash_node *)ms_database_aligned_alloc(
      sizeof(ms_hash_node) + hash_table->key_size, ALIGN_SIZE);
  if (node == NULL) {
    pthread_rwlock_unlock(
        &hash_table->buckets[bucket_idx].subbuckets[subbucket_idx].rwlock);
    return MS_MALLOC_FAIL;
  }
  memset(node, 0, sizeof(ms_hash_node) + hash_table->key_size);
  node->bucket_index = bucket_idx;
  node->subbucket_index = subbucket_idx;
  node->link_next =
      hash_table->buckets[bucket_idx].subbuckets[subbucket_idx].nodes;

  if (hash_table->buckets[bucket_idx].subbuckets[subbucket_idx].nodes != NULL)
    hash_table->buckets[bucket_idx].subbuckets[subbucket_idx].nodes->link_pre =
        node;
  memcpy(node->content, key, key_len);
  node->key_len = key_len;
  node->alias = alias;
  __atomic_store_n(
      &hash_table->buckets[bucket_idx].subbuckets[subbucket_idx].nodes,
      node, __ATOMIC_RELEASE);

  hash_table->buckets[bucket_idx].subbuckets[subbucket_idx].node_num++;
  (void)__atomic_fetch_add(&hash_table->rule_count, 1u, __ATOMIC_RELAXED);
  pthread_rwlock_unlock(
      &hash_table->buckets[bucket_idx].subbuckets[subbucket_idx].rwlock);

  return 0;
}

int hash_table_find(ms_hash *hash_table, const uint8_t *key, uint32_t key_len,
                    uint32_t *alias) {
  uint32_t hash, bucket_idx, subbucket_idx;
  ms_hash_node *node = NULL;

  if (hash_table == NULL || alias == NULL || !hash_table->build_ok) {
    return MS_INVALID_PARA;
  }

  if (key == NULL || key_len == 0 || key_len > hash_table->key_size) {
    return MS_FIND_FAIL;
  }
  if (hash_table->compact != NULL) {
    if (hash_table_is_mutable_compact(hash_table))
      return hash_mutable_find(hash_table,key,key_len,alias);
    return key_len == 16u ? hash_compact_find(hash_table, key, alias)
                          : MS_FIND_FAIL;
  }

  hash = hash_table->hash_func(key, key_len);
  bucket_idx = hash % hash_table->bucket_num;
  subbucket_idx =
      secondary_index(hash, hash_table, bucket_idx);

  if (!hash_table->read_only) {
    /* Empty checks must be atomic with respect to writers. A miss can
     * linearize here without touching the rwlock cache line. Nonempty
     * pointers are never dereferenced until the read lock is held. */
    if (__atomic_load_n(
            &hash_table->buckets[bucket_idx].subbuckets[subbucket_idx].nodes,
            __ATOMIC_ACQUIRE) == NULL)
      return MS_FIND_FAIL;
    pthread_rwlock_rdlock(
        &hash_table->buckets[bucket_idx].subbuckets[subbucket_idx].rwlock);
  }
  node = hash_table->buckets[bucket_idx].subbuckets[subbucket_idx].nodes;
  node = hash_table_match_node(node, key, key_len);
  if (node) {
    *alias = node->alias;
    if (!hash_table->read_only) {
      pthread_rwlock_unlock(
          &hash_table->buckets[bucket_idx].subbuckets[subbucket_idx].rwlock);
    }
    return 0;
  }
  if (!hash_table->read_only) {
    pthread_rwlock_unlock(
        &hash_table->buckets[bucket_idx].subbuckets[subbucket_idx].rwlock);
  }
  return MS_FIND_FAIL;
}

int hash_table_remove(ms_hash *hash_table, const uint8_t *key,
                      uint32_t key_len) {
  uint32_t hash, bucket_idx, subbucket_idx;
  ms_hash_node *node = NULL;

  if (hash_table == NULL || !hash_table->build_ok ||
      hash_table->hash_func == NULL) {
    return MS_INVALID_PARA;
  }
  if (hash_table->read_only) {
    return MS_READ_ONLY;
  }

  if (hash_table_is_mutable_compact(hash_table))
    return hash_mutable_remove(hash_table,key,key_len);

  if (key == NULL || key_len == 0) {
    goto end;
  }

  hash = hash_table->hash_func(key, key_len);
  bucket_idx = hash % hash_table->bucket_num;
  subbucket_idx =
      secondary_index(hash, hash_table, bucket_idx);

  pthread_rwlock_wrlock(
      &hash_table->buckets[bucket_idx].subbuckets[subbucket_idx].rwlock);
  node = hash_table->buckets[bucket_idx].subbuckets[subbucket_idx].nodes;
  node = hash_table_match_node(node, key, key_len);
  if (node) {
    if (node->link_pre)
      node->link_pre->link_next = node->link_next;
    else
      __atomic_store_n(
          &hash_table->buckets[bucket_idx].subbuckets[subbucket_idx].nodes,
          node->link_next, __ATOMIC_RELEASE);

    if (node->link_next)
      node->link_next->link_pre = node->link_pre;
    ms_database_aligned_free(node);
    hash_table->buckets[bucket_idx].subbuckets[subbucket_idx].node_num--;
    (void)__atomic_fetch_sub(&hash_table->rule_count, 1u, __ATOMIC_RELAXED);
  }
  pthread_rwlock_unlock(
      &hash_table->buckets[bucket_idx].subbuckets[subbucket_idx].rwlock);

end:
  return MS_SUCCESS;
}

int hash_table_destroy(ms_hash *hash_table) {
  uint32_t i, j;

  if (hash_table == NULL) {
    return MS_INVALID_PARA;
  }

  if (hash_table->compact != NULL) {
    hash_compact_free(hash_table);
  }

  if (hash_table->buckets != NULL) {
    /* free all rwlock of stage-2 hash_bucket. */
    for (i = 0; i < hash_table->bucket_num; i++) {
      for (j = 0; j < hash_table->buckets[i].subbucket_num; j++) {
        (void)pthread_rwlock_wrlock(
            &hash_table->buckets[i].subbuckets[j].rwlock);
        ms_hash_node *subbucket_head =
            hash_table->buckets[i].subbuckets[j].nodes;
        ms_hash_node *tmp;
        while (subbucket_head) {
          tmp = subbucket_head;
          subbucket_head = subbucket_head->link_next;
          ms_database_aligned_free(tmp);
        }
        (void)pthread_rwlock_unlock(
            &hash_table->buckets[i].subbuckets[j].rwlock);
        (void)pthread_rwlock_destroy(
            &hash_table->buckets[i].subbuckets[j].rwlock);
      }
    }
    ms_database_aligned_free(hash_table->buckets);
    hash_table->buckets = NULL;
  }

  ms_database_aligned_free(hash_table);
  return MS_SUCCESS;
}

int hash_table_set_hash_func(ms_hash *hash_table, hash_calc_func hash_func) {
  if (hash_table == NULL || hash_func == NULL) {
    return MS_INVALID_PARA;
  }
  if (hash_table->read_only) {
    return MS_READ_ONLY;
  }
  if (hash_table_rule_count(hash_table) != 0u) {
    return MS_BUILT_ALREADY;
  }
  hash_table->hash_func = hash_func;
  hash_table->function = MS_HASH_CUSTOM;
  return MS_SUCCESS;
}

/* Copyright (c) 2026 Huawei Technologies Co., Ltd. */
#include "ms_hash.h"
#include "ms_hash_internal.h"
#include "ms_allocator.h"
#include <stddef.h>
#include <string.h>

#if defined(__aarch64__) && defined(__linux__)
#include <arm_acle.h>
#include <sys/auxv.h>
#include <asm/hwcap.h>
#define MS_ARM_CRC 1
#elif defined(__x86_64__) || defined(__i386__)
#include <nmmintrin.h>
#define MS_X86_CRC 1
#endif

#if defined(MS_ARM_CRC)
__attribute__((target("+crc")))
static uint32_t hardware_crc(const uint8_t *key, uint32_t len) {
  uint32_t hash = 0;
  while (len >= 8u) {
    uint64_t word;
    memcpy(&word, key, 8);
    hash = __crc32cd(hash, word);
    key += 8; len -= 8;
  }
  while (len-- != 0u) hash = __crc32cb(hash, *key++);
  return hash;
}
static int crc_available(void) { return (getauxval(AT_HWCAP) & HWCAP_CRC32) != 0; }
#elif defined(MS_X86_CRC)
__attribute__((target("sse4.2")))
static uint32_t hardware_crc(const uint8_t *key, uint32_t len) {
  uint32_t hash = 0;
#if defined(__x86_64__)
  while (len >= 8u) {
    uint64_t word;
    memcpy(&word, key, 8);
    hash = (uint32_t)_mm_crc32_u64(hash, word);
    key += 8; len -= 8;
  }
#else
  while (len >= 4u) {
    uint32_t word;
    memcpy(&word, key, 4);
    hash = _mm_crc32_u32(hash, word);
    key += 4; len -= 4;
  }
#endif
  while (len-- != 0u) hash = _mm_crc32_u8(hash, *key++);
  return hash;
}
static int crc_available(void) { return __builtin_cpu_supports("sse4.2") != 0; }
#else
static int crc_available(void) { return 0; }
#endif

int hash_table_select_function(ms_hash *table, ms_hash_function_t function) {
  if (table == NULL || function < MS_HASH_DJB2 || function > MS_HASH_AUTO)
    return MS_INVALID_PARA;
  if (table->read_only) return MS_READ_ONLY;
  if (hash_table_rule_count(table) != 0u)
    return MS_BUILT_ALREADY;
  if (function == MS_HASH_AUTO)
    function = crc_available() ? MS_HASH_CRC32C : MS_HASH_DJB2;
  if (function == MS_HASH_CRC32C) {
    if (!crc_available()) return MS_NOT_SUPPORTED;
#if defined(MS_ARM_CRC) || defined(MS_X86_CRC)
    table->hash_func = hardware_crc;
#endif
  } else {
    table->hash_func = hash_func_djb2_hash32;
  }
  table->function = function;
  return MS_SUCCESS;
}

static int empty_handler(ms_handler_t *handler) {
  if (handler == NULL) return MS_INVALID_PARA;
  if (handler->ms_matcher != NULL || handler->ms_compile_ctx != NULL)
    return MS_BUILT_ALREADY;
  return handler->type == MS_MATCHER_NONE ? MS_SUCCESS : MS_INVALID_PARA;
}

__attribute__((visibility("default"))) int
ms_hash_init_sized(ms_handler_t *handler, uint32_t expected_rules,
                    ms_hash_function_t function) {
  ms_hash *table = NULL;
  uint32_t primary = 1u;
  uint32_t wanted;
  int ret = empty_handler(handler);
  if (ret != MS_SUCCESS) return ret;
  if (expected_rules == 0u) return MS_INVALID_PARA;
  wanted = expected_rules / 96u + (expected_rules % 96u != 0u);
  while (primary < wanted) primary <<= 1;
  ret = hash_table_create(&table, primary, 16u);
  if (ret != MS_SUCCESS) return ret;
  ret = hash_table_build(table, 96u);
  if (ret == MS_SUCCESS) ret = hash_table_select_function(table, function);
  if (ret != MS_SUCCESS) {
    (void)hash_table_destroy(table);
    return ret;
  }
  handler->ms_matcher = table;
  handler->type = MS_MATCHER_TYPE_HASH;
  handler->is_built = false;
  return MS_SUCCESS;
}

__attribute__((visibility("default"))) int
ms_hash_build_readonly16(ms_handler_t *handler, const void *keys,
                          const uint32_t *aliases, uint32_t count,
                          ms_hash_function_t function) {
  ms_hash *table = NULL;
  int ret = empty_handler(handler);
  if (ret != MS_SUCCESS) return ret;
  if (keys == NULL || count == 0u) return MS_INVALID_PARA;
  ret = hash_compact_build(&table, keys, aliases, count, function);
  if (ret != MS_SUCCESS) return ret;
  handler->ms_matcher = table;
  handler->type = MS_MATCHER_TYPE_HASH;
  handler->is_built = true;
  return MS_SUCCESS;
}

__attribute__((visibility("default"))) int
ms_hash_freeze(ms_handler_t *handler) {
  if (handler == NULL || handler->type != MS_MATCHER_TYPE_HASH ||
      handler->ms_matcher == NULL) return MS_INVALID_PARA;
  ((ms_hash *)handler->ms_matcher)->read_only = 1;
  return MS_SUCCESS;
}

__attribute__((visibility("default"))) int
ms_hash_set_function(ms_handler_t *handler, ms_hash_function_t function) {
  if (handler == NULL || handler->type != MS_MATCHER_TYPE_HASH ||
      handler->ms_matcher == NULL) return MS_INVALID_PARA;
  return hash_table_select_function(handler->ms_matcher, function);
}

__attribute__((visibility("default"))) int
ms_hash_get_info(const ms_handler_t *handler, ms_hash_info_t *info) {
  const ms_hash *table;
  uint64_t heads;
  if (handler == NULL || info == NULL ||
      handler->type != MS_MATCHER_TYPE_HASH || handler->ms_matcher == NULL)
    return MS_INVALID_PARA;
  table = handler->ms_matcher;
  memset(info, 0, sizeof(*info));
  info->rule_count = __atomic_load_n(&table->rule_count, __ATOMIC_RELAXED);
  info->read_only = table->read_only;
  info->compact = table->compact != NULL;
  info->function = table->function;
  if (hash_table_is_mutable_compact(table)) {
    hash_mutable_info(table,info);
  } else if (info->compact) {
    info->capacity = hash_compact_capacity(table);
    info->table_bytes = hash_compact_bytes(table);
  } else {
    heads = (uint64_t)table->bucket_num * table->buckets[0].subbucket_num;
    info->capacity = heads;
    info->table_bytes = sizeof(*table) +
        (uint64_t)table->bucket_num * sizeof(ms_hash_bucket) +
        heads * sizeof(ms_hash_subbucket) +
        info->rule_count * (sizeof(ms_hash_node) + table->key_size);
  }
  return MS_SUCCESS;
}

__attribute__((visibility("default"))) int
ms_hash_lookup16_bulk(const ms_handler_t *handler, const void *const *keys,
                       uint32_t count, uint32_t *aliases, uint64_t *hit_mask) {
  const ms_hash *table;
  if (handler == NULL || handler->type != MS_MATCHER_TYPE_HASH ||
      handler->ms_matcher == NULL || keys == NULL || aliases == NULL ||
      hit_mask == NULL || count == 0u || count > 64u)
    return MS_INVALID_PARA;
  for (uint32_t i = 0; i < count; i++)
    if (keys[i] == NULL) return MS_INVALID_PARA;
  table = handler->ms_matcher;
  if (table->compact == NULL || hash_table_is_mutable_compact(table))
    return MS_NOT_SUPPORTED;
  return hash_compact_bulk(table, keys, count, aliases, hit_mask);
}

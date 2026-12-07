/* Copyright (c) 2026 Huawei Technologies Co., Ltd. */
#ifndef MS_HASH_API_H
#define MS_HASH_API_H

#include "ms_handler.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  MS_HASH_DJB2 = 0,
  MS_HASH_CRC32C = 1,
  MS_HASH_AUTO = 2,
  MS_HASH_CUSTOM = 3 /* Information only; use ms_set_hash_func for callbacks. */
} ms_hash_function_t;

typedef struct {
  uint64_t rule_count;
  uint64_t capacity; /* Legacy chain heads, or total compact slots. */
  uint64_t table_bytes; /* Logical allocations; excludes allocator overhead. */
  uint32_t read_only;
  uint32_t compact;
  ms_hash_function_t function;
} ms_hash_info_t;

/* Initialize an empty HASH handler with about one chain head per expected key.
 * expected_rules is a capacity hint, not an insertion limit. Existing explicit
 * ms_handler_init bucket sizes remain supported. */
int ms_hash_init_sized(ms_handler_t *handler, uint32_t expected_rules,
                       ms_hash_function_t function);

/* Build an immutable table from count contiguous, fully initialized 16-byte
 * keys. NULL aliases means 1..count; duplicate keys keep the last alias.
 * AUTO selects hardware CRC32C when available and otherwise DJB2. Explicit CRC
 * returns MS_NOT_SUPPORTED when hardware support is unavailable.
 * handler must be empty. Failure leaves it empty. */
int ms_hash_build_readonly16(ms_handler_t *handler, const void *keys,
                             const uint32_t *aliases, uint32_t count,
                             ms_hash_function_t function);

/* Publish a mutable table as immutable. No operation may be active during
 * this call. Subsequent add/remove/function changes return MS_READ_ONLY.
 * Readers may then share it without locks. Destruction still requires that
 * all readers have stopped. There is deliberately no in-place thaw API. */
int ms_hash_freeze(ms_handler_t *handler);
/* Select a built-in function before inserting keys; no active operations. */
int ms_hash_set_function(ms_handler_t *handler, ms_hash_function_t function);
/* Capacity/byte totals may sample different instants during concurrent writes;
 * quiesce writers when an exact diagnostic snapshot is required. */
int ms_hash_get_info(const ms_handler_t *handler, ms_hash_info_t *info);

/* Tables built by ms_hash_build_readonly16 only; the adaptive default backend
 * does not support this optional API, including after explicit freezing.
 * 1..64 keys, each pointing to 16 bytes.
 * hit_mask uses bit i for key i; aliases for misses are zero. Call success is
 * MS_SUCCESS even when all keys miss. Inputs/output arrays must not overlap. */
int ms_hash_lookup16_bulk(const ms_handler_t *handler,
                          const void *const *keys, uint32_t count,
                          uint32_t *aliases, uint64_t *hit_mask);

#ifdef __cplusplus
}
#endif
#endif

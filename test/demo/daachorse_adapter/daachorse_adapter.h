/* Copyright (c) 2026 Huawei Technologies Co., Ltd. */
#ifndef DEMO_DAACHORSE_ADAPTER_H
#define DEMO_DAACHORSE_ADAPTER_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* All statuses use ms_common.h values. Patterns are nonempty byte strings;
 * their lengths and original IDs are supplied separately. The arrays and
 * bytes need only remain valid until build returns. No logical combinations
 * or quiet filtering are performed here. use_prefilter must be 0 or 1. */
int demo_daachorse_build(const uint8_t *const *patterns,
                        const uint32_t *lengths, const uint32_t *ids,
                        uint32_t count, int use_prefilter, void **database_out);
int demo_daachorse_worker_create(void *database, void **worker_out);

/* Return every distinct original ID matched in this call, including all
 * overlapping and suffix occurrences. Order is unspecified. Zero matches
 * returns MS_FIND_FAIL. On insufficient capacity, *id_count is the required
 * capacity, no output is written, and MS_INVALID_PARA is returned. A failed
 * stream call does not advance the stream and can be retried with more space.
 * data may be NULL only when length is zero; ids may be NULL only when
 * capacity is zero. id_count is required. */
int demo_daachorse_scan_block(void *worker, const uint8_t *data, uint32_t length,
                             uint32_t *ids, uint32_t *id_count,
                             uint32_t capacity);
int demo_daachorse_reset_stream(void *worker);
int demo_daachorse_scan_stream(void *worker, const uint8_t *data, uint32_t length,
                              uint32_t *ids, uint32_t *id_count,
                              uint32_t capacity);

/* A worker retains its database, so destroying the database handle before its
 * workers is allowed. Each worker must be used by only one thread at a time;
 * separate workers can share a database. NULL free arguments are accepted. */
void demo_daachorse_worker_free(void *worker);
void demo_daachorse_free(void *database);
const char *demo_daachorse_version(void);

#ifdef __cplusplus
}
#endif
#endif

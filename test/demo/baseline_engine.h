/* Optional benchmark engines. This interface is private to test/demo. */
#ifndef MEGASCAN_DEMO_BASELINE_ENGINE_H
#define MEGASCAN_DEMO_BASELINE_ENGINE_H

#include <stdint.h>
#include "ms_common.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct demo_baseline_db demo_baseline_db_t;
typedef struct demo_baseline_worker demo_baseline_worker_t;

typedef struct {
    const char *engine;                /* dpdk_hash or daachorse */
    uint32_t dpdk_mem_mb;               /* EAL pool reservation, MiB */
    const char *dpdk_hash_function;     /* default, crc, or jhash */
    uint32_t hash_batch;               /* 1: scalar; 2..64: bulk lookup */
    int daac_prefilter;                 /* nonzero enables the prefilter */
    int ac_atomic_only;                 /* ac_on_combo: drop combos and clear QUIET */
    int socket_id;                     /* -1: any; no-huge uses process binding */
} demo_baseline_config_t;

void demo_baseline_config_init(demo_baseline_config_t *config);
/* Run outside the database compile timer. EAL is initialized at most once. */
int demo_baseline_runtime_init(const demo_baseline_config_t *config);
int demo_baseline_available(const char *engine);
const char *demo_baseline_last_error(void);

/* keys is a contiguous array of count fully initialized 16-byte keys.
 * NULL ids means aliases 1..count. Insertion failure is never ignored. */
int demo_baseline_build_hash16(demo_baseline_db_t **out, const void *keys,
                               const uint32_t *ids, uint32_t count,
                               const demo_baseline_config_t *config);
int demo_baseline_build_ac(demo_baseline_db_t **out,
                          const char *const *expressions,
                          const uint32_t *flags, const uint32_t *ids,
                          uint32_t count, const demo_baseline_config_t *config);
int demo_baseline_worker_create(demo_baseline_db_t *db,
                                demo_baseline_worker_t **out);
int demo_baseline_lookup16(demo_baseline_worker_t *worker, const void *key,
                           uint32_t *alias);
int demo_baseline_lookup16_bulk(demo_baseline_worker_t *worker,
                                const void **keys, uint32_t count,
                                uint32_t *aliases, uint64_t *hit_mask);
int demo_baseline_scan_block(demo_baseline_worker_t *worker, const void *data,
                             uint32_t length, uint32_t *ids,
                             uint32_t *id_count, uint32_t capacity);
int demo_baseline_reset_stream(demo_baseline_worker_t *worker);
int demo_baseline_scan_stream(demo_baseline_worker_t *worker, const void *data,
                              uint32_t length, uint32_t *ids,
                              uint32_t *id_count, uint32_t capacity);
const char *demo_baseline_engine_version(const demo_baseline_db_t *db);
/* Metadata contains no CSV commas, quotes, or newlines. */
const char *demo_baseline_engine_config(const demo_baseline_db_t *db);
void demo_baseline_worker_free(demo_baseline_worker_t *worker);
/* Workers must be freed before their database. */
void demo_baseline_free(demo_baseline_db_t *db);

#ifdef __cplusplus
}
#endif
#endif

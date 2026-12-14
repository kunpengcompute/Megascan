#define _GNU_SOURCE
#include "baseline_engine.h"

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef MS_DEMO_HAVE_DPDK
#include <sched.h>
#include <rte_config.h>
#include <rte_cpuflags.h>
#include <rte_eal.h>
#include <rte_errno.h>
#include <rte_hash.h>
#include <rte_hash_crc.h>
#include <rte_jhash.h>
#include <rte_version.h>
#if RTE_VER_YEAR != 24 || RTE_VER_MONTH != 11
#error "The demo DPDK baseline requires DPDK 24.11 headers"
#endif
#endif

#ifdef MS_DEMO_HAVE_DAACHORSE
#include "daachorse_adapter/daachorse_adapter.h"
#endif

enum { BASELINE_DPDK = 1, BASELINE_DAAC = 2 };
struct demo_baseline_db {
    int kind;
    void *handle;
    int empty;
    char version[96];
    char configuration[256];
};

struct demo_baseline_worker {
    demo_baseline_db_t *db;
    void *handle;
};

static _Thread_local char baseline_error[512];

static int baseline_fail(int result, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    (void)vsnprintf(baseline_error, sizeof(baseline_error), format, args);
    va_end(args);
    return result;
}

static int engine_is(const demo_baseline_config_t *config, const char *engine)
{
    return config != NULL && config->engine != NULL &&
           strcmp(config->engine, engine) == 0;
}

void demo_baseline_config_init(demo_baseline_config_t *config)
{
    if (config != NULL) {
        (void)memset(config, 0, sizeof(*config));
        config->engine = "megascan";
        config->dpdk_mem_mb = 1024u;
        config->dpdk_hash_function = "default";
        config->hash_batch = 1u;
        config->daac_prefilter = 1;
        config->socket_id = -1;
    }
}

const char *demo_baseline_last_error(void)
{
    return baseline_error;
}

int demo_baseline_available(const char *engine)
{
    if (engine == NULL) {
        return 0;
    }
    if (strcmp(engine, "megascan") == 0) {
        return 1;
    }
#ifdef MS_DEMO_HAVE_DPDK
    if (strcmp(engine, "dpdk_hash") == 0) {
        return 1;
    }
#endif
#ifdef MS_DEMO_HAVE_DAACHORSE
    if (strcmp(engine, "daachorse") == 0) {
        return 1;
    }
#endif
    return 0;
}

#ifdef MS_DEMO_HAVE_DPDK
static pthread_mutex_t dpdk_init_mutex = PTHREAD_MUTEX_INITIALIZER;
static int dpdk_init_attempted;
static int dpdk_init_result;
static uint32_t dpdk_pool_mb;
static char dpdk_init_error[256];
static uint32_t dpdk_table_serial;

static int initialize_dpdk(uint32_t memory_mb)
{
    char pool[32];
    char mapping[64];
    int cpu;
    int ret;
    if (memory_mb == 0 || memory_mb > INT_MAX) {
        return baseline_fail(MS_INVALID_PARA, "DPDK memory pool must be 1..%d MiB", INT_MAX);
    }
    if (pthread_mutex_lock(&dpdk_init_mutex) != 0) {
        return baseline_fail(MS_INIT_RWLOCK_FAIL, "Cannot lock DPDK initialization");
    }
    if (dpdk_init_attempted) {
        ret = dpdk_init_result;
        if (ret == MS_SUCCESS && memory_mb != dpdk_pool_mb) {
            ret = baseline_fail(MS_INVALID_PARA,
                "DPDK EAL already reserved %u MiB; requested %u MiB", dpdk_pool_mb, memory_mb);
        } else if (ret != MS_SUCCESS) {
            ret = baseline_fail(ret, "%s", dpdk_init_error);
        }
        (void)pthread_mutex_unlock(&dpdk_init_mutex);
        return ret;
    }
    if (strncmp(rte_version(), "DPDK 24.11.", 11u) != 0) {
        ret = baseline_fail(MS_NOT_SUPPORTED, "Expected DPDK 24.11 runtime; found %s", rte_version());
        (void)pthread_mutex_unlock(&dpdk_init_mutex);
        return ret;
    }
#ifdef MS_DEMO_DPDK_EXPECTED_VERSION
    if (MS_DEMO_DPDK_EXPECTED_VERSION[0] != '\0' &&
        strcmp(rte_version() + 5, MS_DEMO_DPDK_EXPECTED_VERSION) != 0) {
        ret = baseline_fail(MS_NOT_SUPPORTED, "Expected DPDK %s runtime; found %s",
                            MS_DEMO_DPDK_EXPECTED_VERSION, rte_version());
        (void)pthread_mutex_unlock(&dpdk_init_mutex);
        return ret;
    }
#endif
    dpdk_init_attempted = 1;
    dpdk_pool_mb = memory_mb;
    cpu = sched_getcpu();
    if (cpu < 0) {
        dpdk_init_result = baseline_fail(MS_INVALID_PARA, "Cannot identify current CPU for EAL: %s", strerror(errno));
    } else {
        char *arguments[] = {"megascan_baseline", "--lcores", mapping,
            "--main-lcore", "0", "--no-huge", "--no-shconf", "--no-pci",
            "--no-telemetry", "--iova-mode=va", "-m", pool, NULL};
        (void)snprintf(pool, sizeof(pool), "%u", memory_mb);
        (void)snprintf(mapping, sizeof(mapping), "0@%d", cpu);
        ret = rte_eal_init((int)(sizeof(arguments) / sizeof(arguments[0])) - 1, arguments);
        dpdk_init_result = ret < 0 ? baseline_fail(MS_INVALID_PARA,
            "DPDK EAL initialization failed: %s (pool=%u MiB)", rte_strerror(rte_errno), memory_mb) : MS_SUCCESS;
    }
    if (dpdk_init_result != MS_SUCCESS) {
        (void)snprintf(dpdk_init_error, sizeof(dpdk_init_error), "%.255s", baseline_error);
    }
    ret = dpdk_init_result;
    (void)pthread_mutex_unlock(&dpdk_init_mutex);
    return ret;
}

static int dpdk_hardware_crc(void)
{
#if defined(RTE_ARCH_ARM64)
    return rte_cpu_get_flag_enabled(RTE_CPUFLAG_CRC32) > 0;
#elif defined(RTE_ARCH_X86)
    return rte_cpu_get_flag_enabled(RTE_CPUFLAG_SSE4_2) > 0;
#else
    return 0;
#endif
}
#endif

int demo_baseline_runtime_init(const demo_baseline_config_t *config)
{
    baseline_error[0] = '\0';
    if (config == NULL || config->engine == NULL) {
        return baseline_fail(MS_INVALID_PARA, "Missing baseline engine configuration");
    }
    if (engine_is(config, "megascan")) {
        return MS_SUCCESS;
    }
    if (!demo_baseline_available(config->engine)) {
        return baseline_fail(MS_NOT_SUPPORTED,
            "Baseline engine '%s' is not built; configure MS_ENABLE_DPDK_BASELINE or MS_ENABLE_DAACHORSE_BASELINE", config->engine);
    }
#ifdef MS_DEMO_HAVE_DPDK
    if (engine_is(config, "dpdk_hash")) {
        return initialize_dpdk(config->dpdk_mem_mb);
    }
#endif
    return engine_is(config, "daachorse") ? MS_SUCCESS :
        baseline_fail(MS_NOT_SUPPORTED, "Unknown baseline engine '%s'", config->engine);
}

int demo_baseline_build_hash16(demo_baseline_db_t **out, const void *keys,
                               const uint32_t *ids, uint32_t count,
                               const demo_baseline_config_t *config)
{
    if (out != NULL) {
        *out = NULL;
    }
    if (out == NULL || keys == NULL || count == 0 || !engine_is(config, "dpdk_hash")) {
        return baseline_fail(MS_INVALID_PARA, "DPDK hash requires nonempty 16-byte keys and the dpdk_hash engine");
    }
#ifdef MS_DEMO_HAVE_DPDK
    {
        demo_baseline_db_t *db;
        struct rte_hash_parameters parameters;
        struct rte_hash *hash;
        const char *requested = config->dpdk_hash_function == NULL ? "default" : config->dpdk_hash_function;
        const char *chosen;
        char name[32];
        uint32_t i;
        uint32_t slots = 1u;
        int ret;
        if (count < 8u || count > RTE_HASH_ENTRIES_MAX) {
            return baseline_fail(MS_INVALID_PARA, "DPDK entries must be 8..%u", (unsigned)RTE_HASH_ENTRIES_MAX);
        }
        ret = demo_baseline_runtime_init(config);
        if (ret != MS_SUCCESS) {
            return ret;
        }
        db = (demo_baseline_db_t *)calloc(1, sizeof(*db));
        if (db == NULL) {
            return baseline_fail(MS_MALLOC_FAIL, "Cannot allocate DPDK database wrapper");
        }
        (void)memset(&parameters, 0, sizeof(parameters));
        if (strcmp(requested, "default") == 0) {
#if defined(RTE_ARCH_X86)
            chosen = "crc";
#else
            chosen = dpdk_hardware_crc() ? "crc" : "jhash";
#endif
            parameters.hash_func = NULL;
        } else if (strcmp(requested, "jhash") == 0) {
            chosen = "jhash";
            parameters.hash_func = rte_jhash;
        } else if (strcmp(requested, "crc") == 0 && dpdk_hardware_crc()) {
            chosen = "crc";
            parameters.hash_func = rte_hash_crc;
        } else {
            free(db);
            return baseline_fail(MS_NOT_SUPPORTED, "Unsupported DPDK hash function '%s' or hardware CRC unavailable", requested);
        }
        (void)pthread_mutex_lock(&dpdk_init_mutex);
        (void)snprintf(name, sizeof(name), "demo_hash_%u", ++dpdk_table_serial);
        (void)pthread_mutex_unlock(&dpdk_init_mutex);
        parameters.name = name;
        parameters.entries = count;
        parameters.key_len = 16u;
        parameters.socket_id = config->socket_id;
        parameters.extra_flag = 0u;
        hash = rte_hash_create(&parameters);
        if (hash == NULL) {
            free(db);
            return baseline_fail(MS_MALLOC_FAIL, "rte_hash_create(entries=%u) failed: %s; increase --dpdk-mem-mb if necessary", count, rte_strerror(rte_errno));
        }
        for (i = 0; i < count; i++) {
            const uint32_t alias = ids == NULL ? i + 1u : ids[i];
            ret = rte_hash_add_key_data(hash, (const uint8_t *)keys + (size_t)i * 16u,
                                       (void *)(uintptr_t)alias);
            if (ret < 0) {
                rte_hash_free(hash);
                free(db);
                return baseline_fail(ret == -ENOMEM ? MS_MALLOC_FAIL : MS_INVALID_PARA,
                    "DPDK insert failed at rule %u/%u: %s", i, count, rte_strerror(-ret));
            }
        }
        if (rte_hash_count(hash) != (int32_t)count) {
            rte_hash_free(hash);
            free(db);
            return baseline_fail(MS_INVALID_PARA, "DPDK unique key count differs from rule count; duplicate keys are unsupported");
        }
        while (slots < count) {
            slots <<= 1;
        }
        db->kind = BASELINE_DPDK;
        db->handle = hash;
        (void)snprintf(db->version, sizeof(db->version), "%s", rte_version());
        (void)snprintf(db->configuration, sizeof(db->configuration),
            "%s_lookup_data;hash_%s;hw_crc_%d;seed_0;entries_%u;bucket_slots_%u;flags_0;no_huge;pool_mib_%u;process_numa_binding;compile_rss_excludes_eal_pool;batch_%u",
            config->hash_batch > 1u ? "bulk" : "scalar",
            chosen, dpdk_hardware_crc(), count, slots, config->dpdk_mem_mb,
            config->hash_batch);
        *out = db;
        return MS_SUCCESS;
    }
#else
    (void)ids;
    return baseline_fail(MS_NOT_SUPPORTED, "dpdk_hash was not built; configure -DMS_ENABLE_DPDK_BASELINE=ON");
#endif
}

int demo_baseline_build_ac(demo_baseline_db_t **out,
                          const char *const *expressions,
                          const uint32_t *flags, const uint32_t *ids,
                          uint32_t count, const demo_baseline_config_t *config)
{
    if (out != NULL) {
        *out = NULL;
    }
    if (out == NULL || expressions == NULL || count == 0 || !engine_is(config, "daachorse")) {
        return baseline_fail(MS_INVALID_PARA, "Literal AC build requires nonempty expressions and the daachorse engine");
    }
#ifdef MS_DEMO_HAVE_DAACHORSE
    {
        demo_baseline_db_t *db;
        const uint8_t **patterns;
        uint32_t *lengths;
        uint32_t *aliases;
        uint32_t selected = 0;
        uint32_t i;
        int ret;
        db = (demo_baseline_db_t *)calloc(1, sizeof(*db));
        patterns = (const uint8_t **)calloc(count, sizeof(*patterns));
        lengths = (uint32_t *)calloc(count, sizeof(*lengths));
        aliases = (uint32_t *)calloc(count, sizeof(*aliases));
        if (db == NULL || patterns == NULL || lengths == NULL || aliases == NULL) {
            free(db); free(patterns); free(lengths); free(aliases);
            return baseline_fail(MS_MALLOC_FAIL, "Cannot allocate Daachorse compile inputs");
        }
        ret = MS_SUCCESS;
        for (i = 0; i < count; i++) {
            size_t length;
            uint32_t flag = flags == NULL ? 0u : flags[i];
            if ((flag & ~(MS_FLAG_QUIET | MS_FLAG_COMBINATION)) != 0u) {
                ret = baseline_fail(MS_NOT_SUPPORTED, "Daachorse supports ordinary literal rules and QUIET only; rule %u flags=%u", i, flag);
                break;
            }
            if ((flag & MS_FLAG_COMBINATION) != 0u) {
                if (config->ac_atomic_only) {
                    continue;
                }
                ret = baseline_fail(MS_NOT_SUPPORTED, "Daachorse does not evaluate logical combinations; rule %u", i);
                break;
            }
            if (expressions[i] == NULL || (length = strlen(expressions[i])) == 0 || length > UINT32_MAX) {
                ret = baseline_fail(MS_INVALID_PARA, "Invalid Daachorse literal at rule %u", i);
                break;
            }
            if ((flag & MS_FLAG_QUIET) != 0u && !config->ac_atomic_only) {
                continue;
            }
            patterns[selected] = (const uint8_t *)expressions[i];
            lengths[selected] = (uint32_t)length;
            aliases[selected] = ids == NULL ? i + 1u : ids[i];
            selected++;
        }
        if (ret == MS_SUCCESS && selected != 0u) {
            ret = demo_daachorse_build(patterns, lengths, aliases, selected,
                                       config->daac_prefilter != 0, &db->handle);
            if (ret != MS_SUCCESS) {
                (void)baseline_fail(ret, "Daachorse compile failed (code=%d)", ret);
            }
        }
        free(patterns); free(lengths); free(aliases);
        if (ret != MS_SUCCESS) {
            free(db);
            return ret;
        }
        db->kind = BASELINE_DAAC;
        db->empty = selected == 0u;
        (void)snprintf(db->version, sizeof(db->version), "%s", demo_daachorse_version());
        (void)snprintf(db->configuration, sizeof(db->configuration),
            "literal_ac;block_prefilter_%s;stream_stepper_no_prefilter;unique_ids_per_call;atomic_only_%d;reported_rules_%u",
            config->daac_prefilter ? "on" : "off", config->ac_atomic_only != 0, selected);
        *out = db;
        return MS_SUCCESS;
    }
#else
    (void)flags; (void)ids;
    return baseline_fail(MS_NOT_SUPPORTED, "daachorse was not built; configure -DMS_ENABLE_DAACHORSE_BASELINE=ON");
#endif
}

int demo_baseline_worker_create(demo_baseline_db_t *db, demo_baseline_worker_t **out)
{
    demo_baseline_worker_t *worker;
    if (out != NULL) {
        *out = NULL;
    }
    if (db == NULL || out == NULL) {
        return baseline_fail(MS_INVALID_PARA, "Invalid baseline worker arguments");
    }
    worker = (demo_baseline_worker_t *)calloc(1, sizeof(*worker));
    if (worker == NULL) {
        return baseline_fail(MS_MALLOC_FAIL, "Cannot allocate baseline worker");
    }
    worker->db = db;
#ifdef MS_DEMO_HAVE_DAACHORSE
    if (db->kind == BASELINE_DAAC && !db->empty) {
        int ret = demo_daachorse_worker_create(db->handle, &worker->handle);
        if (ret != MS_SUCCESS) {
            free(worker);
            return baseline_fail(ret, "Cannot create Daachorse worker (code=%d)", ret);
        }
    }
#endif
    *out = worker;
    return MS_SUCCESS;
}

int demo_baseline_lookup16(demo_baseline_worker_t *worker, const void *key, uint32_t *alias)
{
    if (worker == NULL || key == NULL || alias == NULL || worker->db->kind != BASELINE_DPDK) {
        return baseline_fail(MS_INVALID_PARA, "Invalid DPDK scalar lookup arguments");
    }
    *alias = 0u;
#ifdef MS_DEMO_HAVE_DPDK
    {
        void *value = NULL;
        int ret = rte_hash_lookup_data((const struct rte_hash *)worker->db->handle, key, &value);
        if (ret >= 0) {
            *alias = (uint32_t)(uintptr_t)value;
            return MS_SUCCESS;
        }
        return ret == -ENOENT ? MS_FIND_FAIL : baseline_fail(MS_INVALID_PARA, "DPDK lookup failed: %s", rte_strerror(-ret));
    }
#else
    return baseline_fail(MS_NOT_SUPPORTED, "dpdk_hash was not built");
#endif
}

int demo_baseline_lookup16_bulk(demo_baseline_worker_t *worker,
                                const void **keys, uint32_t count,
                                uint32_t *aliases, uint64_t *hit_mask)
{
    if (worker == NULL || keys == NULL || aliases == NULL || hit_mask == NULL ||
        count == 0u || count > 64u || worker->db->kind != BASELINE_DPDK) {
        return baseline_fail(MS_INVALID_PARA, "Invalid DPDK bulk lookup arguments");
    }
#ifdef MS_DEMO_HAVE_DPDK
    {
        void *values[64];
        uint64_t mask = 0u;
        int ret = rte_hash_lookup_bulk_data(worker->db->handle, keys, count,
                                             &mask, values);
        if (ret < 0) return baseline_fail(MS_INVALID_PARA, "DPDK bulk lookup failed");
        for (uint32_t i = 0; i < count; i++)
            aliases[i] = (mask & (UINT64_C(1) << i)) ?
                (uint32_t)(uintptr_t)values[i] : 0u;
        *hit_mask = mask;
        return MS_SUCCESS;
    }
#else
    return baseline_fail(MS_NOT_SUPPORTED, "dpdk_hash was not built");
#endif
}

static int scan_literal(demo_baseline_worker_t *worker, const void *data,
                        uint32_t length, uint32_t *ids, uint32_t *id_count,
                        uint32_t capacity, int stream)
{
    if (worker == NULL || (data == NULL && length != 0u) || id_count == NULL ||
        (ids == NULL && capacity != 0u) || worker->db->kind != BASELINE_DAAC) {
        return baseline_fail(MS_INVALID_PARA, "Invalid Daachorse scan arguments");
    }
    *id_count = 0u;
    if (worker->db->empty) {
        return MS_FIND_FAIL;
    }
#ifdef MS_DEMO_HAVE_DAACHORSE
    return stream ? demo_daachorse_scan_stream(worker->handle, (const uint8_t *)data,
                       length, ids, id_count, capacity) :
                    demo_daachorse_scan_block(worker->handle, (const uint8_t *)data,
                       length, ids, id_count, capacity);
#else
    (void)stream;
    return baseline_fail(MS_NOT_SUPPORTED, "daachorse was not built");
#endif
}

int demo_baseline_scan_block(demo_baseline_worker_t *worker, const void *data,
                             uint32_t length, uint32_t *ids,
                             uint32_t *id_count, uint32_t capacity)
{
    return scan_literal(worker, data, length, ids, id_count, capacity, 0);
}

int demo_baseline_reset_stream(demo_baseline_worker_t *worker)
{
    if (worker == NULL || worker->db->kind != BASELINE_DAAC) {
        return baseline_fail(MS_INVALID_PARA, "Stream reset requires a Daachorse worker");
    }
    if (worker->db->empty) {
        return MS_SUCCESS;
    }
#ifdef MS_DEMO_HAVE_DAACHORSE
    return demo_daachorse_reset_stream(worker->handle);
#else
    return baseline_fail(MS_NOT_SUPPORTED, "daachorse was not built");
#endif
}

int demo_baseline_scan_stream(demo_baseline_worker_t *worker, const void *data,
                              uint32_t length, uint32_t *ids,
                              uint32_t *id_count, uint32_t capacity)
{
    return scan_literal(worker, data, length, ids, id_count, capacity, 1);
}

const char *demo_baseline_engine_version(const demo_baseline_db_t *db)
{
    return db == NULL ? "unavailable" : db->version;
}

const char *demo_baseline_engine_config(const demo_baseline_db_t *db)
{
    return db == NULL ? "unavailable" : db->configuration;
}

void demo_baseline_worker_free(demo_baseline_worker_t *worker)
{
    if (worker == NULL) {
        return;
    }
#ifdef MS_DEMO_HAVE_DAACHORSE
    if (worker->db->kind == BASELINE_DAAC && worker->handle != NULL) {
        demo_daachorse_worker_free(worker->handle);
    }
#endif
    free(worker);
}

void demo_baseline_free(demo_baseline_db_t *db)
{
    if (db == NULL) {
        return;
    }
#ifdef MS_DEMO_HAVE_DPDK
    if (db->kind == BASELINE_DPDK) {
        rte_hash_free((struct rte_hash *)db->handle);
    }
#endif
#ifdef MS_DEMO_HAVE_DAACHORSE
    if (db->kind == BASELINE_DAAC && db->handle != NULL) {
        demo_daachorse_free(db->handle);
    }
#endif
    free(db);
}

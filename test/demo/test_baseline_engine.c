/* Copyright (c) 2026 Huawei Technologies Co., Ltd. */
/* Direct C-adapter unit tests. Optional engines run only when built. */
#include "baseline_engine.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition) do { if (!(condition)) { \
    fprintf(stderr, "FAIL %s:%d: %s (%s)\n", __FILE__, __LINE__, \
            #condition, demo_baseline_last_error()); \
    exit(EXIT_FAILURE); \
} } while (0)

static void defaults_and_invalid_arguments(void)
{
    demo_baseline_config_t config;
    demo_baseline_db_t *db = NULL;
    demo_baseline_worker_t *worker = NULL;
    uint8_t key[16] = {0};
    const void *inputs[] = {key};
    const char *expressions[] = {"abc"};
    uint32_t alias = 0, count = 0;
    uint64_t mask = 0;

    demo_baseline_config_init(NULL);
    demo_baseline_config_init(&config);
    CHECK(strcmp(config.engine, "megascan") == 0);
    CHECK(config.dpdk_mem_mb == 1024 && config.hash_batch == 1);
    CHECK(strcmp(config.dpdk_hash_function, "default") == 0);
    CHECK(config.daac_prefilter == 1 && config.ac_atomic_only == 0 && config.socket_id == -1);
    CHECK(demo_baseline_available("megascan") && !demo_baseline_available(NULL));
    CHECK(!demo_baseline_available("unknown"));
    CHECK(demo_baseline_runtime_init(&config) == MS_SUCCESS);
    CHECK(demo_baseline_runtime_init(NULL) == MS_INVALID_PARA);
    config.engine = NULL;
    CHECK(demo_baseline_runtime_init(&config) == MS_INVALID_PARA);
    config.engine = "unknown";
    CHECK(demo_baseline_runtime_init(&config) == MS_NOT_SUPPORTED);
    CHECK(demo_baseline_last_error()[0] != '\0');

    CHECK(demo_baseline_build_hash16(&db, key, NULL, 1, &config) == MS_INVALID_PARA);
    CHECK(db == NULL);
    config.engine = "dpdk_hash";
    CHECK(demo_baseline_build_hash16(NULL, key, NULL, 1, &config) == MS_INVALID_PARA);
    CHECK(demo_baseline_build_hash16(&db, NULL, NULL, 1, &config) == MS_INVALID_PARA);
    CHECK(demo_baseline_build_hash16(&db, key, NULL, 0, &config) == MS_INVALID_PARA);
    CHECK(db == NULL);
    config.engine = "daachorse";
    CHECK(demo_baseline_build_ac(NULL, expressions, NULL, NULL, 1, &config) == MS_INVALID_PARA);
    CHECK(demo_baseline_build_ac(&db, NULL, NULL, NULL, 1, &config) == MS_INVALID_PARA);
    CHECK(demo_baseline_build_ac(&db, expressions, NULL, NULL, 0, &config) == MS_INVALID_PARA);
    CHECK(db == NULL);
    CHECK(demo_baseline_worker_create(NULL, &worker) == MS_INVALID_PARA && worker == NULL);
    CHECK(demo_baseline_worker_create(NULL, NULL) == MS_INVALID_PARA);
    CHECK(demo_baseline_lookup16(NULL, key, &alias) == MS_INVALID_PARA);
    CHECK(demo_baseline_lookup16_bulk(NULL, inputs, 1, &alias, &mask) == MS_INVALID_PARA);
    CHECK(demo_baseline_scan_block(NULL, key, 16, &alias, &count, 1) == MS_INVALID_PARA);
    CHECK(demo_baseline_scan_stream(NULL, key, 16, &alias, &count, 1) == MS_INVALID_PARA);
    CHECK(demo_baseline_reset_stream(NULL) == MS_INVALID_PARA);
    CHECK(strcmp(demo_baseline_engine_version(NULL), "unavailable") == 0);
    CHECK(strcmp(demo_baseline_engine_config(NULL), "unavailable") == 0);
    demo_baseline_worker_free(NULL);
    demo_baseline_free(NULL);
}

static void unavailable_engines(void)
{
    const char *engines[] = {"dpdk_hash", "daachorse"};
    for (unsigned i = 0; i < 2; i++) {
        demo_baseline_config_t config;
        demo_baseline_db_t *db = NULL;
        uint8_t keys[8][16] = {{0}};
        const char *expressions[] = {"abc"};
        if (demo_baseline_available(engines[i])) continue;
        demo_baseline_config_init(&config);
        config.engine = engines[i];
        CHECK(demo_baseline_runtime_init(&config) == MS_NOT_SUPPORTED);
        if (i == 0)
            CHECK(demo_baseline_build_hash16(&db, keys, NULL, 8, &config) == MS_NOT_SUPPORTED);
        else
            CHECK(demo_baseline_build_ac(&db, expressions, NULL, NULL, 1, &config) == MS_NOT_SUPPORTED);
        CHECK(db == NULL);
        printf("SKIP: %s dependency-specific cases (engine not built)\n", engines[i]);
    }
}

static void dpdk_hash_aliases_and_bulk(void)
{
    enum { COUNT = 17 }; /* Leaves spare slots in DPDK's power-of-two capacity. */
    demo_baseline_config_t config;
    demo_baseline_db_t *db = NULL;
    demo_baseline_worker_t *worker = NULL;
    uint8_t keys[COUNT][16], miss[16] = {0xff};
    uint32_t ids[COUNT], output[66];
    const void *inputs[64];
    uint64_t mask;

    if (!demo_baseline_available("dpdk_hash")) return;
    demo_baseline_config_init(&config);
    config.engine = "dpdk_hash";
    config.dpdk_mem_mb = 128;
    config.dpdk_hash_function = "jhash";
    config.hash_batch = 64;
    for (uint32_t i = 0; i < COUNT; i++) {
        memset(keys[i], 0, 16);
        memcpy(keys[i], &i, sizeof(i));
        ids[i] = i == 0 ? 0U : UINT32_MAX - i;
    }
    CHECK(demo_baseline_build_hash16(&db, keys, ids, COUNT, &config) == MS_SUCCESS);
    CHECK(demo_baseline_worker_create(db, &worker) == MS_SUCCESS);
    CHECK(demo_baseline_engine_version(db)[0] != '\0');
    CHECK(strstr(demo_baseline_engine_config(db), "hash_jhash") != NULL);
    for (uint32_t i = 0; i < COUNT; i++) {
        uint32_t alias = 123;
        CHECK(demo_baseline_lookup16(worker, keys[i], &alias) == MS_SUCCESS && alias == ids[i]);
    }
    output[0] = 123;
    CHECK(demo_baseline_lookup16(worker, miss, output) == MS_FIND_FAIL && output[0] == 0);
    CHECK(demo_baseline_lookup16(worker, NULL, output) == MS_INVALID_PARA);
    CHECK(demo_baseline_lookup16(worker, keys[0], NULL) == MS_INVALID_PARA);
    for (uint32_t count = 1; count <= 64; count++) {
        uint64_t expected = 0;
        for (uint32_t i = 0; i < count; i++) {
            inputs[i] = i % 3 ? keys[i % COUNT] : miss;
            if (i % 3) expected |= UINT64_C(1) << i;
        }
        output[0] = output[count + 1] = 0x12345678;
        CHECK(demo_baseline_lookup16_bulk(worker, inputs, count, output + 1, &mask) == MS_SUCCESS);
        CHECK(mask == expected);
        for (uint32_t i = 0; i < count; i++)
            CHECK(output[i + 1] == (i % 3 ? ids[i % COUNT] : 0U));
        CHECK(output[0] == 0x12345678 && output[count + 1] == 0x12345678);
    }
    for (unsigned i = 0; i < 64; i++) inputs[i] = keys[0];
    CHECK(demo_baseline_lookup16_bulk(worker, inputs, 64, output + 1, &mask) == MS_SUCCESS);
    CHECK(mask == UINT64_MAX);
    for (unsigned i = 0; i < 64; i++) CHECK(output[i + 1] == 0); /* Valid zero alias. */
    for (unsigned i = 0; i < 64; i++) inputs[i] = miss;
    CHECK(demo_baseline_lookup16_bulk(worker, inputs, 64, output + 1, &mask) == MS_SUCCESS);
    CHECK(mask == 0);
    for (unsigned i = 0; i < 64; i++) CHECK(output[i + 1] == 0);
    CHECK(demo_baseline_lookup16_bulk(worker, inputs, 0, output, &mask) == MS_INVALID_PARA);
    CHECK(demo_baseline_lookup16_bulk(worker, inputs, 65, output, &mask) == MS_INVALID_PARA);
    CHECK(demo_baseline_lookup16_bulk(worker, NULL, 1, output, &mask) == MS_INVALID_PARA);
    CHECK(demo_baseline_lookup16_bulk(worker, inputs, 1, NULL, &mask) == MS_INVALID_PARA);
    CHECK(demo_baseline_lookup16_bulk(worker, inputs, 1, output, NULL) == MS_INVALID_PARA);
    demo_baseline_worker_free(worker);
    demo_baseline_free(db);

    /* Unique-key rejection must release the failed wrapper/table. */
    for (unsigned i = 1; i < COUNT; i++) memcpy(keys[i], keys[0], 16);
    db = NULL;
    CHECK(demo_baseline_build_hash16(&db, keys, ids, COUNT, &config) == MS_INVALID_PARA && db == NULL);
}

static void daachorse_filtering_and_worker_state(void)
{
    const char *patterns[] = {"ab", "bc", "99&100"};
    const uint32_t flags[] = {MS_FLAG_QUIET, MS_FLAG_NONE, MS_FLAG_COMBINATION};
    const uint32_t aliases[] = {99, 100, 101};
    if (!demo_baseline_available("daachorse")) return;
    for (int prefilter = 0; prefilter < 2; prefilter++) {
        demo_baseline_config_t config;
        demo_baseline_db_t *db = NULL;
        demo_baseline_worker_t *first = NULL, *second = NULL;
        uint32_t output[2], count = 0;
        demo_baseline_config_init(&config);
        config.engine = "daachorse";
        config.daac_prefilter = prefilter;
        CHECK(demo_baseline_build_ac(&db, patterns, flags, aliases, 3, &config) == MS_NOT_SUPPORTED);
        CHECK(db == NULL);

        CHECK(demo_baseline_build_ac(&db, patterns, flags, aliases, 2, &config) == MS_SUCCESS);
        CHECK(demo_baseline_worker_create(db, &first) == MS_SUCCESS);
        CHECK(demo_baseline_scan_block(first, "abcabc", 6, output, &count, 2) == MS_SUCCESS);
        CHECK(count == 1 && output[0] == 100); /* QUIET is filtered in ordinary AC. */
        demo_baseline_worker_free(first);
        demo_baseline_free(db);

        db = NULL;
        config.ac_atomic_only = 1;
        CHECK(demo_baseline_build_ac(&db, patterns, flags, aliases, 3, &config) == MS_SUCCESS);
        CHECK(demo_baseline_worker_create(db, &first) == MS_SUCCESS);
        CHECK(demo_baseline_worker_create(db, &second) == MS_SUCCESS);
        CHECK(demo_baseline_lookup16(first, "0123456789abcdef", output) == MS_INVALID_PARA);
        CHECK(demo_baseline_scan_block(first, "abcabc", 6, output, &count, 2) == MS_SUCCESS);
        CHECK(count == 2 && output[0] == 99 && output[1] == 100);
        CHECK(demo_baseline_scan_block(first, "abc", 3, output, &count, 1) == MS_INVALID_PARA);
        CHECK(count == 2);
        CHECK(demo_baseline_scan_stream(first, "a", 1, output, &count, 2) == MS_FIND_FAIL && count == 0);
        CHECK(demo_baseline_scan_stream(second, "bc", 2, output, &count, 2) == MS_SUCCESS);
        CHECK(count == 1 && output[0] == 100);
        CHECK(demo_baseline_scan_stream(first, "bc", 2, output, &count, 2) == MS_SUCCESS);
        CHECK(count == 2 && output[0] == 99 && output[1] == 100);
        CHECK(demo_baseline_reset_stream(first) == MS_SUCCESS);
        CHECK(demo_baseline_scan_stream(first, "bc", 2, output, &count, 2) == MS_SUCCESS);
        CHECK(count == 1 && output[0] == 100);
        CHECK(demo_baseline_scan_block(first, NULL, 0, output, &count, 2) == MS_FIND_FAIL && count == 0);
        demo_baseline_worker_free(second);
        demo_baseline_worker_free(first);
        demo_baseline_free(db);

        db = NULL;
        config.ac_atomic_only = 0;
        CHECK(demo_baseline_build_ac(&db, patterns, flags, aliases, 1, &config) == MS_SUCCESS);
        CHECK(demo_baseline_worker_create(db, &first) == MS_SUCCESS);
        CHECK(demo_baseline_scan_block(first, "ab", 2, output, &count, 2) == MS_FIND_FAIL && count == 0);
        demo_baseline_worker_free(first);
        demo_baseline_free(db);
    }
}

int main(void)
{
    defaults_and_invalid_arguments();
    unavailable_engines();
    dpdk_hash_aliases_and_bulk();
    daachorse_filtering_and_worker_state();
    puts("baseline C adapter unit tests: PASS");
    return EXIT_SUCCESS;
}

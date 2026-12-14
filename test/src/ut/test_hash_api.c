/*
 * Copyright (c) 2026 Huawei Technologies Co., Ltd.
 * Description: regression tests for the optimized HASH public APIs
 */
#include <stdint.h>
#include <string.h>

#include "ktest.h"
#include "ms.h"
#include "ms_hash.h"

/* Stop this case safely if setup fails, while still releasing its handler. */
#define HASH_REQUIRE_OK(call) do {                 \
    int hash_ret = (call);                         \
    EXPECT_EQ(hash_ret, MS_SUCCESS);               \
    if (hash_ret != MS_SUCCESS) goto cleanup;      \
} while (0)

static void make_api_key(uint8_t key[16], uint32_t id)
{
    memset(key, 0, 16);
    memcpy(key, &id, sizeof(id));
    key[15] = 0xa5;
}

static uint32_t identity_hash(const uint8_t *key, uint32_t length)
{
    uint32_t value = 0;
    if (length >= sizeof(value)) memcpy(&value, key, sizeof(value));
    return value;
}

static void test_hash_api_invalid_handlers(void)
{
    ms_handler_t empty = {0};
    ms_handler_t wrong_type = {0};
    ms_hash_info_t info;
    uint8_t key[16] = {0};
    const void *input[] = {key};
    uint32_t alias = 0;
    uint64_t mask = 0;

    wrong_type.type = MS_MATCHER_TYPE_AC;
    EXPECT_EQ(ms_hash_init_sized(NULL, 1, MS_HASH_DJB2), MS_INVALID_PARA);
    EXPECT_EQ(ms_hash_build_readonly16(NULL, key, NULL, 1, MS_HASH_DJB2), MS_INVALID_PARA);
    EXPECT_EQ(ms_hash_init_sized(&wrong_type, 1, MS_HASH_DJB2), MS_INVALID_PARA);
    EXPECT_EQ(ms_hash_build_readonly16(&wrong_type, key, NULL, 1, MS_HASH_DJB2), MS_INVALID_PARA);
    EXPECT_EQ(ms_hash_freeze(NULL), MS_INVALID_PARA);
    EXPECT_EQ(ms_hash_freeze(&empty), MS_INVALID_PARA);
    EXPECT_EQ(ms_hash_set_function(NULL, MS_HASH_DJB2), MS_INVALID_PARA);
    EXPECT_EQ(ms_hash_set_function(&empty, MS_HASH_DJB2), MS_INVALID_PARA);
    EXPECT_EQ(ms_hash_get_info(NULL, &info), MS_INVALID_PARA);
    EXPECT_EQ(ms_hash_get_info(&empty, &info), MS_INVALID_PARA);
    EXPECT_EQ(ms_hash_lookup16_bulk(NULL, input, 1, &alias, &mask), MS_INVALID_PARA);
    EXPECT_EQ(ms_hash_lookup16_bulk(&empty, input, 1, &alias, &mask), MS_INVALID_PARA);
}

static void test_hash_build_failure_leaves_handler_empty(void)
{
    ms_handler_t handler = {0};
    uint8_t key[16] = {0};
    const ms_hash_function_t invalid[] = {
        (ms_hash_function_t)-1, MS_HASH_CUSTOM, (ms_hash_function_t)99
    };

    EXPECT_EQ(ms_hash_init_sized(&handler, 0, MS_HASH_DJB2), MS_INVALID_PARA);
    EXPECT_EQ(ms_hash_build_readonly16(&handler, NULL, NULL, 1, MS_HASH_DJB2), MS_INVALID_PARA);
    EXPECT_EQ(ms_hash_build_readonly16(&handler, key, NULL, 0, MS_HASH_DJB2), MS_INVALID_PARA);
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
        EXPECT_EQ(ms_hash_init_sized(&handler, 1, invalid[i]), MS_INVALID_PARA);
        EXPECT_EQ(ms_hash_build_readonly16(&handler, key, NULL, 1, invalid[i]), MS_INVALID_PARA);
        EXPECT_TRUE(handler.ms_matcher == NULL);
        EXPECT_TRUE(handler.ms_compile_ctx == NULL);
        EXPECT_EQ(handler.type, MS_MATCHER_NONE);
    }
    /* A failed build must not prevent retrying with a valid configuration. */
    HASH_REQUIRE_OK(ms_hash_build_readonly16(&handler, key, NULL, 1, MS_HASH_DJB2));
    ms_rule_t query = {99, 16, key};
    EXPECT_EQ(ms_find_rule(&handler, &query), MS_SUCCESS);
    EXPECT_EQ(query.alias, 1U);
cleanup:
    EXPECT_EQ(ms_handler_destroy(&handler), MS_SUCCESS);
}

static void test_hash_build_preserves_existing_handler(void)
{
    ms_handler_t handler = {0};
    uint8_t key[16] = {1, 0, 2};
    ms_rule_t rule = {UINT32_MAX, 16, key};
    ms_hash_info_t info;

    HASH_REQUIRE_OK(ms_handler_init(&handler, MS_MATCHER_TYPE_HASH, 0, 0));
    HASH_REQUIRE_OK(ms_add_rule(&handler, &rule, 1));
    void *matcher = handler.ms_matcher;
    EXPECT_EQ(ms_hash_init_sized(&handler, 1, MS_HASH_DJB2), MS_BUILT_ALREADY);
    EXPECT_EQ(ms_hash_build_readonly16(&handler, key, NULL, 1, MS_HASH_DJB2), MS_BUILT_ALREADY);
    EXPECT_TRUE(handler.ms_matcher == matcher);
    rule.alias = 0;
    EXPECT_EQ(ms_find_rule(&handler, &rule), MS_SUCCESS);
    EXPECT_EQ(rule.alias, UINT32_MAX);
    HASH_REQUIRE_OK(ms_hash_get_info(&handler, &info));
    EXPECT_EQ(info.rule_count, 1U);
    EXPECT_EQ(info.read_only, 0U);
cleanup:
    EXPECT_EQ(ms_handler_destroy(&handler), MS_SUCCESS);
}

static void test_hash_function_selection_and_freeze(void)
{
    for (unsigned explicit_geometry = 0; explicit_geometry < 2; explicit_geometry++) {
        ms_handler_t handler = {0};
        ms_hash_info_t info;
        uint8_t key[16] = {3, 0, 4};
        ms_rule_t rule = {0, 16, key};

        HASH_REQUIRE_OK(ms_handler_init(&handler, MS_MATCHER_TYPE_HASH,
                                         explicit_geometry ? 4 : 0,
                                         explicit_geometry ? 4 : 0));
        HASH_REQUIRE_OK(ms_set_hash_func(&handler, identity_hash));
        HASH_REQUIRE_OK(ms_hash_get_info(&handler, &info));
        EXPECT_EQ(info.function, MS_HASH_CUSTOM);
        HASH_REQUIRE_OK(ms_hash_set_function(&handler, MS_HASH_DJB2));
        EXPECT_EQ(ms_hash_set_function(&handler, MS_HASH_CUSTOM), MS_INVALID_PARA);
        HASH_REQUIRE_OK(ms_hash_get_info(&handler, &info));
        EXPECT_EQ(info.function, MS_HASH_DJB2);
        HASH_REQUIRE_OK(ms_add_rule(&handler, &rule, 1));
        EXPECT_EQ(ms_hash_set_function(&handler, MS_HASH_AUTO), MS_BUILT_ALREADY);
        EXPECT_EQ(ms_set_hash_func(&handler, identity_hash), MS_BUILT_ALREADY);
        HASH_REQUIRE_OK(ms_remove_rule(&handler, &rule, 1));
        HASH_REQUIRE_OK(ms_hash_set_function(&handler, MS_HASH_AUTO));
        HASH_REQUIRE_OK(ms_hash_get_info(&handler, &info));
        EXPECT_TRUE(info.function == MS_HASH_DJB2 || info.function == MS_HASH_CRC32C);
        /* Freezing an empty table also forbids all subsequent mutation. */
        HASH_REQUIRE_OK(ms_hash_freeze(&handler));
        HASH_REQUIRE_OK(ms_hash_freeze(&handler));
        EXPECT_EQ(ms_add_rule(&handler, &rule, 1), MS_READ_ONLY);
        EXPECT_EQ(ms_remove_rule(&handler, &rule, 1), MS_READ_ONLY);
        EXPECT_EQ(ms_hash_set_function(&handler, MS_HASH_DJB2), MS_READ_ONLY);
        EXPECT_EQ(ms_set_hash_func(&handler, identity_hash), MS_READ_ONLY);
        EXPECT_EQ(ms_find_rule(&handler, &rule), MS_FIND_FAIL);
cleanup:
        EXPECT_EQ(ms_handler_destroy(&handler), MS_SUCCESS);
    }
}

/* Independent bit-at-a-time CRC32C oracle: seed zero, no final complement. */
static uint32_t reference_crc32c(const uint8_t *bytes, uint32_t length)
{
    uint32_t crc = 0;
    for (uint32_t i = 0; i < length; i++) {
        crc ^= bytes[i];
        for (unsigned bit = 0; bit < 8; bit++)
            crc = (crc >> 1) ^ ((crc & 1U) ? UINT32_C(0x82f63b78) : 0U);
    }
    return crc;
}

static void test_hash_crc32c_vectors_and_unaligned_tails(void)
{
    ms_handler_t handler = {0};
    ms_hash_info_t info;
    uint8_t storage[18];
    int ret;

    HASH_REQUIRE_OK(ms_handler_init(&handler, MS_MATCHER_TYPE_HASH, 0, 0));
    HASH_REQUIRE_OK(ms_hash_set_function(&handler, MS_HASH_DJB2));
    ret = ms_hash_set_function(&handler, MS_HASH_CRC32C);
    if (ret == MS_NOT_SUPPORTED) {
        HASH_REQUIRE_OK(ms_hash_get_info(&handler, &info));
        EXPECT_EQ(info.function, MS_HASH_DJB2);
        HASH_REQUIRE_OK(ms_hash_set_function(&handler, MS_HASH_AUTO));
        HASH_REQUIRE_OK(ms_hash_get_info(&handler, &info));
        EXPECT_EQ(info.function, MS_HASH_DJB2);
        goto cleanup;
    }
    EXPECT_EQ(ret, MS_SUCCESS);
    if (ret != MS_SUCCESS) goto cleanup;
    ms_hash *table = handler.ms_matcher;
    EXPECT_EQ(table->hash_func((const uint8_t *)"123456789", 9), UINT32_C(0x58e3fa20));
    for (unsigned i = 0; i < sizeof(storage); i++) storage[i] = (uint8_t)(i * 29U);
    for (uint32_t length = 1; length <= 16; length++) {
        EXPECT_EQ(table->hash_func(storage + 1, length), reference_crc32c(storage + 1, length));
        ms_rule_t rule = {length, length, storage + 1};
        HASH_REQUIRE_OK(ms_add_rule(&handler, &rule, 1));
        rule.alias = 0;
        EXPECT_EQ(ms_find_rule(&handler, &rule), MS_SUCCESS);
        EXPECT_EQ(rule.alias, length);
    }
cleanup:
    EXPECT_EQ(ms_handler_destroy(&handler), MS_SUCCESS);
}

static void test_hash_bulk_invalid_arguments(void)
{
    ms_handler_t handler = {0};
    uint8_t key[16] = {0};
    const void *inputs[] = {key, NULL};
    uint32_t aliases[2];
    uint64_t mask;

    HASH_REQUIRE_OK(ms_hash_build_readonly16(&handler, key, NULL, 1, MS_HASH_DJB2));
    EXPECT_EQ(ms_hash_get_info(&handler, NULL), MS_INVALID_PARA);
    EXPECT_EQ(ms_hash_lookup16_bulk(&handler, NULL, 1, aliases, &mask), MS_INVALID_PARA);
    EXPECT_EQ(ms_hash_lookup16_bulk(&handler, inputs, 1, NULL, &mask), MS_INVALID_PARA);
    EXPECT_EQ(ms_hash_lookup16_bulk(&handler, inputs, 1, aliases, NULL), MS_INVALID_PARA);
    EXPECT_EQ(ms_hash_lookup16_bulk(&handler, inputs, 0, aliases, &mask), MS_INVALID_PARA);
    EXPECT_EQ(ms_hash_lookup16_bulk(&handler, inputs, 65, aliases, &mask), MS_INVALID_PARA);
    EXPECT_EQ(ms_hash_lookup16_bulk(&handler, inputs, 2, aliases, &mask), MS_INVALID_PARA);
cleanup:
    EXPECT_EQ(ms_handler_destroy(&handler), MS_SUCCESS);
}

static void test_hash_bulk_full_hit_and_miss_masks(void)
{
    ms_handler_t handler = {0};
    uint8_t keys[64][16], misses[64][16];
    uint32_t expected[64], output[66];
    const void *inputs[64];
    uint64_t mask;

    for (uint32_t i = 0; i < 64; i++) {
        make_api_key(keys[i], i);
        make_api_key(misses[i], i + 64);
        expected[i] = i == 63 ? 0U : UINT32_MAX - i;
        inputs[i] = keys[i];
    }
    HASH_REQUIRE_OK(ms_hash_build_readonly16(&handler, keys, expected, 64, MS_HASH_DJB2));
    output[0] = 0x12345678;
    output[65] = 0x87654321;
    HASH_REQUIRE_OK(ms_hash_lookup16_bulk(&handler, inputs, 64, output + 1, &mask));
    EXPECT_TRUE(mask == UINT64_MAX); /* Includes bit 63 and a hit whose alias is zero. */
    for (unsigned i = 0; i < 64; i++) EXPECT_EQ(output[i + 1], expected[i]);
    for (unsigned i = 0; i < 64; i++) inputs[i] = misses[i];
    HASH_REQUIRE_OK(ms_hash_lookup16_bulk(&handler, inputs, 64, output + 1, &mask));
    EXPECT_TRUE(mask == 0);
    for (unsigned i = 0; i < 64; i++) EXPECT_EQ(output[i + 1], 0U);
    EXPECT_EQ(output[0], 0x12345678U);
    EXPECT_EQ(output[65], 0x87654321U);
cleanup:
    EXPECT_EQ(ms_handler_destroy(&handler), MS_SUCCESS);
}

static void test_hash_bulk_rejects_mutable_and_frozen_handlers(void)
{
    for (unsigned backend = 0; backend < 3; backend++) {
        ms_handler_t handler = {0};
        uint8_t key[16] = {1};
        ms_rule_t rule = {7, 16, key};
        const void *inputs[] = {key};
        uint32_t alias;
        uint64_t mask;
        int ret = backend == 2 ? ms_hash_init_sized(&handler, 1, MS_HASH_DJB2) :
            ms_handler_init(&handler, MS_MATCHER_TYPE_HASH, backend ? 4 : 0, backend ? 4 : 0);

        HASH_REQUIRE_OK(ret);
        HASH_REQUIRE_OK(ms_add_rule(&handler, &rule, 1));
        EXPECT_EQ(ms_hash_lookup16_bulk(&handler, inputs, 1, &alias, &mask), MS_NOT_SUPPORTED);
        HASH_REQUIRE_OK(ms_hash_freeze(&handler));
        EXPECT_EQ(ms_hash_lookup16_bulk(&handler, inputs, 1, &alias, &mask), MS_NOT_SUPPORTED);
        rule.alias = 0;
        EXPECT_EQ(ms_find_rule(&handler, &rule), MS_SUCCESS);
        EXPECT_EQ(rule.alias, 7U);
cleanup:
        EXPECT_EQ(ms_handler_destroy(&handler), MS_SUCCESS);
    }
}

static void test_hash_readonly_owns_keys_and_aliases(void)
{
    ms_handler_t handler = {0};
    uint8_t keys[3][16], original[3][16];
    uint32_t aliases[] = {0, UINT32_MAX, 17};
    const uint32_t expected[] = {0, UINT32_MAX, 17};

    for (uint32_t i = 0; i < 3; i++) make_api_key(keys[i], i);
    memcpy(original, keys, sizeof(keys));
    HASH_REQUIRE_OK(ms_hash_build_readonly16(&handler, keys, aliases, 3, MS_HASH_DJB2));
    memset(keys, 0xff, sizeof(keys));
    memset(aliases, 0, sizeof(aliases));
    for (unsigned i = 0; i < 3; i++) {
        ms_rule_t query = {99, 16, original[i]};
        EXPECT_EQ(ms_find_rule(&handler, &query), MS_SUCCESS);
        EXPECT_EQ(query.alias, expected[i]);
    }
cleanup:
    EXPECT_EQ(ms_handler_destroy(&handler), MS_SUCCESS);
}

static void test_hash_sized_hint_is_not_an_insertion_limit(void)
{
    ms_handler_t handler = {0};
    ms_hash_info_t info;

    HASH_REQUIRE_OK(ms_hash_init_sized(&handler, 1, MS_HASH_DJB2));
    for (uint32_t i = 0; i < 193; i++) {
        uint8_t key[16];
        make_api_key(key, i);
        ms_rule_t rule = {i, 16, key};
        HASH_REQUIRE_OK(ms_add_rule(&handler, &rule, 1));
    }
    HASH_REQUIRE_OK(ms_hash_get_info(&handler, &info));
    EXPECT_EQ(info.rule_count, 193U);
    for (uint32_t i = 0; i < 193; i++) {
        uint8_t key[16];
        make_api_key(key, i);
        ms_rule_t query = {UINT32_MAX, 16, key};
        EXPECT_EQ(ms_find_rule(&handler, &query), MS_SUCCESS);
        EXPECT_EQ(query.alias, i);
    }
cleanup:
    EXPECT_EQ(ms_handler_destroy(&handler), MS_SUCCESS);
}

static void test_hash_secondary_buckets_are_reachable(void)
{
    ms_handler_t handler = {0};

    HASH_REQUIRE_OK(ms_handler_init(&handler, MS_MATCHER_TYPE_HASH, 16, 8));
    HASH_REQUIRE_OK(ms_set_hash_func(&handler, identity_hash));
    for (uint32_t i = 0; i < 128; i++) {
        uint8_t key[16];
        make_api_key(key, i);
        ms_rule_t rule = {i + 1, 16, key};
        HASH_REQUIRE_OK(ms_add_rule(&handler, &rule, 1));
    }
    /* Equal coverage of all 128 chain heads catches the former index folding
     * bug with power-of-two primary geometry, even if lookups still succeed. */
    ms_hash *table = handler.ms_matcher;
    for (unsigned bucket = 0; bucket < 16; bucket++)
        for (unsigned secondary = 0; secondary < 8; secondary++)
            EXPECT_EQ(table->buckets[bucket].subbuckets[secondary].node_num, 1U);
    for (uint32_t i = 0; i < 128; i++) {
        uint8_t key[16];
        make_api_key(key, i);
        ms_rule_t query = {0, 16, key};
        EXPECT_EQ(ms_find_rule(&handler, &query), MS_SUCCESS);
        EXPECT_EQ(query.alias, i + 1);
    }
cleanup:
    EXPECT_EQ(ms_handler_destroy(&handler), MS_SUCCESS);
}

static void test_hash_database_compile_failure_and_retry(void)
{
    const char *invalid[] = {"ok", "0123456789abcdefg"};
    const char *valid[] = {"alpha", "beta"};
    const uint32_t ids[] = {0, UINT32_MAX};
    for (unsigned explicit_geometry = 0; explicit_geometry < 2; explicit_geometry++) {
        ms_database_t *db = NULL;
        uint32_t buckets = explicit_geometry ? 4U : 0U;

        EXPECT_EQ(ms_compile_database_multi(&db, MS_MATCHER_TYPE_HASH, buckets, buckets,
                                              invalid, NULL, ids, 2), MS_INVALID_PARA);
        EXPECT_TRUE(db == NULL);
        int ret = ms_compile_database_multi(&db, MS_MATCHER_TYPE_HASH, buckets, buckets,
                                              valid, NULL, ids, 2);
        EXPECT_EQ(ret, MS_SUCCESS);
        if (ret == MS_SUCCESS) {
            for (unsigned i = 0; i < 2; i++) {
                ms_rule_t query = {99, (uint32_t)strlen(valid[i]), (uint8_t *)valid[i]};
                EXPECT_EQ(ms_find_database_rule(db, &query), MS_SUCCESS);
                EXPECT_EQ(query.alias, ids[i]);
            }
            ms_rule_t prefix = {99, 3, (uint8_t *)"alpha"};
            EXPECT_EQ(ms_find_database_rule(db, &prefix), MS_FIND_FAIL);
            EXPECT_EQ(prefix.alias, 99U);
        }
        if (db != NULL) EXPECT_EQ(ms_free_database(db), MS_SUCCESS);
    }
}

KTEST_ADD_TEST_CASE(SuiteHashApi, test_hash_api_invalid_handlers);
KTEST_ADD_TEST_CASE(SuiteHashApi, test_hash_build_failure_leaves_handler_empty);
KTEST_ADD_TEST_CASE(SuiteHashApi, test_hash_build_preserves_existing_handler);
KTEST_ADD_TEST_CASE(SuiteHashApi, test_hash_function_selection_and_freeze);
KTEST_ADD_TEST_CASE(SuiteHashApi, test_hash_crc32c_vectors_and_unaligned_tails);
KTEST_ADD_TEST_CASE(SuiteHashApi, test_hash_bulk_invalid_arguments);
KTEST_ADD_TEST_CASE(SuiteHashApi, test_hash_bulk_full_hit_and_miss_masks);
KTEST_ADD_TEST_CASE(SuiteHashApi, test_hash_bulk_rejects_mutable_and_frozen_handlers);
KTEST_ADD_TEST_CASE(SuiteHashApi, test_hash_readonly_owns_keys_and_aliases);
KTEST_ADD_TEST_CASE(SuiteHashApi, test_hash_sized_hint_is_not_an_insertion_limit);
KTEST_ADD_TEST_CASE(SuiteHashApi, test_hash_secondary_buckets_are_reachable);
KTEST_ADD_TEST_CASE(SuiteHashApi, test_hash_database_compile_failure_and_retry);

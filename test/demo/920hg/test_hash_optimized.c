/* Regression tests for mutable, frozen and compact binary-key HASH APIs. */
#include "ms.h"
#include "ms_handler.h"
#include "ms_rule.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { \
  fprintf(stderr, "CHECK failed %s:%d: %s\n", __FILE__, __LINE__, #x); \
  exit(1); } } while (0)
#define N 8192u
static uint8_t keys[N][16];
static uint32_t aliases[N];

static void make_keys(void) {
  for (uint32_t i = 0; i < N; i++) {
    uint64_t a = i, b = (uint64_t)i * UINT64_C(0x9e3779b97f4a7c15);
    memcpy(keys[i], &a, 8); memcpy(keys[i] + 8, &b, 8);
    aliases[i] = i == 0 ? 0u : UINT32_MAX - i;
  }
}
static uint32_t collide(const uint8_t *key, uint32_t len) {
  (void)key; (void)len; return 0u;
}
static void verify_all(ms_handler_t *h) {
  for (uint32_t i = 0; i < N; i++) {
    ms_rule_t q = {123u,16u,keys[i]};
    CHECK(ms_find_rule(h, &q) == MS_SUCCESS && q.alias == aliases[i]);
    uint8_t miss[16]; memcpy(miss, keys[i], 16); miss[15] ^= 0x80;
    q.key = miss;
    CHECK(ms_find_rule(h, &q) == MS_FIND_FAIL);
  }
}
static void *reader(void *arg) {
  ms_handler_t *h = arg;
  for (unsigned i = 0; i < 8; i++) verify_all(h);
  return NULL;
}
static void check_readers(ms_handler_t *h) {
  pthread_t threads[4];
  for (unsigned i = 0; i < 4; i++) CHECK(pthread_create(&threads[i],NULL,reader,h)==0);
  for (unsigned i = 0; i < 4; i++) CHECK(pthread_join(threads[i],NULL)==0);
}

typedef struct {
  ms_handler_t *handler;
  pthread_barrier_t *start;
  uint32_t writer_id;
} mutable_thread;

static void *mutable_worker(void *arg) {
  mutable_thread *t = arg;
  (void)pthread_barrier_wait(t->start);
  for (uint32_t round = 0; round < 9; round++) {
    for (uint32_t i = 0; i < 256; i++) {
      ms_rule_t r = {(t->writer_id << 16) | i,16u,keys[i]};
      if (t->writer_id != 0u) {
        CHECK((round & 1u ? ms_remove_rule(t->handler,&r,1) :
                             ms_add_rule(t->handler,&r,1)) == MS_SUCCESS);
      } else {
        int ret = ms_find_rule(t->handler,&r);
        CHECK(ret == MS_SUCCESS || ret == MS_FIND_FAIL);
        if (ret == MS_SUCCESS)
          CHECK((r.alias & 0xffffu) == i &&
                (r.alias >> 16 == 1u || r.alias >> 16 == 2u));
      }
    }
  }
  return NULL;
}

static void check_mutable_concurrency(void) {
  ms_handler_t h = {0}; ms_hash_info_t info;
  pthread_barrier_t start; pthread_t threads[4]; mutable_thread args[4];
  CHECK(ms_handler_init(&h,MS_MATCHER_TYPE_HASH,16,4)==MS_SUCCESS);
  CHECK(ms_set_hash_func(&h,collide)==MS_SUCCESS);
  CHECK(pthread_barrier_init(&start,NULL,5)==0);
  for(unsigned i=0;i<4;i++){
    args[i]=(mutable_thread){&h,&start,i<2?i+1u:0u};
    CHECK(pthread_create(&threads[i],NULL,mutable_worker,&args[i])==0);
  }
  (void)pthread_barrier_wait(&start);
  for(unsigned i=0;i<4;i++)CHECK(pthread_join(threads[i],NULL)==0);
  CHECK(pthread_barrier_destroy(&start)==0);
  CHECK(ms_hash_get_info(&h,&info)==MS_SUCCESS && info.rule_count==256);
  for(uint32_t i=0;i<256;i++){
    ms_rule_t q={0,16,keys[i]};
    CHECK(ms_find_rule(&h,&q)==MS_SUCCESS && (q.alias & 0xffffu)==i);
  }
  CHECK(ms_handler_destroy(&h)==MS_SUCCESS);
}
static void check_bulk(ms_handler_t *h) {
  const void *input[64]; uint32_t result[64]; uint64_t mask;
  uint8_t misses[64][16];
  for (uint32_t count = 1; count <= 64; count++) {
    uint64_t expected = 0;
    for (uint32_t i = 0; i < count; i++) {
      memcpy(misses[i],keys[i],16); misses[i][15] ^= 0x80;
      input[i] = i % 3u ? keys[i] : misses[i];
      if (i % 3u) expected |= UINT64_C(1) << i;
    }
    CHECK(ms_hash_lookup16_bulk(h,input,count,result,&mask)==MS_SUCCESS);
    CHECK(mask==expected);
    for (uint32_t i = 0; i < count; i++)
      CHECK(result[i]==(i % 3u ? aliases[i] : 0u));
  }
  input[0]=keys[0];
  CHECK(ms_hash_lookup16_bulk(h,input,1,result,&mask)==MS_SUCCESS);
  CHECK(mask==1 && result[0]==0); /* Alias zero is a valid hit. */
  CHECK(ms_hash_lookup16_bulk(h,input,0,result,&mask)==MS_INVALID_PARA);
  CHECK(ms_hash_lookup16_bulk(h,input,65,result,&mask)==MS_INVALID_PARA);
  input[0]=NULL;
  CHECK(ms_hash_lookup16_bulk(h,input,1,result,&mask)==MS_INVALID_PARA);
}

static size_t alloc_calls, free_calls, fail_at;
static void *failing_alloc(size_t bytes) {
  alloc_calls++;
  return alloc_calls == fail_at ? NULL : malloc(bytes);
}
static void *failing_calloc(size_t n, size_t bytes) {
  alloc_calls++;
  return alloc_calls == fail_at ? NULL : calloc(n,bytes);
}
static void counted_free(void *ptr) { free_calls++; free(ptr); }
static void allocation_failures(void) {
  for (size_t fail = 1; fail <= 4; fail++) {
    ms_handler_t h = {0};
    alloc_calls=free_calls=0; fail_at=fail;
    CHECK(ms_set_database_allocator(failing_alloc,failing_calloc,counted_free)==MS_SUCCESS);
    CHECK(ms_hash_build_readonly16(&h,keys,aliases,N,MS_HASH_DJB2)==MS_MALLOC_FAIL);
    CHECK(h.ms_matcher==NULL && h.type==MS_MATCHER_NONE);
    /* The last allocation can fail while an earlier one failed as well only
     * in a short-circuited build; all successful allocations must be freed. */
    CHECK(free_calls+1==alloc_calls);
    CHECK(ms_set_database_allocator(NULL,NULL,NULL)==MS_SUCCESS);
  }
}

int main(void) {
  make_keys();
  for (unsigned f = 0; f < 3; f++) {
    ms_handler_t h = {0}; ms_hash_info_t info;
    int ret=ms_hash_build_readonly16(&h,keys,aliases,N,(ms_hash_function_t)f);
    if (ret==MS_NOT_SUPPORTED && f==MS_HASH_CRC32C) continue;
    CHECK(ret==MS_SUCCESS);
    CHECK(ms_hash_get_info(&h,&info)==MS_SUCCESS && info.rule_count==N);
    CHECK(info.read_only && info.compact && info.capacity>=N);
    verify_all(&h); check_bulk(&h); check_readers(&h);
    ms_rule_t r={77,16,keys[1]};
    CHECK(ms_add_rule(&h,&r,1)==MS_READ_ONLY);
    CHECK(ms_remove_rule(&h,&r,1)==MS_READ_ONLY);
    CHECK(ms_set_hash_func(&h,collide)==MS_READ_ONLY);
    CHECK(ms_hash_build_readonly16(&h,keys,aliases,N,MS_HASH_DJB2)==MS_BUILT_ALREADY);
    CHECK(ms_hash_freeze(&h)==MS_SUCCESS);
    CHECK(ms_handler_destroy(&h)==MS_SUCCESS);
  }
  { /* Duplicate keys update the last alias without consuming extra slots. */
    ms_handler_t h={0}; ms_hash_info_t info;
    uint8_t repeated[5][16];uint32_t values[5]={1,2,3,4,5};
    for(unsigned i=0;i<5;i++)memcpy(repeated[i],keys[3],16);
    CHECK(ms_hash_build_readonly16(&h,repeated,values,5,MS_HASH_AUTO)==MS_SUCCESS);
    ms_rule_t q={0,16,keys[3]};
    CHECK(ms_find_rule(&h,&q)==MS_SUCCESS && q.alias==5);
    CHECK(ms_hash_get_info(&h,&info)==MS_SUCCESS && info.rule_count==1);
    CHECK(ms_handler_destroy(&h)==MS_SUCCESS);
  }
  { /* Sized chains, alias updates, removals, and explicit freezing. */
    ms_handler_t h={0}; ms_hash_info_t info;
    CHECK(ms_hash_init_sized(&h,N,MS_HASH_DJB2)==MS_SUCCESS);
    for(uint32_t i=0;i<N;i++){
      ms_rule_t r={aliases[i],16,keys[i]};CHECK(ms_add_rule(&h,&r,1)==MS_SUCCESS);
    }
    CHECK(ms_set_hash_func(&h,collide)==MS_BUILT_ALREADY);
    verify_all(&h);
    ms_rule_t r={123,16,keys[7]};
    CHECK(ms_add_rule(&h,&r,1)==MS_SUCCESS);
    CHECK(ms_remove_rule(&h,&r,1)==MS_SUCCESS);
    CHECK(ms_find_rule(&h,&r)==MS_FIND_FAIL);
    r.alias=aliases[7];CHECK(ms_add_rule(&h,&r,1)==MS_SUCCESS);
    CHECK(ms_hash_get_info(&h,&info)==MS_SUCCESS && info.rule_count==N);
    CHECK(ms_hash_freeze(&h)==MS_SUCCESS);check_readers(&h);
    CHECK(ms_add_rule(&h,&r,1)==MS_READ_ONLY);
    CHECK(ms_remove_rule(&h,&r,1)==MS_READ_ONLY);
    CHECK(ms_handler_destroy(&h)==MS_SUCCESS);
  }
  { /* 200 distinct DJB2-colliding keys span multiple complete groups.
     * Each adjacent byte pair changes by (+1,-33), preserving DJB2. */
    uint8_t colliding[202][16]; ms_handler_t h={0}; ms_hash_info_t info;
    for(uint32_t i=0;i<200;i++)for(uint32_t b=0;b<8;b++){
      unsigned bit=(i>>b)&1u;
      colliding[i][2*b]=(uint8_t)(7u+bit);
      colliding[i][2*b+1]=(uint8_t)(100u-33u*bit);
    }
    memcpy(colliding[200],colliding[0],16);
    memcpy(colliding[201],colliding[197],16);
    CHECK(ms_hash_build_readonly16(&h,colliding,NULL,202,MS_HASH_DJB2)==MS_SUCCESS);
    CHECK(ms_hash_get_info(&h,&info)==MS_SUCCESS && info.rule_count==200);
    for(uint32_t i=0;i<200;i++){
      ms_rule_t q={0,16,colliding[i]};
      uint32_t expected=i==0?201u:(i==197?202u:i+1u);
      CHECK(ms_find_rule(&h,&q)==MS_SUCCESS && q.alias==expected);
    }
    uint8_t miss[16];
    for(uint32_t b=0;b<8;b++){
      unsigned bit=(250u>>b)&1u;
      miss[2*b]=(uint8_t)(7u+bit);miss[2*b+1]=(uint8_t)(100u-33u*bit);
    }
    ms_rule_t q={0,16,miss};CHECK(ms_find_rule(&h,&q)==MS_FIND_FAIL);
    q.key_len=15;CHECK(ms_find_rule(&h,&q)==MS_FIND_FAIL);
    CHECK(ms_handler_destroy(&h)==MS_SUCCESS);
  }
  { /* Legacy variable-length binary keys and forced collisions. */
    ms_handler_t h={0};
    CHECK(ms_handler_init(&h,MS_MATCHER_TYPE_HASH,4,2)==MS_SUCCESS);
    CHECK(ms_set_hash_func(&h,collide)==MS_SUCCESS);
    for(uint32_t i=0;i<32;i++){
      ms_rule_t r={i+1,4,keys[i]};CHECK(ms_add_rule(&h,&r,1)==MS_SUCCESS);
    }
    for(uint32_t i=0;i<32;i++){
      ms_rule_t q={0,4,keys[i]};CHECK(ms_find_rule(&h,&q)==MS_SUCCESS && q.alias==i+1);
    }
    CHECK(ms_handler_destroy(&h)==MS_SUCCESS);
  }
  allocation_failures();
  check_mutable_concurrency();
  {ms_handler_t h={0};
    CHECK(ms_hash_build_readonly16(&h,NULL,NULL,1,MS_HASH_AUTO)==MS_INVALID_PARA);
    CHECK(ms_hash_build_readonly16(&h,keys,NULL,0,MS_HASH_AUTO)==MS_INVALID_PARA);
    CHECK(ms_hash_build_readonly16(&h,keys,NULL,N,MS_HASH_CUSTOM)==MS_INVALID_PARA);
    CHECK(h.ms_matcher==NULL);
  }
  puts("hash optimized API regression: PASS");
  return 0;
}

/* Copyright (c) 2026 Huawei Technologies Co., Ltd. */
#include "ms.h"
#include "ms_rule.h"
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { \
  fprintf(stderr,"FAIL line %d: %s\n",__LINE__,#x); abort(); } } while (0)

static uint32_t constant_hash(const uint8_t *key, uint32_t len) {
  (void)key; (void)len; return UINT32_MAX;
}
static uint32_t resize_hash(const uint8_t *key, uint32_t len) {
  /* Deliberately limit the reachable shards. Concurrent tests must still
   * resize populated arrays when the production shard count increases. */
  return len ? key[0] : 0u;
}
static void make_key(uint8_t key[16], uint32_t id) {
  for (uint32_t b = 0; b < 16; b++) key[b] = (uint8_t)(id * 37u + b * 19u);
  key[0] = (uint8_t)id; key[1] = (uint8_t)(id >> 8);
}
static uint32_t key_length(uint32_t id) { return 2u + id % 15u; }
static void expect(ms_handler_t *h, uint32_t id, int found, uint32_t alias) {
  uint8_t key[16]; make_key(key,id);
  ms_rule_t q = {UINT32_C(0x12345678),key_length(id),key};
  CHECK(ms_find_rule(h,&q) == (found ? MS_SUCCESS : MS_FIND_FAIL));
  CHECK(q.alias == (found ? alias : UINT32_C(0x12345678)));
}
static ms_hash_info_t info(ms_handler_t *h) {
  ms_hash_info_t result;
  CHECK(ms_hash_get_info(h,&result) == MS_SUCCESS);
  return result;
}

static void compatibility(void) {
  for (unsigned legacy = 0; legacy < 2; legacy++) {
    ms_handler_t h = {0};
    CHECK(ms_handler_init(&h,MS_MATCHER_TYPE_HASH,legacy ? 16u : 0u,
                           legacy ? 8u : 0u) == MS_SUCCESS);
    CHECK(info(&h).compact == !legacy && !info(&h).read_only);
    CHECK(ms_handler_init(&h,MS_MATCHER_TYPE_HASH,0,0) == MS_BUILT_ALREADY);
    uint8_t zeros[16] = {0};
    for (uint32_t len = 1; len <= 16; len++) {
      ms_rule_t r = {len == 1 ? 0u : UINT32_MAX-len,len,zeros};
      CHECK(ms_add_rule(&h,&r,1) == MS_SUCCESS);
    }
    CHECK(info(&h).rule_count == 16u);
    for (uint32_t len = 1; len <= 16; len++) {
      ms_rule_t q = {99,len,zeros};
      CHECK(ms_find_rule(&h,&q) == MS_SUCCESS);
      CHECK(q.alias == (len == 1 ? 0u : UINT32_MAX-len));
    }
    uint8_t a[16], b[16]; make_key(a,700); make_key(b,701);
    ms_rule_t batch[3] = {{19,16,a},{20,17,b},{21,16,b}};
    CHECK(ms_add_rule(&h,batch,3) == MS_INVALID_PARA);
    ms_rule_t q = {0,16,a};
    CHECK(ms_find_rule(&h,&q) == MS_SUCCESS && q.alias == 19u);
    q.key=b; CHECK(ms_find_rule(&h,&q) == MS_FIND_FAIL);
    CHECK(ms_add_rule(&h,batch,0) == MS_SUCCESS);
    CHECK(ms_add_rule(&h,NULL,0) == MS_INVALID_PARA);
    CHECK(ms_remove_rule(&h,batch,0) == MS_INVALID_PARA);
    /* HASH deletion identifies a key, independently of the supplied alias. */
    batch[0].alias = 999;
    CHECK(ms_remove_rule(&h,batch,1) == MS_SUCCESS);
    CHECK(ms_remove_rule(&h,batch,1) == MS_SUCCESS);
    q.key=a; CHECK(ms_find_rule(&h,&q) == MS_FIND_FAIL);
    CHECK(ms_set_hash_func(&h,constant_hash) == MS_BUILT_ALREADY);
    CHECK(ms_handler_destroy(&h) == MS_SUCCESS);
    CHECK(ms_handler_destroy(&h) == MS_SUCCESS);
    CHECK(ms_handler_init(&h,MS_MATCHER_TYPE_HASH,0,0) == MS_SUCCESS);
    CHECK(ms_handler_destroy(&h) == MS_SUCCESS);
  }
  /* Key storage is owned by the table, not by the caller. */
  ms_handler_t h = {0}; uint8_t key[16], original[16];
  make_key(key,42); memcpy(original,key,16);
  CHECK(ms_handler_init(&h,MS_MATCHER_TYPE_HASH,0,0) == MS_SUCCESS);
  ms_rule_t r = {UINT32_MAX,16,key};
  CHECK(ms_add_rule(&h,&r,1) == MS_SUCCESS); memset(key,0,16);
  r.key=original; r.alias=0;
  CHECK(ms_find_rule(&h,&r) == MS_SUCCESS && r.alias == UINT32_MAX);
  CHECK(ms_handler_destroy(&h) == MS_SUCCESS);
}

static void collisions(void) {
  ms_handler_t h = {0};
  CHECK(ms_handler_init(&h,MS_MATCHER_TYPE_HASH,0,0) == MS_SUCCESS);
  CHECK(ms_set_hash_func(&h,constant_hash) == MS_SUCCESS);
  for (uint32_t i = 0; i < 600; i++) {
    uint8_t key[16]; make_key(key,i);
    ms_rule_t r = {i,key_length(i),key};
    CHECK(ms_add_rule(&h,&r,1) == MS_SUCCESS);
  }
  uint64_t capacity = info(&h).capacity;
  /* Erasing within a partial group must not hide a later candidate in the
   * same group, including after the optimized erase-to-empty path. */
  uint8_t partial[16];make_key(partial,592);
  ms_rule_t hole={0,key_length(592),partial};
  CHECK(ms_remove_rule(&h,&hole,1)==MS_SUCCESS);
  expect(&h,592,0,0);expect(&h,599,1,599);
  hole.alias=592;CHECK(ms_add_rule(&h,&hole,1)==MS_SUCCESS);
  for (uint32_t i = 0; i < 500; i++) {
    uint8_t key[16]; make_key(key,i);
    ms_rule_t r = {999,key_length(i),key};
    CHECK(ms_remove_rule(&h,&r,1) == MS_SUCCESS);
  }
  for (uint32_t i = 0; i < 600; i++) expect(&h,i,i>=500,i);
  /* A duplicate beyond tombstones must update, not create another entry. */
  uint8_t key[16]; make_key(key,599);
  ms_rule_t r = {0,key_length(599),key};
  CHECK(ms_add_rule(&h,&r,1) == MS_SUCCESS);
  CHECK(info(&h).rule_count == 100u && info(&h).capacity == capacity);
  expect(&h,599,1,0);
  make_key(key,900); r=(ms_rule_t){900,key_length(900),key};
  CHECK(ms_add_rule(&h,&r,1) == MS_SUCCESS);
  CHECK(info(&h).capacity == capacity);
  for (uint32_t i=500;i<599;i++) expect(&h,i,1,i);
  expect(&h,900,1,900);
  CHECK(ms_hash_freeze(&h) == MS_SUCCESS);
  CHECK(ms_add_rule(&h,&r,1) == MS_READ_ONLY);
  CHECK(ms_remove_rule(&h,&r,1) == MS_READ_ONLY);
  CHECK(ms_set_hash_func(&h,constant_hash) == MS_READ_ONLY);
  expect(&h,900,1,900);
  CHECK(ms_handler_destroy(&h) == MS_SUCCESS);
}

static void model_and_churn(void) {
  enum { KEYS=4096 };
  uint8_t present[KEYS] = {0}; uint32_t aliases[KEYS] = {0};
  ms_handler_t h = {0}; uint32_t rng=9202026;
  CHECK(ms_handler_init(&h,MS_MATCHER_TYPE_HASH,0,0) == MS_SUCCESS);
  for (uint32_t step=0;step<250000;step++) {
    rng^=rng<<13; rng^=rng>>17; rng^=rng<<5;
    uint32_t id=rng%KEYS, op=(rng>>16)%10;
    uint8_t key[16]; make_key(key,id);
    ms_rule_t r={rng,key_length(id),key};
    if (op<4) {
      CHECK(ms_add_rule(&h,&r,1)==MS_SUCCESS);
      present[id]=1; aliases[id]=rng;
    } else if (op<7) {
      CHECK(ms_remove_rule(&h,&r,1)==MS_SUCCESS); present[id]=0;
    } else expect(&h,id,present[id],aliases[id]);
    if (step%10000==0) {
      uint32_t count=0;
      for(uint32_t i=0;i<KEYS;i++) { expect(&h,i,present[i],aliases[i]); count+=present[i]; }
      CHECK(info(&h).rule_count==count);
    }
  }
  for(uint32_t i=0;i<KEYS;i++) {
    expect(&h,i,present[i],aliases[i]);
    uint8_t key[16]; make_key(key,i);
    ms_rule_t r={0,key_length(i),key}; CHECK(ms_remove_rule(&h,&r,1)==MS_SUCCESS);
  }
  CHECK(info(&h).rule_count==0);
  CHECK(ms_set_hash_func(&h,constant_hash)==MS_SUCCESS);
  CHECK(ms_handler_destroy(&h)==MS_SUCCESS);
  for(unsigned geometry=0;geometry<2;geometry++) {
    CHECK(ms_handler_init(&h,MS_MATCHER_TYPE_HASH,geometry?8u:0u,
                           geometry?0u:8u)==MS_SUCCESS);
    CHECK(info(&h).compact==0u);
    CHECK(ms_handler_destroy(&h)==MS_SUCCESS);
  }

  enum { MANY=20000 };
  uint8_t (*keys)[16]=malloc(MANY*16u);
  ms_rule_t *rules=malloc(MANY*sizeof(*rules));
  CHECK(keys && rules);
  for(uint32_t i=0;i<MANY;i++) { make_key(keys[i],i); rules[i]=(ms_rule_t){i,16,keys[i]}; }
  memset(&h,0,sizeof(h)); CHECK(ms_handler_init(&h,MS_MATCHER_TYPE_HASH,0,0)==MS_SUCCESS);
  uint64_t capacity=0;
  for(unsigned round=0;round<12;round++) {
    CHECK(ms_add_rule(&h,rules,MANY)==MS_SUCCESS);
    CHECK(info(&h).rule_count==MANY);
    if(round==0)capacity=info(&h).capacity;
    CHECK(info(&h).capacity==capacity);
    for(uint32_t i=0;i<MANY;i+=97) {
      ms_rule_t q={99,16,keys[i]}; CHECK(ms_find_rule(&h,&q)==MS_SUCCESS && q.alias==i);
    }
    CHECK(ms_remove_rule(&h,rules,MANY)==MS_SUCCESS);
    CHECK(info(&h).rule_count==0);
  }
  CHECK(ms_handler_destroy(&h)==MS_SUCCESS); free(rules); free(keys);
}

static void guard_pages(void) {
  long page=sysconf(_SC_PAGESIZE); CHECK(page>0);
  uint8_t *memory=mmap(NULL,(size_t)page*2u,PROT_READ|PROT_WRITE,
                       MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  CHECK(memory!=MAP_FAILED && mprotect(memory+page,(size_t)page,PROT_NONE)==0);
  ms_handler_t h={0}; CHECK(ms_handler_init(&h,MS_MATCHER_TYPE_HASH,0,0)==MS_SUCCESS);
  for(uint32_t len=1;len<=16;len++) {
    uint8_t *key=memory+page-len; memset(key,0,len); key[0]=(uint8_t)len;
    ms_rule_t r={len,len,key}; CHECK(ms_add_rule(&h,&r,1)==MS_SUCCESS);
    r.alias=0; CHECK(ms_find_rule(&h,&r)==MS_SUCCESS && r.alias==len);
    CHECK(ms_remove_rule(&h,&r,1)==MS_SUCCESS);
  }
  CHECK(ms_handler_destroy(&h)==MS_SUCCESS);
  CHECK(munmap(memory,(size_t)page*2u)==0);
}

static size_t alloc_calls, live_allocs, fail_from, fail_once_at;
static void *test_alloc(size_t bytes) {
  alloc_calls++;
  if((fail_from && alloc_calls>=fail_from) || alloc_calls==fail_once_at)return NULL;
  void *p=malloc(bytes); if(p)live_allocs++; return p;
}
static void *test_calloc(size_t n,size_t bytes) {
  alloc_calls++;
  if((fail_from && alloc_calls>=fail_from) || alloc_calls==fail_once_at)return NULL;
  void *p=calloc(n,bytes); if(p)live_allocs++; return p;
}
static void test_free(void *p) { CHECK(live_allocs>0); live_allocs--; free(p); }
static void allocation_failures(void) {
  for(size_t point=1;point<=3;point++) {
    ms_handler_t h={0}; alloc_calls=live_allocs=0;fail_from=point;
    CHECK(ms_set_database_allocator(test_alloc,test_calloc,test_free)==MS_SUCCESS);
    CHECK(ms_handler_init(&h,MS_MATCHER_TYPE_HASH,0,0)==MS_MALLOC_FAIL);
    CHECK(h.ms_matcher==NULL && live_allocs==0);
    CHECK(ms_set_database_allocator(NULL,NULL,NULL)==MS_SUCCESS);
  }
  for(unsigned cleanup=0;cleanup<2;cleanup++)for(size_t point=1;point<=2;point++) {
    ms_handler_t h={0}; alloc_calls=live_allocs=fail_from=0;
    CHECK(ms_set_database_allocator(test_alloc,test_calloc,test_free)==MS_SUCCESS);
    CHECK(ms_handler_init(&h,MS_MATCHER_TYPE_HASH,0,0)==MS_SUCCESS);
    CHECK(ms_set_hash_func(&h,constant_hash)==MS_SUCCESS);
    uint32_t count=cleanup?40:12;
    for(uint32_t i=0;i<count;i++) {
      uint8_t key[16]; make_key(key,i);ms_rule_t r={i,key_length(i),key};
      CHECK(ms_add_rule(&h,&r,1)==MS_SUCCESS);
    }
    if(cleanup)for(uint32_t i=0;i<30;i++) {
      uint8_t key[16];make_key(key,i);ms_rule_t r={0,key_length(i),key};
      CHECK(ms_remove_rule(&h,&r,1)==MS_SUCCESS);
    }
    ms_hash_info_t before=info(&h);
    fail_from=alloc_calls+point;
    uint8_t key[16];make_key(key,count-1);
    ms_rule_t update={123,key_length(count-1),key};
    CHECK(ms_add_rule(&h,&update,1)==MS_SUCCESS);
    make_key(key,999);ms_rule_t next={999,key_length(999),key};
    CHECK(ms_add_rule(&h,&next,1)==MS_MALLOC_FAIL);
    ms_hash_info_t after=info(&h);
    CHECK(after.rule_count==before.rule_count && after.capacity==before.capacity &&
          after.table_bytes==before.table_bytes);
    for(uint32_t i=cleanup?30:0;i<count;i++)expect(&h,i,1,i==count-1?123:i);
    expect(&h,999,0,0); fail_from=0;
    CHECK(ms_add_rule(&h,&next,1)==MS_SUCCESS); expect(&h,999,1,999);
    CHECK(ms_handler_destroy(&h)==MS_SUCCESS && live_allocs==0);
    CHECK(ms_set_database_allocator(NULL,NULL,NULL)==MS_SUCCESS);
  }
}

/* Empty-table reservation is advisory. Failure of either allocation in the
 * reservation must still allow ordinary insertion to finish the batch. */
static void reservation_failure_falls_back(void) {
  enum { COUNT=1024 };
  uint8_t keys[COUNT][16];ms_rule_t rules[COUNT];
  for(uint32_t i=0;i<COUNT;i++) {
    make_key(keys[i],i);rules[i]=(ms_rule_t){i,16,keys[i]};
  }
  for(size_t point=1;point<=2;point++) {
    ms_handler_t h={0};alloc_calls=live_allocs=fail_from=fail_once_at=0;
    CHECK(ms_set_database_allocator(test_alloc,test_calloc,test_free)==MS_SUCCESS);
    CHECK(ms_handler_init(&h,MS_MATCHER_TYPE_HASH,0,0)==MS_SUCCESS);
    CHECK(ms_set_hash_func(&h,constant_hash)==MS_SUCCESS);
    fail_once_at=alloc_calls+point;
    CHECK(ms_add_rule(&h,rules,COUNT)==MS_SUCCESS);
    CHECK(alloc_calls>=fail_once_at && info(&h).rule_count==COUNT);
    for(uint32_t i=0;i<COUNT;i++) {
      ms_rule_t q={UINT32_MAX,16,keys[i]};
      CHECK(ms_find_rule(&h,&q)==MS_SUCCESS && q.alias==i);
    }
    fail_once_at=0;
    CHECK(ms_handler_destroy(&h)==MS_SUCCESS && live_allocs==0);
    CHECK(ms_set_database_allocator(NULL,NULL,NULL)==MS_SUCCESS);
  }
}

static void large_batch_keeps_successful_prefix(void) {
  enum { BATCH=1024, COUNT=BATCH+11, INVALID=BATCH };
  uint8_t keys[COUNT][16];ms_rule_t rules[COUNT];ms_handler_t h={0};
  for(uint32_t i=0;i<COUNT;i++) {
    make_key(keys[i],i);rules[i]=(ms_rule_t){i+1u,16,keys[i]};
  }
  /* Exercise the reservation path before the first invalid input. */
  rules[INVALID].key=NULL;
  CHECK(ms_handler_init(&h,MS_MATCHER_TYPE_HASH,0,0)==MS_SUCCESS);
  CHECK(ms_set_hash_func(&h,constant_hash)==MS_SUCCESS);
  CHECK(ms_add_rule(&h,rules,COUNT)==MS_INVALID_PARA);
  CHECK(info(&h).rule_count==INVALID);
  for(uint32_t i=0;i<COUNT;i++) {
    ms_rule_t q={UINT32_MAX,16,keys[i]};
    CHECK(ms_find_rule(&h,&q)==(i<INVALID?MS_SUCCESS:MS_FIND_FAIL));
    CHECK(q.alias==(i<INVALID?i+1u:UINT32_MAX));
  }
  rules[INVALID].key=keys[INVALID];
  CHECK(ms_add_rule(&h,rules+INVALID,COUNT-INVALID)==MS_SUCCESS);
  CHECK(info(&h).rule_count==COUNT);
  CHECK(ms_handler_destroy(&h)==MS_SUCCESS);

  /* An alias update preceding a failed growth remains committed; neither the
   * failed key nor any later key may appear. Repeating the batch can recover. */
  memset(&h,0,sizeof(h));alloc_calls=live_allocs=fail_from=fail_once_at=0;
  CHECK(ms_set_database_allocator(test_alloc,test_calloc,test_free)==MS_SUCCESS);
  CHECK(ms_handler_init(&h,MS_MATCHER_TYPE_HASH,0,0)==MS_SUCCESS);
  CHECK(ms_set_hash_func(&h,constant_hash)==MS_SUCCESS);
  CHECK(ms_add_rule(&h,rules,12)==MS_SUCCESS);
  rules[0].alias=UINT32_MAX;
  /* Keep the initial 12-slot live population; the second batch item needs growth. */
  ms_rule_t batch[BATCH];batch[0]=rules[0];
  for(uint32_t i=1;i<BATCH;i++)batch[i]=rules[i+11u];
  fail_from=alloc_calls+1u;
  CHECK(ms_add_rule(&h,batch,BATCH)==MS_MALLOC_FAIL);
  CHECK(info(&h).rule_count==12u);
  for(uint32_t i=0;i<COUNT;i++) {
    ms_rule_t q={0,16,keys[i]};
    CHECK(ms_find_rule(&h,&q)==(i<12?MS_SUCCESS:MS_FIND_FAIL));
    if(i<12)CHECK(q.alias==(i==0?UINT32_MAX:i+1u));
  }
  fail_from=0;
  CHECK(ms_add_rule(&h,batch,BATCH)==MS_SUCCESS);
  CHECK(info(&h).rule_count==COUNT);
  for(uint32_t i=0;i<COUNT;i++) {
    ms_rule_t q={0,16,keys[i]};
    CHECK(ms_find_rule(&h,&q)==MS_SUCCESS && q.alias==(i==0?UINT32_MAX:i+1u));
  }
  CHECK(ms_handler_destroy(&h)==MS_SUCCESS && live_allocs==0);
  CHECK(ms_set_database_allocator(NULL,NULL,NULL)==MS_SUCCESS);
}

/* A preallocated table at the live limit must reuse erased capacity. This
 * catches rebuilding the entire shard on every fixed-size update pair. */
static void churn_without_allocation(void) {
  ms_handler_t h={0};uint32_t ids[12];
  alloc_calls=live_allocs=fail_from=0;
  CHECK(ms_set_database_allocator(test_alloc,test_calloc,test_free)==MS_SUCCESS);
  CHECK(ms_handler_init(&h,MS_MATCHER_TYPE_HASH,0,0)==MS_SUCCESS);
  CHECK(ms_set_hash_func(&h,constant_hash)==MS_SUCCESS);
  for(uint32_t i=0;i<12;i++) {
    uint8_t key[16];make_key(key,i);ids[i]=i;
    ms_rule_t r={i+1u,key_length(i),key};CHECK(ms_add_rule(&h,&r,1)==MS_SUCCESS);
  }
  CHECK(info(&h).capacity==16u && info(&h).rule_count==12u);
  size_t initial_allocs=alloc_calls;fail_from=alloc_calls+1u;
  for(uint32_t i=0;i<400;i++) {
    uint32_t slot=i%12u,id=1000u+i;uint8_t key[16];make_key(key,ids[slot]);
    ms_rule_t r={0,key_length(ids[slot]),key};
    CHECK(ms_remove_rule(&h,&r,1)==MS_SUCCESS);
    make_key(key,id);r=(ms_rule_t){id+1u,key_length(id),key};
    CHECK(ms_add_rule(&h,&r,1)==MS_SUCCESS);ids[slot]=id;
  }
  CHECK(alloc_calls==initial_allocs);
  for(uint32_t i=0;i<12;i++)expect(&h,ids[i],1,ids[i]+1u);
  CHECK(info(&h).capacity==16u && info(&h).rule_count==12u);
  fail_from=0;CHECK(ms_handler_destroy(&h)==MS_SUCCESS && live_allocs==0);
  CHECK(ms_set_database_allocator(NULL,NULL,NULL)==MS_SUCCESS);
}

typedef struct {
  unsigned kind, begin, end;
  uint32_t value, observed;
  int ret;
} history_op;
typedef struct {
  ms_handler_t *handler;
  pthread_barrier_t *barrier;
  unsigned *clock;
  history_op *ops;
} history_arg;
static void *history_worker(void *opaque) {
  history_arg *a=opaque; uint8_t key[16]={1,0,2};
  (void)pthread_barrier_wait(a->barrier);
  for(unsigned i=0;i<6;i++) {
    history_op *op=a->ops+i;
    ms_rule_t r={op->value,16,key};
    op->begin=__atomic_fetch_add(a->clock,1u,__ATOMIC_SEQ_CST);
    if(op->kind==0)op->ret=ms_add_rule(a->handler,&r,1);
    else if(op->kind==1)op->ret=ms_remove_rule(a->handler,&r,1);
    else {op->ret=ms_find_rule(a->handler,&r);op->observed=r.alias;}
    op->end=__atomic_fetch_add(a->clock,1u,__ATOMIC_SEQ_CST);
    (void)sched_yield();
  }
  return NULL;
}
/* Exhaustively check a short concurrent history against the sequential key
 * contract, respecting every response-before-invocation predecessor. */
static int linearizable(const history_op ops[12],unsigned used,int present,
                          uint32_t value) {
  if(used==4095u)return 1;
  for(unsigned i=0;i<12;i++) {
    if(used&(1u<<i))continue;
    int ready=1;
    for(unsigned j=0;j<12;j++)
      if(!(used&(1u<<j)) && ops[j].end<ops[i].begin)ready=0;
    if(!ready)continue;
    int next_present=present;uint32_t next_value=value;
    if(ops[i].kind==2) {
      if(ops[i].ret!=(present?MS_SUCCESS:MS_FIND_FAIL) ||
          (present && ops[i].observed!=value))continue;
    } else {
      if(ops[i].ret!=MS_SUCCESS)continue;
      next_present=ops[i].kind==0;
      if(next_present)next_value=ops[i].value;
    }
    if(linearizable(ops,used|(1u<<i),next_present,next_value))return 1;
  }
  return 0;
}
static void same_key_histories(void) {
  const unsigned kinds[6]={0,2,1,0,2,1};
  for(unsigned repeat=0;repeat<40;repeat++) {
    ms_handler_t h={0};pthread_barrier_t start;pthread_t threads[2];
    unsigned clock=0;history_op ops[12]={0};history_arg args[2];
    CHECK(ms_handler_init(&h,MS_MATCHER_TYPE_HASH,0,0)==MS_SUCCESS);
    CHECK(pthread_barrier_init(&start,NULL,3)==0);
    for(unsigned i=0;i<12;i++){ops[i].kind=kinds[i%6];ops[i].value=100u+i;}
    for(unsigned i=0;i<2;i++) {
      args[i]=(history_arg){&h,&start,&clock,ops+6*i};
      CHECK(pthread_create(threads+i,NULL,history_worker,args+i)==0);
    }
    (void)pthread_barrier_wait(&start);
    for(unsigned i=0;i<2;i++)CHECK(pthread_join(threads[i],NULL)==0);
    CHECK(linearizable(ops,0,0,0));
    CHECK(info(&h).rule_count==0);
    CHECK(pthread_barrier_destroy(&start)==0);
    CHECK(ms_handler_destroy(&h)==MS_SUCCESS);
  }
}

typedef struct { ms_handler_t *h; pthread_barrier_t *start; unsigned worker; } thread_arg;
static void *concurrent_worker(void *opaque) {
  thread_arg *a=opaque; (void)pthread_barrier_wait(a->start);
  for(uint32_t round=1;round<=5;round++)for(uint32_t i=0;i<32768;i++) {
    uint8_t key[16];make_key(key,i);ms_rule_t r={round<<16|i,key_length(i),key};
    if(a->worker<2) {
      if(i%2!=a->worker)continue;
      if(round%2==0 && i%3==0)CHECK(ms_remove_rule(a->h,&r,1)==MS_SUCCESS);
      else CHECK(ms_add_rule(a->h,&r,1)==MS_SUCCESS);
    } else {
      int ret=ms_find_rule(a->h,&r);
      CHECK(ret==MS_SUCCESS || ret==MS_FIND_FAIL);
      if(ret==MS_SUCCESS)CHECK((r.alias&65535u)==i && (r.alias>>16)>=1u && (r.alias>>16)<=5u);
    }
  }
  return NULL;
}
static void concurrency_and_database(void) {
  ms_handler_t h={0};pthread_t threads[6];pthread_barrier_t start;thread_arg args[6];
  CHECK(ms_handler_init(&h,MS_MATCHER_TYPE_HASH,0,0)==MS_SUCCESS);
  CHECK(ms_set_hash_func(&h,resize_hash)==MS_SUCCESS);
  CHECK(pthread_barrier_init(&start,NULL,7)==0);
  for(unsigned i=0;i<6;i++) {args[i]=(thread_arg){&h,&start,i};CHECK(pthread_create(&threads[i],NULL,concurrent_worker,&args[i])==0);}
  (void)pthread_barrier_wait(&start);
  for(unsigned i=0;i<6;i++)CHECK(pthread_join(threads[i],NULL)==0);
  CHECK(pthread_barrier_destroy(&start)==0);
  CHECK(info(&h).rule_count==32768u);
  for(uint32_t i=0;i<32768;i++)expect(&h,i,1,(5u<<16)|i);
  CHECK(ms_handler_destroy(&h)==MS_SUCCESS);
  ms_database_t *db=NULL;
  const char *patterns[]={"abc","abcd","xyz"};
  uint32_t ids[]={11,22,0};
  CHECK(ms_compile_database_multi(&db,MS_MATCHER_TYPE_HASH,0,0,patterns,NULL,ids,3)==MS_SUCCESS);
  ms_rule_t q={99,3,(uint8_t *)"xyz"};
  CHECK(ms_find_database_rule(db,&q)==MS_SUCCESS && q.alias==0);
  CHECK(ms_remove_database_rule(db,&q,1)==MS_NOT_SUPPORTED);
  CHECK(ms_free_database(db)==MS_SUCCESS);
}

int main(void) {
  compatibility(); collisions(); model_and_churn(); guard_pages();
  allocation_failures(); reservation_failure_falls_back(); large_batch_keeps_successful_prefix();
  churn_without_allocation(); same_key_histories(); concurrency_and_database();
  puts("mutable HASH legacy API regression: PASS");
  return 0;
}

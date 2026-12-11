/* Copyright (c) 2026 Huawei Technologies Co., Ltd. */
#define _GNU_SOURCE
#include "baseline_engine.h"
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <rte_hash.h>
#include <rte_hash_crc.h>
#include <rte_lcore.h>
#include <rte_malloc.h>
#include <rte_rcu_qsbr.h>

#define CHECK(x) do { if(!(x)) { fprintf(stderr,"CHECK failed line %d: %s\n",__LINE__,#x);abort(); } } while(0)
#define VALUE UINT64_C(0xabcdfedc12345678)
typedef struct {
  struct rte_hash *hash;
  struct rte_rcu_qsbr *qsbr;
  atomic_uint stage;
  atomic_uint_fast64_t freed;
  uint64_t key[2];
} guard;

static void free_payload(void *context,void *data) {
  guard *g=context;
  CHECK(atomic_load_explicit(&g->stage,memory_order_acquire)>=3);
  CHECK(*(uint64_t *)data==VALUE);
  free(data);
  atomic_fetch_add_explicit(&g->freed,1,memory_order_relaxed);
}
static void wait_stage(guard *g,unsigned stage) {
  while(atomic_load_explicit(&g->stage,memory_order_acquire)<stage)sched_yield();
}
static void *held_reader(void *context) {
  guard *g=context;void *data=NULL;
  CHECK(rte_thread_register()==0);
  CHECK(rte_rcu_qsbr_thread_register(g->qsbr,0)==0);
  rte_rcu_qsbr_thread_online(g->qsbr,0);
  CHECK(rte_hash_lookup_data(g->hash,g->key,&data)>=0);
  CHECK(*(uint64_t *)data==VALUE);
  atomic_store_explicit(&g->stage,1,memory_order_release);
  wait_stage(g,2);
  /* This reference must remain usable until the reader goes offline. */
  CHECK(*(uint64_t *)data==VALUE);
  CHECK(atomic_load_explicit(&g->freed,memory_order_relaxed)==0);
  rte_rcu_qsbr_thread_offline(g->qsbr,0);
  atomic_store_explicit(&g->stage,3,memory_order_release);
  CHECK(rte_rcu_qsbr_thread_unregister(g->qsbr,0)==0);
  rte_thread_unregister();
  return NULL;
}
static uint64_t *payload(void) {
  uint64_t *p=malloc(sizeof(*p));CHECK(p!=NULL);*p=VALUE;return p;
}
int main(void) {
  demo_baseline_config_t runtime;demo_baseline_config_init(&runtime);
  runtime.engine="dpdk_hash";runtime.dpdk_mem_mb=64;
  CHECK(demo_baseline_runtime_init(&runtime)==0);
  guard g={0};g.key[0]=1;g.key[1]=7;
  size_t bytes=rte_rcu_qsbr_get_memsize(1);
  g.qsbr=rte_zmalloc(NULL,bytes,RTE_CACHE_LINE_SIZE);CHECK(g.qsbr!=NULL);
  CHECK(rte_rcu_qsbr_init(g.qsbr,1)==0);
  struct rte_hash_parameters hp={.name="lf_guard",.entries=256,.key_len=16,
    .hash_func=rte_hash_crc,.socket_id=-1,
    .extra_flag=RTE_HASH_EXTRA_FLAGS_RW_CONCURRENCY_LF|RTE_HASH_EXTRA_FLAGS_MULTI_WRITER_ADD};
  g.hash=rte_hash_create(&hp);CHECK(g.hash!=NULL);
  struct rte_hash_rcu_config cfg={0};cfg.v=g.qsbr;cfg.mode=RTE_HASH_QSBR_MODE_DQ;
  cfg.dq_size=128;cfg.trigger_reclaim_limit=64;cfg.max_reclaim_size=64;
  cfg.free_key_data_func=free_payload;cfg.key_data_ptr=&g;
  CHECK(rte_hash_rcu_qsbr_add(g.hash,&cfg)==0);
  CHECK(rte_hash_add_key_data(g.hash,g.key,payload())==0);
  pthread_t reader;CHECK(pthread_create(&reader,NULL,held_reader,&g)==0);
  wait_stage(&g,1);
  CHECK(rte_hash_del_key(g.hash,g.key)>=0);
  unsigned freed=0,pending=0,available=0;
  CHECK(rte_hash_rcu_qsbr_dq_reclaim(g.hash,&freed,&pending,&available)==0);
  CHECK(freed==0 && pending==1 && atomic_load(&g.freed)==0);
  atomic_store_explicit(&g.stage,2,memory_order_release);
  CHECK(pthread_join(reader,NULL)==0);
  CHECK(rte_hash_rcu_qsbr_dq_reclaim(g.hash,&freed,&pending,&available)==0);
  CHECK(freed==1 && pending==0 && atomic_load(&g.freed)==1);

  /* Automatic in-operation reclamation must recycle more positions than the
   * complete key store, including every possible lcore cache reservation. */
  uint32_t max_id=(uint32_t)rte_hash_max_key_id(g.hash);
  uint64_t iterations=(uint64_t)max_id*3u;
  for(uint64_t i=0;i<iterations;i++) {
    uint64_t key[2]={i+2u,(i+2u)^VALUE};
    CHECK(rte_hash_add_key_data(g.hash,key,payload())==0);
    CHECK(rte_hash_del_key(g.hash,key)>=0);
  }
  CHECK(atomic_load(&g.freed)>2u*max_id);
  do {
    CHECK(rte_hash_rcu_qsbr_dq_reclaim(g.hash,&freed,&pending,&available)==0);
    CHECK(!pending || freed);
  } while(pending);
  CHECK(atomic_load(&g.freed)==iterations+1u);
  CHECK(rte_hash_count(g.hash)==0);
  printf("DPDK LF QSBR guard: PASS; held reader protected; max_key_id=%u recycled=%llu pending=0\n",
    max_id,(unsigned long long)atomic_load(&g.freed));
  rte_hash_free(g.hash);rte_free(g.qsbr);
  return 0;
}

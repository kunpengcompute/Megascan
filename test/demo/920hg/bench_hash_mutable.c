/* Copyright (c) 2026 Huawei Technologies Co., Ltd. */
#define _GNU_SOURCE
#include "ms.h"
#include "ms_rule.h"
#include "baseline_engine.h"
#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#if defined(__aarch64__)
#include <arm_acle.h>
#include <sys/auxv.h>
#include <asm/hwcap.h>
#elif defined(__x86_64__)
#include <nmmintrin.h>
#endif
#ifdef MS_DEMO_HAVE_DPDK
#include <rte_hash.h>
#include <rte_hash_crc.h>
#include <rte_jhash.h>
#include <rte_lcore.h>
#include <rte_malloc.h>
#include <rte_rcu_qsbr.h>
#include <rte_version.h>
#endif

/* The same executable can load a pre-optimization libms. Only the old handler
 * API is required by the mutable workload; diagnostics/readonly are optional. */
#pragma weak ms_hash_get_info
#pragma weak ms_hash_build_readonly16

typedef struct { uint64_t word[2]; uint32_t alias, padding; } query;
typedef struct {
  const char *engine, *function, *concurrency, *revision, *csv, *update_pattern;
  uint32_t rules, pool, hit_bps, update_pct, trials, warmups, sample;
  uint32_t qsbr_dq_size, qsbr_trigger, qsbr_reclaim_max;
  uint64_t seed;
  double seconds;
  int control, workers, cpus[CPU_SETSIZE];
} options;
typedef struct {
  options o;
  ms_handler_t handler;
#ifdef MS_DEMO_HAVE_DPDK
  struct rte_hash *dpdk;
  struct rte_rcu_qsbr *qsbr;
  size_t qsbr_bytes;
  uint64_t controller_reclaimed;
  atomic_uint_fast64_t rcu_callback_errors;
#endif
  pthread_barrier_t start, done;
  atomic_int stop;
  int phase; /* 0: corpus validation, 1: timed workload, 2: stop, 3: restore. */
  uint32_t dpdk_entries;
  uint32_t dpdk_max_key_id;
} shared;
typedef struct __attribute__((aligned(64))) {
  shared *s;
  query *queries, *writes;
  uint32_t id, cursor, write_cursor, write_count;
  uint64_t reads, hits, inserts, deletes, checksum, errors;
  uint64_t next_key;
  uint64_t rcu_retired_total, rcu_reclaimed_total, rcu_reclaimed_round;
  uint64_t rcu_read_sections;
  uint64_t *latencies[3]; /* read, insert, delete; instrumentation is optional. */
  uint32_t latency_count[3], latency_capacity;
  int ready;
} worker;

#ifdef MS_DEMO_HAVE_DPDK
/* The SDK invokes reclaim callbacks synchronously on an updating thread or
 * the explicit, externally quiescent drain caller. Per-worker counters avoid
 * introducing a global atomic write into every reclaimed key. */
static _Thread_local worker *rcu_worker;
static void reclaimed_key(void *context, void *data) {
  shared *s=context;
  uintptr_t alias=(uintptr_t)data;
  if(alias==0 || alias>s->o.rules)
    atomic_fetch_add_explicit(&s->rcu_callback_errors,1,memory_order_relaxed);
  if(rcu_worker) {
    rcu_worker->rcu_reclaimed_total++;
    rcu_worker->rcu_reclaimed_round++;
  } else s->controller_reclaimed++;
}
#endif

static inline void read_begin(worker *w) {
#ifdef MS_DEMO_HAVE_DPDK
  if(w->s->qsbr) {
    rte_rcu_qsbr_thread_online(w->s->qsbr,w->id);
    w->rcu_read_sections++;
  }
#else
  (void)w;
#endif
}
static inline void read_end(worker *w) {
#ifdef MS_DEMO_HAVE_DPDK
  if(w->s->qsbr)rte_rcu_qsbr_thread_offline(w->s->qsbr,w->id);
#else
  (void)w;
#endif
}

static uint64_t now_ns(void) {
  struct timespec t; (void)clock_gettime(CLOCK_MONOTONIC,&t);
  return (uint64_t)t.tv_sec * UINT64_C(1000000000) + (uint64_t)t.tv_nsec;
}
static uint64_t mix64(uint64_t x) {
  x=(x^(x>>30))*UINT64_C(0xbf58476d1ce4e5b9);
  x=(x^(x>>27))*UINT64_C(0x94d049bb133111eb);
  return x^(x>>31);
}
static void key_for(uint64_t key[2],uint64_t id,uint64_t seed) {
  key[0]=id; key[1]=mix64(id^seed);
}
static uint32_t djb2(const uint8_t *key,uint32_t length) {
  uint32_t h=5381; for(uint32_t i=0;i<length;i++)h=h*33u+key[i];return h;
}
#if defined(__aarch64__)
__attribute__((target("+crc")))
static uint32_t crc_hash(const uint8_t *key,uint32_t length) {
  uint32_t h=0;
  while(length>=8){uint64_t v;memcpy(&v,key,8);h=__crc32cd(h,v);key+=8;length-=8;}
  while(length--)h=__crc32cb(h,*key++);
  return h;
}
static int has_crc(void){return (getauxval(AT_HWCAP)&HWCAP_CRC32)!=0;}
#elif defined(__x86_64__)
__attribute__((target("sse4.2")))
static uint32_t crc_hash(const uint8_t *key,uint32_t length) {
  uint32_t h=0;
  while(length>=8){uint64_t v;memcpy(&v,key,8);h=(uint32_t)_mm_crc32_u64(h,v);key+=8;length-=8;}
  while(length--)h=_mm_crc32_u8(h,*key++);
  return h;
}
static int has_crc(void){return __builtin_cpu_supports("sse4.2")!=0;}
#else
static uint32_t crc_hash(const uint8_t *key,uint32_t length){return djb2(key,length);}
static int has_crc(void){return 0;}
#endif
static int pin(int cpu) {
  cpu_set_t set;CPU_ZERO(&set);CPU_SET(cpu,&set);
  return pthread_setaffinity_np(pthread_self(),sizeof(set),&set);
}
static uint64_t rss_kb(void) {
  FILE *f=fopen("/proc/self/statm","r");unsigned long pages=0,ignored=0;
  if(f){if(fscanf(f,"%lu %lu",&ignored,&pages)!=2)pages=0;fclose(f);}
  return (uint64_t)pages*(uint64_t)sysconf(_SC_PAGESIZE)/1024u;
}
static int find(shared *s,const query *q,uint32_t *alias) {
#ifdef MS_DEMO_HAVE_DPDK
  if(s->dpdk){void *value=NULL;int r=rte_hash_lookup_data(s->dpdk,q->word,&value);
    if(r>=0){*alias=(uint32_t)(uintptr_t)value;return MS_SUCCESS;}
    return r==-ENOENT?MS_FIND_FAIL:MS_INVALID_PARA;}
#endif
  ms_rule_t rule={0,16,(uint8_t *)(void *)q->word};
  int r=ms_find_rule(&s->handler,&rule);*alias=rule.alias;return r;
}
static int insert(shared *s,const query *q) {
#ifdef MS_DEMO_HAVE_DPDK
  if(s->dpdk){int r=rte_hash_add_key_data(s->dpdk,q->word,(void *)(uintptr_t)q->alias);
    if(r<0){static atomic_uint messages; if(atomic_fetch_add(&messages,1)<8)
      fprintf(stderr,"DPDK insert failed ret=%d key=%" PRIu64 " lcore=%u\n",r,q->word[0],rte_lcore_id());}
    return r<0?MS_INVALID_PARA:MS_SUCCESS;}
#endif
  ms_rule_t rule={q->alias,16,(uint8_t *)(void *)q->word};
  return ms_add_rule(&s->handler,&rule,1);
}
static int erase(shared *s,const query *q) {
#ifdef MS_DEMO_HAVE_DPDK
  if(s->dpdk){int r=rte_hash_del_key(s->dpdk,q->word);
    if(r<0){static atomic_uint messages; if(atomic_fetch_add(&messages,1)<8)
      fprintf(stderr,"DPDK delete failed ret=%d key=%" PRIu64 " lcore=%u\n",r,q->word[0],rte_lcore_id());}
    if(r>=0 && s->qsbr && rcu_worker)rcu_worker->rcu_retired_total++;
    return r<0?MS_INVALID_PARA:MS_SUCCESS;}
#endif
  ms_rule_t rule={q->alias,16,(uint8_t *)(void *)q->word};
  return ms_remove_rule(&s->handler,&rule,1);
}
static void read_one(worker *w,const query *q,int validate) {
  uint32_t alias=0;uint64_t begin=0;
  int sampled=w->s->o.sample && w->reads%w->s->o.sample==0;
  if(sampled)begin=now_ns();
  int r=find(w->s,q,&alias);
  if(sampled && w->latency_count[0]<w->latency_capacity)
    w->latencies[0][w->latency_count[0]++]=now_ns()-begin;
  w->reads++;
  if(r==MS_SUCCESS){w->hits++;w->checksum+=alias;
    /* Updates only replace original keys with fresh keys. Any original key
     * that is still found must retain its alias, including during timing. */
    if(alias!=q->alias)w->errors++;}
  else if(r!=MS_FIND_FAIL)w->errors++;
  if(validate && ((r==MS_SUCCESS)!=(q->alias!=0)))w->errors++;
}
static void *thread_main(void *opaque) {
  worker *w=opaque;shared *s=w->s;
  if(pin(s->o.cpus[w->id])!=0)w->ready=-1;
#ifdef MS_DEMO_HAVE_DPDK
  int eal_registered=0,qsbr_registered=0;
  if(s->dpdk) {
    if(rte_thread_register()!=0)w->ready=-1;
    else eal_registered=1;
  }
  if(s->qsbr && w->ready>=0) {
    if(rte_rcu_qsbr_thread_register(s->qsbr,w->id)!=0)w->ready=-1;
    else qsbr_registered=1;
  }
  rcu_worker=w;
#endif
  if(w->ready==0)w->ready=1;
  for(;;) {
    (void)pthread_barrier_wait(&s->start);
    if(s->phase==2)break;
    w->reads=w->hits=w->inserts=w->deletes=w->checksum=w->errors=0;
    w->rcu_reclaimed_round=w->rcu_read_sections=0;
    memset(w->latency_count,0,sizeof(w->latency_count));
    if(w->ready<0){w->errors++;(void)pthread_barrier_wait(&s->done);continue;}
    if(s->phase==0) {
      read_begin(w);
      for(uint32_t i=0;i<s->o.pool;i++)read_one(w,w->queries+i,1);
      read_end(w);
    } else if(s->phase==3) {
      /* Verify every current writer key, then restore the original corpus
       * outside the measured interval. Writers own disjoint key sets. */
      for(uint32_t i=0;i<w->write_count;i++) {
        query *q=w->writes+i;uint32_t alias=0;
        read_begin(w);
        if(find(s,q,&alias)!=MS_SUCCESS || alias!=q->alias)w->errors++;
        read_end(w);
        if(q->word[0]!=(uint64_t)q->alias-1u) {
          if(erase(s,q)!=MS_SUCCESS)w->errors++;
          key_for(q->word,(uint64_t)q->alias-1u,s->o.seed);
          if(insert(s,q)!=MS_SUCCESS)w->errors++;
        }
      }
    } else {
      uint32_t block=s->o.update_pct?(200u/s->o.update_pct-2u):256u;
      while(!atomic_load_explicit(&s->stop,memory_order_relaxed)) {
        read_begin(w);
        for(uint32_t i=0;i<block;i++) {
          read_one(w,w->queries+w->cursor,0);
          if(++w->cursor==s->o.pool)w->cursor=0;
        }
        /* Alias values are copied before leaving the read-side section. No
         * key-store reference escapes. Go offline before acquiring a writer
         * lock, so a queued writer cannot hold up every reader grace period. */
        read_end(w);
        if(s->o.update_pct) {
          query *q=w->writes+w->write_cursor;
          /* Complete each pair before stopping, preserving the rule count.
           * Churn moves this key to a fresh position and exercises tombstones
           * and same-capacity rehashes, rather than reusing the same vacancy. */
          int sampled=s->o.sample && w->deletes%s->o.sample==0;
          uint64_t begin=sampled?now_ns():0;
          if(erase(s,q)!=MS_SUCCESS)w->errors++;
          if(sampled && w->latency_count[2]<w->latency_capacity)
            w->latencies[2][w->latency_count[2]++]=now_ns()-begin;
          w->deletes++;
          if(!strcmp(s->o.update_pattern,"churn")) {
            uint64_t index=(uint64_t)s->o.rules+w->next_key*(uint64_t)s->o.workers+w->id;
            if(index>=UINT64_C(0x8000000000000000))w->errors++;
            key_for(q->word,index,s->o.seed);w->next_key++;
          }
          begin=sampled?now_ns():0;
          if(insert(s,q)!=MS_SUCCESS)w->errors++;
          if(sampled && w->latency_count[1]<w->latency_capacity)
            w->latencies[1][w->latency_count[1]++]=now_ns()-begin;
          w->inserts++;
          if(++w->write_cursor==w->write_count)w->write_cursor=0;
        }
      }
    }
    (void)pthread_barrier_wait(&s->done);
  }
#ifdef MS_DEMO_HAVE_DPDK
  if(qsbr_registered)rte_rcu_qsbr_thread_unregister(s->qsbr,w->id);
  rcu_worker=NULL;
  if(eal_registered)rte_thread_unregister();
#endif
  return NULL;
}

static int parse_u32(const char *value,uint32_t *out) {
  char *end=NULL;errno=0;unsigned long long v=strtoull(value,&end,10);
  if(errno || value[0]=='-' || end==value || *end || v>UINT32_MAX)return -1;
  *out=(uint32_t)v;return 0;
}
static int parse(options *o,int argc,char **argv) {
  *o=(options){.engine="megascan",.function="default",.concurrency="rwlock",
    .revision="unspecified",.update_pattern="churn",.rules=5000000,.pool=1000000,.hit_bps=5000,
    .trials=10,.warmups=2,.seed=9202026,.seconds=1.0,.control=-1,
    .qsbr_dq_size=262144,.qsbr_trigger=1024,.qsbr_reclaim_max=4096};
  char *cpu_text=NULL;
  for(int i=1;i<argc;i+=2) {
    if(i+1>=argc)return -1;
    const char *key=argv[i],*v=argv[i+1];
    if(strcmp(key,"--engine")==0)o->engine=v;
    else if(strcmp(key,"--function")==0)o->function=v;
    else if(strcmp(key,"--concurrency")==0)o->concurrency=v;
    else if(strcmp(key,"--update-pattern")==0)o->update_pattern=v;
    else if(strcmp(key,"--revision")==0)o->revision=v;
    else if(strcmp(key,"--csv")==0)o->csv=v;
    else if(strcmp(key,"--cpus")==0){free(cpu_text);cpu_text=strdup(v);if(!cpu_text)return -1;}
    else if(strcmp(key,"--control-cpu")==0){uint32_t c;if(parse_u32(v,&c)||c>=CPU_SETSIZE)return -1;o->control=(int)c;}
    else if(strcmp(key,"--seconds")==0){char *end;errno=0;o->seconds=strtod(v,&end);if(errno||end==v||*end||!(o->seconds>0&&o->seconds<=3600))return -1;}
    else {
      uint32_t number;if(parse_u32(v,&number))return -1;
      if(strcmp(key,"--rules")==0)o->rules=number;
      else if(strcmp(key,"--queries")==0)o->pool=number;
      else if(strcmp(key,"--hit-bps")==0)o->hit_bps=number;
      else if(strcmp(key,"--update-pct")==0)o->update_pct=number;
      else if(strcmp(key,"--trials")==0)o->trials=number;
      else if(strcmp(key,"--warmups")==0)o->warmups=number;
      else if(strcmp(key,"--sample")==0)o->sample=number;
      else if(strcmp(key,"--seed")==0)o->seed=number;
      else if(strcmp(key,"--qsbr-dq-size")==0)o->qsbr_dq_size=number;
      else if(strcmp(key,"--qsbr-trigger")==0)o->qsbr_trigger=number;
      else if(strcmp(key,"--qsbr-reclaim-max")==0)o->qsbr_reclaim_max=number;
      else return -1;
    }
  }
  if(cpu_text) {
    char *save=NULL;
    for(char *p=strtok_r(cpu_text,",",&save);p;p=strtok_r(NULL,",",&save)) {
      uint32_t cpu;if(parse_u32(p,&cpu)||cpu>=CPU_SETSIZE)return -1;
      for(int j=0;j<o->workers;j++)if(o->cpus[j]==(int)cpu)return -1;
      o->cpus[o->workers++]=(int)cpu;
    }
    free(cpu_text);
  }
  if(!o->workers){o->workers=1;o->cpus[0]=sched_getcpu();if(o->cpus[0]<0)return -1;}
  if(o->control>=0)for(int i=0;i<o->workers;i++)if(o->control==o->cpus[i])return -1;
  if(!o->csv || o->rules<8 || !o->pool || !o->trials || o->hit_bps>10000 ||
      (o->update_pct!=0 && o->update_pct!=2 && o->update_pct!=20) ||
      o->rules<(uint32_t)o->workers ||
      (strcmp(o->engine,"megascan") && strcmp(o->engine,"megascan_readonly") && strcmp(o->engine,"dpdk_hash")) ||
      (strcmp(o->function,"default") && strcmp(o->function,"djb2") && strcmp(o->function,"crc")) ||
      (strcmp(o->concurrency,"rwlock") && strcmp(o->concurrency,"readonly") && strcmp(o->concurrency,"lf")) ||
      (!strcmp(o->concurrency,"lf") && strcmp(o->engine,"dpdk_hash")) ||
      o->qsbr_dq_size<16 || o->qsbr_dq_size>(1u<<24) ||
      (o->qsbr_dq_size&(o->qsbr_dq_size-1u)) || !o->qsbr_trigger ||
      o->qsbr_trigger>=o->qsbr_dq_size || !o->qsbr_reclaim_max || o->qsbr_reclaim_max>o->qsbr_dq_size ||
      (strcmp(o->update_pattern,"churn") && strcmp(o->update_pattern,"reinsert")) ||
      (o->update_pct && (!strcmp(o->engine,"megascan_readonly") ||
                        (!strcmp(o->engine,"dpdk_hash") && !strcmp(o->concurrency,"readonly")))))return -1;
  for(const char *p=o->revision;*p;p++)if(*p==','||*p=='\n'||*p=='\r'||*p=='"')return -1;
  return 0;
}

#ifdef MS_DEMO_HAVE_DPDK
static uint32_t dpdk_djb2(const void *key,uint32_t length,uint32_t seed) {
  (void)seed;return djb2(key,length);
}
#endif
static int build(shared *s,uint64_t (*keys)[2],uint32_t *flags) {
  options *o=&s->o;
  *flags=0;
#ifdef MS_DEMO_HAVE_DPDK
  if(!strcmp(o->engine,"dpdk_hash")) {
    demo_baseline_config_t config;demo_baseline_config_init(&config);
    config.engine="dpdk_hash";config.dpdk_mem_mb=8192;
    if(demo_baseline_runtime_init(&config)!=MS_SUCCESS)return -1;
    struct rte_hash_parameters p={0};p.name="mutable_comparison";
    /* Reserve insertion/cache headroom instead of exercising a 100%-full
     * cuckoo table in the mixed workload. Record the actual reservation. */
    uint64_t requested=((uint64_t)o->rules*4u+2u)/3u;
    uint64_t cached=(uint64_t)o->rules+((uint64_t)o->workers+1u)*64u;
    if(requested<cached)requested=cached;
    if(requested>RTE_HASH_ENTRIES_MAX)return -1;
    p.entries=(uint32_t)requested;s->dpdk_entries=p.entries;
    p.key_len=16;p.socket_id=-1;
    if(!strcmp(o->function,"crc")){if(!has_crc())return -1;p.hash_func=rte_hash_crc;}
    else if(!strcmp(o->function,"djb2"))p.hash_func=dpdk_djb2;
    if(!strcmp(o->concurrency,"rwlock")) {
      p.extra_flag=RTE_HASH_EXTRA_FLAGS_RW_CONCURRENCY;
      if(o->workers>1)p.extra_flag|=RTE_HASH_EXTRA_FLAGS_MULTI_WRITER_ADD;
    }
    if(!strcmp(o->concurrency,"lf")) {
      p.extra_flag=RTE_HASH_EXTRA_FLAGS_RW_CONCURRENCY_LF;
      if(o->workers>1)p.extra_flag|=RTE_HASH_EXTRA_FLAGS_MULTI_WRITER_ADD;
    }
    *flags=p.extra_flag;s->dpdk=rte_hash_create(&p);if(!s->dpdk)return -1;
    s->dpdk_max_key_id=(uint32_t)rte_hash_max_key_id(s->dpdk);
    if(!strcmp(o->concurrency,"lf")) {
      s->qsbr_bytes=rte_rcu_qsbr_get_memsize((uint32_t)o->workers);
      s->qsbr=rte_zmalloc(NULL,s->qsbr_bytes,RTE_CACHE_LINE_SIZE);
      if(!s->qsbr || rte_rcu_qsbr_init(s->qsbr,(uint32_t)o->workers)!=0)return -1;
      struct rte_hash_rcu_config cfg={0};
      cfg.v=s->qsbr;cfg.mode=RTE_HASH_QSBR_MODE_DQ;
      cfg.dq_size=o->qsbr_dq_size;cfg.trigger_reclaim_limit=o->qsbr_trigger;
      cfg.max_reclaim_size=o->qsbr_reclaim_max;
      cfg.free_key_data_func=reclaimed_key;cfg.key_data_ptr=s;
      if(rte_hash_rcu_qsbr_add(s->dpdk,&cfg)!=0)return -1;
    }
    for(uint32_t i=0;i<o->rules;i++)
      if(rte_hash_add_key_data(s->dpdk,keys[i],(void *)(uintptr_t)(i+1u))<0)return -1;
    return 0;
  }
#else
  if(!strcmp(o->engine,"dpdk_hash"))return -1;
#endif
  if(!strcmp(o->engine,"megascan_readonly")) {
    if(!ms_hash_build_readonly16)return -1;
    ms_hash_function_t fn=!strcmp(o->function,"djb2")?MS_HASH_DJB2:
      (!strcmp(o->function,"crc")?MS_HASH_CRC32C:MS_HASH_AUTO);
    return ms_hash_build_readonly16(&s->handler,keys,NULL,o->rules,fn);
  }
  int ret=ms_handler_init(&s->handler,MS_MATCHER_TYPE_HASH,0,0);
  if(ret!=MS_SUCCESS)return ret;
  if(strcmp(o->function,"default")) {
    if(!strcmp(o->function,"crc") && !has_crc())return -1;
    ret=ms_set_hash_func(&s->handler,!strcmp(o->function,"crc")?crc_hash:djb2);
    if(ret!=MS_SUCCESS)return ret;
  }
  ms_rule_t batch[4096];
  for(uint32_t offset=0;offset<o->rules;) {
    uint32_t n=o->rules-offset;if(n>4096)n=4096;
    for(uint32_t i=0;i<n;i++)batch[i]=(ms_rule_t){offset+i+1u,16,(uint8_t *)keys[offset+i]};
    ret=ms_add_rule(&s->handler,batch,n);if(ret!=MS_SUCCESS)return ret;
    offset+=n;
  }
  return 0;
}

static uint64_t gcd(uint64_t a,uint64_t b){while(b){uint64_t t=a%b;a=b;b=t;}return a;}
static int prepare(worker *w,shared *s,uint32_t id) {
  w->s=s;w->id=id;
  if((uint64_t)s->o.pool*sizeof(query)>SIZE_MAX)return -1;
  w->queries=malloc((size_t)s->o.pool*sizeof(query));
  w->write_count=s->o.rules/(uint32_t)s->o.workers;
  if(w->write_count>4096)w->write_count=4096;
  w->writes=calloc(w->write_count,sizeof(query));
  if(s->o.sample){
    w->latency_capacity=65536;
    for(unsigned kind=0;kind<3;kind++) {
      w->latencies[kind]=malloc(w->latency_capacity*sizeof(uint64_t));
      if(!w->latencies[kind])return -1;
    }
  }
  if(!w->queries||!w->writes)return -1;
  uint64_t order=999983;while(gcd(order,s->o.pool)!=1)order+=2;
  uint64_t seed=mix64(s->o.seed+id*UINT64_C(0x9e3779b97f4a7c15));
  uint64_t hits=(uint64_t)s->o.pool*s->o.hit_bps/10000;
  for(uint32_t i=0;i<s->o.pool;i++) {
    uint64_t rank=((uint64_t)i*order+seed%s->o.pool)%s->o.pool;
    uint64_t key=mix64(seed+rank);
    int hit=rank<hits;
    /* Misses are in a separate namespace from both original and churn keys. */
    uint64_t index=hit?key%s->o.rules:(key|UINT64_C(0x8000000000000000));
    key_for(w->queries[i].word,index,s->o.seed);
    w->queries[i].alias=hit?(uint32_t)index+1u:0u;
    w->queries[i].padding=0;
  }
  uint64_t permutation=999983;while(gcd(permutation,s->o.rules)!=1)permutation+=2;
  for(uint32_t i=0;i<w->write_count;i++) {
    uint64_t index=((uint64_t)i*s->o.workers+id)*permutation%s->o.rules;
    key_for(w->writes[i].word,index,s->o.seed);w->writes[i].alias=(uint32_t)index+1u;
  }
  return 0;
}

static int compare_u64(const void *a,const void *b) {
  uint64_t x=*(const uint64_t *)a,y=*(const uint64_t *)b;return (x>y)-(x<y);
}
static int percentiles(worker *w,int workers,unsigned kind,uint32_t *count,
                          uint64_t *p50,uint64_t *p95,uint64_t *p99) {
  *count=0;*p50=*p95=*p99=0;
  for(int i=0;i<workers;i++)*count+=w[i].latency_count[kind];
  if(!*count)return 0;
  uint64_t *values=malloc((size_t)*count*sizeof(uint64_t));if(!values)return -1;
  uint32_t offset=0;
  for(int i=0;i<workers;i++) {
    memcpy(values+offset,w[i].latencies[kind],w[i].latency_count[kind]*sizeof(uint64_t));
    offset+=w[i].latency_count[kind];
  }
  qsort(values,*count,sizeof(uint64_t),compare_u64);
  *p50=values[(*count-1u)/2];*p95=values[(uint64_t)(*count-1u)*95/100];
  *p99=values[(uint64_t)(*count-1u)*99/100];free(values);return 0;
}
static int run_round(shared *s,worker *workers,int phase,uint64_t *elapsed) {
  s->phase=phase;atomic_store_explicit(&s->stop,0,memory_order_relaxed);
  uint64_t begin=now_ns();(void)pthread_barrier_wait(&s->start);
  if(phase==1) {
    struct timespec duration={(time_t)s->o.seconds,(long)((s->o.seconds-(time_t)s->o.seconds)*1e9)};
    while(nanosleep(&duration,&duration)!=0 && errno==EINTR){}
    atomic_store_explicit(&s->stop,1,memory_order_relaxed);
  }
  (void)pthread_barrier_wait(&s->done);*elapsed=now_ns()-begin;
  for(int i=0;i<s->o.workers;i++)if(workers[i].errors){
    fprintf(stderr,"worker %d errors=%" PRIu64 " reads=%" PRIu64 " inserts=%" PRIu64 " deletes=%" PRIu64 "\n",i,workers[i].errors,workers[i].reads,workers[i].inserts,workers[i].deletes);
    return -1;
  }
  return 0;
}
static void rcu_counts(shared *s,worker *w,uint64_t *retired,uint64_t *reclaimed,
                       uint64_t *in_round,uint64_t *sections) {
  *retired=*reclaimed=*in_round=*sections=0;
  for(int i=0;i<s->o.workers;i++) {
    *retired+=w[i].rcu_retired_total;*reclaimed+=w[i].rcu_reclaimed_total;
    *in_round+=w[i].rcu_reclaimed_round;*sections+=w[i].rcu_read_sections;
  }
#ifdef MS_DEMO_HAVE_DPDK
  *reclaimed+=s->controller_reclaimed;
#endif
}
static int rcu_drain(shared *s,worker *w) {
#ifdef MS_DEMO_HAVE_DPDK
  if(s->qsbr) {
    /* Called only after the done barrier, with every reader offline and all
     * writers idle. Automatic reclamation remains inside timed deletes; no
     * explicit drain is performed between timed rounds. */
    uint64_t begin=now_ns(),retired,reclaimed,round,sections;
    unsigned freed,pending,available;
    do {
      if(rte_hash_rcu_qsbr_dq_reclaim(s->dpdk,&freed,&pending,&available)!=0)return -1;
      if(pending && !freed)return -1;
    } while(pending);
    rcu_counts(s,w,&retired,&reclaimed,&round,&sections);
    if(retired!=reclaimed || atomic_load_explicit(&s->rcu_callback_errors,memory_order_relaxed))return -1;
    fprintf(stderr,"[qsbr] drain ns=%" PRIu64 " retired=%" PRIu64 " reclaimed=%" PRIu64 " pending=0\n",
      now_ns()-begin,retired,reclaimed);
  }
#else
  (void)s;(void)w;
#endif
  return 0;
}
static int output(FILE *f,shared *s,worker *w,uint32_t trial,uint64_t elapsed,
                     uint64_t compile_ns,uint32_t flags) {
  uint64_t reads=0,hits=0,inserts=0,deletes=0,checksum=0,errors=0;
  for(int i=0;i<s->o.workers;i++) {
    reads+=w[i].reads;hits+=w[i].hits;inserts+=w[i].inserts;deletes+=w[i].deletes;
    checksum+=w[i].checksum;errors+=w[i].errors;
  }
  uint64_t p50[3],p95[3],p99[3];uint32_t samples[3];
  for(unsigned kind=0;kind<3;kind++)
    if(percentiles(w,s->o.workers,kind,samples+kind,p50+kind,p95+kind,p99+kind))return -1;
  const char *version="project";
#ifdef MS_DEMO_HAVE_DPDK
  if(s->dpdk)version=rte_version();
#endif
  ms_hash_info_t hi={0};
  if(strcmp(s->o.engine,"dpdk_hash") && ms_hash_get_info)
    (void)ms_hash_get_info(&s->handler,&hi);
  if(s->dpdk_entries){hi.capacity=1;while(hi.capacity<s->dpdk_entries)hi.capacity*=2u;}
  const char *actual=s->o.function;
  if(!strcmp(actual,"default")) {
    if(s->dpdk_entries)actual=has_crc()?"crc":"jhash";
    else if(ms_hash_get_info)actual=hi.function==MS_HASH_CRC32C?"crc":"djb2";
    else actual="unreported";
  }
  double seconds=(double)elapsed/1e9;
  fprintf(f,"%s,%s,%s,%s,%u,%u,%d,%u,%u,%u,%u,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%.3f,%.3f,%.3f,%.3f,%.8f,%" PRIu64 ",%" PRIu64 ",%u,%u,%" PRIu64 ",%u,%u,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%u,%u,%u,%" PRIu64 ",%" PRIu64 ",%u,%s,%s",
    s->o.engine,s->o.revision,version,s->o.function,trial,s->o.rules,s->o.workers,s->o.pool,s->o.hit_bps,s->o.update_pct,flags,
    s->o.seed,elapsed,reads,hits,inserts,deletes,(reads+inserts+deletes)/seconds,reads/seconds,inserts/seconds,deletes/seconds,
    reads?(double)hits/reads:0.0,compile_ns,rss_kb(),s->o.warmups,s->o.sample,hi.capacity,hi.compact,hi.read_only,
    p50[0],p95[0],p99[0],p50[1],p95[1],p99[1],p50[2],p95[2],p99[2],samples[0],samples[1],samples[2],errors,checksum,s->dpdk_entries,actual,s->o.update_pattern);
  uint64_t retired,reclaimed,in_round,sections;
  rcu_counts(s,w,&retired,&reclaimed,&in_round,&sections);
  if(reclaimed>retired)return -1;
  uint32_t dq=0,trigger=0,reclaim_max=0;size_t qsbr_bytes=0;
  const char *policy="none";
#ifdef MS_DEMO_HAVE_DPDK
  if(s->qsbr) {
    dq=s->o.qsbr_dq_size;trigger=s->o.qsbr_trigger;reclaim_max=s->o.qsbr_reclaim_max;
    qsbr_bytes=s->qsbr_bytes;policy="read_block_online;offline_before_write_and_wait";
    if(atomic_load_explicit(&s->rcu_callback_errors,memory_order_relaxed))return -1;
  }
#endif
  fprintf(f,",%s,%s,%u,%u,%u,%zu,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%u\n",
    !strcmp(s->o.engine,"megascan_readonly")?"readonly":s->o.concurrency,policy,
    dq,trigger,reclaim_max,qsbr_bytes,sections,retired,reclaimed,in_round,retired-reclaimed,s->dpdk_max_key_id);
  return fflush(f);
}

int main(int argc,char **argv) {
  shared s={0};worker *workers=NULL;pthread_t *threads=NULL;
  uint64_t (*keys)[2]=NULL;FILE *csv=NULL;
  int created=0,result=EXIT_FAILURE,barriers=0;
  if(parse(&s.o,argc,argv)!=0){fprintf(stderr,"Invalid arguments. Required: --csv PATH; --engine megascan|megascan_readonly|dpdk_hash --rules N --queries N --hit-bps 0..10000 --update-pct 0|2|20 --update-pattern churn|reinsert --cpus LIST --control-cpu CPU --seconds N --trials N --warmups N --function default|djb2|crc --concurrency readonly|rwlock|lf --qsbr-dq-size N --qsbr-trigger N --qsbr-reclaim-max N --sample N --seed N --revision LABEL\n");return result;}
  if(s.o.control>=0 && pin(s.o.control)!=0){perror("control affinity");return result;}
  if((uint64_t)s.o.rules*sizeof(*keys)>SIZE_MAX)goto cleanup;
  keys=malloc((size_t)s.o.rules*sizeof(*keys));if(!keys)goto cleanup;
  for(uint32_t i=0;i<s.o.rules;i++)key_for(keys[i],i,s.o.seed);
  uint32_t flags;uint64_t begin=now_ns();
  if(build(&s,keys,&flags)!=0){fprintf(stderr,"table build failed\n");goto cleanup;}
  uint64_t compile_ns=now_ns()-begin;free(keys);keys=NULL;
  fprintf(stderr,"[phase] build complete ns=%" PRIu64 "\n",compile_ns);
  workers=aligned_alloc(64,(size_t)s.o.workers*sizeof(*workers));
  if(workers)memset(workers,0,(size_t)s.o.workers*sizeof(*workers));
  threads=calloc((size_t)s.o.workers,sizeof(*threads));if(!workers||!threads)goto cleanup;
  for(int i=0;i<s.o.workers;i++)if(prepare(workers+i,&s,(uint32_t)i)!=0)goto cleanup;
  if(pthread_barrier_init(&s.start,NULL,(unsigned)s.o.workers+1u)!=0)goto cleanup;
  if(pthread_barrier_init(&s.done,NULL,(unsigned)s.o.workers+1u)!=0){pthread_barrier_destroy(&s.start);goto cleanup;}
  barriers=1;
  for(;created<s.o.workers;created++)if(pthread_create(threads+created,NULL,thread_main,workers+created)!=0){fprintf(stderr,"worker creation failed\n");_Exit(EXIT_FAILURE);}
  uint64_t elapsed;
  if(run_round(&s,workers,0,&elapsed)!=0){fprintf(stderr,"initial validation failed\n");goto cleanup;}
  fprintf(stderr,"[phase] validation passed; warmup\n");
  for(uint32_t i=0;i<s.o.warmups;i++)if(run_round(&s,workers,1,&elapsed)!=0)goto cleanup;
  csv=fopen(s.o.csv,"wx");if(!csv){perror("new CSV file");goto cleanup;}
  fputs("engine,revision,engine_version,hash_function,trial,rule_count,workers,query_pool_per_worker,configured_hit_bps,update_pct,dpdk_flags,seed,elapsed_ns,read_ops,read_hits,insert_ops,delete_ops,total_ops_s,read_ops_s,insert_ops_s,delete_ops_s,observed_hit_rate,compile_ns,rss_kb,warmups,latency_sample_every,capacity,compact,readonly,read_p50_ns,read_p95_ns,read_p99_ns,insert_p50_ns,insert_p95_ns,insert_p99_ns,delete_p50_ns,delete_p95_ns,delete_p99_ns,read_samples,insert_samples,delete_samples,errors,checksum,dpdk_reserved_entries,hash_function_actual,update_pattern,concurrency,qsbr_policy,qsbr_dq_size,qsbr_trigger,qsbr_reclaim_max,qsbr_bytes,qsbr_read_sections,retired_total,reclaimed_total,reclaimed_in_round,pending_retired,dpdk_max_key_id\n",csv);
  fprintf(stderr,"[phase] timed trials start\n");
  for(uint32_t i=1;i<=s.o.trials;i++) {
    if(run_round(&s,workers,1,&elapsed)!=0 || output(csv,&s,workers,i,elapsed,compile_ns,flags)!=0){fprintf(stderr,"timed workload failed\n");goto cleanup;}
  }
  if(rcu_drain(&s,workers)!=0 || run_round(&s,workers,3,&elapsed)!=0 ||
     rcu_drain(&s,workers)!=0 || run_round(&s,workers,0,&elapsed)!=0){fprintf(stderr,"final validation failed\n");goto cleanup;}
#ifdef MS_DEMO_HAVE_DPDK
  if(s.dpdk && rte_hash_count(s.dpdk)!=(int32_t)s.o.rules)goto cleanup;
#endif
  if(!strcmp(s.o.engine,"megascan") && ms_hash_get_info){ms_hash_info_t hi;
    if(ms_hash_get_info(&s.handler,&hi)!=MS_SUCCESS || hi.rule_count!=s.o.rules)goto cleanup;}
  fprintf(stderr,"[phase] final validation PASS\n");result=EXIT_SUCCESS;
cleanup:
  if(created){s.phase=2;(void)pthread_barrier_wait(&s.start);for(int i=0;i<created;i++)pthread_join(threads[i],NULL);}
  if(barriers){pthread_barrier_destroy(&s.start);pthread_barrier_destroy(&s.done);}
  if(csv)fclose(csv);
  if(workers)for(int i=0;i<s.o.workers;i++){
    free(workers[i].queries);free(workers[i].writes);
    for(unsigned kind=0;kind<3;kind++)free(workers[i].latencies[kind]);
  }
  free(workers);free(threads);free(keys);
#ifdef MS_DEMO_HAVE_DPDK
  if(s.dpdk)rte_hash_free(s.dpdk);
  if(s.qsbr)rte_free(s.qsbr);
#endif
  if(s.handler.ms_matcher)ms_handler_destroy(&s.handler);
  return result;
}

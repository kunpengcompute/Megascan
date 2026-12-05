# HASH 容量预留与紧凑只读查询

本功能面向固定二进制 key 查找。现有可增删 HASH 接口继续可用；新增按预期规则量预留容量、冻结后的无锁读，以及专用于 16 字节 key 的紧凑只读表。

## 1. 实现与适用场景

| 路径 | 存储结构 | 查询同步 | 更新方式 |
|---|---|---|---|
| `ms_handler_init` 的 HASH | 两级桶、链表 | 原子空桶快判断，非空桶读锁 | 原有 add/remove 接口 |
| `ms_hash_init_sized` | 按预期规则量决定桶数的链表 | 读写锁 | 原有 add/remove 接口 |
| 链表调用 `ms_hash_freeze` 后 | 保留链表布局 | 读路径无锁 | 销毁、重新构建 |
| `ms_hash_build_readonly16` | 连续 16 槽签名组、连续 key/alias | 读路径无锁 | 销毁、重新构建 |

两级链表的子桶索引使用 `(hash / 主桶数) % 子桶数`，与主桶余数使用不同的信息。旧的 `hash ^ rotate16(hash)` 在较大的二次幂主桶配置下会导致大量子桶不可达，现已替换。

紧凑表将容量设为至少 `ceil(规则数 / 0.75)` 的二次幂，16 个槽组成一组。每槽有 16 位签名，完整记录为 24 字节；签名不匹配时避免读取完整 key。组满时按组线性探测，存在空槽时可以结束未命中查询。ARM64 使用 NEON、支持 SSE2 的平台使用 SSE2 比较签名，其他平台保留标量实现。

紧凑表复制输入 key 和 alias；重复 key 保留最后一个 alias。其公开构建接口只接受连续的 16 字节 key。动态链表路径仍支持长度不超过 16 字节的二进制 key。

## 2. 使用 API

公共声明位于 `ms_hash_api.h`，也由 `ms.h` 引入。

### 2.1 构建紧凑只读表

```c
#include "ms.h"
#include "ms_rule.h"

ms_handler_t matcher = {0};
/* keys 指向 N 个连续的 16 字节 key；NULL aliases 表示 1..N。 */
int ret = ms_hash_build_readonly16(&matcher, keys, NULL, N, MS_HASH_AUTO);
if (ret != MS_SUCCESS) {
    /* 处理错误。失败时 matcher 保持为空。 */
}

ms_rule_t query = {0, 16, query_key};
ret = ms_find_rule(&matcher, &query);
if (ret == MS_SUCCESS) {
    /* query.alias 为匹配的 alias，alias 为 0 也允许。 */
} else if (ret == MS_FIND_FAIL) {
    /* 未命中。 */
}

/* 必须先停止所有 reader。 */
ms_handler_destroy(&matcher);
```

不要先调用 `ms_handler_init` 再调用只读构建接口；构建接口要求传入空 handler。实际程序应在构建失败后终止该使用路径，不能继续查询。

### 2.2 预留容量与冻结

```c
ms_handler_t matcher = {0};
int ret = ms_hash_init_sized(&matcher, expected_rules, MS_HASH_AUTO);
/* 检查 ret 后，通过 ms_add_rule 添加规则。 */

/* 所有操作静止后，显式冻结。后续 reader 可以共享此表。 */
ret = ms_hash_freeze(&matcher);
```

`expected_rules` 是容量提示，不是最大规则数量；超过提示仍可添加，但链负载会增加。该接口不会在并发插入期间后台扩容。

冻结前不能有任何活动操作，销毁前必须停止所有 reader。冻结后没有原地解冻接口；新增、删除和修改 Hash 函数返回 `MS_READ_ONLY`，需要更新时应构建新实例并在应用中安排切换和旧实例回收。

### 2.3 Hash 函数

| 值 | 行为 |
|---|---|
| `MS_HASH_DJB2` | 32 位 DJB2 |
| `MS_HASH_CRC32C` | 硬件 CRC32C；硬件不支持时返回 `MS_NOT_SUPPORTED` |
| `MS_HASH_AUTO` | 硬件支持时选择 CRC32C，否则选择 DJB2 |

ARM64 Linux 通过硬件能力检测选择 CRC 指令，x86 通过 CPU 能力检测选择 SSE4.2 CRC。Megascan 核心不依赖 DPDK。

可在空的动态 HASH 表上调用 `ms_hash_set_function` 选择内置函数。自定义回调仍使用 `ms_set_hash_func`；更改函数必须在插入任何 key 之前完成。已有 key 时返回 `MS_BUILT_ALREADY`，以免旧 key 仍保留在旧函数的桶位置；冻结表返回 `MS_READ_ONLY`。

### 2.4 批量查询

```c
const void *input[32]; /* 每个元素指向 16 字节 key。 */
uint32_t aliases[32];
uint64_t hit_mask = 0;
int ret = ms_hash_lookup16_bulk(&matcher, input, 32, aliases, &hit_mask);
```

仅紧凑只读表支持此 API，单批 1～64 个 key。`hit_mask` 第 i 位表示第 i 个 key 是否命中；未命中的 alias 写为 0。由于 alias=0 也是合法命中，必须使用掩码判断命中状态。

接口调用成功返回 `MS_SUCCESS`，即使所有 key 都未命中。输入指针数组和输出数组不能重叠。动态或冻结的链表返回 `MS_NOT_SUPPORTED`。

### 2.5 元数据

`ms_hash_get_info` 提供规则数、容量、是否只读、是否紧凑、实际 Hash 函数和逻辑分配字节数。

链表容量表示链头数量，紧凑表容量表示槽数；两者不是同一种负载指标。`table_bytes` 不包含分配器包装与堆开销，不能代替进程真实峰值 RSS。

## 3. 构建与正确性测试

在 Linux 使用已安装的 DPDK 24.11.0，按实际安装目录设置 `PKG_CONFIG_PATH` 和动态库搜索路径。DPDK 安装说明见 [基线引擎说明](../../test/demo/BASELINE_ENGINES.md)。

```bash
cmake -S . -B test/build/hash_opt \
  -DCMAKE_BUILD_TYPE=Release \
  -DMS_BUILD_BASELINE_BENCHMARK=ON \
  -DMS_BENCHMARK_USE_EXISTING_MS=OFF \
  -DMS_ENABLE_DPDK_BASELINE=ON \
  -DMS_DPDK_EXPECTED_VERSION=24.11.0 \
  -DMS_ENABLE_DAACHORSE_BASELINE=OFF

cmake --build test/build/hash_opt \
  --target bench_920hg test_hash_optimized --parallel 4

export LD_LIBRARY_PATH="$PWD/output/lib:${LD_LIBRARY_PATH:-}"
test/build/hash_opt/bin/test_hash_optimized
```

回归覆盖二进制 key、alias=0、重复规则、超出一组的强 Hash 冲突、多个探测组后的未命中、短 key、冻结后拒绝更新、并发只读、动态表并发增删查、批量掩码、1～64 批量长度和分配失败清理。

完整基准集成检查需要数据生成器：

```bash
cc -O2 test/demo/920hg/gen_920hg_data.c \
  -o test/build/hash_opt/bin/gen_920hg_data

python3 test/demo/920hg/test_hash_benchmark.py \
  --bench test/build/hash_opt/bin/bench_920hg \
  --generator test/build/hash_opt/bin/gen_920hg_data \
  --workdir test/build/hash_opt/integration_run_01 \
  --cpus 288,290 --dpdk
```

示例 CPU 编号须换成当前机器的空闲核。集成测试会检查不整批尾部、多个 worker 查询起点、命中/未命中和返回 alias，并回归 AC block/stream。该正确性运行不应与同 NUMA 上的正式性能测试并发执行。

Sanitizer 检查应使用独立源码副本和独立构建目录，因为本项目的库输出位于源码根目录的 `output/lib`。不要让 Sanitizer 构建覆盖正在测量的 Release 库。

## 4. 基准配置

`bench_920hg` 增加以下选项：

| 选项 | 值 | 默认 |
|---|---|---|
| `--ms-hash-profile` | `legacy` / `sized` / `frozen` / `compact` | `compact` |
| `--ms-hash-function` | `djb2` / `crc` / `auto` | `auto` |
| `--hash-batch` | 1～64 | 1 |

`legacy` 使用当前代码的默认桶数和可变链表，并非历史二进制的逐指令复现；它也包含映射和同步正确性修正。严格复测旧版应使用保留的旧二进制和旧 `libms.so`。

`sized` 按当前规则数预留；`frozen` 在相同链表上冻结；`compact` 使用紧凑只读表。Megascan 的 batch>1 仅支持 `compact`，DPDK 对应使用 `rte_hash_lookup_bulk_data`。

AC 测试行为不变。CSV 保留原有列，`engine_config` 明确记录 profile、实际函数、映射、只读状态、容量、逻辑字节数和批量长度。计时前会检查命中数及返回 alias 指向的原规则。

例如，以下两条命令使用相同输入比较标量查找：

```bash
numactl --physcpubind=288 --membind=3 \
  test/build/hash_opt/bin/bench_920hg \
  --engine megascan --ms-hash-profile compact --ms-hash-function auto \
  --hash-batch 1 -a hash -M lookup -n 90000000 \
  -t DATA/shared/hash_90000000_rules.bin \
  -s DATA/shared/hash_q200000_h100.bin \
  -p scalar.csv -T 950 -R 10 -w 32 -c 288

numactl --physcpubind=288 --membind=3 \
  test/build/hash_opt/bin/bench_920hg \
  --engine dpdk_hash --dpdk-mem-mb 8192 --hash-batch 1 \
  -a hash -M lookup -n 90000000 \
  -t DATA/shared/hash_90000000_rules.bin \
  -s DATA/shared/hash_q200000_h100.bin \
  -p dpdk_scalar.csv -T 950 -R 10 -w 32 -c 288
```

批量对比时，将两条命令同时改为 `--hash-batch 32`，并指定新的输出文件。性能配对使用相同 batch：标量 MS 对标量 DPDK，MS batch=32 对 DPDK batch=32。

## 5. 自动测试脚本

```bash
python3 test/script/test_hash_optimization.py \
  --bench test/build/hash_opt/bin/bench_920hg \
  --library-dir output/lib \
  --data /path/to/hash_data \
  --output test/build/hash_opt/full_run_01 \
  --node 3 --control-cpu 286 \
  --suite full --modes both
```

脚本自动从指定 NUMA 的 SMT sibling 列表选择每物理核一个线程。未指定 `--node` 时，按前置 CPU 负载和剩余内存选择节点；控制 CPU 必须在测试 NUMA 外。每用例前检查节点负载，忙时等待，输入和程序在执行后复核 SHA256。

默认要求节点至少有 32 GiB 空闲内存；不修改系统配置、其他进程或其他任务的亲和性。脚本依赖 Linux 的 `numactl`、GNU `/usr/bin/time` 和 Python 3。

| suite | 用途 |
|---|---|
| `pilot` | 500 万的分阶段标量/批量及 9000 万紧凑表对照 |
| `ablation` | 9000 万、1% 命中率下，预留/冻结/紧凑/DJB2/CRC/DPDK 的单核和 NUMA 对照 |
| `full` | 4 种规模、6 种命中率、2 种执行模式、标量及 batch=32，两引擎共 192 组 |
| `anchors` | 使用显式指定的原版程序/库复测 500 万和 9000 万的 1% 命中锚点 |

原版锚点额外提供 `--original-bench` 和 `--original-library-dir`，脚本对其设置独立库路径，防止旧程序意外加载新库。

输出包括 `plan.json`、`status.json`、逐例命令/日志/原始 CSV、`all_raw.csv`、`performance.csv`、`comparison.csv`、资源检查和 GNU time 峰值 RSS。`comparison.csv` 中比值定义为 **Megascan / DPDK**，大于 1 表示 Megascan 更快。

比值方向与部分旧报告的 DPDK / Megascan 相反，分析时必须确认列名。峰值 RSS 包含该进程加载的规则、语料和运行时；另保留 CSV 的编译 RSS 增量，二者不能混用。

## 6. 兼容性与测试边界

- 库的旧初始化接口默认仍为可变链表；基准 HASH 默认使用新的 `compact + auto`。应用需显式采用新 API 才会使用紧凑只读结构。
- 只读表不支持原地增删；需要动态更新的应用继续使用可变接口，或自行组织新实例发布和旧实例回收。
- 原版容量映射已经改变，旧表内存或持久化的内部桶布局不能直接套用新映射；通过正常 API 重新构建。
- 16 字节 key 按原始字节比较，输入 padding 应按调用方语义初始化；没有改变二进制匹配为字符串或字段级匹配。
- 当前性能测试保持原有前缀热点和重复语料口径。全规则域均匀命中、独立 worker 语料和并发更新需要单独测试。

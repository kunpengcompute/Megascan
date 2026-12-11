# HASH 默认动态表与紧凑只读查询

HASH 默认初始化使用 C 实现的分片紧凑动态表，继续通过现有的 init/add/find/remove/destroy 接口增删查，不需要切换到另一套接口。显式指定桶配置时保留两级链表。此前增加的容量预留、显式冻结和 16 字节只读构建接口继续兼容。

## 1. 实现与适用场景

| 路径 | 存储结构 | 查询同步 | 更新方式 |
|---|---|---|---|
| `ms_handler_init(..., HASH, 0, 0)` | 分片、16 槽签名组、连续记录 | 分片读写锁 | 原有 add/remove；自动扩容、墓碑清理 |
| `ms_handler_init` 显式指定桶数 | 两级桶、链表 | 原子空桶快判断，非空桶读锁 | 原有 add/remove 接口 |
| `ms_hash_init_sized` | 按预期规则量决定桶数的链表 | 读写锁 | 原有 add/remove 接口 |
| 动态表调用 `ms_hash_freeze` 后 | 保留原布局 | 读路径无锁 | 销毁、重新构建 |
| `ms_hash_build_readonly16` | 连续 16 槽签名组、连续 key/alias | 读路径无锁 | 销毁、重新构建 |

两级链表的子桶索引使用 `(hash / 主桶数) % 子桶数`，与主桶余数使用不同的信息。旧的 `hash ^ rotate16(hash)` 在较大的二次幂主桶配置下会导致大量子桶不可达，现已替换。

紧凑表将容量设为至少 `ceil(规则数 / 0.75)` 的二次幂，16 个槽组成一组。每槽有 16 位签名，完整记录为 24 字节；签名不匹配时避免读取完整 key。组满时按组线性探测，存在空槽时可以结束未命中查询。ARM64 使用 NEON、支持 SSE2 的平台使用 SSE2 比较签名，其他平台保留标量实现。

默认动态表也按 16 槽分组探测，每条记录保留真实 key 长度，支持 1～16 字节的二进制 key。长度参与完整比较，短 key 不会因补零而混淆。满组删除留下墓碑；组内原本已有空槽时可直接清空，因为查询是在检查完整组后才停止。查询遇到墓碑继续探测；插入先确认不存在重复 key，再复用墓碑。活规则上限为75%，含墓碑的非空槽上限为87.5%，给清理留出摊销空间，避免接近75%活规则时少量更新就整片重建。在分片写锁内完成扩容或同容量清理，分配失败时保留原表。查询先取得分片锁再读取数组，避免重建期间访问已释放内存。计数保存在分片中，避免每次更新争用一个全局计数器。

各路径复制输入 key 和 alias；重复 key 更新 alias，alias=0 合法。默认动态表和显式链表支持 1～16 字节 key；专用只读构建接口只接受连续的 16 字节 key。默认动态表选择 AUTO 哈希函数；显式桶配置保留 DJB2 默认值。自定义 32 位哈希回调仍有效，内部混合不会增加它的信息量或消除原有哈希碰撞。

## 2. 使用 API

公共声明位于 `ms_hash_api.h`，也由 `ms.h` 引入。

推荐的动态使用方式仍是已有接口：

```c
ms_handler_t matcher = {0};
int ret = ms_handler_init(&matcher, MS_MATCHER_TYPE_HASH, 0, 0);
/* 检查 ret；可选的 ms_set_hash_func 必须在插入第一条规则前调用。 */
ms_rule_t rule = {123, key_length, key_bytes};
ret = ms_add_rule(&matcher, &rule, 1);
ret = ms_find_rule(&matcher, &rule);
ret = ms_remove_rule(&matcher, &rule, 1);
/* 等待所有操作结束后销毁。 */
ms_handler_destroy(&matcher);
```

直接 HASH handler 的 add/find/remove 可并发，单次 key 操作按分片锁串行化；批量操作逐条执行，不是跨 key 事务。批量添加在首个错误处停止，之前成功的规则保留。有效但不存在的 key 删除返回成功；删除按 key 和长度匹配，忽略输入 alias。查询未命中时不修改调用者的 alias。

初始化、销毁、设置哈希函数和冻结要求外部保证没有并发操作。带编译上下文的通用规则生命周期不承诺并发编译/更新；数据库规则删除仍维持原有不支持行为。默认表不会在查询或构建完成后自动冻结。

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

仅专用只读构建器产生的紧凑表支持此 API，单批 1～64 个 key。`hit_mask` 第 i 位表示第 i 个 key 是否命中；未命中的 alias 写为 0。由于 alias=0 也是合法命中，必须使用掩码判断命中状态。

接口调用成功返回 `MS_SUCCESS`，即使所有 key 都未命中。输入指针数组和输出数组不能重叠。默认动态表和链表（包括显式冻结后的这两种表）返回 `MS_NOT_SUPPORTED`。

### 2.5 元数据

`ms_hash_get_info` 提供规则数、容量、是否只读、是否紧凑、实际 Hash 函数和逻辑分配字节数。

链表容量表示链头数量，紧凑表容量表示槽数；两者不是同一种负载指标。`table_bytes` 不包含分配器包装与堆开销，不能代替进程真实峰值 RSS。

默认动态表逐分片加锁汇总；有并发更新时，各分片来自不同时刻，因此规则数和容量是诊断快照，不是跨分片事务一致快照。内部结构不应作为应用接口访问。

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
  --target bench_920hg test_hash_optimized test_hash_mutable bench_hash_mutable --parallel 4

export LD_LIBRARY_PATH="$PWD/output/lib:${LD_LIBRARY_PATH:-}"
test/build/hash_opt/bin/test_hash_optimized
test/build/hash_opt/bin/test_hash_mutable
```

回归覆盖二进制 key、alias=0、重复规则、超出一组的强 Hash 冲突、多个探测组后的未命中、短 key、冻结后拒绝更新、并发只读、动态表并发增删查、批量掩码、1～64 批量长度和分配失败清理。

默认动态表还覆盖参考模型随机操作、持续增删、墓碑后的重复 key、扩容和清理的分配失败、保护页旁的短缓冲区、多线程扩容、同 key 并发历史的线性化检查、数据库编译及原有删除限制。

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

在独立副本中按以下参数构建，仅运行正确性测试，不采集性能数字：

```bash
# SRC 为独立源码副本，BUILD 为该副本专用构建目录。
cmake -S "$SRC" -B "$BUILD" -DCMAKE_BUILD_TYPE=Debug \
  -DMS_BUILD_BASELINE_BENCHMARK=ON -DMS_ENABLE_PROFILING=ON \
  -DMS_ENABLE_DPDK_BASELINE=OFF -DMS_ENABLE_DAACHORSE_BASELINE=OFF \
  -DCMAKE_C_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined" \
  -DCMAKE_SHARED_LINKER_FLAGS="-fsanitize=address,undefined"
cmake --build "$BUILD" --target test_hash_mutable test_hash_optimized --parallel 4
LD_LIBRARY_PATH="$SRC/output/lib:${LD_LIBRARY_PATH:-}" \
  ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 \
  "$BUILD/bin/test_hash_mutable"
```

ThreadSanitizer 使用另一份源码和构建目录，将三个 sanitizer 参数改为 `-fsanitize=thread`；可执行链接参数追加 `-pie`，并设置 `-DCMAKE_POSITION_INDEPENDENT_CODE=ON`。运行时设置 `TSAN_OPTIONS=halt_on_error=1`。编译器对应的 libasan/libubsan/libtsan 运行库必须可用。两种 sanitizer 分开构建，不能叠加。

## 4. 基准配置

`bench_920hg` 增加以下选项：

| 选项 | 值 | 默认 |
|---|---|---|
| `--ms-hash-profile` | `mutable` / `legacy` / `sized` / `frozen` / `compact` | `mutable` |
| `--ms-hash-function` | `djb2` / `crc` / `auto` | `auto` |
| `--hash-batch` | 1～64 | 1 |

`mutable` 使用旧初始化接口的 `(0,0)` 默认动态表；`legacy` 显式指定原来的 100000×96 桶配置，保留可变链表。后者不是历史二进制的逐指令复现；它也包含映射和同步正确性修正。严格复测旧版应使用保留的旧二进制和旧 `libms.so`。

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

- 库的旧初始化接口 `(0,0)` 和基准 HASH 默认均使用 `mutable + auto`，保持可增删；显式指定桶配置仍为链表。专用紧凑只读表仍须显式构建。
- 只读表不支持原地增删；需要动态更新的应用继续使用可变接口，或自行组织新实例发布和旧实例回收。
- 原版容量映射已经改变，旧表内存或持久化的内部桶布局不能直接套用新映射；通过正常 API 重新构建。
- 16 字节 key 按原始字节比较，输入 padding 应按调用方语义初始化；没有改变二进制匹配为字符串或字段级匹配。
- `bench_920hg` 保持原有文件语料口径。下述持续基准单独覆盖全规则域均匀命中、独立 worker 语料和并发更新，不能混合两种口径计算收益。

## 7. 现有接口的持续读写性能测试

`bench_hash_mutable` 在 Megascan 动态场景中只调用旧 handler API；同一可执行程序分别加载保留的旧库和新库。脚本会检查 `ldd` 实际加载路径、测试前后库的 SHA256、每例运行前的 NUMA 空闲状态，并保存每轮原始数据。基准通过 RUNPATH 允许独立的 `LD_LIBRARY_PATH` 生效。

```bash
python3 test/demo/920hg/test_hash_mutable_benchmark.py \
  --bench test/build/hash_opt/bin/bench_hash_mutable \
  --workdir test/build/hash_opt/mutable_integration_01 \
  --cpus 288,290 --dpdk

python3 test/script/test_hash_mutable.py \
  --bench test/build/hash_opt/bin/bench_hash_mutable \
  --library-dir "$PWD/output/lib" \
  --baseline-library-dir /path/to/retained/old/output/lib \
  --sdk-library-dir /path/to/dpdk-24.11/lib \
  --output test/build/hash_opt/mutable_full_01 \
  --node 3 --control-cpu 286 --suite full --modes both \
  --seconds 1 --trials 10 --warmups 2
```

旧库应是上轮修正过并发链表、但默认仍为链表的版本，例如 `a3f11d1`。保存旧库时也应保留源码版本与校验值。输出目录必须是新目录，失败重试也保留原始记录。示例 CPU 和目录须按部署环境替换。

同一环境中断后，可使用原命令加 `--resume`，指定原来的输出目录。脚本要求 CPU/NUMA、程序和库的 SHA256、语料及计时参数、任务顺序完全一致，只补测尚未接受的配置，已有失败尝试的文件名递增保留。节点或参数需要变化时应使用新目录，避免混合不同条件的记录。`performance.csv` 与 `all_raw.csv` 的检查点必须完整一致。

计划还锁定调度脚本本身的 SHA256。前置检查按3秒窗口，运行期按覆盖完整计时阶段的窗口计算 CPU 平均负载：未用线程均值不超过1.5%，其中最忙线程的平均负载不超过8%。半秒瞬时峰值保留作诊断，不单凭短时峰值拒绝。每例的 `runtime_load.json` 保存实际平均值和采样窗口；最终恢复和语料校验不计入吞吐窗口。

| suite | 内容 |
|---|---|
| `pilot` | 500 万、50% 初始命中、0/2/20% 更新，旧/新/DPDK，单核和单 NUMA，共 18 例 |
| `full` | 500/1000/5000/9000 万，7 种只读命中率及 2/20% 更新，单核和单 NUMA，共 216 例 |
| `defaults` | 比较旧 DJB2 默认和新 AUTO 默认，500/9000 万，共 8 例 |
| `readonly` | 显式紧凑只读构建器与无更新保护的 DPDK，共 8 例 |
| `scaling` | 500 万、2% 更新、2/4/8/16/32 线程扩展性，共 15 例（节点物理核充足时） |
| `latency` | 独立每 128 次操作采样，报告查询/插入/删除各自的 P50/P95/P99，共 24 例 |

规则为确定性生成的 16 字节二进制 key。命中 key 从全部原始规则中均匀抽样，每个 worker 使用独立语料，构建和生成语料不计入吞吐。默认每轮持续 1 秒，预热 2 轮、正式 10 轮，汇总中位数、范围、编译时间和进程峰值 RSS。延迟采样增加计时开销，单独运行，不能拿采样吞吐替代正常吞吐。

更新比例按操作次数计算：2% 是 98 次查找、1 次删除、1 次插入；20% 是 8 次查找、1 次删除、1 次插入。默认 `--update-pattern churn` 持续把各 worker 独占的一组 key 替换成新 key，规则数保持不变，迫使墓碑持续产生和清理。读请求仍针对原始域，因此被替换的原始 key 会变成未命中；混合场景应查看实测命中率。`--update-pattern reinsert` 则删除后插回同一 key，可作为局部更新对照。两种结果应分开比较。所有更新 key 在结束后校验并恢复，随后完整校验读语料和规则数。

三方对比固定同一 CRC32C 回调语义，并保留独立默认函数对比。DPDK 24.11 使用 RW_CONCURRENCY，多 worker 再开启 MULTI_WRITER_ADD；预留至少 `ceil(N/0.75)` 和每线程缓存所需余量，输出实际预留及槽容量。这个配置用于比较安全并发增删查；无更新保护的 DPDK 只用于独立的 `readonly` 对照。本基准尚未覆盖 DPDK 的无锁读、QSBR 回收等其他配置，不能将 RW 锁模式的表现视为 DPDK 的性能上限。

输出 `comparison.csv` 的 `new_over_reference` 为新表吞吐除以参考吞吐；大于 1 表示新表更快。动态场景看 `total_ops_s`，同时检查读写分项和错误数；不可与只读 batch=32 的历史吞吐直接相除。实测报告和原始结果保存在忽略目录中，不随源码入库。

## 8. DPDK LF 与安全回收对照

`bench_hash_mutable --engine dpdk_hash --concurrency lf` 使用 DPDK 24.11 的 `RW_CONCURRENCY_LF`；多个 worker 时同时开启 `MULTI_WRITER_ADD`。CSV 的实际 flags 为单核32、多核34。Megascan继续走默认可变表的旧标量接口，三方对照均使用同一基准程序，不改变核心库实现。

LF接入集成QSBR延迟队列。每个worker只在读块期间online：2%更新时读98次，20%时读8次；alias复制完成后offline，再执行删除和插入。等待写锁、阶段屏障时没有仍被QSBR追踪的读引用。队列默认262144项，达到1024项尝试回收，每次最多4096项；三项可分别通过 `--qsbr-dq-size`、`--qsbr-trigger`、`--qsbr-reclaim-max` 指定。

自动回收包含在更新计时内。正式轮次之间不额外清空队列；所有计时轮次结束、以及恢复原始key后，才在读者全部offline且写者空闲时显式排空，并验证退休数等于回收数、积压为零。本SDK的显式排空接口标为experimental，基准目标通过 `ALLOW_EXPERIMENTAL_API` 显式启用，核心Megascan库不依赖该接口。

计时期间每次命中也检查alias是否正确，三方执行相同检查。未命中是否符合恢复后的规则集，则在计时前后遍历完整查询池验证；不能在并发删除时把所有原始命中key的未命中都当作错误。

```bash
cmake --build BUILD --target bench_hash_mutable test_dpdk_lf_qsbr --parallel 4
BUILD/bin/test_dpdk_lf_qsbr
python3 test/demo/920hg/test_hash_mutable_benchmark.py \
  --bench BUILD/bin/bench_hash_mutable --workdir NEW_INTEGRATION_DIR \
  --cpus IDLE_CPU_A,IDLE_CPU_B --dpdk

python3 test/script/test_hash_mutable.py \
  --bench BUILD/bin/bench_hash_mutable --library-dir "$PWD/output/lib" \
  --sdk-library-dir /path/to/dpdk-24.11/lib \
  --output NEW_LF_RESULTS_DIR --suite lf --modes both \
  --node IDLE_NUMA --control-cpu OUTSIDE_CPU \
  --seconds 1 --trials 10 --warmups 2
```

`lf`套件为500/1000/5000/9000万规则、单核/单NUMA、2%/20%更新，配置初始命中50%，Megascan/DPDK RW/DPDK LF三方同期运行，共48个配置。无需指定旧链表库。`lf-pilot`仅使用500万规则，共12个配置，可在正式测试前短测。两者都不包含七种命中率的纯查询完整矩阵。

新增CSV字段包括 `concurrency`、`qsbr_policy`、队列配置、QSBR状态字节、读区次数、累计退休/回收数、当轮自动回收数及轮末积压。轮末快照不是瞬时积压峰值，不能据此断言队列从未出现更高占用。`dpdk_max_key_id`包含SDK为lcore缓存保留的额外位置，容量复用压力测试须超过该值，而不只是超过规则数。进程RSS仍包含输入、查询池、队列和运行库。

保护测试保留真实payload读引用，确认删除后仍不能回收，读者offline后才能释放；同时用自动回收循环超过整个key store容量。集成测试另测单/多线程持续换key并核对最终key、alias、规则数及回收计数。DPDK SDK本身没有因此被重新编译为Sanitizer版本；工具验证应明确实际覆盖的基准与适配代码范围。

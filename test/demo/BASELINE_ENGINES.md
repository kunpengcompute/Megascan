# Megascan 外部引擎：Linux 安装与测试指南

本次接入 DPDK 24.11 Hash 和 Daachorse 5.1.0 Double-array AC。三种引擎共用原有数据读取、worker pool、正确性检查、预热、计时和 CSV 统计。

| `--engine` | 依赖 | 支持的 `-a` | 支持的 `-M` |
|---|---|---|---|
| `megascan` | 当前项目 | 原有全部算法 | 原有模式 |
| `dpdk_hash` | DPDK 24.11.0 | `hash` | `lookup`，逐 key 查询 |
| `daachorse` | Daachorse 5.1.0 | `ac`、`ac_on_combo` | `block`、`stream-full`、`both` |

依赖默认关闭。手动选择不兼容组合会报错；正式矩阵自动只选兼容 case。当前没有接入 bulk HASH、外部组合求值、外部动态删除、query loops/min-duration 或四进程全局 barrier。

## 1. 目录与系统依赖

以下命令在 Linux 服务器执行。将项目路径改为实际路径；所有引擎在同一台机器上使用相同 CPU、内存和输入数据。

```sh
export MEGASCAN_ROOT=/path/to/Megascan
export BASELINE_ROOT="$HOME/megascan-baselines"
mkdir -p "$BASELINE_ROOT/src" "$BASELINE_ROOT/install" "$BASELINE_ROOT/results"
```

openEuler / RHEL：

```sh
sudo dnf install -y gcc gcc-c++ make cmake git curl tar xz \
  pkgconf-pkg-config python3 python3-pip numactl numactl-devel
```

Ubuntu / Debian（二选一）：

```sh
sudo apt-get update
sudo apt-get install -y build-essential cmake git curl xz-utils pkg-config \
  python3 python3-venv python3-pip numactl libnuma-dev
```

CMake 使用 3.22 或更高版本。Python 构建工具采用独立环境：

```sh
python3 -m venv "$BASELINE_ROOT/venv"
. "$BASELINE_ROOT/venv/bin/activate"
python -m pip install 'meson>=0.57' ninja pyelftools
cmake --version
meson --version
```

记录环境；两台机器固定同一源码、外部库版本及工具链选择策略：

```sh
uname -a
lscpu
lscpu -e=CPU,NODE,SOCKET,CORE,ONLINE
numactl --hardware
gcc --version
```

还应记录 governor、SMT、NUMA balancing、THP 和页大小。下文 CPU 1、CPU 1-95 都是示例，执行前按实际可用物理核修改；正式模式默认不使用 CPU 0。

## 2. 下载并构建 DPDK 24.11.0

严格固定原始发布 tag `v24.11`，不跟随分支：

```sh
cd "$BASELINE_ROOT/src"
git clone --depth 1 --branch v24.11 \
  https://github.com/DPDK/dpdk.git dpdk-24.11.0
cd dpdk-24.11.0
cat VERSION
git rev-parse HEAD

meson setup build \
  --prefix="$BASELINE_ROOT/install/dpdk-24.11" --libdir=lib \
  --buildtype=release -Doptimization=2 -Db_ndebug=true \
  -Ddefault_library=shared -Dplatform=generic -Dmax_lcores=256 \
  -Ddeveloper_mode=disabled -Denable_libs=hash \
  -Denable_drivers=bus/pci,bus/vdev,mempool/ring \
  -Ddisable_apps='*' -Dtests=false -Denable_kmods=false -Dexamples=''
ninja -C build
meson install -C build

export PKG_CONFIG_PATH="$BASELINE_ROOT/install/dpdk-24.11/lib/pkgconfig:${PKG_CONFIG_PATH:-}"
export LD_LIBRARY_PATH="$BASELINE_ROOT/install/dpdk-24.11/lib:${LD_LIBRARY_PATH:-}"
pkg-config --modversion libdpdk
```

版本预期为 `24.11.0`。ARM 原生编译按 CPU 检测配置；此处使用 `generic` 固定选择策略。测试 `native`/`kunpeng920` 时应建立另一组构建配置并保存实际参数。`enable_drivers=''` 不是关闭所有驱动，因此显式保留必要驱动。

DPDK 插件安装路径的上级目录不能全局可写；避免把 SDK 安装在 `/tmp` 或 Windows 挂载目录下。无需绑定网卡、配置 VFIO/UIO 或配置收发包。

## 3. 安装 Rust/Cargo

已有符合要求的工具链可跳过安装。Daachorse 要求 Rust >=1.77，两台机器使用相同具体版本。

```sh
curl --proto '=https' --tlsv1.2 -sSf https://sh.rustup.rs \
  -o "$BASELINE_ROOT/rustup-init.sh"
sh "$BASELINE_ROOT/rustup-init.sh" -y --profile minimal
. "$HOME/.cargo/env"
rustc -Vv
cargo -V

cd "$MEGASCAN_ROOT"
cargo fetch --locked --manifest-path test/demo/daachorse_adapter/Cargo.toml
```

源码中的 Cargo.toml/Cargo.lock 已固定 Daachorse `=5.1.0` 和包校验值，不需要 `cargo install daachorse`。首次构建需要 crates.io 访问；离线服务器应预先准备 Cargo vendor/cache。

适配层编译为 Rust staticlib，Release opt-level=2。每条 query 只跨一次 C/Rust 边界，扫描字节循环留在 Rust 内部；worker 预分配去重及结果空间。

## 4. 构建 Megascan 与 demo

```sh
cd "$MEGASCAN_ROOT"
cmake -S . -B build-ms -DCMAKE_BUILD_TYPE=Release \
  -DMS_BENCHMARK_USE_EXISTING_MS=OFF
cmake --build build-ms --parallel 4

cmake -S test -B test/build \
  -DMS_ENABLE_DPDK_BASELINE=ON \
  -DMS_ENABLE_DAACHORSE_BASELINE=ON
cmake --build test/build --target megascan_demo --parallel 4

export DEMO="$MEGASCAN_ROOT/test/build/bin/megascan_demo"
"$DEMO" benchmark --list-engines
"$DEMO" benchmark --help
```

预期三种引擎都是 `available`。只需要其中一个外部引擎时，关闭另一个 CMake 选项即可；默认均为 OFF。依赖缺失会在构建时明确失败，不会退回 Megascan 冒充外部结果。

DPDK 默认同时检查构建 SDK 和运行时的精确版本 24.11.0。若有意使用维护版，将 `MS_DPDK_EXPECTED_VERSION` 设置为其精确版本；空值允许 24.11 系列。正式 workflow 会继承这一选择，同一组基线不要混用 patch。

仅构建独立 benchmark 的可选入口：

```sh
cmake -S . -B build-baseline -DCMAKE_BUILD_TYPE=Release \
  -DMS_BUILD_BASELINE_BENCHMARK=ON \
  -DMS_BENCHMARK_USE_EXISTING_MS=OFF \
  -DMS_ENABLE_DPDK_BASELINE=ON -DMS_ENABLE_DAACHORSE_BASELINE=ON
cmake --build build-baseline --target bench_920hg --parallel 4
./build-baseline/bin/bench_920hg --list-engines
```

## 5. 服务器功能验证

先执行自动回归，再跑性能矩阵：

```sh
cd "$MEGASCAN_ROOT"
cargo test --release --locked --manifest-path test/demo/daachorse_adapter/Cargo.toml
python3 test/demo/test_baseline_engines.py --demo "$DEMO" \
  --require-engine dpdk_hash --require-engine daachorse
```

Rust 单测覆盖原始 ID、重叠/后缀匹配、重复匹配去重、二进制字节、跨 chunk、reset、容量不足重试和生命周期。集成回归覆盖真实生成数据的 0/50/100% 命中、两个外部引擎、两种 DAAC 预过滤配置、block/stream、共享库多 worker、不兼容组合及 CSV schema 检查。

需要手工检查 DPDK 的三种 hash 配置时：

```sh
mkdir -p "$BASELINE_ROOT/smoke"
"$DEMO" generate-data -a hash -n 1025 -q 2000 -H 5000 \
  -t "$BASELINE_ROOT/smoke/hash_rules.bin" \
  -s "$BASELINE_ROOT/smoke/hash_corpus.bin"

for fn in default jhash crc; do
  "$DEMO" benchmark --engine dpdk_hash --dpdk-mem-mb 128 \
    --dpdk-hash-function "$fn" -a hash -M lookup -n 1025 \
    -t "$BASELINE_ROOT/smoke/hash_rules.bin" \
    -s "$BASELINE_ROOT/smoke/hash_corpus.bin" \
    -p "$BASELINE_ROOT/smoke/hash_${fn}.csv" -T 920B -R 3 -w 1 -c 1,2
done
```

显式 CRC 在硬件不支持时会报错，改测 default/jhash；不要将不支持记成零吞吐。满载 Hash 小表也可能发生插入失败，适配层会报错并终止，不会悄悄减小规则集。重复验证建议使用新的结果路径。

## 6. 复用或生成完整数据

优先使用此前同一份数据目录，并检查 SHA256。需要新建数据时：

```sh
export DATA_ROOT="$BASELINE_ROOT/data"
"$DEMO" 920hg generate --data-root "$DATA_ROOT" \
  --hash-rule-counts '5000000 10000000 50000000 90000000' \
  --ac-rule-counts '50000 100000 500000 900000' \
  --hash-hit-bps '100 500 1000 5000 9000 10000' \
  --ac-hit-bps '100 1000 5000 9000' \
  --query-count 200000 --payload-size 560 --combo-percent 10 --seed 9202026
find "$DATA_ROOT" -type f -print0 | sort -z | xargs -0 sha256sum \
  > "$BASELINE_ROOT/results/data.sha256"
```

若使用已有目录，直接把 DATA_ROOT 设为该目录，不必重新生成。

HASH 直接使用原始 16 字节 tuple，包括 padding。较小 case 只读共享最大规则文件前 N 条；不能 packed 成 13 字节、转换网络序或改变查询集合。当前 corpus 在不同规则规模间复用，其 query 工作集由矩阵最小规则规模决定，没有均匀覆盖全部 9000 万规则。

## 7. 单核性能矩阵

使用同一 DATA_ROOT，分别写入新目录。先前已构建好 libms，所以下列命令使用 `--no-build` 沿用它，同时仍构建本轮独立 benchmark 和适配层；修改核心库源码后要先重新构建 libms。

```sh
export BUILD_JOBS=4

"$DEMO" 920hg single --machine 920B --engine megascan \
  --data-root "$DATA_ROOT" --out-dir "$BASELINE_ROOT/results/single/megascan" \
  --cpu-core 1 --trials 11 --warmups 2 \
  --skip-accombo --skip-dynamic-delete --no-build --keep-build --no-clean

"$DEMO" 920hg single --machine 920B --engine dpdk_hash \
  --data-root "$DATA_ROOT" --out-dir "$BASELINE_ROOT/results/single/dpdk" \
  --dpdk-mem-mb 8192 --dpdk-hash-function default \
  --cpu-core 1 --trials 11 --warmups 2 \
  --skip-dynamic-delete --no-build --keep-build --no-clean

"$DEMO" 920hg single --machine 920B --engine daachorse \
  --data-root "$DATA_ROOT" --out-dir "$BASELINE_ROOT/results/single/daac_plain" \
  --daac-prefilter false --cpu-core 1 --trials 11 --warmups 2 \
  --skip-dynamic-delete --no-build --keep-build --no-clean

"$DEMO" 920hg single --machine 920B --engine daachorse \
  --data-root "$DATA_ROOT" --out-dir "$BASELINE_ROOT/results/single/daac_default" \
  --daac-prefilter true --cpu-core 1 --trials 11 --warmups 2 \
  --skip-dynamic-delete --no-build --keep-build --no-clean
```

机器标识支持 920、hg、920B 等安全名称。不同引擎和配置使用不同 out-dir；已有 raw_trials.csv 时拒绝覆盖。

若服务器环境预检失败，应先按错误信息调整环境。功能排查时可临时加 `--no-strict-env`；该设置应记录并与正式性能基线区分。

Daachorse 的 true/false 仅控制 block 预过滤。stream 始终使用真正 stepper，不使用 slice 预过滤；stream-full 仍逐 query reset，再扫描完整 payload。外部引擎的 Megascan 专用 block/stream 性能 gate 标为 NOT_APPLICABLE，但两种模式的正确性分别校验。

## 8. 整机性能矩阵

先根据 lscpu 确定 CPU 列表，再为所有引擎使用同一列表。下面的 full 是原有单进程共享数据库模式，不是四进程吞吐相加。

```sh
export CPU_LIST=1-95

for engine in megascan dpdk_hash daachorse; do
  "$DEMO" 920hg full --machine 920B --engine "$engine" \
    --data-root "$DATA_ROOT" --out-dir "$BASELINE_ROOT/results/full/$engine" \
    --cpu-list "$CPU_LIST" --trials 11 --warmups 2 \
    --dpdk-mem-mb 8192 --daac-prefilter false \
    --skip-accombo --skip-dynamic-delete --no-build --keep-build --no-clean
done
```

默认 full 的 numactl interleave、SMT、governor 等要求保持原行为。单核与整机不要混用结果目录。四 NUMA 各持一份数据库的多进程部署，需要外部统一计时协调，本次没有实现该 barrier。

每个 worker 每轮扫描完整 corpus 一遍，只错开起始位置。因此总 query 数为 workers×200000；每轮 payload 字节为该数乘以 16 或 560。trials=11 是 11 次独立计时，不会把每轮 query 数再乘 11。当前没有新增自动延时或 K 次 query loops。

## 9. 汇总及跨引擎对比

正式 single/full 会自动生成 summary.csv。需要重做汇总时：

```sh
"$DEMO" 920hg summarize --out-dir "$BASELINE_ROOT/results/single/dpdk"
```

按相同机器、输入、workload 和 worker 配置比较：

```sh
for candidate in dpdk daac_plain daac_default; do
  "$DEMO" 920hg compare-engines \
    --baseline-result "$BASELINE_ROOT/results/single/megascan/summary.csv" \
    --engine-result "$BASELINE_ROOT/results/single/$candidate/summary.csv" \
    --output "$BASELINE_ROOT/results/single/${candidate}_vs_megascan.csv"
done
```

整机对应将 single 路径改成 full，并使用实际的目录名 dpdk_hash / daachorse。

比较列 `engine_over_megascan_query_ops` = 外部 QPS / Megascan QPS，大于 1 表示外部引擎更快。吞吐比同理；compile_ns 是建库耗时，应按绝对时间评估。匹配数或 ID 数不一致时标 FAIL，而不是作为有效性能优势。

raw CSV 在原字段后追加 engine、engine_version、engine_config、dpdk_mem_mb、runtime_init_ns。summary 按引擎/版本/配置/worker/CPU 分组，旧 CSV 默认视为 Megascan。旧 schema 的 raw 文件不能直接追加新行。原始指标保留绝对数值，比例只放在对比表。

同一目录包含不同引擎的 raw 行时，summarize 也会输出 engine_vs_megascan.csv。跨目录比较前仍须人工确认规则/corpus 校验值一致；字段配对不替代数据指纹核对。

## 10. 计时、内存和能力边界

- 查询计时继续使用原 worker pool 和 CLOCK_MONOTONIC_RAW。文件加载、EAL 初始化、建库、worker/scratch/stream 创建、正确性检查和预热均在查询计时外。
- runtime_init_ns 单列 EAL 初始化。compile_ns 包含规则插入/自动机构建，不是源码编译时间；一次建库值不能当成多次独立建库的 p50。
- DPDK 使用 scalar lookup_data、entries=N、flags=0、seed=0，所有规则必须成功插入。default 的实际 CRC/Jenkins 选择记录在 engine_config。
- dpdk-mem-mb 是每个进程预留的 EAL 池，不是表实际内存；9000 万规则需要足量空间。rss_compile_growth_kb 在 EAL 初始化后取基线，因此排除初始池提交，也不是进程峰值。
- 当前普通页 EAL 参数固定为 --no-huge --no-shconf --no-pci --no-telemetry --iova-mode=va；24.11 不叠加 --in-memory 或 --socket-mem。NUMA 驻留仍取决于进程内存绑定，应检查 numa_maps/numastat。
- Daachorse 返回完整重叠命中的原始 ID，每次 scan 按 ID 去重；ac_on_combo 会过滤组合规则并清除原子 QUIET，按 expected_candidates 校验。
- 默认构建保持无外部依赖。只有显式开启相应 CMake 选项才编译/链接外部库，缺依赖或版本不符会明确报错。

## 11. 补充执行说明

- `megascan_demo benchmark` 的例子用于功能检查和单 case 排查；正式性能采用 `920hg single/full` 构建的独立 Release benchmark。
- `quick` 选择 DPDK HASH 时，需指定 `--algorithm hash --rule-count 5000000` 等真实存在于 manifest 的 HASH 规模，避免沿用普通 AC 的默认 500000。
- 两次运行之间不要修改核心库或适配层；变更源码后重新构建并使用新的输出目录。

整机结果的对比命令为：

```sh
for candidate in dpdk_hash daachorse; do
  "$DEMO" 920hg compare-engines \
    --baseline-result "$BASELINE_ROOT/results/full/megascan/summary.csv" \
    --engine-result "$BASELINE_ROOT/results/full/$candidate/summary.csv" \
    --output "$BASELINE_ROOT/results/full/${candidate}_vs_megascan.csv"
done
```

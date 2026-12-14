### KTest测试框架：

#### 1、整体介绍

KTest测试框架内部支持gtest、cunit两种测试框架，用户可在`test/CMakeLists.txt`中指定具体采用何种框架。当前Megascan使用cunit。

具体测试代码可参考`test/src/ut`目录中的现有用例。

用户使用框架时可修改项均在`test/CMakeLists.txt`中通过注释指出，用户可参考修改。

#### 2、编译

前提：

1. 首先保证源码已编译完成。
2. openEuler可通过`sudo dnf install -y python3 CUnit-devel`安装测试依赖。
3. 如果环境中没有`CUnit-devel`软件包，可从CUnit上游源码构建，并确保CUnit头文件和库能够被`test/CMakeLists.txt`找到。

    ```text
    python3 build.py [target] [release/debug/clean] [cover/asan/tsan]
    cover：覆盖率
    asan：内存检测（暂未开启）
    tsan：线程竞争检测（暂未开启）
    ```

    `target`不指定时默认编译全部目标，也可指定`testdemo_ut`或`megascan_demo`。

```bash
cd test
python3 build.py debug
```

#### 3、运行

```bash
cd ./build/bin/
./testdemo_ut
```

#### 4、覆盖率

保证源码先编译完成，并安装`lcov`和`genhtml`。返回`Megascan/test`目录后执行：

```bash
python3 build.py testdemo_ut debug cover
```

报告生成位置为`build/cover/lcov_result`目录，可打开其中的`index.html`查看覆盖率报告。

#### 5、运行demo

返回`Megascan/test`目录后执行：

```bash
./build/bin/megascan_demo --help
```

API参数化调用、session流程和920/HG测试方法请参见[《Demo使用说明》](./demo/README.md)。

#### 6、HASH优化回归UT

从`b974aa3`开始的改动已有适配层集成测试、8个Daachorse Rust单元测试，
以及`test_hash_optimized`、`test_hash_mutable`两个独立C回归程序。
这些C程序现已注册到CTest，并由UT CI自动构建和执行。
新增的`SuiteHashApi`包含12个常规CUnit用例，通过`testdemo_ut`执行。

| 测试入口 | 主要覆盖 |
| --- | --- |
| `SuiteHashApi` | API参数和生命周期、CRC32C标准向量及非对齐输入、完整批量掩码、只读输入所有权、容量提示、二级桶分布、数据库编译失败恢复 |
| `hash_optimized` | 只读构建、重复key、碰撞、1～64批量查询、冻结、多读者和分配失败 |
| `hash_mutable` | 1～16字节key、墓碑与扩容、预分配失败回退、大批量失败前缀、保护页、分配失败回滚、并发历史与模型校验 |
| `baseline_adapter` | C适配层参数与未启用引擎、DPDK别名及批量查询、Daachorse QUIET/组合过滤、预过滤开关和独立流状态 |
| `baseline_daachorse_rust` | Rust适配器的8个UT；仅启用Daachorse时注册 |

在Linux仓库根目录构建独立UT，无需安装DPDK、Rust或CUnit：

```bash
cmake -S . -B test/build/hash_regression_ut \
  -DCMAKE_BUILD_TYPE=Debug -DMS_BUILD_BASELINE_BENCHMARK=ON -DBUILD_TESTING=ON
cmake --build test/build/hash_regression_ut --target ms_regression_tests --parallel 4
ctest --test-dir test/build/hash_regression_ut -L unit --output-on-failure --no-tests=error
```

未启用可选引擎时，C适配层UT会检查对应的`MS_NOT_SUPPORTED`路径，并输出
依赖专属用例的`SKIP`提示。启用真实引擎后，这些用例也会执行。在上面的
配置命令中按需增加：

```text
-DMS_ENABLE_DPDK_BASELINE=ON -DMS_DPDK_EXPECTED_VERSION=24.11.0
-DMS_ENABLE_DAACHORSE_BASELINE=ON
```

依赖安装方法见[基线引擎说明](./demo/BASELINE_ENGINES.md)。Cargo UT使用
`--locked --offline`，复用构建适配器时下载的依赖。

安装CUnit开发包后，继续运行完整CUnit套件。以下步骤使用独立构建目录，
不调用会清理整个`test/build`目录的`build.py`：

```bash
export LIBRARY_PATH="$PWD/output/lib${LIBRARY_PATH:+:$LIBRARY_PATH}"
export LD_LIBRARY_PATH="$PWD/output/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
cmake -S test -B test/build/hash_cunit_ut -DBUILD_TESTING=ON
cmake --build test/build/hash_cunit_ut --target testdemo_ut --parallel 4
./test/build/bin/testdemo_ut
```

确认CUnit的`Run Summary`中`tests`、`asserts`的`failed`均为0，且没有
未执行用例；该程序固定返回0，不能只依据进程退出码判定成功。
这些测试只断言功能正确性，不设吞吐或耗时阈值。

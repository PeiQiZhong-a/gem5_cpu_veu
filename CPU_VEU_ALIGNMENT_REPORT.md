# gem5 CPU/VEU 与 Mikui RTL VCS 拍数对齐报告

生成日期：2026-09-01（Asia/Shanghai）

## 1. 最终结论

本轮目标已经完成并通过实际双仿真验证：

- CPU 混合指令用例在 RTL VCS 与 gem5 中共有 11 条退休事件；以第一条退休为锚点后，10 个相邻退休间隔全部一致，`mismatches=0`。
- gem5 与 RTL 的整条 CPU 退休序列只存在固定的 17 拍启动偏移，该偏移来自两套仿真的外层复位/测试平台起点；对 gem5 周期统一加 17 后，11 个退休周期与 RTL 逐项完全相等。
- 简单 VEU 用例为 `vadd vector, VLEN=128, mask=0xffff`。从 CPU 发起指令到目标 SRAM 实际写回，RTL 和 gem5 都是 13 拍。
- VEU 的 5 个端到端边界指标全部一致，最终 16 字节目标数据全部为 `0xfe`，软件检查寄存器 `x10=0`。
- gem5 VEU 使用 RTL timing profile：`profile_hits=1`、`profile_fallbacks=0`，没有使用 fallback 时序。
- 最终 `-j8` 全目标构建成功；3 个定向测试程序共 38 项测试全部通过。
- 没有修改 `/home/zly/work/mikui` 中的 RTL 或原测试平台；VCS 使用原有 `top_mikui_dma_tb`。所有新增代码、辅助脚本和数据都位于 `/home/zly/work`。

结论适用范围是本报告中的 CPU 混合路径和一个 VEU VADD-128 端到端用例。它证明了本次目标涉及的乘法、DBUS load/store、taken branch、除法，以及 CPU→VEU→SRAM 写回路径的拍数对齐；不把该结果扩展声称为全 ISA 或全部 VEU 操作矩阵验证。

## 2. 工程身份与仿真环境

| 项目 | 值 |
|---|---|
| gem5 工程 | `/home/zly/work/gem5_cpu_veu` |
| gem5 基线提交 | `65c0bbbd47c39d18d0c6709d4f89dba62782fdcd` |
| gem5 版本输出 | `25.1.0.1` |
| RTL 工程 | `/home/zly/work/mikui` |
| RTL 提交 | `e7c05d066fd5bc52f7ec1f31d53d8c5cef5651a8` |
| RTL top | `top_mikui_dma_tb` 实例化 `dut_mikui_dma` |
| crossbar | `crossbar_mi_full` |
| SRAM beat | 128 bit / 16 byte |
| CPU 时钟 | 100 MHz，10 ns/拍 |
| 构建并行度 | 固定 `-j8` |
| 编译器 | GCC 8.5.0 |
| 构建 Python | 工作区内 Python 3.9.6 |

RTL 工作区当前存在此前已有的未跟踪补测目录，但本轮未改动它们；RTL 提交号仍与交接手册要求完全一致。

## 3. CPU 对齐用例

### 3.1 指令序列

| PC | 指令 | 覆盖目的 |
|---|---|---|
| `0x00` | `addi x1,x0,7` | 普通整数指令 |
| `0x04` | `addi x2,x0,6` | 普通整数指令 |
| `0x08` | `mul x3,x1,x2` | 乘法器拍数 |
| `0x0c` | `lui x4,0x20010` | 构造 stack SRAM 地址 |
| `0x10` | `sw x3,0(x4)` | DBUS 写 |
| `0x14` | `lw x5,0(x4)` | DBUS 读 |
| `0x18` | `beq x5,x3,+8` | taken branch 与重定向取指 |
| `0x1c` | wrong-path `addi` | 必须被冲刷，不退休 |
| `0x20` | target `addi` | 分支目标 |
| `0x24` | `divu x6,x3,x1` | 除法器路径 |
| `0x28` | `addi x10,x0,0` | 软件成功码 |
| `0x2c` | `ebreak` | 仿真结束 |

指令定义文件：[`instructions.csv`](/home/zly/work/gem5_cpu_veu/test_by_agent/cpu_rtl_alignment/results/cpu_mix/instructions.csv)

### 3.2 最终逐退休拍数

RTL 周期由 VCS FSDB 的 10 ns CPU 上升沿采样；gem5 周期来自 `cycle_trace.log`。比较器以第一条退休为锚点，并比较每一对相邻退休的拍数差。

| PC | RTL 周期 | gem5 周期 | RTL 间隔 | gem5 间隔 | 结果 |
|---|---:|---:|---:|---:|---|
| `0x00000000` | 26 | 9 | — | — | ANCHOR |
| `0x00000004` | 27 | 10 | 1 | 1 | PASS |
| `0x00000008` | 31 | 14 | 4 | 4 | PASS |
| `0x0000000c` | 32 | 15 | 1 | 1 | PASS |
| `0x00000010` | 35 | 18 | 3 | 3 | PASS |
| `0x00000014` | 38 | 21 | 3 | 3 | PASS |
| `0x00000018` | 39 | 22 | 1 | 1 | PASS |
| `0x00000020` | 44 | 27 | 5 | 5 | PASS |
| `0x00000024` | 49 | 32 | 5 | 5 | PASS |
| `0x00000028` | 50 | 33 | 1 | 1 | PASS |
| `0x0000002c` | 51 | 34 | 1 | 1 | PASS |

每一行均满足 `RTL 周期 = gem5 周期 + 17`，因此锚定后的绝对退休序列和相邻间隔都完全一致。

机器可读结果：[`retire_comparison.csv`](/home/zly/work/gem5_cpu_veu/test_by_agent/cpu_rtl_alignment/results/cpu_mix/retire_comparison.csv)

### 3.3 CPU 偏差根因与修改

1. 乘法器少 1 拍

   RTL `Multiplier.sv` 从 state 0 接收，经过 state 1、2，在 state 3 才 ready。gem5 原先只配置 2 个 stalled EX 周期，导致 `mul` 少 1 拍。将 `MultiplierLatencyCycles` 从 2 改为 3 后，`mul` 的相邻退休间隔变为 RTL/gem5 均为 4 拍。

2. DMA 版本 DBUS 错用了旧的有状态 32→128 转换模型

   当前 `dut_mikui_dma` 使用的 `sram_converter_32to128.sv` 是组合式数据/地址/strobe 映射；gem5 原实现仍让 DMA 拓扑经过旧 FSM 等待流程，使每次 `sw/lw` 多 3 拍。DMA 拓扑现直接进行当前 RTL 的组合式 32→128 映射，同时保留非 DMA 拓扑的旧模型行为。

3. DBUS 响应取错了时钟沿相位

   RTL 的 SRAM ack 在请求采样沿寄存更新，物理上经历 1 个注册边沿。gem5 初步修复后仍读取 crossbar 时钟沿之前的响应，因而又多等待 1 拍。最终改为读取该次 `clock()` 后的寄存输出，CPU 在下一拍看到响应，与 RTL 一致。最终 `sw` 和 `lw` 都由 4 拍修正为 3 拍。

4. taken branch 重定向取指早 1 拍

   RTL 在分支重定向沿先更新 IBU 地址，重定向 IBus 请求在下一沿才出现；gem5 原先允许 redirect 与新请求同一步发生。现禁止 redirect 当步发请求，并在下一步发出目标地址请求。分支到目标退休间隔最终均为 5 拍。

## 4. VEU VADD-128 端到端验证

### 4.1 用例与功能结果

- 操作：vector `vadd`
- VLEN：128 bit，1 个 16-byte chunk
- mask：`0xffff`
- source set：`src1+src2`
- source1：16 字节 `0xfd`
- source2：16 字节 `0x01`
- 期望/实际目标：16 字节 `0xfe`
- 最终软件检查：`x10=0`
- RTL VCS：`Error Count: 0`、`ALL TESTS PASSED`
- gem5：`status=PASS`、`profile_hits=1`、`profile_fallbacks=0`

功能验证结果：[`verify.json`](/home/zly/work/gem5_cpu_veu/test_by_agent/cpu_rtl_alignment/results/veu_vadd_128/gem5/verify.json)

### 4.2 RTL 边沿

| 事件 | RTL 时间 | 相对 Creq |
|---|---:|---:|
| CPU `csr_vestart` 首次出现 | 475 ns | -1 拍 |
| Creq（`vestart && ready`） | 485 ns | 0 拍 |
| crossbar lock start | 495 ns | 1 拍 |
| source1 read request | 535 ns | 5 拍 |
| source2 read request | 545 ns | 6 拍 |
| destination write request | 595 ns | 11 拍 |
| destination SRAM commit | 605 ns | 12 拍 |
| crossbar lock finish | 645 ns | 16 拍 |

原始边沿摘要：[`rtl_edge_summary.csv`](/home/zly/work/gem5_cpu_veu/test_by_agent/cpu_rtl_alignment/results/veu_vadd_128/rtl_edge_summary.csv)

### 4.3 RTL 与 gem5 拍数比较

| 指标 | RTL | gem5 | 结果 |
|---|---:|---:|---|
| CPU 发指令 → SRAM commit | 13 | 13 | PASS |
| Creq → SRAM commit | 12 | 12 | PASS |
| Creq → write request | 11 | 11 | PASS |
| Creq → lock start | 1 | 1 | PASS |
| Creq → lock finish | 16 | 16 | PASS |

机器可读结果：[`timing_comparison.csv`](/home/zly/work/gem5_cpu_veu/test_by_agent/cpu_rtl_alignment/results/veu_vadd_128/timing_comparison.csv)

gem5 VEU 的对应事件为：operation start 31、lock start 32、write request 42、SRAM commit 43、lock finish/operation finish 47。CPU 请求在 Creq 前 1 拍，因此 CPU issue 30 到 SRAM commit 43 正好为 13 拍。

## 5. 修改文件

### 5.1 时序与功能源码

- `src/brs/pipeline/stage_ex.cc`
  - 乘法器 stalled EX 周期从 2 调整为 3。
- `src/brs/pipeline/frontend_fetch_unit.cc`
  - redirect 当步不再发 IBus 请求，目标请求延后一沿。
- `src/brs/memory/npu_lpnpu_mikui_memory_model.hh`
  - 保存 DMA DBUS word offset 和读写类型。
- `src/brs/memory/npu_lpnpu_mikui_memory_model.cc`
  - DMA 拓扑使用组合式 32→128 映射；DBUS 使用 crossbar 本次时钟沿之后的寄存响应；非 DMA 拓扑不变。

### 5.2 回归测试

- `src/brs/pipeline/pipeline_rv32m.test.cc`
  - 乘法 stalled 周期期望更新为 3。
- `src/brs/pipeline/frontend_fetch_unit.test.cc`
  - 新增 redirect 下一沿发请求测试。
- `src/brs/memory/npu_lpnpu_mikui_memory_model.test.cc`
  - 新增 DMA 组合宽度转换和一次注册边沿响应测试。

### 5.3 本工作站构建兼容性

- `site_scons/gem5_scons/defaults.py`
  - 将 `PYTHONHOME` 传入 SCons 子环境，以使用工作区内 Python 3.9。
- `SConstruct`
  - GCC 8 构建时链接 `stdc++fs`，解决该版本 `std::filesystem` 的链接符号问题。

### 5.4 辅助脚本与采集目录

新增目录：[`test_by_agent/cpu_rtl_alignment`](/home/zly/work/gem5_cpu_veu/test_by_agent/cpu_rtl_alignment)

其中包含 CPU 用例生成、RTL firmware 转换、gem5 `-j8` 构建、双用例运行、CPU 退休比较、VEU 功能检查、VEU 端到端比较脚本，以及所有 VCS FSDB/CSV/log 和 gem5 trace/stats/log。

本轮没有新增或修改 RTL testbench。VCS 可执行文件由原 `top_mikui_dma_tb` 构建并保存在数据目录中。

## 6. 构建与测试结果

### 6.1 最终 `-j8` 构建

最终构建目标：

```text
build/RISCV/gem5.opt
build/RISCV/brs/brs_pipeline_rv32m.test.opt
build/RISCV/brs/brs_npu_lpnpu_mikui_memory_model.test.opt
build/RISCV/brs/brs_frontend_fetch_unit.test.opt
```

构建退出码为 0，SCons 报告 `done building targets`。完整日志：[`gem5_build_j8.log`](/home/zly/work/gem5_cpu_veu/test_by_agent/cpu_rtl_alignment/results/gem5_build_j8.log)

GCC 8 版本提示、缺少 tcmalloc/HDF5/capstone/protoc 均为非致命可选能力警告，不影响本次目标和测试结果。

### 6.2 单元测试

| 测试程序 | 结果 |
|---|---:|
| RV32M pipeline | 11/11 PASS |
| NPU/LPNPU Mikui memory model | 7/7 PASS |
| frontend fetch unit | 20/20 PASS |
| 合计 | 38/38 PASS |

日志目录：[`results/unit_tests`](/home/zly/work/gem5_cpu_veu/test_by_agent/cpu_rtl_alignment/results/unit_tests)

### 6.3 代码完整性

- `git diff --check`：PASS，无空白符错误。
- gem5 基线提交号未变化，修改保持为未提交工作区差异，便于审查。
- RTL 工程提交号未变化，没有产生 tracked RTL/TB 修改。

## 7. 复现命令

所有命令均从 `/home/zly/work/gem5_cpu_veu` 执行。

### 7.1 构建（固定 `-j8`）

```bash
test_by_agent/cpu_rtl_alignment/build_gem5.sh \
  build/RISCV/gem5.opt \
  build/RISCV/brs/brs_pipeline_rv32m.test.opt \
  build/RISCV/brs/brs_npu_lpnpu_mikui_memory_model.test.opt \
  build/RISCV/brs/brs_frontend_fetch_unit.test.opt
```

### 7.2 gem5 CPU 与 VEU 仿真

```bash
test_by_agent/cpu_rtl_alignment/run_gem5_alignment.sh
```

### 7.3 CPU 拍数比较

```bash
env PYTHONHOME=/home/zly/work/.deps/python39/root/usr \
  LD_LIBRARY_PATH=/home/zly/work/.deps/python39/root/usr/lib64 \
  /home/zly/work/.deps/python39/root/usr/bin/python3.9 \
  test_by_agent/cpu_rtl_alignment/compare_retire.py \
  --rtl-trace test_by_agent/cpu_rtl_alignment/results/cpu_mix/rtl_retire_sampled.csv \
  --gem5-trace test_by_agent/cpu_rtl_alignment/results/cpu_mix/gem5/cycle_trace.log \
  --out test_by_agent/cpu_rtl_alignment/results/cpu_mix/retire_comparison.csv
```

预期输出：

```text
common_retire_events=11 mismatches=0 status=PASS
```

### 7.4 VEU 功能与拍数比较

功能检查预期：

```text
status=PASS profile_hits=1 fallbacks=0 errors=0
```

端到端比较预期：

```text
timing_mismatches=0
rtl_final_words=fefefefe:fefefefe:fefefefe:fefefefe
functional=PASS status=PASS
```

完整参数已固化在本目录的 `verify_single_veu.py`、`compare_veu_e2e.py` 及结果 metadata 中。

## 8. 数据位置

### CPU

- 结果目录：[`results/cpu_mix`](/home/zly/work/gem5_cpu_veu/test_by_agent/cpu_rtl_alignment/results/cpu_mix)
- RTL FSDB：[`alignment.fsdb`](/home/zly/work/gem5_cpu_veu/test_by_agent/cpu_rtl_alignment/results/cpu_mix/alignment.fsdb)
- RTL 退休采样：[`rtl_retire_sampled.csv`](/home/zly/work/gem5_cpu_veu/test_by_agent/cpu_rtl_alignment/results/cpu_mix/rtl_retire_sampled.csv)
- RTL CPU 总线采样：[`rtl_cpu_bus_posedge.csv`](/home/zly/work/gem5_cpu_veu/test_by_agent/cpu_rtl_alignment/results/cpu_mix/rtl_cpu_bus_posedge.csv)
- RTL 日志：[`sim_cpu_mix.log`](/home/zly/work/gem5_cpu_veu/test_by_agent/cpu_rtl_alignment/results/cpu_mix/sim_cpu_mix.log)
- gem5 周期日志：[`cycle_trace.log`](/home/zly/work/gem5_cpu_veu/test_by_agent/cpu_rtl_alignment/results/cpu_mix/gem5/cycle_trace.log)
- 最终比较：[`retire_comparison.csv`](/home/zly/work/gem5_cpu_veu/test_by_agent/cpu_rtl_alignment/results/cpu_mix/retire_comparison.csv)

### VEU

- 结果目录：[`results/veu_vadd_128`](/home/zly/work/gem5_cpu_veu/test_by_agent/cpu_rtl_alignment/results/veu_vadd_128)
- RTL FSDB：[`rtl_veu_vadd.fsdb`](/home/zly/work/gem5_cpu_veu/test_by_agent/cpu_rtl_alignment/results/veu_vadd_128/rtl_veu_vadd.fsdb)
- RTL 边沿摘要：[`rtl_edge_summary.csv`](/home/zly/work/gem5_cpu_veu/test_by_agent/cpu_rtl_alignment/results/veu_vadd_128/rtl_edge_summary.csv)
- RTL 目标 SRAM 采样：[`rtl_destination_mem.csv`](/home/zly/work/gem5_cpu_veu/test_by_agent/cpu_rtl_alignment/results/veu_vadd_128/rtl_destination_mem.csv)
- RTL 日志：[`rtl_sim.log`](/home/zly/work/gem5_cpu_veu/test_by_agent/cpu_rtl_alignment/results/veu_vadd_128/rtl_sim.log)
- gem5 VEU 事件：[`veu_trace.csv`](/home/zly/work/gem5_cpu_veu/test_by_agent/cpu_rtl_alignment/results/veu_vadd_128/gem5/veu_trace.csv)
- gem5 统计：[`stats.txt`](/home/zly/work/gem5_cpu_veu/test_by_agent/cpu_rtl_alignment/results/veu_vadd_128/gem5/stats.txt)
- 功能验证：[`verify.json`](/home/zly/work/gem5_cpu_veu/test_by_agent/cpu_rtl_alignment/results/veu_vadd_128/gem5/verify.json)
- 最终拍数比较：[`timing_comparison.csv`](/home/zly/work/gem5_cpu_veu/test_by_agent/cpu_rtl_alignment/results/veu_vadd_128/timing_comparison.csv)

## 9. 最终状态

```text
CPU retire timing:       PASS (11 events, 10/10 deltas matched)
CPU anchored sequence:   PASS (constant offset 17, all rows exact)
VEU functional result:   PASS (16 bytes 0xfe, x10=0)
VEU end-to-end timing:   PASS (5/5 metrics matched)
VEU profile selection:   PASS (hits=1, fallbacks=0)
Directed unit tests:     PASS (38/38)
Final gem5 -j8 build:    PASS
```

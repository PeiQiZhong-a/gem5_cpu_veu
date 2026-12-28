# 应龙 SAU CPU 驱动回归

2026-12-22 · [122 组验收清单](acceptance.csv) · [网络和压力测试](network/README.md) · [INT16 和 ABTD](arithmetic/README.md) · [转置和加法](transform/README.md) · [SAU 和 VEU 混合链](mixed/README.md)

**从 gem5 工程根目录执行 `bash util/brs/yinglong_sau/network/check.sh all` 可运行完整离线回归。** 下方 `run.py` 是原有单算子入口。完整回归中的 112 组正常功能和 10 组原生模式诊断采用不同判据。诊断重现实测行为时脚本成功，详情见[交接说明](../../../交接说明.md)。

本次以 `npu_lpnpu-yinglong-develop-test` 为基准。仅当核对硬件源码或重编固件时，才需要将 `LPNPU_HOME` 设为本机应龙工程的绝对路径。执行 `python3 util/brs/yinglong_sau/check_source.py --rtl "$LPNPU_HOME"` 可核对 [240 个 RTL 构建输入及 7 个固件依赖](yinglong_sources.json)。若保留了本轮原始 VCS 构建目录，可加 `--original-build` 指向它核对 5 个制品。全新构建时制品哈希可随环境而异。

[实测报告](../../../SAU对拍报告.md) · [48 组汇总](summary.csv) · [116 条命令](commands.csv) · [37 组启动测试](boot.csv) · [状态切换覆盖测试](coverage/README.md)

所有命令在仓库根目录执行。默认使用 `build/SAU/gem5.fast`。离线回归只用 Python 标准库，已用 Python 3.6 和 3.8 验证。

## 运行已保存的波形对拍

```bash
python3 util/brs/yinglong_sau/run.py --diagnostics
```

默认运行 42 组正常用例。`--diagnostics` 另跑 4 组算术诊断和 2 组 PE 模式位探测。可用 `--case` 指定用例。验收时使用 `--strict` 要求所有所选用例状态均为 `PASS`，否则返回非零退出码。

```bash
python3 util/brs/yinglong_sau/run.py --strict
python3 util/brs/yinglong_sau/run.py --case ordinary breuse tretain conv_pipe dw5 dw_split pw64
python3 util/brs/yinglong_sau/test_boot.py
```

每个用例运行三遍 gem5。先用 `timing-baseline` 复现硬件选路，再用 `timing` 对照候选修正。两次均启用 `--yinglong-boot`，由 CPU 执行 ROM 并配置 DMA。最后用 `timing` 跳过 ROM，直接从应用入口冷启动作对照。输出在 `build/yinglong_sau/` 下，可以用 `--out` 改目录。

- `summary.csv` 给出驱动计数、命令数、读写次数、镜像 SHA256、错误字节数和两端的入口状态。`rtl_boot_cycles` 和 `gem5_boot_cycles` 从第一次 ROM 取指计到应用入口。`dma_beats` 是 128 位写入总数，`dma_done` 是各次搬运完成时相对 ROM 首次取指的拍数。`cold_diff` 列出跳过 ROM 后有差异的事件类别。`commands.csv` 给出相对应用入口的命令起止拍和 RTL 绝对时间，单位为 ps。
- 每组的 `timing-baseline/bus.csv`、`timing/bus.csv`、`cold/bus.csv` 保存应用执行事件，`gem5.log` 保存诊断信息。需要首处差异时，查看运行终端输出。
- `PASS` 要求两端算术、入口状态、驱动计数和采样事件均一致。`RTL_GOLDEN_DIFF` 标出 RTL 与独立参考值不同的直接 CSR 配置。基线必须逐拍复现 RTL，候选修正必须通过算术校验、驱动计数、起止拍、busy、读事件、结果有效、CSR 及写回时刻、地址和掩码检查。`RTL_GEMM_PATH` 仅验证 `pe2` 和 `pe3` 在当前直接配置下复现了普通矩阵乘。两类诊断均不计入正常通过。回归失败显示 `FAIL` 并以非零状态退出。
- `reference/*.json.gz` 包含应用指令字节、入口实测值和 VCS 波形事件。离线回归重新生成输入和数学参考值，并校验 IMEM 与 DMEM 拼接后的 SHA256。gem5 不读取参考事件、波形延时或实测入口状态。CPU 固件只在 SAU 完成后读取参考缓冲区验算。

## 构建 gem5

已验证 GCC 11、Python 3.8、SCons 4.8.1。使用 gem5 所需的开发库和对应 Python 环境。新增的 `build_opts/SAU` 关闭系统 ISA、Ruby 和 SystemC，BRS 自带的 CPU 仍执行固件指令。

```bash
python3 -m SCons defconfig build/SAU build_opts/SAU --ignore-style
python3 -m SCons build/SAU/gem5.fast -j8 --ignore-style
```

若只更新了 C++，执行第二条即可。已有其他构建时可用 `--gem5 /path/to/gem5.fast` 指定可执行文件。

## 重新编译固件及 RTL

离线回归不需要应龙工程。要重跑硬件仿真，请将下方示例路径替换为应龙工程的绝对路径。需要支持 `+xkl` 的 Kuiloong clang/clang++ 和 llvm-objcopy。使用应龙工程的仿真环境和 VCS、Verdi 许可证。本次使用 VCS T-2022.06-SP2 和 Verdi T-2022.06。已载入环境时，可执行以下命令。

```bash
export LPNPU_HOME=/path/to/npu_lpnpu-yinglong-develop-test
rtl_build="$PWD/build/yinglong_rtl64"
make -C "$LPNPU_HOME/sim/vcs/script/case_sau_regress" compile_inc \
    BUILD_DIR="$rtl_build" SAU_SRAM_KB=64
make -C "$LPNPU_HOME/tools/npi_fsdb_probe"
python3 util/brs/yinglong_sau/run.py --rtl "$LPNPU_HOME" \
    --rtl-build "$rtl_build" --out build/yinglong_live --diagnostics
SAU_PROBE_FEEDER=1 python3 util/brs/yinglong_sau/run.py --rtl "$LPNPU_HOME" \
    --rtl-build "$rtl_build" --out build/yinglong_diag --case wide_diag abtd_diag
```

`--recompile` 单独重编固件并对照保存的参考波形，镜像变化会拒绝比较。`--waves build/yinglong_live` 可对已采集的目录重新编译固件、检查镜像并重算对拍。实时运行生成的参考数据放在输出目录的 `reference/`，不会改动随项目提供的参考数据。

本次 RTL 构建清单记录的 `rtl_sha256` 是 `b352e2c5895fd1dcf32763a1267c72125f4643ca0cfa1b3230e0e93b19e80cec`。原始对拍使用本地工作区快照 `cb1c90d817bd2baa442f0465e543fdd5cca5f992`。GitHub 上的集成基线为 `d4399bd`。

## 计数和比对规则

1. `cases.py` 生成定种子输入、独立标量参考和镜像。`firmware.cc.in` 的驱动调用在两次 `mcycle` 读取之间。输出区初值为 `0xa5`，位于参考区之后。CPU 通过 DBus 写入周期差、错误字节数，最后对 `0x4001e004` 写 2 表示成功，写 4 表示失败。
2. `rtl.sh` 配合 `wave.tcl` 导出 FSDB，再用应龙的 `npi_fsdb_probe` 提取 39 个信号。`compare.py` 按 1,666 ps 时钟的上升沿采样，取沿前的值，同一时间的非阻塞赋值在下一沿可见。旧版 27 信号导出缺少 DBus 响应等字段，完整验收会拒绝，请按当前信号列表重新导出。复核旧波形时，`--out` 和 `--waves` 应指向不同目录。
3. 启动段从首次访问 ROM 地址 0 起算，比较 IBus 请求和返回指令、DBus 请求和返回数据、每拍 DMA 读写时间和载荷、写突发末拍、完成信号。首次访问 `0x29110008` 时核对两端沿前的 `btbu_i.r_write_pointer` 和 `csru_i.r_mcycle`，应用段在此重新从第 0 拍计数。手工指定的 `--boot-btb-index`、`--boot-mcycle` 仅供直接应用调试，与 `--yinglong-boot` 互斥。
4. 逐拍比较 IBus 请求、DBus 读写请求与写数据、CSR 握手和数据、启动、busy、A/B 有效、结果有效、完成。每笔 SAU 读在请求后第 3 拍比较完整返回值，每笔写按地址、掩码、数据核对。另检查 RTL 的 `flow_end` 到 `done` 间隔，以及 gem5 接受、返回和丢弃情况。对所有写回地址检查覆盖、重复和越界。
5. `--sau-trace bus.csv` 启用独立的紧凑记录，沿号是实际 CPU 活动沿，静默周期会略过。手工运行时要禁用 I-cache 并使用 `--mem-system rtl-dut-kui-tb`。单 bank 容量由 `--sau-sram-kb` 选择，默认 64，另支持 128、192、384、512。只有前 3 个 bank 有存储，64 和 128 的第 4 个端口保留地址译码。

## 自查与故障复现

完整回归先用 [check_acceptance.py](check_acceptance.py) 核对 122 组清单、镜像哈希、参考记录和逐命令表。批次列按随包清单核对，原始 FSDB 的采集日期只能在保留了仿真制品的机器上复核。每次运行都要求本轮生成非空轨迹。退出码异常、未生成新轨迹、缺少启动或应用事件组都会导致验收失败。核查范围包括写入最终状态的当拍。

使用 ROM 启动时，应用段按初始 DMEM、CPU 字节写和 SAU 写回重建 SRAM 内容，核对 CPU 读请求对应的 32 位返回值。混合链的 VEU 输出由后级 SAU 读取，[混合链脚本](mixed/mixed.py) 单独检查该数据和 VADD 的起止拍、长度与时序配置。跳过 ROM 的 cold 对照会省略只有响应的周期，仅用于原有的冷启动比较。

负测入口为 [test_integrity.py](test_integrity.py)、[test_checker.py](network/test_checker.py) 和 [test_mixed.py](mixed/test_mixed.py)。前两项需要先运行对应的 legacy 和 network 测试组，完整回归已包含这些步骤。

## 应用入口和冷启动

手动运行已生成的镜像时，可从项目根目录执行以下命令。取指、数据和状态日志写入 `build/pw64_manual`。

```bash
build/SAU/gem5.fast --outdir=build/pw64_manual configs/brs/run_pipeline_mini.py \
    --mem-system rtl-dut-kui-tb --sau-model timing-baseline --no-icache --yinglong-boot \
    --imem-image build/yinglong_sau/pw64/imem.bin --dmem-image build/yinglong_sau/pw64/dmem.bin \
    --max-cycles 500000 --sau-trace bus.csv
```

启用 `--yinglong-boot` 时默认选择 `timing-baseline`。CPU 从地址 0 执行 [188 字节 ROM](../../../configs/brs/yinglong_boot.bin)，取自应龙 `software/benchmarks/yinglong_boot/build/firmware.bin`，零填充到 4 KiB 后与 VCS 使用的 RCF 逐字节相同。[`yinglong_boot.py`](../../../configs/brs/yinglong_boot.py) 仅校验镜像边界。两份镜像装入 `0x60000000` 和 `0x60010000` 起始的 Flash。ROM 读取长度，写入 DMA 源地址、目的地址和长度，读 NEXT_ID 提交，轮询 STATUS，最后跳转应用。BTB 和计数器在执行中自然形成。

[`DutKuiMemoryModel`](../../../src/brs/memory/dut_kui_memory_model.cc) 对本测试台的 DMA 0 号流建模，按 128 位读入缓冲队列并逐拍写入 SRAM。突发、回压和完成时延由本地波形标定。仅覆盖启动使用的寄存器和访问方式，未验证通用 AXI 仲裁、多流并发或故障处理。使用 64 KiB 单 bank，代码按 16 字节对齐且不超过 4 KiB，数据按 32 字节对齐。37 组独立启动测试覆盖代码 240 至 2,048 字节，数据 640 至 65,536 字节。`test_boot.py` 执行 gem5，逐组检查 DMA 载荷、两次提交到完成的时长、应用首拍、计数器和 BTB 写指针。这些测试不计入功能用例。

## 定位证据

信号前缀 `D` 代表 `top_sau_regress_tb.u_dut.u_dut_kui`，`C` 代表 `D.RV_CORE_inst.Core_inst`。下列时间均为对应测试的 RTL 绝对时间。IFU 内部调试信号来自单独加深层次的 FSDB，常规回归保存接口事件和入口状态。

| 用例 | 信号和时间 | 对应逻辑 |
| --- | --- | --- |
| ordinary | `D.sau_crossbar_start` 在 1,290,317 ps 有效。1,403,605 和 1,405,271 ps 的 `D.sau_sram_enable=1`，`D.sau_sram_wstrb=0`，`D.sau_sram_addr=0x291207e0`。1,418,599 ps 时 `D.SAU_1_inst.data_A_valid=0`，`data_B_valid=1` | `hardware/src/sa_element/mem_addr.sv` 的 RUNNING 末地址分支会保持一拍。gem5 单独校验 B 尾拍 |
| breuse | 1,966,713 ps 的 `C.ifu_i.sc2if_stall=7`，`C.ifu_i.id2if_id_pc=0x29110140`，下一拍解除 | `hardware/src/spirit/Multiplier.sv` 在 `&r_state` 时 ready |
| conv3 / dw3 / pw64 | 分别在 2,146,641、1,428,595、1,900,073 ps 观察到 `C.ifu_i.sc2if_stall=7` 且 `C.ifu_i.w_new_btb_match=1` | `IFU.sv` 的 `w_if_pc` 在停顿时保持，`w_flush` 仍有效，`r_btb_match` 仍更新 |
| pw64 | 1,456,917 ps 时 `D.ibus_out_addr=0x29110008`，`C.btbu_i.r_write_pointer=2`，`C.csru_i.r_mcycle=781` | `BTBU.sv` 循环写入 4 个槽，同一 PC 多次命中时高编号优先。起始写位置会改变后续预测 |
| abdt | 从 1,291,983 ps 启动，到 1,406,937 ps 才开始读 B，1,676,829 ps 完成 | `sa_element/scheduler.sv` 的非零 trans_mode 进入 TRANSPOSE_LOAD，单指令需预读 A |
| wide | 1,801,779 ps 写 `0x29121000`，`D.sau_sram_wdata` 低 64 位为 `003200f3005e00c8`。写回的 1,024 个高字节均为零 | `sa_execute/sa_feeder.sv` 的 steer_logic 将结果送往 T2，直接 ABD 下 T1 没有高字节结果输入，宽位拼接仍读取 T1 |
| abtd | 1,358,623 ps 已见 `D.SAU_1_inst.data_B_valid` 单拍，接着在 1,416,933 至 1,468,579 ps 看到连续 32 拍。1,615,187 ps 首次写 `0x29120c00` | `scheduler.sv` 的 REUSE_LOAD 和 `sa_feeder.sv` 的 input_switch 决定输入选路。基线跟随实际选路，候选模型交换输入并调整转置调度 |
| wide_diag | `D.SAU_1_inst.u_trans2sa_top.trans2_inRow_en` 从 1,680,161 到 1,731,807 ps 共 32 拍，整条命令 `trans1_inRow_en` 为零。1,801,779 ps 的 `D.sau_sram_wdata[15:0]` 为 `0x0090` | `sa_feeder.sv` 的 `steer_logic` 只向 T2 送出低位，`combine_evenodd_optimal` 从 T1 取高位。预期 `0x0190` |
| abtd_diag | 1,418,599 到 1,470,245 ps，`D.SAU_1_inst.u_trans2sa_top.sa_en_i` 有效的 32 拍中 `input_switch_i` 均为 01 | `scheduler.sv` 将 `conv_reuse_flag` 固定为 1，在 REUSE_LOAD 选择 01。`sa_feeder.sv` 的 01 分支将转置器送至左侧，10 分支才送至上方 |
| pe2 / pe3 | 1,260,329 ps 时 `D.SAU_1_inst.csr_addr=0x206`，写入 `0x110080` 或 `0x1100c0`。1,565,207 ps 首次写回，32 笔写数据均和 ordinary 相同 | `SA_ENGINE.sv` 传递 op_mode，`SA_PE_array.sv` 的乘累加路径使用 shift_mode、keep_mode，未按 op_mode 2/3 另选运算 |
| 启动 240 / 4,096 字节 | `D.dbus_out_addr=0x4001a044` 的两次请求在 349,027 和 622,251 ps，`D.idma_stream_done_event` 在 452,319 和 1,093,729 ps 有效 | `yinglong_boot/boot.c` 两次提交并轮询。1,177,029 ps 请求应用入口，BTB 指针 0，mcycle 为 613 |
| 启动 752 / 65,536 字节 | 757,197 ps 提交第二次 DMA，8,109,255 ps 取应用入口，BTB 指针 1，mcycle 为 4,774 | ROM 的 0x6e 处比较长度与 64 KiB。刚好整段时不跳转，少一次 BTB 分配 |
| pw96 启动 | 第二次 DMA 的 `D.dma_rvalid && D.dma_rready` 在 1,561,875 ps 最后一次握手，1,586,865 ps 的 `D.dbus_in_rdata=0xa2`，1,591,863 ps 才有最后一次写握手 | 短尾突发在写回结束前读完。`idma_pkg::idma_busy_t` 的 r_dp_busy 随读进度清零，写通道和最终响应仍在等待 |

设置 `SAU_PROBE_FEEDER=1` 会增加 15 个内部信号，共提取 54 个信号。内部信号用于定位，常规比对仍按上述接口事件执行。`wide` 和 `abtd` 的输入布局是否属于目标硬件保证支持的组合，需要结合设计约定判断。

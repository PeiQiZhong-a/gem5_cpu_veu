# 应龙 SAU 状态切换覆盖

2026-12-15，基于 `324bb26` 中的 gem5 和本地应龙 RTL。以交接包列举的 17 个状态机、56 个状态、78 种非自环切换为统计范围。相同逻辑的 8 个宏行分别计数。

**CPU 正常下发时实测 56/56 个状态、68/78 种切换。** 交接包的 11 种缺口中，1 种由 CPU 程序命中，另外 10 种在模块定向测试中命中并完成 RTL 与 gem5 对照。模块注入不计入 CPU 覆盖率。

| 交接时缺失 | CPU 实测 | 模块验证与可达条件 |
| --- | --- | --- |
| 调度器 `46`，`TRANSPOSE_CLIP → D_OUT` | `a3`、`fsm_a2`、`fsm_queue` 各 2 次 | 无需注入，共 6 次 |
| 调度器 `05`，`IDLE → REUSE_LOAD` | 0 次 | 从复位不可达。仅在测试台把指令状态置为 `INS_LOOP`，两端自行转到 `REUSE_LOAD` |
| 调度器 `15`，`FIRST_LOAD → REUSE_LOAD` | 0 次 | 满足下述计数与配置约束时不可达。在 `FIRST_LOAD` 中把 `flow_times_i` 从 1 改成 2，两端均命中 |
| 宏行 0–7 各自的 `02`，`IDLE → STREAMING` | 8 行均为 0 次 | 满足下述输出约束时不可达。让各行的 `token_i` 与 `final_array_done` 同拍，命中掩码为 `0xff`，8 行都完成输出并返回空闲 |

[78 种切换明细](transitions.csv) 和 [70 组程序统计](programs.csv) 是本轮汇总快照。交接包 13 组 59 条、本地 48 组 116 条、另补紧凑存储 4 组 8 条、此次新增 5 组 6 条，合计 189 条命令。以每个上升沿前的值采样，周期 1,666 ps。从 `start` 到 `done` 后两拍，在下一条 `start` 前截断，窗口内共 54,689 拍。每个窗口单独统计相邻拍，`relative_cycle` 以 `start` 为 0，记录目标状态首次出现的相对拍号。`RTL_outside_window` 另列窗口外及跨窗口边界的 RTL 切换，未发现遗漏的 10 种切换。

所有窗口内两端状态和所比控制信号均一致。这里按 `timing-baseline` 核对硬件行为。旧的 16 位和 ABTD 共 4 组算术诊断仍需单独看待，详见[主回归](../README.md)。

## 新增 CPU 程序

| 程序 | M×K×N 或卷积参数 | 命令数 | 驱动 mcycle 差 | SAU 各命令 done − start |
| --- | --- | ---: | ---: | ---: |
| `fsm_a1` | 32×32×96 | 1 | 549 | 430 |
| `fsm_a2` | 32×64×96 | 1 | 613 | 495 |
| `fsm_b1` | 96×32×32 | 1 | 698 | 454 |
| `fsm_queue` | 64×64×64 | 2 | 907 | 395、395 |
| `fsm_conv` | 3×3 卷积，输入 C×H×W 为 1×1×96，步长 1 | 1 | 488 | 424 |

5 组均通过 CPU 验算。`fsm_queue` 的第二条命令在第一条完成后一拍启动。`cpu.py` 沿用主回归的固件生成与 CPU 启动流程，校验镜像和 RTL 事件摘要，包含 ROM、DMA、取指、总线、CSR、SAU 读写和结果回读。`replay.cc` 用 gem5 自身的 CSR 操作及 SRAM 返回重放 SAU，逐拍比较 17 个状态机。RTL 波形只用于比对。限定访问权限的编译选项 `-fno-access-control` 只用于独立测试程序。

## 波形和形式验证

以下信号的共同前缀为 `top_sau_regress_tb.u_dut.u_dut_kui.SAU_1_inst.`，时间对应 `npi_fsdb_probe` 导出的 FSDB 在上升沿前的采样值。

- `fsm_a2` 的 `scheduler_inst.cur_state` 在第 +164、+232 拍进入 `D_OUT`，分别对应 2,906,337 和 3,019,625 ps。`fsm_queue` 的两条命令均在 +164 拍出现同一切换。
- `hardware/src/sa_element/scheduler.sv` 第 144–198、235–289 行控制两个状态机。复位后 `IDLE` 或 `REGISTER_UNLOAD` 与 `INS_LOOP` 不能同时成立，排除了 `05`。对 `15` 的证明要求在 `REUSE_LOAD` 或 `FIRST_LOAD` 时无 `ins_valid`，到下一拍 `reuse_mode_i` 和 `flow_times_i` 保持稳定，且 `REUSE_LOAD` 中 `data_last` 有效时 `last_ins_time` 为 0。这样进入 `FIRST_LOAD` 时流计数已等于目标，遇到 `data_last` 时优先清零并转到 `D_OUT`。70 组共观察到 10 次这样的退出。模块另扫 504 组 A 复用 ATBD 配置，497 次经 `FIRST_LOAD` 退出，全都进入 `D_OUT`。
- `hardware/src/sa_execute/SA_ROW.sv` 第 108–143 行要求行完成与令牌同时有效才能走 `02`。例如 `A32` 的 `u_trans2sa_top.u_SA_TOP.MACRO_ROW_INST[0].u_macro_row` 在 1,673,497 ps 采到 `final_array_done`，在 1,676,829 ps 才采到 `token_i`。行 0 等待 2 拍，行 7 等待 23 拍。保持令牌链连接，分别令首行延后 2、13、21 拍拿到令牌时，8 行全部经过 `WAIT_TOKEN`。
- `SA_ENGINE.sv` 第 220–273、320–328 行决定令牌流动。对 32×32 阵列的证明要求 `Flag_o` 有效时 `storage_ready && !cal_finish_t`，禁止 `storage_ready && macro_valid_out[0]`，同时要求 `(macro_valid_out & macro_stream_valid) == 0`，防止未输出完的结果被覆盖。

`prove.py` 仅在 sv2v 转换后的构建副本添加观察信号。调度器用复位起点加归纳步，阵列先证明非输出状态下流计数为 0、`output_start_flag` 蕴含 `storage_ready`，再检查复位起始 12 拍及从该不变量出发的任意 12 拍窗口末拍。证明不包含注入测试台。除 `05` 外，结论取决于上述前提，尚未证明上层在所有可能输入下都满足它们。

为核实证明前提，本轮还从每组第一条 `start` 连续查到最后一条 `done` 后两拍，包含命令间隙，共 61,794 拍。70 组均未发现前提违反，详见 `programs.csv` 的 `guard_cycles` 和 `guard_violations`。其中引擎的 `Flag_o`、`storage_ready` 分别取自 `u_trans2sa_top.sa_output_flag`、`u_trans2sa_top.sa_storage_ready`，其余引擎信号位于 `u_trans2sa_top.u_SA_TOP`，调度器信号位于 `scheduler_inst`。

## 复跑

在仓库根目录执行。准备好 `build/SAU/gem5.fast`，并将 `LPNPU_HOME` 设为应龙工程的绝对路径。本机使用 GCC 11、Verilator 5.030、sv2v 0.0.13、Yosys 0.59+62 和 Python 3.8。请先将这些工具加入 `PATH`。

```bash
export LPNPU_HOME=/path/to/npu_lpnpu-yinglong-develop-test
bash util/brs/yinglong_sau/coverage/run.sh "$LPNPU_HOME"
```

默认依次运行模块对拍、8 项 RTL 形式检查、5 个新程序的 gem5 CPU 回归和内部状态重放。结果保存在 `build/yinglong_edges/` 下的 `modules.log`、`scheduler.log`、`engine.log`、`cpu.csv`。使用随附的 `cpu_ref.json` 时无需 VCS 许可证。脚本只复跑新增测试，保留本轮 70 组汇总快照。

如需重新采集 5 组 RTL，按[主回归的编译说明](../README.md#重新编译固件及-rtl)准备 Kuiloong 工具链、VCS、Verdi、64 KiB 单 bank 仿真器与 `npi_fsdb_probe`，设置 `LPNPU_HOME` 和 `rtl_build`。在已加载许可证的终端执行以下命令。

```bash
bash util/brs/yinglong_sau/coverage/run.sh "$LPNPU_HOME" build/yinglong_edges_vcs \
    --rtl-build "$rtl_build"
cmp util/brs/yinglong_sau/coverage/cpu_ref.json build/yinglong_edges_vcs/cpu_ref.json
```

`--rtl-build` 自动开启 `SAU_PROBE_STATES=1`，仅在输出目录生成新参考。第二次采集的事件摘要、状态序列和固件与随附参考逐字节一致。

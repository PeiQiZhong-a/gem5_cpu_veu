# 应龙 SAU 的 32×32 INT8 转置和饱和加法

2026-12-22 · CPU 从 ROM 启动 · 64 KiB/bank · 固定输入种子 20261222

**数学算子已通过。** 固件使用现有 GEMM 数据通路实现转置和加法。两个独立模式位在本次探测中均产生矩阵乘结果。这四个探测保留为诊断，不能计入独立 PE 指令通过数。

[双端结果](summary.csv) · [逐命令时序](commands.csv) · [输入、固件命令和数学参考](ops.py) · [校验器](run_ops.py)

| 测试 | SAU 操作 | CPU 驱动拍数 | 结果 |
| --- | --- | ---: | --- |
| transpose | 以单位阵 I 为左操作数，X 以原始行主序作为右操作数，CTRANS 写回 (I×X)ᵀ | 263 | 与逐元素 Xᵀ 比较，0/1024 字节错误 |
| add | 两条 ATBD 命令。第一条保留 X×I，不写回。第二条累加 Y×I，写回饱和 INT8 | 463 | 与 clip(X+Y, −128, 127) 比较，0/1024 字节错误 |
| control、reuse_control | 普通 ABD 和 ATBD 复用 A 各计算 X×Y | 264、295 | 两组均与标量矩阵乘相同 |
| probe_transpose、reuse_probe_transpose | 分别在两组控制配置中设置 PE 模式 2 | 263、293 | 每组与 Xᵀ 相差 1021 字节，和 GEMM 完全相同 |
| probe_add、reuse_probe_add | 分别在两组控制配置中设置 PE 模式 3 | 263、293 | 每组与饱和 X+Y 相差 894 字节，和 GEMM 完全相同 |

所有用例的 cutbit 为 0。直接 ABD 控制组按硬件要求以反序行索引逐列打包 X，ATBD 复用组以行主序存放 X。转置等效用例只使用原始 X 与单位阵。加法等效用例以固件第三个输入缓冲区存放单位阵，未启用偏置。CPU 下发指令、轮询、计数并读回全部 1024 字节。主机独立检查全部写回及验算地址。对探测组，CPU 直接使用转置或加法参考，因此 RTL 日志中的 TEST FAILED 表示算子不符。仅当两套 gem5 均重现此差异且每个写回字节均符合独立 GEMM 参考时，回归脚本才接受为 GEMM_INSTEAD。

## RTL 证据

本机应龙工程的 docs/SAU_SPEC.md 第 603–604 行和 hardware/src/sa_execute/SA_pkg.sv 第 53–54 行列出模式 2、3。在 hardware/src/sa_element/csr.sv 第 672 行，模式取自 MSET4 的 [7:6]。当前路径由 SA_CORE.sv 第 586–596 行实例化 sa_feeder，再实例化 SA_ENGINE。SA_ENGINE.sv 第 68、77、301 行将模式 1 用于卷积并传递 op_mode。SA_PE_array.sv 第 35–89 行使用移位和保留控制，未见 op_mode 选择转置或逐元素加法的分支。SA_PE.sv 第 29–52 行执行乘积累加。未据此推断其他版本或未测配置的行为。

每组由 npi_fsdb_probe 提取 39 个信号。以下均为上升沿前采样时间，单位 ps。令 D = top_sau_regress_tb.u_dut.u_dut_kui。

- D.SAU_1_inst.csr_we 与 csr_ready 同时有效，csr_addr 为 0x206。两组 ATBD 复用探测在 1260329 ps 出现 csr_wdata 为 0x100091 和 0x1000d1。D.sau_crossbar_start 在 1288651 ps 生效，D.sau_crossbar_done 在 1673497 ps 生效。首笔 D.sau_sram_wdata 在 1615187 ps 写至 0x29120c00。
- 等效转置在 1260329 ps 写入 MSET4 = 0x100100。首笔结果在 1565207 ps 写至 0x29120c00。等效加法于 1461915、1743469 ps 写入 0x100211、0x100011，首笔写回在第二条启动后 2094995 ps，地址为 0x29121000。

## 复现

从 gem5 工程根目录执行。请使用包含 ATBD 复用探测兼容修改的 gem5 可执行文件。默认运行 8 组，校验 4 组正常结果及 4 组已知差异。若只验收数学算子，执行第二条。

```bash
t=util/brs/yinglong_sau/transform
python3 "$t/run_ops.py"
python3 "$t/run_ops.py" --case transpose add --strict --out build/extra_transform/operators
```

离线模式从 reference 读取实测 RTL 事件和指令字节，重新生成输入并校验镜像哈希。默认输出至 build/extra_transform/replay。也可通过 --gem5 指定可执行文件。现场复测需按[主回归说明](../README.md)准备应龙工程、固件编译器、VCS、Verdi 与 npi_fsdb_probe。

```bash
python3 "$t/run_ops.py" --rtl "$LPNPU_HOME" --rtl-build build/yinglong_rtl64 --out build/extra_transform/vcs
```

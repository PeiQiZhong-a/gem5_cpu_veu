# 16 位矩阵乘与 B 转置矩阵乘补测

2026-12-22 · 本地应龙测试台 · CPU 执行启动 ROM · 每个 SRAM bank 64 KiB

## 验收范围

前四组对比两种执行路径。第一种沿用[直接 CSR 测试](../cases.py)，从已保存的 RTL 记录复查原有差异。第二种使用新固件，CPU 和 SAU 协作完成同一数学算子。第二种新增测试由应龙 VCS 实际运行，使用 npi_fsdb_probe 提取 39 个信号，与 gem5 的 timing-baseline、timing 两种后端逐拍对拍。

[原直接配置记录](direct.csv) · [等效算子结果](summary.csv) · [等效算子起止拍及 RTL 时间](commands.csv)

| 输入 | 直接配置 RTL 与数学参考不符的字节 | 原直接配置驱动拍数 | 等效算子方法 |
| --- | ---: | ---: | --- |
| wide | 873 / 2048 | 292 | CPU 分解与合并，SAU 分平面矩阵乘 |
| wide_diag | 16 / 2048 | 292 | 同上，检查 400 的高字节 |
| abtd | 976 / 1024 | 295 | CPU 转置 B，SAU 矩阵乘 |
| abtd_diag | 31 / 1024 | 295 | 同上，检查 32 个对角元素 |

直接配置的基线仍重现 RTL。候选模型算术与参考相同，但写回数据与硬件有差异。等效路径不改变这一结论，也不能据此宣称原生 INT16 或 ABTD 已修复。等效路径的 mcycle 包含 CPU 预处理、下发、轮询与必要的后处理，读回验算在第二次计数之后。输出结果由 CPU 逐字节核验，主机另检查中间张量、读写地址、数据、掩码、计数和执行顺序。

## 计算过程

- [16 位分解固件](split.inc) 读取有符号 32×16 的 INT16 激活，拆为 8 个二位平面。低 7 个平面取 0 至 3，最高平面按符号扩展。K 维零填充到 32，原始 16×32 INT8 权重同步补零。SAU 顺序执行 8 个无移位的 INT8 GEMM，CPU 按四进制合成宽累加结果，算术右移两位并饱和到 INT16。生成器对每个输入检查全部中间乘积都能由 INT8 无损表示，超限时拒绝执行。此分解适用于本次数据范围，未保证对任意权重都能避免中间饱和。
- [B 转置固件](transpose.inc) 读取两份行主序的 32×32 输入，由 CPU 在 SRAM 生成 B 的转置，随后用应龙 Matmul_n32_clean 计算 A×Bᵀ，右移两位并饱和到 INT8。对角及随机输入均以[原输入生成器](../cases.py)为准。程序按原 CSR 输入布局还原逻辑矩阵，并检查逐字节数学参考与原用例完全一致。
- CPU 字节及半字写入仅比较 WSTRB 生效的字节，保留地址和掩码。离线记录包含镜像、启动与应用各类事件摘要、完整指令字节和命令时刻。应用计时以首个应用取指为第 0 拍，RTL 绝对时间单位为 ps。

## 全数值范围补测

[full_range](balanced.py) 使用 32×16 的 INT16 激活和 16×32 的 INT8 权重，数据范围包括 −32768、32767、−128、127。结果按 32 位累加、算术右移 2 位、饱和到 INT16。首行前五个结果应为 32767、−32768、0、−8192、8192。该算法使用数学点积定义，没有模拟 24 位逐次饱和。

主机在准备 Flash 镜像时，将激活拆成 7 个平衡五进制平面，每个数字为 −2 至 2。权重拆成 3 个平衡七进制平面，每个数字为 −3 至 3。K 从 16 零填充至 32。每个 INT8 部分点积的绝对值至多为 16×2×3 = 96，所以任意 INT16、INT8 输入均不会在这一阶段发生截断。[固件](balanced.inc) 下发 21 次 SAU 矩阵乘，CPU 在 SRAM 读回 21 个部分结果，以七进制、五进制逐级重组，完成移位和饱和。主机打包耗时不计入 mcycle。

[test_balanced.py](test_balanced.py) 穷举所有 65536 个 INT16 和 256 个 INT8 标量的编解码，并检查部分和、重组界限。矩阵级验证使用一组包含饱和及非饱和结果的确定性输入，未穷举矩阵组合。

## 原生接口待确认

应龙的 docs/SAU_SPEC.md 第 478–500 行给出 ABTD 数学定义及 8×8 阵列描述。software/app/sau_benchmark_8x8_16b.cpp 第 77–94 行使用旧式三条 ACE 指令配置。当前 32×32 的 software/benchmarks/yinglong_sau_test/matmul_n32_v2.hpp 驱动使用 INT8 接口，未从这些材料确认直接诊断中的全部参数属于硬件承诺支持的组合。

[原始观测](../README.md#定位证据)中，wide_diag 在 1801779 ps 的 sau_sram_wdata 低 16 位为 0x0090，应为 0x0190。hardware/src/sa_execute/sa_feeder.sv 第 299–325、511 行体现 T1/T2 选路与宽位拼接。abtd_diag 在 1418599 至 1470245 ps 的 32 个有效拍中 input_switch_i 均为 01。hardware/src/sa_element/scheduler.sv 第 78、349–351 行的 REUSE_LOAD 路径选择 01，sa_feeder.sv 第 524–534 行仅在 10 路径把转置结果送到上方。这里仅报告实际配置行为。

## 复现

在 gem5 工程根目录执行，离线验收使用已有的 build/SAU/gem5.fast，也可用环境变量 GEM5 指向其他可执行程序的绝对路径。

```bash
u=util/brs/yinglong_sau
bash "$u/arithmetic/check.sh"
```

第一段应复现 4 组 RTL_GOLDEN_DIFF，脚本同时比对 direct.csv。第二段运行等效路径。现场重采需要按[主回归说明](../README.md)准备应龙工具链、64 KiB 配置的 VCS 测试台和 npi_fsdb_probe，设置 LPNPU_HOME 后执行下列命令。

```bash
python3 "$u/arithmetic/arithmetic.py" --rtl "$LPNPU_HOME" --rtl-build build/yinglong_rtl64 --out build/extra_arithmetic/live
```

现场参考输出在指定目录的 reference 子目录内。已有现场波形时，可将 --rtl-build 参数替换为 --waves build/extra_arithmetic/live，并使用其他输出目录。

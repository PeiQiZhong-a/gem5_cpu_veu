# 应龙 SAU 组网、分块与压力测试

2026-12-22 · INT8 · 3 个 SRAM bank，每个 64 KiB

本目录对应 60 组双端测试，共 3979 条 SAU 命令。应龙 RTL 和 gem5 两种后端都从地址 0 执行启动 ROM，运行同一份 CPU 固件。启用 ROM 时，命令起止拍、驱动计数、已采集事件和各层结果一致。其中 52 组随机和极值扩展测试已补采 RTL 波形。

## 小型分类网络

单次 cnn 使用 3×32 整数图，repeat 使用 1×32 输入。两者的权重和偏置由固定种子生成。trained 读取经过训练的权重和三张 2×32 图。连续推理在同一次启动内换输入并复用缓存。

| 阶段 | 执行方 | 单次 cnn 的输出 | 数据流 |
| --- | --- | --- | --- |
| 3×3 普通卷积 | SAU | 32×3×32 | 右移 2 位后饱和到 INT8 |
| ReLU | CPU | 32×3×32 | 读取普通卷积结果，负数置零 |
| 3×3 深度卷积 | SAU | 32×3×32 | 读取 ReLU 输出，右移 2 位 |
| 1×1 逐点卷积 | SAU | 32×3×32 | 读取深度卷积输出，右移 4 位 |
| ReLU 和全局平均池化 | CPU | 32 | 各通道取非负值后求均值，向下取整 |
| 全连接 | SAU | 32 个分数 | GEMM 的第 0 行有效，另 31 行补零，右移 3 位 |
| 分类和验算 | CPU | 1 个类别编号 | 从 0 编号，并列取首项，逐字节校验 32 个分数 |

[模型与独立整数参考](model.py) · [固件](net.cc.in) · [汇总](summary.csv)

| 测试 | 命令数 | RTL 与 gem5 的 mcycle 差值计数 | 结果 |
| --- | ---: | --- | --- |
| [单次 cnn](cnn_layers.csv) | 103 | 179306 | 类别 4 |
| [连续三次 repeat](repeat_layers.csv) | 105 | 59334 / 59328 / 59325 | 类别 28 / 11 / 15 |
| [已训练网络 trained](trained_layers.csv) | 207 | 114956 / 114945 / 114949 | 类别 0 / 1 / 2 |
| [连续 GEMM](gemm1000_commands.csv) | 1000 | 356999 | 每轮 1024 字节写回均正确 |

网络计时从调用卷积前到分类完成，包含 CPU 后处理和各层之间的等待，排除启动和最终验算。GEMM 压测统计整个循环。每轮用上一轮输出作下一轮输入，在两个 bank 之间交替，第二块缓冲区紧贴 bank 末端。权重为置换矩阵，避免长链饱和或衰减。该项检验持续下发、读后写和跨 bank 复用，未测任意总线反压、多 DMA 流或并发抢占。

[cnn 命令](cnn_commands.csv) · [repeat 命令](repeat_commands.csv) · [cnn 各层参考值](cnn_tensors.json.gz) · [repeat 各层参考值](repeat_tensors.json.gz)

命令表以首个应用取指为第 0 拍，同时给出 RTL 绝对时间 ps。层表的 SAU 时间为首条启动至末条完成，CPU 时间为首末写回。张量文件按轮次保存已逐字节验证的十六进制数据，CHW 顺序，按有符号 8 位解释。

## 已训练网络

[训练代码](train.py)对卷积、深度卷积、逐点卷积和全连接四层做量化感知训练，使用 384 个有噪声的合成图样，改变对比度、相位和噪声。独立生成的 192 个留出样本在主机整数前向计算中全部分类正确。前 3 个样本单独在应龙 RTL 和 gem5 实测，分别是竖纹、横纹、棋盘纹。每轮核对全部中间层及 32 个分数，三轮共 207 条命令。结果只说明该小型纹理任务的表现，不代表自然图像分类精度。

[训练参数、样本和分数](trained.json) · [实测时序](trained_commands.csv)。首次采样 top_sau_regress_tb.u_dut.u_dut_kui.sau_crossbar_start 为 3421131 ps，sau_crossbar_done 为 3671031 ps。离线复测仅需 Python 标准库。若要重新训练，可在工程根目录用 NumPy 1.19.5 执行下列命令，导出到 build 下，保留原始参考。

```bash
mkdir -p build/retrain
(cd build/retrain && OPENBLAS_NUM_THREADS=1 python3 ../../util/brs/yinglong_sau/network/train.py)
cmp build/retrain/trained.json util/brs/yinglong_sau/network/trained.json
python3 util/brs/yinglong_sau/network/regress.py --case trained --out build/verify_trained
```

## 分块算子与扩展回归

| 测试 | 形状 | 命令 | 双端驱动拍数 |
| --- | --- | ---: | ---: |
| gemm_k960 | M=32, K=960, N=32，数据镜像 63488 字节 | 4 | 3251 |
| conv_h8 | 3×3，2 输入、32 输出通道，8×32 | 8 | 1708 |
| dw_h8 | 3×3，32 通道，8×32 | 256 | 49565 |
| pw_h8 | 1×1，96 输入、32 输出通道，8×32 | 24 | 4522 |

[分块结果](tiled.csv) · [分块命令](tiled_commands.csv)。CPU 读回整个输出，共 25600 字节。表中数字使用 ROM 启动。跳过 ROM 的冷启动对照中，除 dw_h8 外三项驱动计数存在差异，详见 cold_mcycle。

下列两项共 2272 条命令。全部运行 VCS，逐例提取波形并与两种 gem5 后端和独立数学参考进行比较。

- [32 组随机形状](shapes.csv)，GEMM、普通、深度、逐点卷积各 8 组，共 [196 条命令](shapes_commands.csv)。形状依次为 M×K×N 或核宽×输入通道×高×宽×步长。数字后缀为随机种子。
- [20 组网络输入](sweep.csv)，16 组随机权重和输入，另测全零、全 −128、全 127、正负极值交替。共 36 次推理、[2076 条命令](sweep_commands.csv)。

## 复现

从 gem5 工程根目录执行。构建方法和依赖见[主回归](../README.md)。离线模式使用随包的指令字节和实测参考，重新生成输入和参考结果，不需要 RTL 工具。

```bash
n=util/brs/yinglong_sau/network
bash "$n/check.sh" network
bash "$n/check.sh" all
```

可单独选 legacy、tiled、network、shapes、sweep、transform、arithmetic、mixed。完整执行还包含 37 组启动边界测试以及对输出、地址、输入、状态和事件摘要的故意损坏检查。默认使用 build/SAU/gem5.fast，可通过 GEM5 环境变量指定已有程序。各组在 build 下写入独立输出目录，再次执行会更新对应结果。

现场重测时，按上级说明设置 LPNPU_HOME 并构建 64 KiB/bank 的 VCS 测试台与 npi_fsdb_probe。示例命令如下。

```bash
u=util/brs/yinglong_sau
python3 "$u/check_source.py" --rtl "$LPNPU_HOME"
python3 "$u/network/shapes.py" --rtl "$LPNPU_HOME" --rtl-build build/yinglong_rtl64 --out build/shapes_live
python3 "$u/network/regress.py" --sweep 16 --rtl "$LPNPU_HOME" --rtl-build build/yinglong_rtl64 --out build/sweep_live
python3 "$u/network/regress.py" --rtl "$LPNPU_HOME" --rtl-build build/yinglong_rtl64 --out build/network_live
python3 "$u/run.py" --rtl "$LPNPU_HOME" --rtl-build build/yinglong_rtl64 --out build/tiled_live --strict --case gemm_k960 conv_h8 dw_h8 pw_h8
```

本次沿用 12 月 15 日编译的 VCS 程序，核对构建清单内 240 个源文件和 5 个制品哈希。RTL 指纹为 `b352e2c5895fd1dcf32763a1267c72125f4643ca0cfa1b3230e0e93b19e80cec`。新固件已重新编译。gem5.fast 已从干净源码编译。默认 32 组形状和 20 组扩展网络均强制核对保存的 RTL 参考。超过这些数量时，新增样本只有在提供 --rtl-build 或 --waves 时才有双端结论。

每组从 FSDB 提取 39 个信号，检查启动、取指、数据总线、CSR、busy、A/B 有效、结果有效、SRAM 请求和返回、命令起止拍。网络离线参考保存各类逐拍事件的 SHA256、起止拍和计数。CPU 字节写按 WSTRB 比较有效数据，地址及掩码仍严格检查。例如 cnn 相对第 790 拍写入 0x29140000，掩码 0x1，RTL 数据 0x05050505，gem5 数据 0x00000005，生效字节同为 0x05。原始 FSDB 留在本机。

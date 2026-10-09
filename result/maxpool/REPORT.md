# 完整 MaxPooling 双 VEU gem5 对比

在当前双 VEU gem5 中完成了 signed int8、NCHW、2×2 窗口、stride=2 的完整池化：两轮 VMAX 和两次真实 SAU 转置。9 个 C/H/W 形状 × 2 种 bank 布局 × 单/双核，共 36 次正式仿真全部 PASS；4 次小尺寸 smoke PASS。两核运行有实际重叠，报告保留跨 bank 同拍访问和被仲裁拒绝次数。

## 实现范围

算法对应 `/home/zly/work/kuiloong-toolchain-retry/kuiloong-NN/acenn/matrix/maxpool.hpp` 的加速路径，但固件由 `run.py` 直接编码 RV32 指令生成，并非原库编译出的固件。当前模型使用 16×16 SAU tile，而原库转置使用 8×8 tile，所以本测试适配了 tile、单位矩阵、步长字段。H/W 目前要求为 32 的倍数，保证最终转置也有完整 16×16 tile；本轮不测 CPU fallback 或不完整 tile。

执行顺序：输入 → 相邻行 VMAX → SAU 转置 → 转置后相邻行 VMAX → SAU 转置 → 输出。SAU 采用单位矩阵 GEMM 的转置方法（Atbd + Ctrans，cutbit=0），没有用主机转换数据代替仿真中的 SAU。输入覆盖有符号 int8 的正数、负数和边界值，四个阶段的所有输出均由 RV CPU 读回，并与独立 Python 参考结果比较。参考数据生成不计入运行时间，也不参与被测算法。

`pipeline_mini_cpu.cc` 现在允许 VEU 与 SAU 分阶段使用同一份 Mikui SRAM：SAU 使用已有周期交叉开关，双 VEU 使用研究仲裁接口。整个 SAU 命令期间保持活动状态检查；SAU/VEU 同时活动仍报错。这不是支持三加速核并发的共同仲裁器。本轮无 DMA 流量。

## 公平基线与调度

单/双核使用相同输入、相同输出/临时缓冲区地址、相同每行任务划分和相同 SAU 指令。每轮 VMAX 先配置公共模式与掩码，每个任务重新加载会被消耗的 VLEN，并指定输出地址。单核串行处理全部行对；双核先配置两核的输出和长度，再连续启动两核，最后等待两核完成。相邻行对之间互不重叠，阶段间严格等待，释放/覆盖缓冲区没有提前发生。

`same`：输入及四个结果缓冲区均在 bank0 的不重叠区域。`separated`：输入在 bank0，第一轮 VMAX 输出在 bank1，首次转置输出在 bank0，第二轮 VMAX 输出在 bank1，最终输出在 bank2。每个单核基线沿用对应双核布局；没有通过更换单核数据布局制造收益。参考数据及单位矩阵预先放在 bank2，仅验证或 SAU 使用。

计时从第一轮 VEU 配置前的 CPU 退休标记，到最终 SAU 转置完成并被 CPU 确認的退休标记；包含配置、核选择、启动、轮询和全部运算。排除输入/单位矩阵装载、malloc/free 以及之后的结果校验。CPU 与 SAU 均 100 MHz，gem5 每拍 10000 ticks。表中是实际 gem5 仿真的 CPU 周期差，不是 Python 时间估算。

## 正式结果

| C×H×W | 布局 | 单核拍数 | 双核拍数 | 整体加速 | 双核同时活动拍数 | 跨 bank 同拍访问 | 未获 grant 请求数 |
|---|---|---:|---:|---:|---:|---:|---:|
| 1×32×32 | same | 1867 | 1678 | 1.113× | 96 | 0 | 0 |
| 1×32×32 | separated | 1867 | 1678 | 1.113× | 96 | 0 | 0 |
| 1×32×64 | same | 3047 | 2849 | 1.069× | 184 | 0 | 8 |
| 1×32×64 | separated | 3047 | 2849 | 1.069× | 184 | 8 | 0 |
| 1×64×32 | same | 3119 | 2765 | 1.128× | 168 | 0 | 0 |
| 1×64×32 | separated | 3119 | 2765 | 1.128× | 168 | 0 | 0 |
| 1×64×64 | same | 4914 | 4600 | 1.068× | 320 | 0 | 16 |
| 1×64×64 | separated | 4914 | 4600 | 1.068× | 320 | 16 | 0 |
| 2×32×32 | same | 3703 | 3293 | 1.125× | 192 | 0 | 0 |
| 2×32×32 | separated | 3703 | 3293 | 1.125× | 192 | 0 | 0 |
| 1×32×256 | same | 10838 | 10012 | 1.083× | 1008 | 0 | 584 |
| 1×32×256 | separated | 10838 | 9796 | 1.106× | 816 | 192 | 208 |
| 1×256×32 | same | 10694 | 9624 | 1.111× | 752 | 0 | 200 |
| 1×256×32 | separated | 10694 | 9540 | 1.121× | 688 | 64 | 80 |
| 1×64×128 | same | 8958 | 8324 | 1.076× | 832 | 0 | 400 |
| 1×64×128 | separated | 8958 | 8156 | 1.098× | 704 | 128 | 160 |
| 2×64×64 | same | 9806 | 9148 | 1.072× | 640 | 0 | 32 |
| 2×64×64 | separated | 9806 | 9148 | 1.072× | 640 | 32 | 0 |

以 1×32×256、separated 为例，两轮 VMAX 及其调度开销合计 6300→5258 拍，两次 SAU 转置及配置等待合计 4538→4538 拍，完整算子 10838→9796 拍，1.106×。SAU 占比和短 VMAX 的配置开销限制整体收益，不能套用长逐元素 VADD 的 1.5×/2×。同 bank 短任务也可能节省调度时间，但不能把同时活动拍数等同于同拍 SRAM 服务；两个统计分别保留。

## 检查与复现

除所有中间/最终数值外，还检查 VEU 启动/完成数、读写次数、每拍每个 bank 至多一次已接受访问、SAU 命令启动/完成数、SAU 时序/掩码/配置错误计数为零，以及 SAU 请求没有被丢弃。12 个原 VADD/VMUL 2 KiB 单/双核三布局用例复测 PASS，计时与之前结果一致。两个故意重叠的反例（先 SAU 后 VEU、先 VEU 后 SAU）均按预期拒绝。

```bash
cd /home/zly/work/gem5_cpu_veu_veudouble
bash test_by_agent/dual_veu_e2e/build.sh
/home/ic/python38/bin/python3 test_by_agent/dual_veu_maxpool/run.py --smoke
/home/ic/python38/bin/python3 test_by_agent/dual_veu_maxpool/run.py
/home/ic/python38/bin/python3 test_by_agent/dual_veu_maxpool/check_regressions.py
```

`runs/comparisons.csv` 是汇总，`runs/raw.json` 保留分阶段周期及任务信息，每个用例目录保留 hex、SRAM 初始化、CPU/VEU/SAU 轨迹、stats.txt 和执行命令。`runs/provenance.json` 保留模型、脚本和二进制 SHA-256；首次编译后仅对新增 C++ 行做 CRLF/LF 的无语义规范化，编译前与规范化后哈希分别注明。

本结果不覆盖原库编译链、动态内存分配、整网络推理、不完整窗口、SAU/VEU/DMA 并发和对目标 RTL 的 MaxPooling 时序校准；它是当前 gem5 模型中完整算法的单/双 VEU 对比。


后续新增两核各占一个 bank 的完整测试，见 [PARTITION_REPORT.md](PARTITION_REPORT.md)。本报告上面的 36 次原始数据保持不变。

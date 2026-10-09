# 完整 AveragePooling_2x2：gem5 单/双 VEU

按 `/home/zly/work/kuiloong-toolchain-retry/kuiloong-NN/acenn/matrix/avgpool.hpp` 的实际算法生成 RV 固件：CPU 从 NCHW 输入读四个 signed int8 像素，写入 16 字节窗口（其余十二字节清零），VEU 用 VREDSUM 产生完整 signed 32-bit 和，CPU 通过 RV32 DIV 除以 4（向零截断），写回 int8 输出。无 SAU 指令，没有采用两轮饱和 int8 VADD 近似平均。

采用固定每核结果地址的调度，36 次正式仿真全部通过，另有 4 次边界值 smoke 通过。VLEN once/reload 另有 2 次定向检查，once 按预期产生错误数值，reload 全部正确。模型不需要重新编译。

## 库接口需要适配的一点

原函数在外层仅写一次 `VEUVLEN=128`。当前 gem5 在 VREDSUM 完成时把这个长度消耗至零；保持一次配置的实验确实只有 1 次实际归约、15 次 zero-length no-op，结果错误。测试固件在每次归约前重载长度。原库编译固件若沿用当前 CSR 接口，也需要在循环内启动前加入：

```cpp
__kuiloong_ace_vsetcsr(128, VEUVLEN);
__kuiloong_ace_vredsum((uint32_t)(uintptr_t)window);
```

原头文件未修改。本测试固件直接编码机器指令，不是原库编译产物；验证的是其完整计算算法、CPU/VEU 软件调度和当前 gem5 接口。没有计入 malloc/free，也未测编译器或运行时。

## 计时和公平性

逻辑输入相同，优先按 channel 均分，单 channel 时按偶数高度边界均分。每个分片仍保持原始 NCHW 布局，输入不是提前打包好的窗口。单/双核均用同样的两个分片、窗口缓冲区、32-bit 归约结果缓冲区和最终输出地址。单核在 VEU 0 串行处理相同的两个任务，双核同时提交两份任务。

- `same`：两份输入、窗口缓冲区、归约结果和最终输出都在 bank0 的不重叠地址。
- `partition`：VEU 0 的窗口/结果只在 bank0，VEU 1 只在 bank1；对应输入和最终输出也在各自 bank。参考结果在 bank2。

每组先由 CPU 拷贝两个窗口，再发出归约，等待完成后 CPU 读取两份 32-bit 和、分别除以 4 并写出。当前研究互连在任意 VEU 活动期间暂停 CPU 数据访存，所以不能声称 CPU 同时准备下一窗口。

计时从窗口尾部十二字节初始化及 VEU 配置前，到最后输出字节写回后的 CPU 退休标记，包含 CPU 输入读取、窗口拷贝、寄存器配置/核选择/轮询、全部 VREDSUM、CPU DIV 和输出写回。不包含输入/参考预载、初始分片/最后拼接、malloc/free 和之后的结果检查。CPU 100 MHz，每拍对应 10000 gem5 ticks，拍数来自实际仿真。

调度利用每核独立 CSR 和归约不递增 WADDR 的特性，仅在初始化时固定每核结果地址，之后选择核、重载长度并立即启动，减少重复配置和反复核选择。原库单核函数已在循环外设置结果地址；本测试将这种配置复用用于新增双核调度，不改变求平均算法。

## 结果

下表为各占一个 bank 的完整周期，同 bank 对照得到相同周期。两种布局均无未获 grant 请求，也没有跨 bank 同拍 SRAM 服务：任务只读一拍、写一拍，两个核的启动相差若干 CPU 指令周期，访问没有撞在同一拍。两核仍有实际活动重叠，但不能把活动重叠当作 SRAM 并行服务。

| C×H×W | 数据模式 | 输出个数 | 单核 | 双核 | 加速比 |
|---|---|---:|---:|---:|---:|
| 1×32×32 | mixed | 256 | 17042 | 15775 | 1.080× |
| 2×32×32 | mixed | 512 | 33984 | 31421 | 1.082× |
| 1×64×64 | mixed | 1024 | 67469 | 62346 | 1.082× |
| 2×64×64 | mixed | 2048 | 134834 | 124559 | 1.082× |
| 1×32×256 | mixed | 2048 | 135218 | 124991 | 1.082× |
| 1×256×32 | mixed | 2048 | 135610 | 125271 | 1.083× |
| 2×4×8 | edges | 16 | 1137 | 1082 | 1.051× |
| 2×3×5 | mixed | 4 | 373 | 380 | 0.982× |
| 2×7×9 | mixed | 24 | 1697 | 1600 | 1.061× |

例如 2×64×64 有 2048 个输出，需要 2048 次 16-byte VREDSUM，每次 start→done 15 拍。单核完整周期 134834，其中所有 VEU 操作区间合计 30720 拍（约 23%）；大量时间位于 CPU 拷贝、配置、读取结果、DIV 和输出写回。优化双核完整周期 124559，1.082×。独立 bank 没有解决这些 CPU 串行操作，因此不能套用长逐元素向量接近 2× 的收益。

此结果仅说明逐窗口 VREDSUM 这版算法的单/双 VEU 收益；进一步性能优化需要研究多个窗口批量求和和减少 CPU gather，不等同于已经测过这种改写算法。极短的 2×3×5 即使优化后仍稍慢，因为额外双核初始化还未摊薄。

## 数值与接口检查

每个输出的 32-bit 和都通过 CPU 退休轨迹逐个对照独立参考，最终每个输出字节也由 CPU 读回比较。边界覆盖四个 -128（和 -512）、四个 127（和 508）、和为 -1/-3/-5/1/3/5 的向零截断，避免把有符号右移误当成除法。2×3×5 和 2×7×9 检查右/下不完整窗口丢弃。

还检查启动/完成/读/写次数均等于输出数，每次归约只读窗口地址并写结果地址，每拍每个 bank 至多一次已接受访问，独占布局的每核 bank 归属，所有最终完成/结果读取，以及无 SAU 命令。未把原函数一次 VLEN 导致的错误结果用于性能表。

## 复现

```bash
cd /home/zly/work/gem5_cpu_veu_veudouble
/home/ic/python38/bin/python3 test_by_agent/dual_veu_avgpool/run.py --smoke --cached
/home/ic/python38/bin/python3 test_by_agent/dual_veu_avgpool/run.py --cached
# 长度兼容性检查
/home/ic/python38/bin/python3 test_by_agent/dual_veu_avgpool/check_vlen.py
```

`cached_runs/comparisons.csv` 保留当前 18 组对比，`cached_runs/raw.json` 保存元数据、求和参考和访存统计。用例目录保留 hex、输入、执行命令、CPU/VEU 原始轨迹、run.log 和 stats.txt，provenance.json 固定所用二进制、脚本和原算子头文件 SHA-256。旧调度原始记录放在 `archive/`，不参与当前 README 与统一汇总表。

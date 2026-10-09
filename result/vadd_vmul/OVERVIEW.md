# 双 VEU gem5 接入与端到端数据

双 VEU 已接入此复制工程，使用实际 `build/RISCV/gem5.opt` 执行 RV 配置、启动、轮询和输出数值校验。

VADD/VMUL × 无符号8/16-bit × 每输入128 B/512 B/2 KiB/4 KiB × 三布局 × 单/双核，共 **96例全部通过**；另有12例gem5冒烟、12例独立端点检查及4例默认单核路径功能检查通过。

详细方法、限制、结果与复现命令见 [端到端报告](REPORT.md)，完整48组对比见 [comparisons.csv](runs/comparisons.csv)，逐例证据见 [raw.json](runs/raw.json)。

## 2 KiB 每输入的代表结果

下表计入 RV 配置、启动、轮询时间，单位为CPU周期；8/16-bit同字节长度结果相同。

| 布局 | VADD 单→双 | 加速 | VMUL 单→双 | 加速 |
|---|---:|---:|---:|---:|
| A/B/Y 全同 bank | 429→453 | 0.947× | 429→453 | 0.947× |
| A/B 同 bank，Y 另一 bank | 429→337 | 1.273× | 429→336 | 1.277× |
| 两核各自独占不同 bank | 460→273 | 1.685× | 469→273 | 1.718× |

独占 bank 方案单核基线为在同一预排布上串行处理两半；不能把早期不同排布下的单条长指令396拍直接放入本表。4 KiB时，A/B共bank方案约1.372×，独占bank方案约1.853×；全同bank仍无端到端收益。

## 代码入口

- [dual_timing_veu.cc](../../src/brs/veu/dual_timing_veu.cc)：两个TimingVeu、逐bank轮询、返回归属及共享SRAM服务。
- [timing_veu.cc](../../src/brs/veu/timing_veu.cc)：从独立研究移入的两阶段访存、有限结果容量、排空完成。
- [pipeline_mini_cpu.cc](../../src/brs/pipeline_mini_cpu.cc)：真实CPU端点接入及聚合统计。
- [run_pipeline_mini.py](../../configs/brs/run_pipeline_mini.py)：`--veu-bank-fabric --veu-count 1|2`。
- [run.py](../../test_by_agent/dual_veu_e2e/run.py)：RV程序生成、逐字数值校验和单/双核对比。

CSR `0x108` 选择后续VEU指令的目标核，0/1对应VEU0/VEU1。各核可访问三块bank，数据布局不等于永久绑定bank。默认不启用研究互连时仍走单VEU模式。

范围：三块32 KiB、128-bit SRAM，数据预初始化；CPU取指和结果读取使用gem5中的Mikui周期模型，VEU数据服务使用新增研究互连。尚未计入搬运或SAU/DMA并发，不代表完整模型推理数据。原 `gem5_cpu_veu` 源码未修改。


后续完整 MaxPooling 验证已完成，见 [MaxPooling 报告](../maxpool/REPORT.md)。当前版本允许 VEU 与 SAU 分阶段运行，SAU/VEU 并发仍拒绝；本文原逐元素数据和计时口径保持不变。

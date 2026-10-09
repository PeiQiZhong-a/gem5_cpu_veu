# gem5 单/双 VEU 端到端对比

工程：`/home/zly/work/gem5_cpu_veu_veudouble`。

## 实现

将 `dual_veu_study` 的 TimingVeu 两阶段请求收集/仲裁、排空完成和有限结果槽逻辑移入复制工程，新增 `DualTimingVeu`，通过 PipelineCore 的真实 HC/VEU 接口与 PipelineMiniCPU 连接。不是独立 C++ harness，也不是把单核周期除以二；本矩阵实际执行新编译的 `build/RISCV/gem5.opt`。

新参数 `--veu-bank-fabric --veu-count 1|2` 选择研究互连及核数。默认未启用研究互连时仍走原单核路径。新 CSR `0x108` 选择后续 VEU CSR/向量指令的目标核，0/1 分别对应 VEU0/VEU1；各核独立配置、启动、状态及返回。

三个 32 KiB SRAM bank，地址 0x20010000/0x20018000/0x20020000，每 bank 每拍一次 128-bit 读或写；逐 bank 轮询，两核先收集请求再仲裁，拒绝后保留请求，返回按 core/transaction 投递；同步一拍内存服务，返回在核心沿之后投递。每核输入 FIFO=4、结果槽=8、最多3笔在途读；VADD 执行延迟1拍、VMUL 3拍、执行 II=2，完成排空参数3拍，与之前研究配置一致。

研究互连直接访问 Mikui gem5 内存模型的同一份 SRAM 字节存储，替换原单 VEU master 路径，CPU 取指与32-bit数据读回仍用 gem5 内的 Mikui 周期模型。VEU 活动期间 CPU 数据访存等待，CSR 配置/轮询和取指继续运行。不是原 crossbar 的逐行双核翻译，不宣称 SAU/DMA 并发已实现：本矩阵无 SAU/DMA 流量，检测到 SAU 活动即报错。

## 对比范围和计时

VADD/VMUL × 无符号8/16-bit × 每输入128 B/512 B/2 KiB/4 KiB × 三布局 × 单/双核，共96例。两核由真实 RV 指令依次配置、依次启动，没有额外的零成本同步启动机制。单/双核算术输入内容相同；SRAM 数据预初始化，不计输入初始化、CPU到SRAM搬运或临时重排成本。

- `same`：A/B/Y 全在 bank0。
- `ab_y`：A/B 在 bank0，Y 在 bank1。
- `partition`：前半 A/B/Y 在 bank1，后半 A/B/Y 在 bank2。两核各处理一半；单核在相同预排布下串行执行两条半向量指令。单条连续向量指令不能描述这两套分离地址，因此这里不拿不同排布下的单条长指令作为端到端基线。

`single_e2e/dual_e2e`：RV 的配置开始标记到两核状态轮询结束标记，包含配置、地址准备、启动、轮询及对应取指/流水线时间；不含后续数值校验。

`single_veu/dual_veu`：最早 VEU 操作 start 到最后操作 done；双核包括 RV 串行启动造成的错位，partition 单核还包含中间重新配置。不能直接把它当成预配置同步启动的纯 kernel 延迟。

`single_program_cycles/dual_program_cycles`：完整 RV 程序的 active CPU 周期，包含逐字读取全部输出并与独立参考值比较。该校验开销通常占比较大，独立报告，不能用它代替实际应用后处理时间。

## 功能验证

96例全部实际运行 PASS。RV 程序逐32-bit字读取所有输出，与独立数学参考比较，累计 mismatch 到 x10，最终必须为0。另检查：每例总读2Q、总写Q、预期核/操作启动完成数、每输入地址恰好读一次、每输出地址恰好写一次、grant只在接受时计数、每 bank 每拍最多一个 grant、事务不重复、被拒绝请求稳定、各核末次写回不晚于完成。

## 代表结果

下表为8-bit，单位为CPU/VEU周期；16-bit同字节长度结果见完整CSV。

| 算子 | 每输入长度 | 布局 | 单核端到端 | 双核端到端 | 加速 | 单核首启→末完 | 双核首启→末完 |
|---|---:|---|---:|---:|---:|---:|---:|
| vadd | 2048 B | same | 429 | 453 | 0.947× | 396 | 396 |
| vadd | 2048 B | ab_y | 429 | 337 | 1.273× | 396 | 276 |
| vadd | 2048 B | partition | 460 | 273 | 1.685× | 434 | 215 |
| vadd | 4096 B | same | 807 | 841 | 0.960× | 780 | 780 |
| vadd | 4096 B | ab_y | 807 | 588 | 1.372× | 780 | 532 |
| vadd | 4096 B | partition | 856 | 462 | 1.853× | 824 | 407 |
| vmul | 2048 B | same | 429 | 453 | 0.947× | 397 | 397 |
| vmul | 2048 B | ab_y | 429 | 336 | 1.277× | 397 | 277 |
| vmul | 2048 B | partition | 469 | 273 | 1.718× | 435 | 216 |
| vmul | 4096 B | same | 807 | 841 | 0.960× | 781 | 781 |
| vmul | 4096 B | ab_y | 807 | 588 | 1.372× | 781 | 533 |
| vmul | 4096 B | partition | 856 | 462 | 1.853× | 825 | 408 |

端到端结果与早期预配置组件矩阵不能混为一谈：新结果计入 RV 发射路径，且 partition 基线使用同样预排布的两条串行指令。相同 bank 的访存带宽限制仍然存在，第二核不会减少总访存量。

## 原始证据与复现

- `runs/comparisons.csv`：48组单/双核对比。
- `runs/raw.json`：96例时序、计数、输入布局和基线语义。
- `runs/<case>/metadata.json`：程序标记PC和布局。
- `runs/<case>/run.log`、`stats.txt`、`cpu.trace`：实际gem5运行、CPU统计及退休记录。
- `runs/<case>/veu.fabric.csv`：bank请求/grant/commit/start/done。
- `runs/<case>/veu.core0.csv`、`veu.core1.csv`：TimingVeu每核流水线/访存事件。
- `runs/provenance.json`：二进制与源码哈希。

```bash
cd /home/zly/work/gem5_cpu_veu_veudouble
bash test_by_agent/dual_veu_e2e/build.sh
/home/ic/python38/bin/python3 test_by_agent/dual_veu_e2e/run.py --smoke
/home/ic/python38/bin/python3 test_by_agent/dual_veu_e2e/run.py
/home/ic/python38/bin/python3 test_by_agent/dual_veu_e2e/write_report.py
```

`--smoke`运行12个小尺寸用例，完整运行96例。脚本在gem5非零退出、超时、RV数值错误或事务/计数不符时失败，不以进程退出码0独立判定PASS。

范围限制：未覆盖SAU/DMA/CPU数据访存与VEU共同争bank、运行中复位、非对齐尾长、原地覆盖、归约、其他算子或完整网络。刚完成的标量RTL修复不属于这次VADD/VMUL向量矩阵，也未据此宣布标量双核gem5全部校准。

## 默认单核路径补充检查

另用新二进制在不启用研究互连的默认单核路径上运行原 RV VADD/VMUL 程序，VLEN=128/1024 bit，共4例。RV数值校验、全部访存地址/返回事务匹配、读写数量、完成及排空计数均通过，记录在 `legacy_regression/summary.json`。可用 `/home/ic/python38/bin/python3 test_by_agent/dual_veu_e2e/legacy_regression.py` 复现。

原 `rv_veu_e2e/verify_veu_e2e.py` 把 timing 来源统计固定为 legacy，而当前配置 CSV 使用 rtl_sim，因此原验证脚本的来源统计检查会报错；日志原样保留，本补充检查依据配置 CSV 核对来源统计，没有修改或跳过数值与事务检查。原目录现存二进制编译于2026-09-01，缺少当前配置的 console_cycle_trace 参数，无法直接作为当前源码的二进制对照。本报告的96例单/双核比较统一使用本次新编译二进制、同一研究互连和同一输入，未使用该旧二进制作为性能基线。

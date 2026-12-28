# 应龙 CPU 驱动 SAU 与 VEU 混合算子链

2026-12-22，基于本地 `npu_lpnpu-yinglong-develop-test`，64 KiB/bank，INT8。CPU 从 ROM 复位，执行 DMA 搬运，调用应龙矩阵乘驱动并配置 VEU，逐次轮询状态。输入、残差和权重由固定种子生成。

**实测 RTL 与 gem5 两个 SAU 后端均为 964 拍，最终 1024 字节全对。** 从 CPU 首次读取 mcycle 到第二次读取 mcycle 计时，含各阶段配置与等待。应用入口首次取指记为相对第 0 拍，CPU 在第 29742 拍完成逐字节读回并上报。详见[命令表](commands.csv)。

| 顺序 | 计算及存储 | 实测起止拍 |
| --- | --- | --- |
| SAU | 32×32 输入和第一组权重相乘，右移 3 位并饱和到 INT8，写入 0x29130000 | 163–394 |
| VEU | 从上层结果逐元素加上 0x29120800 的残差，分四条 VADD，每条处理 256 字节，写入 0x29140000 | 444–480，508–544，572–608，636–672 |
| SAU | 将 VEU 结果与第二组权重相乘，右移 3 位并饱和到 INT8，写入 0x29130400 | 777–1008 |

VEU 长度单位为位。参考应龙的 `software/benchmarks/yinglong_op_test/main.cpp` 的 CSR 配置和 `software/benchmarks/yinglong_sau_test/common/xklnn.h` 的指令定义。根据 `hardware/src/veu/VCU.sv` 第 281–305 行，每次处理 256 位。这里每条 VADD 设置 VEUVLEN=2048。所测残差加法无溢出。两次 GEMM 和四次 VADD 按依赖顺序执行，未测试两个引擎抢占同一 bank。

## 复现

在 gem5 工程根目录执行。离线模式读取随包指令字节和各组 RTL 事件的 SHA256，重新计算所有输入和整层参考，并运行 gem5 的 timing-baseline 与 timing 两个 SAU 后端。VEU 固定用 timing，复用工程已有的 `configs/brs/veu_timing_profile.csv` 中 rtl_vadd_c8 参数。

```bash
m=util/brs/yinglong_sau/mixed
python3 "$m/mixed.py"
cmp "$m/commands.csv" build/extra_mixed/replay/commands.csv
```

可用 `--gem5` 指定可执行文件。现场重测时按[上级说明](../README.md)准备工具链、64 KiB/bank 测试台及 npi_fsdb_probe。命令默认仅写入输出目录。

```bash
python3 "$m/mixed.py" --rtl "$LPNPU_HOME" --rtl-build build/yinglong_rtl64 --out build/extra_mixed/live
python3 "$m/mixed.py" --rtl "$LPNPU_HOME" --waves build/extra_mixed/live --out build/extra_mixed/audit
```

## 对拍依据

- 用 npi_fsdb_probe 从同一份 FSDB 导出上级回归的 39 个信号及本目录的 18 个信号。检查 CPU 启动与 DMA、取指、数据请求、SAU 74 次 CSR 握手和 VEU 30 次 CSR 握手（含轮询返回值）。SRAM 按 256 位核对 128 次 SAU 读、64 次 SAU 写、64 次 VEU 读、32 次 VEU 写，每层均对照独立标量参考。
- 信号公共前缀为 `top_sau_regress_tb.u_dut.u_dut_kui`。例如 `veu_crossbar_start` 首拍为 2156637 ps，`veu_crossbar_done` 首次完成为 2216613 ps，间隔 36 拍。第 +448 拍 `veu_sram_enable` 有效，`veu_sram_addr=0x29130000`。第 +456 拍向 0x29140000 写回，`veu_sram_wstrb=0xffffffff`。对应 `hardware/src/top/dut_kui.sv` 第 591–597、727–746 行。
- `src/brs/pipeline_mini_cpu.cc` 在写出上升沿采样记录后调用 `clockOneCycle()`，`src/brs/pipeline/pipeline_core.cc` 在该方法中推进 VEU。因而 VEU 模型时钟更新后的请求和锁变化在下一条总线边沿可见。脚本同时检查 gem5 的实际逐拍总线地址、读写类型、受理与响应，要求读请求后 3 拍返回。命令表按两个引擎各自 crossbar 的启动和完成计时。

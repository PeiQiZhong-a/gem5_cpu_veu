# 完整 MaxPooling 测试入口

完整算法、修改范围、计时口径和正式结果见 [REPORT.md](REPORT.md)。

- `run.py`：生成完整 RV 固件，运行单/双 VEU，并检查各阶段数值及访存行为。
- `check_regressions.py`：复测 VADD/VMUL，并验证 SAU/VEU 重叠仍被拒绝。
- `runs/comparisons.csv`：36 次正式仿真的 18 组对照。
- `runs/`：各用例固件、数据、命令、原始日志与统计。
- `smoke/`：4 次小尺寸检查。
- `regressions/`：12 次旧算子复测与 2 次预期报错的重叠检查。

这是手写机器码固件的完整 MaxPooling 算法测试，SAU tile 已适配当前 16×16 模型；不是直接编译原库的测试。

两核各占一个 bank 的新增测试见 [PARTITION_REPORT.md](PARTITION_REPORT.md)，由 `run_partition.py` 运行，16 次仿真的 8 组对照保存在 `partition_runs/comparisons.csv`。

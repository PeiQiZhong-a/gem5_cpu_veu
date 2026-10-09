# 完整 AvgPooling 测试

[REPORT.md](REPORT.md) 说明实际算法、计时、VLEN 适配、调度和结果。

- 当前正式数据：[cached_runs/comparisons.csv](cached_runs/comparisons.csv)，共 18 组单/双核对比。
- `cached_runs/raw.json` 和各用例目录：完整元数据、数值参考、固件及仿真轨迹。
- `cached_smoke/`：4 次边界值小尺寸检查。
- `vlen_check/`：一次设置长度的预期数值失败与每窗口重载的正确结果。

在工程根目录运行 `test_by_agent/dual_veu_avgpool/run.py --cached` 可复现当前正式矩阵。测试采用手写 RV 固件，完整执行原算子算法；不宣称已验证原库编译链。旧调度记录归档在 `archive/`，不进入主结果汇总。

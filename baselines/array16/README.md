# 重构版原生位积阵列基线

本基线以 2026-12-01 完成的 `array16_revision_5000_20261201` 全量运行作为面积和耗时参考。输入为 MutexShare 用例与 GSCL45nm 工艺库，指标为 DC 报告的 CombArea。

| 原始运行统计 | 数值 |
|---|---:|
| 完成的 DC 映射 | 5,000 / 5,000 |
| CombArea 总和 | 58,530,809.189426 |
| 单例端到端均时 | 11.962310 s |
| 单例 Yosys 与成功 DC 进程均时之和 | 11.781560 s |
| 单例前端均时 | 1.380166 s |
| 单例 DC 映射进程均时 | 10.401394 s |
| 单例 DC compile 均时 | 5.147487 s |
| 最高进程峰值 RSS | 1,426,740 KiB |

逐例参考见 [results.csv](reference/results.csv)，启动配置见 [run.json](reference/run.json)，实际启动记录见 [launch.csv](reference/launch.csv) 和 [runner.log](reference/runner.log)。原始运行的 5,000 份前端脚本、网表、日志与 DC 报告位于 [逐例档案](reference/raw)。

## 根入口

```sh
python3 run.py --flow array16-baseline --case 1 30 --jobs 10 --name array16_baseline_sample
```

用 `--case $(seq 1 5000)` 指定全量。四个 Yosys 线程、并发上限十例和操作系统调度均沿用原始配置。新结果输出到根目录的 `run/<name>/`。原版 Yosys＋ABC 使用 `--flow baseline`。

## 执行配置与来源

- Yosys 先做综合和进程降阶，以 `sixth_word_rewrite -array16` 处理字级结构，并执行原生共享。接着执行 `mux_network_trial`、`mux_route_share` 和后置逐位进位改写。符合条件的 16×16 乘积由 `product_arithmetic -array` 生成原生位积阵列并做 Dadda 压缩。随后运行 `booth_dadda -narrow` 处理剩余符合条件的乘积。
- 门级降阶后执行 `adder_protect`，按映射前清单保护被选中的 FA/HA。DC 使用 `set_map_only true`、`compile` 和 `report_area`。执行链未读取 SDC。
- `snapshot/` 保存回放用 Python、插件源码与七个运行插件、Yosys 0.70 二进制与数据、DC Tcl 和 GSCL45nm DB。三个链接原生共享库的插件在回放副本中将 ELF 依赖路径改为 `$ORIGIN/../native_share/native_share.so`。这三个 .so 的原件位于 `reference/plugins/`，冻结时的 Python 文件原件位于 `reference/runner_sources.tar.gz`。
- Yosys 上游提交为 `28ba3cb926fe376fa05ebfc1b921747d011d4557`。用例与 Liberty 继续读取工程公开输入路径，提交为 `6a75068034c4ce3b7b8b01d86b9361babff54ca2`。DC 继续使用 bm6 的 `Y-2026.03-SP2` 安装及许可证环境。
- 原运行选用了 `--no-hashes`。归档中的工具版本、执行脚本、插件加载顺序和源提交来自当时的清单，冻结副本取自原运行所在的工作区。

冻结根入口已对同批 0091、0118、1621 运行完整 mapping，CombArea 依次为 6,479.155881、31,303.248789、4,405.788397，三例与原归档逐例相同。回放的输入记录采用工程原 RTL 路径。[回放结果](../../run/architecture_frozen_ref_20261201/results.csv)

# datapath_logic

研究运算与选择逻辑的互斥共享优化。当前阶段不加载 SDC，只以标准单元网表的 CombArea 作为评测指标。

`python3 run.py --case 30` 默认运行 `open-array-columns`。Yosys 先在字级选择乘积共享、算术绑定和 MUX 路由。符合条件的宽乘积交给 Booth＋Dadda。16×16→32 乘积保留在字级，交给按可观察位宽工作的列压缩器。随后生成所需进位，完成门级展开和加法器覆盖。DC 读取 `premap.v`，用原始工艺库完成 map-only 映射并报告组合面积。[默认流程与代码审阅](docs/默认综合流程与代码审阅.md)

冻结的重构阵列版从 `--flow array16-baseline` 单独进入，5,000 例 CombArea 合计 58,530,809.19。`--flow sixth` 调用原先的第六轮前端。`--flow matrix` 运行独立的矩阵分解流程。`--flow baseline` 使用原版 Yosys 和 ABC `amap`。[冻结阵列版](baselines/array16/README.md) · [ABC 基线](baselines/yosys_abc/README.md)

## 使用

```bash
cd /hpc2hdd/home/haoyuetian/datapath_logic
python3 run.py --case 1 30 --name columns_default
python3 run.py --flow array16-baseline --case 1 30 --name frozen_array
python3 run.py --flow sixth --case 1 30 --name sixth_dc
python3 run.py --flow baseline --case 1 30 --name stock_abc
```

- `--case` 接受 1–5000 之间的公开用例编号。默认流程按给定顺序启动，各例完成后写一行 `results.csv`。
- `--jobs` 控制同时在跑的 case 数，默认 10，范围为 1–10。默认流程为每个 Yosys 设置 `YOSYS_MAX_THREADS=4`，DC 设置 `-max_cores 4`，继承作业的 CPU 亲和性，由操作系统分配空闲核。
- `--name` 指定 `run/` 下的新目录，省略时按北京时间命名。
- 不带研究开关的 `--flow optimized --mapper dc` 与 `--flow open-array-columns` 都使用默认流程。显式 `--mapper abc`、原有 `--product-study` 和 MUX 研究开关仍使用第六轮前端。`--matrix-control` 在矩阵流程中省略矩阵分解。

默认流程的 `elapsed_s` 是单例从启动前端到写出映射记录的墙钟时间，包含交接和许可证等待。`front_s`、`dc_s` 分别是 Yosys 与成功运行的 DC 进程时间。`dc_compile_s` 只计 DC 的 `compile`。它已包含在 `dc_s` 中。ABC 基线的 `elapsed_s` 是 Yosys／ABC 进程墙钟时间。

## 综合后按需检查等价

```bash
python3 run.py --verify-run area_baseline --case 1 2 3 --jobs 3
```

该命令读取选定运行中已有的 `netlist.v`，使用原 RTL 与原 Liberty 单元功能作对照。Yosys 构造覆盖全部输出位的差异电路，并对内部 X 值做显式编码。ABC 对差异电路做 BDD 化简，再检查是否存在使输出不同的二态输入。ABC 找到反例时，Yosys SAT 用同一组输入复验并保存两侧输出。ABC 未得出结论时，Yosys SAT 直接求解原始差异电路。每个用例从构造差异电路到完成验证共用一个时间上限（--verify-timeout），默认 30 秒，设为 0 则不限时。有时限时，ABC 使用当时剩余时间的一半，留出 Yosys 求解或复验的时间。验证每例绑定 1 个物理核，--jobs 最多 40。

每次检查保存于 `run/<运行名>/verification/<时间>/`。检查结果表记录网表摘要、证明方法、`equivalent`、`counterexample` 或 `timeout`。`verified_CombArea` 只在等价时填入，面积从这份受检网表计算。反例保存为 `counterexample.json`。反例或超时返回非零状态。

## 构建默认前端

```bash
source tools/env.sh
make -C src/auto_research/mixed_depth
make -C src/auto_research/columns matrix-guards
make -C src/auto_research/carry
```

以上三个目标生成当前流程使用的 `mixed_depth`、`auto_matrix_guards`、`auto_carry` 插件。共享、MUX、宽位 Booth、字级输出加法和加法器保护使用冻结快照内的六个插件。流程阶段由 `src/array_frontend.py` 指定，批次调度见 `src/array_flow.py`。[前端阶段](src/array_frontend.py) · [批次入口](src/array_flow.py)

## 保留的全量结果

`run/` 保存原版 Yosys `opt_share`＋DC、全程 DC、修复前第七轮和第八轮的 5,000 例原始结果。开放位列版的 5,000 例原始结果保存在同一目录。[全量结果索引](run/README.md) · [open-array-columns 5,000 例](run/open_array_columns_5000_20261202_114914/results.csv)

## 目录

| 目录 | 用途 |
|---|---|
| src/native_share/、src/xls_port/、src/current/ | 独立字级共享、上游 XLS 接入和历史多输出共享实现 |
| build/ | 各前端插件的编译产物 |
| tools/ | 当前运行的原版 Yosys、ABC 及构建依赖 |
| baselines/ | 当前流程来源与外部研究方法 |
| benchmarks/ | 官方 5000 个用例及补充研究数据 |
| ref/ | 原题、论文、参考工具源码与下载来源 |
| run/ | 历次批量映射、逐例对照和新运行的输出目录 |
| figure/ | SVG 电路图 |
| docs/ | 项目目录说明 |

## Git 仓库

run/ 及其所有结果、日志、PID 文件均不纳入 Git。
Yosys、ABC、公开用例及已有 Git 参考项目使用固定提交的子模块；克隆时可使用 git clone --recurse-submodules。
本机编译产物、构建依赖、下载压缩包及解压的第三方参考快照保留在 bm6，不纳入主仓库；对应来源、版本和校验值保存在 ref/SOURCES.json。

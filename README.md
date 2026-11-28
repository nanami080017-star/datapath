# datapath_logic

研究运算与选择逻辑的互斥共享优化。当前阶段不加载 SDC，只以标准单元网表的 CombArea 作为评测指标。

根目录入口默认启用联合优化。Yosys 打开公共二因子子积、公共三项和及三项和与互斥绑定的联合候选，再运行新版 Booth＋Dadda。位级展开后匹配全加器与半加器，在 DC map-only 中对选中的 FAX1 和 HAX1 实例设置 dont_touch，直接读取完成的 DC 报告。

用 --flow baseline 选择原版 Yosys＋ABC amap 基线。命令和参数见 [Yosys＋ABC 流程](baselines/yosys_abc/README.md)。

## 使用

在 bm6 上执行：

~~~bash
cd /hpc2hdd/home/haoyuetian/datapath_logic
python3 run.py --case 1
python3 run.py --flow baseline --case 1 2 3 --jobs 3 --name area_baseline
~~~

- --case：公开测试集编号，范围 1–5000。
- --jobs：最大并发 case 数，范围 1–10，默认 10；--jobs 1 为逐例执行。
- 每个 case 设置 YOSYS_MAX_THREADS=4，并绑定 4 个独立物理核；并发 case 的核心不重叠。
- --name：run/ 下的新输出目录名；省略时使用北京时间。已有同名目录不会覆盖。
- run.py 自动加载 tools/env.sh 中的 GCC 13.1.0 运行环境。
- --flow 选择 optimized 或 baseline，省略时为 optimized。两种流程都以无 SDC 的 CombArea 为指标。

基线的 results.csv 记录 case、CombArea 和整个 Yosys／ABC 进程的墙钟时间 elapsed_s。联合方案记录前端和成功的 DC 进程耗时，并复用配置与输入一致的既有结果。面积沿用原始工艺库数值。

## 综合后按需检查等价

```bash
python3 run.py --verify-run area_baseline --case 1 2 3 --jobs 3
```

该命令读取选定运行中已有的 `netlist.v`，使用原 RTL 与原 Liberty 单元功能作对照。Yosys 构造覆盖全部输出位的差异电路，并对内部 X 值做显式编码。ABC 对差异电路做 BDD 化简，再检查是否存在使输出不同的二态输入。ABC 找到反例时，Yosys SAT 用同一组输入复验并保存两侧输出。ABC 未得出结论时，Yosys SAT 直接求解原始差异电路。每个用例从构造差异电路到完成验证共用一个时间上限（--verify-timeout），默认 30 秒，设为 0 则不限时。有时限时，ABC 使用当时剩余时间的一半，留出 Yosys 求解或复验的时间。验证每例绑定 1 个物理核，--jobs 最多 40。

每次检查保存于 `run/<运行名>/verification/<时间>/`。检查结果表记录网表摘要、证明方法、`equivalent`、`counterexample` 或 `timeout`。`verified_CombArea` 只在等价时填入，面积从这份受检网表计算。反例保存为 `counterexample.json`。反例或超时返回非零状态。

## 构建和运行共享优化插件

在仓库根目录执行以下命令。

~~~bash
source tools/env.sh
make -C src/native_share -j4
make -C src/xls_port -j4
make -C src/current -j4

python3 run.py --flow baseline --case 1 --name demo_baseline
python3 run.py --flow baseline --case 1 --name demo_native --sharing-plugin build/native_share/native_share.so
python3 run.py --flow baseline --case 1 --name demo_xls_port --sharing-plugin build/xls_port/xls_share.so
python3 run.py --flow baseline --case 1 --name demo_current --sharing-plugin build/current/xls_share.so --sharing-strategy coupled-expressions
~~~

每套插件有独立的构建输出和源码摘要。独立字级共享、上游 XLS 参照及历史多输出插件的入口见[源码导览](src/README.md)。

## 已完成的全量结果

| 版本 | 逐例原始结果 | CombArea 合计 |
|---|---|---:|
| 无插件 Yosys＋ABC baseline | [run/baseline/results.csv](run/baseline/results.csv) | 149,134,510.6680 |
| 旧 XLS 移植版 | [run/xls_port/results.csv](run/xls_port/results.csv) | 81,017,798.3823 |
| 历史多输出共享插件 | [run/current/results.csv](run/current/results.csv) | 79,578,096.7371 |

三套各包含 case_0001 至 case_5000 的原始报告和网表。[全量结果索引](run/README.md)记录了实验设置、历史目录名和冻结插件。[逐例对照 CSV](run/comparison.csv)按用例编号汇合三套面积和耗时。

## 目录

| 目录 | 用途 |
|---|---|
| src/native_share/、src/xls_port/、src/current/ | 独立字级共享、上游 XLS 接入和历史多输出共享实现 |
| build/ | 各版本编译产物和源码摘要 |
| tools/ | 当前运行的原版 Yosys、ABC 及构建依赖 |
| baselines/ | 当前流程来源与外部研究方法 |
| benchmarks/ | 官方 5000 个用例及补充研究数据 |
| ref/ | 原题、论文、参考工具源码与下载来源 |
| run/ | 三套正式的 5,000 例结果、逐例对照和新运行的输出目录 |
| figure/ | SVG 电路图 |
| docs/ | 项目目录说明 |

联合方案的 [5,000 例汇总](run/native_followthrough_20261127/21_combined5000/summary.from_reports.json) 和 [逐例配对](run/native_followthrough_20261127/21_combined5000/paired_cases.from_reports.csv) 使用已有 DC 数据。

## Git 仓库

run/ 及其所有结果、日志、PID 文件均不纳入 Git。
Yosys、ABC、公开用例及已有 Git 参考项目使用固定提交的子模块；克隆时可使用 git clone --recurse-submodules。
本机编译产物、构建依赖、下载压缩包及解压的第三方参考快照保留在 bm6，不纳入主仓库；对应来源、版本和校验值保存在 ref/SOURCES.json。

# datapath_logic

研究运算与选择逻辑的互斥共享优化。当前阶段不加载 SDC，只以标准单元网表的 CombArea 作为评测指标。

根目录 `run.py` 默认使用第六轮优化前端和 DC map-only。Yosys 读入原始 Verilog 后，`sixth_word_rewrite` 在 RTLIL 上依次执行四因子整乘积 MUX 共享、四因子平衡乘法树（8 位和 16 位）以及直接输出加法的逐位进位改写。原生 Yosys 插件运行互斥绑定、MUX 提升、公共二因子、公共三项和及三项和与绑定的联合候选。随后运行多输出 MUX 共享、局部 MUX 接线和含 16 位适配的 Booth＋Dadda。`techmap` 后由 `adder_protect` 在同一个 Yosys 进程中识别、估价并将匹配的门组替换为 FAX1 和 HAX1，导出网表和实例清单。

`--mapper dc` 与 `--mapper abc` 使用相同前端和显式库加法器。DC 对选中实例设置 dont_touch。ABC 沿用冻结的 amap 命令映射其余门逻辑。原版 Yosys＋ABC 对照使用 `--flow baseline`。[基线说明](baselines/yosys_abc/README.md)

## 使用

在 bm6 上执行：

~~~bash
cd /hpc2hdd/home/haoyuetian/datapath_logic
python3 run.py --case 1
python3 run.py --case 1 --mapper abc --name optimized_abc_0001
python3 run.py --flow baseline --case 1 2 3 --jobs 3 --name area_baseline
~~~

- --case：公开测试集编号，范围 1–5000。
- --jobs：最大并发 case 数，范围 1–10，默认 10；--jobs 1 为逐例执行。
- 每个 case 设置 YOSYS_MAX_THREADS=4，并绑定 4 个独立物理核；并发 case 的核心不重叠。
- --name：run/ 下的新输出目录名；省略时使用北京时间。已有同名目录不会覆盖。
- run.py 自动加载 tools/env.sh 中的 GCC 13.1.0 运行环境。
- --flow 选择 optimized 或 baseline，省略时为 optimized。两种流程都以无 SDC 的 CombArea 为指标。

基线的 results.csv 记录 case、CombArea 和整个 Yosys／ABC 进程的墙钟时间 elapsed_s。第六轮配置对所选用例完整执行前端与所选映射器，分别记录前端和映射耗时。面积沿用原始工艺库数值。

## 综合后按需检查等价

```bash
python3 run.py --verify-run area_baseline --case 1 2 3 --jobs 3
```

该命令读取选定运行中已有的 `netlist.v`，使用原 RTL 与原 Liberty 单元功能作对照。Yosys 构造覆盖全部输出位的差异电路，并对内部 X 值做显式编码。ABC 对差异电路做 BDD 化简，再检查是否存在使输出不同的二态输入。ABC 找到反例时，Yosys SAT 用同一组输入复验并保存两侧输出。ABC 未得出结论时，Yosys SAT 直接求解原始差异电路。每个用例从构造差异电路到完成验证共用一个时间上限（--verify-timeout），默认 30 秒，设为 0 则不限时。有时限时，ABC 使用当时剩余时间的一半，留出 Yosys 求解或复验的时间。验证每例绑定 1 个物理核，--jobs 最多 40。

每次检查保存于 `run/<运行名>/verification/<时间>/`。检查结果表记录网表摘要、证明方法、`equivalent`、`counterexample` 或 `timeout`。`verified_CombArea` 只在等价时填入，面积从这份受检网表计算。反例保存为 `counterexample.json`。反例或超时返回非零状态。

## 构建优化前端

```bash
source tools/env.sh
make -C src/native_share -j4
make -C src/sixth_plugins -j4
```

早期 RTLIL 改写、MUX、Booth＋Dadda 和位级加法器插件位于 `src/sixth_plugins/`。Booth 部分积保留 Verilog 模板。Python 负责用例调度和统计，DC 的 Tcl 脚本位于 `src/dc/`。历史 XLS、多输出策略和 fallback 插件入口已停用，仍供查阅。部分 `src/current/` 源文件参与原生和 MUX 插件构建。

## 保留的全量结果

`run/` 保存原版 Yosys `opt_share`＋DC、全程 DC、修复前第七轮和当前第八轮的 5,000 例原始结果。运行配置、逐例网表和报告见[全量结果索引](run/README.md)。

## 目录

| 目录 | 用途 |
|---|---|
| src/native_share/、src/xls_port/、src/current/ | 独立字级共享、上游 XLS 接入和历史多输出共享实现 |
| build/ | 各版本编译产物和源码摘要 |
| tools/ | 当前运行的原版 Yosys、ABC 及构建依赖 |
| baselines/ | 当前流程来源与外部研究方法 |
| benchmarks/ | 官方 5000 个用例及补充研究数据 |
| ref/ | 原题、论文、参考工具源码与下载来源 |
| run/ | 四套 5,000 例结果、逐例对照和新运行的输出目录 |
| figure/ | SVG 电路图 |
| docs/ | 项目目录说明 |

## Git 仓库

run/ 及其所有结果、日志、PID 文件均不纳入 Git。
Yosys、ABC、公开用例及已有 Git 参考项目使用固定提交的子模块；克隆时可使用 git clone --recurse-submodules。
本机编译产物、构建依赖、下载压缩包及解压的第三方参考快照保留在 bm6，不纳入主仓库；对应来源、版本和校验值保存在 ref/SOURCES.json。

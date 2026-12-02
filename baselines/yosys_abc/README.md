# 无 SDC 的 Yosys＋ABC amap 面积基线

2026-11-17 用户选定 amap 面积导向映射。当前正常 baseline 不加载共享插件；输入为原始 tc.v 与 gscl45nm.lib，顶层 tc，仅统计 CombArea。历史 &nf 运行记录保留为默认 ABC 流程结果，不再作为当前 baseline。

## 固定来源

| 对象 | 提交 |
|---|---|
| Yosys | 28ba3cb926fe376fa05ebfc1b921747d011d4557 |
| ABC | 6c5104934c90eb3cdef9ea063318f7588908a185 |
| MutexShare-Case-Set | 6a75068034c4ce3b7b8b01d86b9361babff54ca2 |

## 实际流程

通过根目录 run.py --flow baseline 运行。基线的 ABC_SCRIPT 为：

~~~abc
strash; &get -n; &fraig -x; &put; scorr; dc2; dretime;
strash; &get -n; &dch -f; &put; amap
~~~

前缀逐条沿用 Yosys ABC_COMMAND_LIB，将末尾 &nf; &put 替换为 &put; amap。&put 将 GIA 及其 choice 转成 amap 接受的网络；amap 使用全部原版默认参数，默认 Q=0，采用面积导向选择。反相器成本按库面积计入。该配置是本项目经用户选定的流程，不称为 Yosys 默认 ABC 脚本。

每例执行：

~~~yosys
read_verilog "<原始 tc.v>"
synth -top tc -noabc
abc -exe "<原版 ABC>" -liberty "<原始 gscl45nm.lib>" -script "+strash; &get -n; &fraig -x; &put; scorr; dc2; dretime; strash; &get -n; &dch -f; &put; amap"
clean
write_verilog netlist.v
tee -o area.json stat -json -liberty "<原始 gscl45nm.lib>"
~~~

Yosys ABC 接口负责读取位级 BLIF、装入由原 Liberty 转换的库、执行上述命令及读取映射结果。不读取 SDC，不增加延迟目标、驱动、负载、单元过滤或其他 amap 参数。

## 命令来源

- [Yosys synth 实现](https://github.com/YosysHQ/yosys/blob/28ba3cb926fe376fa05ebfc1b921747d011d4557/techlibs/common/synth.cc)：内置综合及 -noabc。
- [Yosys ABC 接口与默认命令](https://github.com/YosysHQ/yosys/blob/28ba3cb926fe376fa05ebfc1b921747d011d4557/passes/techmap/abc.cc)：ABC_COMMAND_LIB；-script 的 +内联命令入口。
- [ABC amap 命令](https://github.com/YosysHQ/abc/blob/6c5104934c90eb3cdef9ea063318f7588908a185/src/base/abci/abc.c)：Abc_CommandAmap；&put 的原版 choice 转换。
- [amap 默认参数](https://github.com/YosysHQ/abc/blob/6c5104934c90eb3cdef9ea063318f7588908a185/src/map/amap/amapCore.c)：Amap_ManSetDefaultParams。
- [amap 面积比较与引用计数](https://github.com/YosysHQ/abc/blob/6c5104934c90eb3cdef9ea063318f7588908a185/src/map/amap/amapMatch.c)：Amap_CutCompareArea、Amap_ManMatchNode。
- [Yosys 面积统计](https://github.com/YosysHQ/yosys/blob/28ba3cb926fe376fa05ebfc1b921747d011d4557/passes/cmds/stat.cc)：stat -json -liberty。

## 指标与资源

CombArea = design.area − design.sequential_area，沿用原始 Liberty 的 area 数值。

每例 YOSYS_MAX_THREADS=4，绑定4个独立物理核；默认10例并发，各例核心不重叠。ABC amap 本身按原版实现执行，没有承诺将单个映射任务并行化。

run.json 保存流程、实际 ABC_SCRIPT、工具版本/提交、工具与输入SHA256、入口脚本SHA256和资源配置。每例保存 flow.ys、yosys.log、netlist.v、area.json、execution.json。results.csv 保存 case、CombArea、完整进程墙钟时间elapsed_s，按完成顺序写入。

## 当前基线运行

当前运行：run/baseline_amap_5000_10x4_20261117_102955，2026-11-17 10:29:55（北京时间）以nohup启动，PID 376344。

5000例，4核/例、10例并发，不加载插件。launch.json保存启动命令；run.json保存工具、脚本、输入摘要；run.log保存进度；results.csv保存已完成逐例结果。

最小流程核对run/amap_check_20261117_102347：case_0001 CombArea=13655.222100，&put转换449个choice后执行amap，正常导出。

## 历史默认 &nf 结果

run/baseline_5000_10x4_20261102_104733 使用原版默认 ABC_COMMAND_LIB 和 &nf。该目录与其全部原始结果保留，归类为历史默认流程。其数据不并入当前 amap baseline。

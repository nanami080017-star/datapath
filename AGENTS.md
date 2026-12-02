# datapath_logic 项目执行配置

## 当前任务范围（高优先级）

- 当前研究无时序约束的字级逻辑与互斥共享优化，只比较 CombArea。
- 原始 RTL 和 Liberty 来自 benchmarks/rtl/MutexShare-Case-Set；原始 tc.sdc 随公开仓库保留，当前流程不读取。
- 根目录默认使用 open-array-columns。Yosys 完成字级共享与 MUX 路由，宽乘积用 Booth＋Dadda，开放的乘加算术按位列压缩，按观察位生成进位，经加法器保护后交给 DC map-only。冻结阵列对照使用 `--flow array16-baseline`，先前的第六轮前端使用 `--flow sixth`。
- 原版 Yosys＋ABC 面积基线由 `--flow baseline` 显式选择。两个流程均不读取 SDC 或计算 TNS。
- 根目录 run.py 是唯一实验入口，支持 --case、--name 和 --jobs。结果保存在 run/，默认按北京时间命名。
- 默认流程的单例设置 YOSYS_MAX_THREADS=4、DC max_cores=4，并继承 CPU 亲和性以便操作系统自由调度。`--jobs` 控制并发，默认 10、最大 10。不自行增加时延目标、驱动、负载或单元过滤。

## 上游流程与来源（高优先级）

- 以题目原文、公开用例仓库、对应工具版本手册和上游源码为依据。命令、参数、单位与指标来源记录在 baselines/yosys_abc/README.md。
- 使用 Yosys 内置 synth -top tc -noabc，再通过 abc -exe 指定原版 ABC、-liberty 指定原始库。按用户2026-11-17授权，保留 ABC_COMMAND_LIB 映射前处理，将末尾 &nf; &put 改为 &put; amap，amap 使用原版默认参数；清理后导出网表并用 stat -json -liberty 统计面积。当前正常 baseline 不加载插件；历史 &nf 结果不再作为当前 baseline。
- -script 仅用于根 run.py 中已授权、冻结的 amap 命令链。禁止自行加入其他优化序列、-D、-constr 或映射参数；流程变更必须有明确来源与用户授权。
- Yosys、ABC 及其他第三方源码保持上游原版。未经用户明确授权，禁止修改源码、打补丁或替换工具内部算法。
- 原始 RTL、SDC、Liberty 不改写。无明确文档依据的步骤和换算不实现。
- 已删除的旧工作和结果不作为新基线依据，不复用其实现，不将补测指标并入当前场景。
- 保存实际工具版本、源码提交、输入与工具摘要、执行脚本、原始报告和逐例运行时间。
- 验证采用当前改动所需的最小有效检查，不反复冒烟测试，不自动运行全量实验。
- 研究参考源码、论文和原始下载记录保留在 ref/、baselines/ 和 benchmarks/，当前执行流程以根目录入口与流程文档为准。

## 服务器工作位置（高优先级）

- 本项目编辑、开发、测试、实验、研究和结果分析均直接在 bm6 进行，根目录为 /hpc2hdd/home/haoyuetian/datapath_logic。
- 本机项目目录保存 SSH 入口规则及说明用 SVG 结构图；工程源码、脚本和实验结果保留在服务器，不在本机同步或备份。
- 优先复用已认证的 bm6 SSH 会话；会话失效后自主重连，任务结束后保持连接。
- 解释问题时直接说明问题与处理结论，不追加题目和用户未要求的指标、检查或修复任务。
- 电路结构图使用 SVG，统一保存在本机 /Users/haoyuetian/Documents/ChatGPT/datapath_select/figure/，便于随时查看。结构图直接在本机绘制；工程开发、测试和实验仍在 bm6 完成。

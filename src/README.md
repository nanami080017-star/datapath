# 共享优化插件源码

两套插件都替换 Yosys 的 opt_share。XLS 移植版对应 11 月 17 日的全量对照，当前版对应 11 月 19 日 15:32 的全量实验。

| 版本 | 源码 | 入口 | 写回方式 |
|---|---|---|---|
| XLS 移植版 | [xls_port](xls_port/) | [pass.cpp](xls_port/pass.cpp) | 每轮提交一个最优候选，在新网表上继续搜索 |
| 当前版 | [current](current/) | [pass.cpp](current/pass.cpp) | 在初始网表上评估单项和联合方案，每个模块最多提交一次 |

## 共同流程

| 文件 | 作用 |
|---|---|
| visibility.cpp | 沿各使用端推导运算的使用条件，检查互斥 |
| resource_sharing.cpp | 从算术节点生成互斥绑定组，构造共享前后的连线 |
| selector_lifting.cpp | 从选择器分支构造改写，把选择移到算术操作数一侧 |
| use_closure.cpp | 组合不同选择器上的改写，计算何时覆盖一个运算的全部用途 |
| macc_sharing.cpp | 匹配带符号的加数和乘积项，构造共享算术和操作数选择器 |
| gate_cost.h、gate_cost.cpp | 建立位级逻辑图，将算术与选择器展开为用于估价的门级结构 |
| area.cpp | 按可观察输出估算改写引起的面积变化，保存最低报价 |
| rewrite.cpp | 将选中的改写复制到正式 RTLIL 模块并重连原输出 |

## 当前版的新增职责

| 文件 | 作用 |
|---|---|
| output_network.cpp | 汇总多个输出的条件需求，并在原选择结构上生成操作数绑定 |
| expression_choices.cpp | 抽取公共部分和，并组合公共和与绑定方案 |
| expression_extract.cpp | 提取多个乘积之间可共享的子乘积 |
| joint_compatibility.cpp | 检查候选组合的读取、写入及组合环 |
| joint_candidates.cpp | 生成联合候选与共享组剩余成员的组合 |
| joint_selection.cpp | 对组合整体估价、尝试删减并选出写回方案 |

讲解可以从两个 pass.cpp 对照入口开始，接着选一条共同路径讲 visibility → resource_sharing → macc_sharing → area → rewrite，再用当前版的联合选择说明两者差别。

两套都是 C++，源文件使用 .cpp 后缀。各自的 Makefile 列出编译单元，共用 [plugin.mk](plugin.mk) 的构建规则，产物分别位于 build/xls_port/ 与 build/current/。构建命令与结果入口见[仓库说明](../README.md)。

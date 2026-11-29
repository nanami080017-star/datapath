# 共享优化插件源码

| 版本 | 源码 | Yosys 入口 |
|---|---|---|
| 独立字级共享优化 | [实现](native_share/) | [native_share/pass.cpp](native_share/pass.cpp) |
| Google XLS 共享优化 | [上游源码与接入导览](xls_port/README.md) | [xls_port/pass.cpp](xls_port/pass.cpp) |
| 历史多输出共享插件 | [current](current/) | [current/pass.cpp](current/pass.cpp) |
| 旧 XLS 移植版 | Git 提交 `8e9c6a8` 中的 `src/xls_port/` | 同一提交中的 `src/xls_port/pass.cpp` |

## 根入口使用的第六轮前端

[word_rewrite.cpp](sixth_plugins/word_rewrite.cpp) 在 Yosys 读取原始 Verilog 后处理整乘积 MUX、四因子平衡树和直接输出加法。`combined_flow.py` 调度原生共享、两个 MUX pass 和 Booth＋Dadda。[adder_protection.cpp](sixth_plugins/adder_protection.cpp) 在位级 RTLIL 上识别并估算可替换的门组，为两条映射路径写出同一份带 FAX1 和 HAX1 的网表。FA 先按原足迹排序，剩余 HA 按共享普通门分组，用同一套 Liberty 覆盖比较保留和展开。组合保护的完整报价若高于裸网表，则清空保护清单。DC 在链接后从实例清单设置 `dont_touch`。构建命令和 `--mapper` 用法见根 README。

## 独立字级共享优化

1. [pass.cpp](native_share/pass.cpp) 从粗粒度 RTLIL 网表建立驱动、扇出及可观察边界。字级有回接的部分保留原接线，其它部分可以单独处理。
2. [binding.cpp](native_share/binding.cpp) 汇总各算术结果的使用条件。两两互斥且接线无环的运算可以绑定到一台算术单元。各条加数、乘积的符号、位宽、交换方向及输入 MUX 均体现在候选接线里。
3. [lifting.cpp](native_share/lifting.cpp) 从原 MUX 的各数据分支追踪算术源，构造把选择移到操作数侧的接法。若多个输出 MUX 共用生产者，既给单个输出报价，也给同时改这些输出的方案报价。
4. [area.cpp](current/area.cpp) 按测试库标定的位级面积，对完整候选及原接法比较。仍有其它用途的原运算继续计价；不同输出共用的逻辑只计一次。绑定候选依次通过原路由面积检查和局部 Liberty 覆盖复核才参与最终选择。被否决后继续比较余下候选。一次 `opt_share` 最多提交一个严格降低估计面积的可行方案。Yosys 的 `opt -full` 再次调入时，按当时的网表重建各使用条件。

## 历史多输出共享插件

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

## 多输出候选与联合选择

| 文件 | 作用 |
|---|---|
| output_network.cpp | 汇总多个输出的条件需求，并在原选择结构上生成操作数绑定 |
| expression_choices.cpp | 抽取公共部分和，并组合公共和与绑定方案 |
| expression_extract.cpp | 提取多个乘积之间可共享的子乘积 |
| joint_compatibility.cpp | 检查候选组合的读取、写入及组合环 |
| joint_candidates.cpp | 生成联合候选与共享组剩余成员的组合 |
| joint_selection.cpp | 对组合整体估价、尝试删减并选出写回方案 |

独立实现构建到 `build/native_share/`。两套历史插件的构建目录分别为 `build/xls_port/` 和 `build/current/`。构建和测评命令见[仓库说明](../README.md)。

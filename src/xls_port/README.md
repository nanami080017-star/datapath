# Google XLS 共享优化接入

本目录的 [upstream/](upstream/) 收录 Google XLS 提交 `1743b6a7dfc38764b1e1c94267d68a88e5c84651` 中本次用到的 pass、等价映射和命令入口，沿用上游的目录、文件名和函数名。插件链接完整上游源码构建的 XLS C++ 优化库，执行顺序为 `select_lifting → dce → resource_sharing → dce`。

| 职责 | XLS 源文件 | 代码入口 |
|---|---|---|
| 选择器提升 | [select_lifting_pass.cc](upstream/xls/passes/select_lifting_pass.cc)，[select_lifting_pass.h](upstream/xls/passes/select_lifting_pass.h) | `SelectLiftingPass::RunOnFunctionBaseInternal` |
| 互斥资源共享 | [resource_sharing_pass.cc](upstream/xls/passes/resource_sharing_pass.cc)，[resource_sharing_pass.h](upstream/xls/passes/resource_sharing_pass.h) | `ResourceSharingPass::RunOnFunctionBaseInternal` |
| 运算等价映射 | [resource_sharing_equivalence.cc](upstream/xls/passes/resource_sharing_equivalence.cc)，[resource_sharing_equivalence.h](upstream/xls/passes/resource_sharing_equivalence.h) | `EquivalenceMapping` |
| 删除无用节点 | [dce_pass.cc](upstream/xls/passes/dce_pass.cc)，[dce_pass.h](upstream/xls/passes/dce_pass.h) | `DeadCodeEliminationPass` |

[opt_main.cc](upstream/xls/tools/opt_main.cc) 是 XLS 命令入口。`tools/local/xls/main-1743b6a7df/` 保留冻结版本，当前插件从独立的 `tools/local/xls/sharing-6081a2ae/source` 构建。

以远端 `6081a2aecf0a4c63fdae613e9eff34aea0d42267` 为对照，两个 pass 自身的上游源码到此提交保持一致。本项目在原基座上同步 `cff1bef845` 的联合查询引擎修复、`d32e7e6170` 的 BDD 可见性修复，并应用 [连续共享的使用条件修复](upstream/patches/fix-chained-visibility.patch)。再次共享时，从原电路为组内所有成员重算使用条件，并验证它们与本次的其他成员互斥。无法证明时保留已有的合法共享，跳过本次合并。普通共享走原有逻辑。三个补丁的摘要随插件构建写入清单。

[pass.cpp](pass.cpp) 在 Yosys 的 `opt_share` 位置配置 XLS pass 和工艺库模型。[rtlil_bridge.cpp](rtlil_bridge.cpp) 在内存中把字级 RTLIL 转成 XLS IR，直接执行上游的 `SelectLiftingPass`、`DeadCodeEliminationPass`、`ResourceSharingPass`、`DeadCodeEliminationPass`，随后写回 RTLIL。原 `$pmux` 的选择端和分支顺序保持一致时，写回更新其 `A`、`B` 数据端口。默认使用 XLS 自带模型，工艺库一致的实验通过 `DATAPATH_XLS_MODELS` 加载 [GSCL45nm 标定模型](gscl45nm/README.md)。最终 CombArea 用测试集 Liberty 和 ABC `amap` 的映射结果计算。

在 bm6 项目根目录执行 `source tools/env.sh`，再执行 `make -C src/xls_port BUILD_DIR="$PWD/build/xls_port_6081a2ae"`。用 `run.py --sharing-plugin build/xls_port_6081a2ae/xls_share.so` 启动测评。旧插件的实验记录仍引用 `build/xls_port/xls_share.so`。

重建独立源码目录时，从 `main-1743b6a7df/source` 的冻结提交检出新的 worktree，指向原版 Bazel，然后在新 worktree 内应用 `src/xls_port/upstream/patches/` 下的补丁。

旧 XLS 移植的源码与测试可用 `git show 8e9c6a8:src/xls_port/<文件>` 查看。旧版全量结果位于 `run/xls_port/`。

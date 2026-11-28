# GSCL45nm 面积与延迟标定

字级模型基于公开测试集的 `gscl45nm.lib`。每个样本包含单个 XLS 运算及其端口形状，使用 `run.py` 中的 Yosys、ABC、Liberty 和 `amap` 命令链映射。面积按 Yosys `stat -json -liberty` 的组合单元面积统计，延迟取同一 ABC 映射网表在 `stime` 默认设置下的最长组合传播延迟，单位为 ps。样本无时钟和寄生参数，延迟供字级候选比较。

`characterize.py` 生成测量数据和 XLS `EstimatorModel` 文本。标定包含加减乘、逻辑、比较、选择器和门控。特征取操作的结果位宽、操作数位宽及分支数量，乘法特征对两个操作数对称。连线、常量和位拼接的模型代价设为零。`compile_models.py` 调用原版 XLS 模型编译接口拟合两个模型，记录未参与拟合的样本误差。对于非采样规格，XLS 按相应运算的回归模型估算。按位逻辑和选择器使用通用输入样本，实际常量和扇出会影响映射。

原生 C++ 插件把 `delay.compiled.textproto` 和 `area.compiled.textproto` 注册为 `gscl45nm`。将 `DATAPATH_XLS_MODELS` 设为这两个文件所在目录的绝对路径，以 `run.py --sharing-plugin build/xls_port/xls_share.so` 运行实验。实验记录保存插件及两个模型的摘要。`opt_main.cc` 是独立的 XLS 命令行入口，供单独检查模型使用。

在 bm6 项目根目录加载 `tools/env.sh`，执行 `python3 src/xls_port/gscl45nm/characterize.py <模型目录>`。将本源目录链接到固定版本 XLS 的 `xls/tools/gscl45nm`，通过该版本 Bazel 构建 `//xls/tools/gscl45nm:compile_models` 和 `//xls/tools/gscl45nm:opt_main_gscl45nm`。执行编译后的 `compile_models <模型目录>`，再把 `opt_main_gscl45nm` 放入模型目录。

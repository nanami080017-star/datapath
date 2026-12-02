# 原生共享的 FA/HA 主报价

独立研究插件覆盖先加载的 opt_share 注册。候选构造、排序规则、区域可写性、候选的路由判决以及原 Liberty 路由覆盖条件沿用 native_share。候选排序所使用的主 AreaQuote 换为下述结构模型。按相同的总体观察根成本取差，正负阈值保持原样。

MACC 单元与候选条目共同生成乘积点和加法点。每个点的模权由操作数实际位宽、符号位和加减极性决定，负权以反相值和常量偏置表示。高于结果模宽的点舍弃。重复点进一列，常量点按偏置的二进制进位规约。逐列使用三输入和二输入计数器，进位送下一列。同形的算术门和计数器输入以已有布尔节点标识复用。普通加减和 ALU 使用逐位进位结构，ALU 的 X、CO 作为可观察节点定价。CO、Y 对同一对端的贡献按整模块观察者的存活引用增量计入。

GSCL45 FA、HA 同时有和、进位读者时分别计一个 FAX1（8.9167）、HAX1（4.6930）。孤立 HA 和位、进位分别计 XOR2、AND2；孤立 FA 和位用 FAX1 价，孤立多数进位用 OR2 加三个 NAND2 价；位未观察且不在有观察的输出扇入时计零。原制程价用于布尔门。同一物理节点的实际报价随两个输出的引用变化。计数器的任一输出可先被加入或移出存活集；两个输出同时活跃时才扣配对差额。

独立正项的有符号／无符号 32×32→64 以及有符号 33×33→64 能进入之后的宽 Booth 核。这些单元和同形候选用原 maccmap 代理。本模型没有专用宽 Booth 的工艺报价。其它乘积项，包括原生 16×16 阵列可接收的单乘形状，以逐列相同权点报价；列压缩方案是面积代理。它也将普通 ALU 的存活逐位评估，包括后端保留较窄 ALU 的情形。

使用现有 bm6 工具链构建，无需重新生成基线插件：

    source baselines/array16/snapshot/tools/env.sh
    make -j4 -C src/auto_research/native_protected_quote

保留冻结前端加载插件的顺序，在第一次运行 synth/opt 之前加入：

    plugin -i /hpc2hdd/home/haoyuetian/datapath_logic/build/auto_native_protected_quote/auto_native_protected_quote.so

已链接的替换插件以本地符号实现主报价。原插件仍可供依赖它的后续插件加载。NATIVE_SHARE 行保留，新增 NATIVE_PROTECTED_QUOTE 行统计有效候选数、实际展开 MACC 与 ALU 的次数，以及继续使用原报价的宽 Booth 形状次数。次数包含每轮基线和候选罩层访值，不能解释为互异操作单元数。

编译与链接完成，墙钟 20.11 秒，记录的峰值 458,520 KiB。[构建记录](../../../run/auto_research_arithmetic_islands_20261202/native_protected_final_build.log)

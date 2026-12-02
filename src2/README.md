# open-array-columns

用于 MutexShare 用例的独立综合源码。前端在字级完成乘积共享、算术绑定与 MUX 路由，再生成 Booth 部分积、压缩位列并构造末级进位。门级选中的 FA、HA 交给 DC 保护，其余门由 DC map-only 映射。插件、前端调度和 DC Tcl 源码集中在本目录。项目原始 RTL、工艺库和工具安装共用。

| 位置 | 用途 |
|---|---|
| `frontend.py` | 按执行顺序生成每例 Yosys 脚本 |
| `word/`、`product_arithmetic/` | 乘积树、跨 MUX 的操作数共享、直接输出加法和算术内核 |
| `native_share/`、`shared/` | 字级绑定、公共表达式、MUX 候选与成本计算 |
| `mux/` | 多输出 MUX 选择网络与局部路由 |
| `booth/` | 三类宽乘积的 Booth＋Dadda 实现和部分积模板 |
| `protection/` | 压缩器端点交接及门级 FA、HA 覆盖 |
| `columns/` | MACC 输入定义性、带符号位堆与按有效位宽的列压缩 |
| `carry/` | 按实际读端生成末级进位 |
| `dc/map.tcl`、`flow.py` | DC 映射、调度及面积和耗时记录 |

构建使用项目的 `tools/local/bin/yosys-config`，输出到 `build/src2/`。运行使用原始 `gscl45nm.lib`、已有的 `build/dc/gscl45nm.db` 和 bm6 的 DC 安装。

在项目根目录可以使用以下命令。

```bash
source tools/env.sh
make -C src2 -j4
python3 -m src2.flow --case 1 30 --name open_array_columns_src2
```

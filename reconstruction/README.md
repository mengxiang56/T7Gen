# MGen 标准单元版图生成器

MGen 是 StdGen 的独立 C++ 重构，在 Linux x86-64 上独立生成标准单元 GDSII。输入沿用当前目录原版的 JSON、扁平晶体管 CDL 和从零开始的子电路序号。生成、求解和写图全部由此目录下的 C++ 实现。原程序只在差分测试里用作参照。[当前版本的宽度、布局和布线回归](results/parser-context/report.md) · [上一版本的兼容性结果](results/compatibility.md)

## 运行

MGen 单颗主路径默认使用 1,800 秒预算。在 H240 多行配置中，布局与 population 共用完整主预算，启用的 SAT 兜底单独计时。H240 多行可显式设置整数 `para.H240_SECONDS` 为 1–3,600 秒，设为 0 时取消多行布局及 population 的墙钟截止，按既有行分配、块序及代数搜索至收敛，SAT 仍用自己的单次预算。其他入口的上限为 1,800。外部 LVS、填充与 DRC 单独计时。

H240 单行后端对超过 24 管的网表先尝试双排共享扩散与按网络布线。原库最大单元 DCCKBD24（124 管）在 600 秒预算内达到单行宽度下界并通过 LVS、布线和填充后 DRC。报告提供逐颗实测、失败结果、默认 GDS 和可复现的运行方式。[600 秒容量和宽度报告](results/tsmc7-scale600/report.md)

重复结构较少的 H240 大单元可以用 `bin/MGen-complex-preview` 和 `para.H240_COMPLEX_SEARCH=1` 尝试双排扩散路径和联合布线。这个入口用于研究。输出 GDS 后须分别检查单体 LVS、详细布线以及填充后阵列 DRC。98 管 CMPE42D4 的实测结果、下界和复现命令见[复杂单元报告](results/tsmc7-complex600/report.md)。

默认工艺为 ASAP7。配置 `technology=tsmc7-h240-p57-svt` 可使用通用 SMT 布局、遗传布线与 TSMC7 绘图后端。该单行流程面向 H240/P57、两鳍 SVT，支持不连续的有源区、栅源漏本地短接，以及必要时的 M2 跨线。复杂单元仍须逐颗检查镜像拼接、布线和填充后的 GDS。[VG/VD 接点与镜像拼接的 19 颗大单元验证](results/tsmc7-vg/report.md) · [最小宽度优先、扩散共享及 16 颗单元回归](results/tsmc7-minwidth/report.md) · [此前的复杂单元 DRC 修正、回归和复现方法](results/tsmc7-routing/report.md) · [上一版逐规则报告](results/tsmc7-complex/report.md)。NAND3 和 AOI21 使用同一入口从原库网表生成。[285 nm 单元的 LVS、拼接、布线和填充后 DRC](results/tsmc7-285/report.md) · [342 nm 版对照](results/tsmc7-generic/report.md) · [历史 NAND2 专用模板的实测](results/tsmc7-nand2/report.md)

### H240 正式全库邻居验收

本流程在项目中称为 **MDRC**。`$GDS` 和 `$LEF` 指定本次待测单元；测试原库单元时，两者均取该型号的原厂视图。流程以 H240 原库的 1,122 个型号为邻居，检查摆位、详细布线和填充三个阶段。

从项目根目录执行。输出目录放在宿主机和 EDA 容器同路径可见的共享盘上。第一次使用新目录。

```bash
bash reconstruction/tsmc7/run_h240_fixture.sh --full-library "$N7_ROOT" "$GDS" "$LEF" "$OUT"
```

只编排夹具可追加 `--plan-only`。随后用相同命令追加 `--resume` 继续，已完成三阶段测量的夹具自动跳过。一次输出只允许一个调度器。只调整并行夹具数可以续跑，每次执行的配置记在 `executions.jsonl`。更换输入或改变会影响版图和分批的配置时使用新目录。

[正式运行配置](tsmc7/catalog_config.json) 统一设置每张图的用例数、并行夹具数、每张图的 Innovus 核数和 Pegasus 进程、线程数。每次运行把实际值、输入哈希和 PDK 路径写入 `$OUT/results/run.json`。夹具数量由单元和用例清单决定。主组、错位组和 tap 组均走正式回读，依次统计摆位、详细布线和显式 DM0 后的 Calibre 标记，按需执行去线、去 DUT、去端帽对照。全库结论查看 `coverage-1122.csv`、`final-attribution.csv`、`endcap-controls.csv` 和 `summary.json`。命令执行成功表示报告完成，逐型号通过情况见覆盖表。

公共验收代码位于 `tsmc7/catalog_flow/`。历史版本的实验脚本可从 Git 历史查阅。

### H240 单元 DRC 与引脚接入

验证一对待交付的 GDS 和 LEF 时，从项目根目录运行以下入口。输出目录须为新目录。运行环境需要 H240 原库、KLayout Python、Innovus 和 Calibre。

```bash
bash reconstruction/tsmc7/run_h240_fixture.sh --qualify "$N7_ROOT" "$GDS" "$LEF" "$OUT"
```

入口从 LEF 读取边界和信号引脚，核对 GDS 工艺网格、边界和顶层名。先测裸单元，再生成无信号布线的拼接场景，最后对每个信号脚分别生成只有一个目标引脚接线的设计。默认选自身、同名原库单元（若存在）、可找到的同高奇宽和偶宽逻辑邻居、FILL2 与 TAPCELL。用可重复的 `--neighbor NAME` 指定原库邻居，`--pin-neighbor NAME` 指定接入环境。`--peer GDS LEF` 加入另一颗生成单元。`--all-neighbors` 展开 core、bcore、bcoreExt 及边界邻居。双行单元按 LEF 电源轨选行，并核对 DEF 站点。边界使用 addEndCap 实际生成的实例，在切行处测试凹角、凸角和边缘。`--all-offsets` 枚举竖直相邻时有正长度重叠的所有整站点横向偏移，`--both-site-phases` 增加起始站点的两种奇偶相位。仍须查看最终合法性和实际接缝覆盖。

`--cases FILE` 可增加指定混合邻居和角接场景。JSON 为数组，每项给出 `label` 和 `cells`。每个实例的四个字段依次是 master（目标用 `@target`）、相对 x 站点、相对 y 行、是否左右镜像。原库 master 须已选入。用 `--placement-case ID --batch 1` 可将个别摆位单独复测，保留同样的邻居选项，并从覆盖表核对重新摆位的朝向与奇偶相位。

`manifest.json` 保存输入哈希和全部计划坐标。`coverage.csv` 逐例记录 DEF 核对、放置违规、连通和 DRC。`contacts.csv` 给出已尝试接触的方向、相对偏移、朝向、站点相位和有效性。`neighbor-coverage.csv` 列出所读原库的每个 master。`footprint-markers.csv` 包含与目标外框相交的规则候选。`summary.json` 给出分阶段结果。入口返回 0 代表本次测试范围通过，1 代表检测到失败，3 代表待复核或覆盖不足。工具和输入异常会中止运行。跨主机运行可依次调用 `qualify_cell.py`、输出目录的 `qualification_eda.sh innovus`、`qualification_report.py flatten`、`qualification_eda.sh calibre` 和 `qualification_report.py report`。脚本使用的 deck 与项目现有块级配置一致。

全库纯拼接使用 `--all-neighbors --abutment-only --batch 128`。额外 tap 用例按最终 DEF 的实际选型归档。`master-coverage.csv` 是逐 master 判定，`placement-gaps.csv.gz` 可按双方朝向与站点奇偶查询遗漏偏移，端帽按 `boundary-directions.csv` 查看。全库模式默认测试每个代表性边、行高和偏移能找到的轨道兼容朝向，方向和偏移的未测集合仍须查看覆盖表。[BUFFD6 全库实跑、独立复测及覆盖明细](results/tsmc7-qualification/BUFFD6/full-library/report.md)

对已生成的全库拼接夹具执行 Innovus 集成验证时，使用以下入口。它也会处理输入下带有作业清单的 `tap-fixtures`。扫描单元等需要沿用已验收摆位时，可用 `--frozen` 指定主组作业。放置与布线阶段用相同的实际 tap 型号，信号网按原计划连接。原始无布线直拼结果继续保留，隔开后的接触单独计数。

```bash
bash reconstruction/tsmc7/run_h240_fixture.sh --integrate-library "$N7_ROOT" "$QUALIFIED_FIXTURES" "$NEW_OUTPUT"
```

一站点空位用 H240 原库的常规 FILL1 候选和 FILL1NOBCM 替换表选型。生成器在已识别的注入边和目标有源区之间预留两站点 FILL2，导入摆位时也保护可能合并成较大 filler 的连续空位。最终 DEF 的实际 tap 和相邻图形须通过复核。布线后按 prBoundary 执行 Pegasus 填充，开启 DM0。Calibre 分别检查 H240.OD.S.1.10 和 H240.OD.S.29，逐夹具的 `library-integration.json` 同时记录全图其他规则、实际 filler、tap、未落位探针和布线连通。退出码 0 为本夹具范围通过，1 为物理检查失败，3 为覆盖不足。各阶段实际产物须完整。已有信号计划和针对环境修正的 DEF 可用 `replay_library_placement.py` 生成新输入。其 `--od-check` 可根据同图 Calibre 的两条 OD 规则定位空档、复核两端实际 OD，在已验证的等宽 filler 组合中重排；`--tap-report` 可处理与测试 tap 相邻的冗余自动 tap。每次修改都须重新执行布线、填充和全规则检查。用本次归档原位重跑的方法见[BUFFD6 正式集成验证](results/tsmc7-qualification/BUFFD6/integrated-library/report.md)。

以网表和原库单元名调用旧入口时，默认生成主候选、提取单元 LEF 并经过上述三项检查。复现旧版 6×5 多实例布线、LVS 和填充选优实验时，在网表参数前使用 `--legacy-array`。[BUFFD6 试点与独立复测](results/tsmc7-qualification/BUFFD6/report.md)

### TSMC7 多行候选

双行反馈搜索沿截线拥塞排名，每批取 20 类行分配。首轮每类试 2 种去镜像块序，次轮复用已测记录，加深至累计 10 种。各类行分配共用单颗预算。[CMPE42D1 分轮实测与覆盖表](results/tsmc7-native-multirow/cmpe42d1-round-quota-dec04/README.md)

H240/P57 两鳍 SVT 使用同一个 `bin/MGen`。设置 `para.NUM_ROWS` 生成指定行数，设置 `para.H240_ROUTE_ALTERNATIVES=1` 同时输出此次搜索找到的候选。下面的批处理入口默认尝试原库的 1、2、3、4 行，每次单颗的布局与主路径布线默认合计限 1,800 秒。可显式指定更短预算。需要新建输出目录，每行分别保存 GDS、输入配置和日志。示例从本次归档读取真实 CMPE42D4 的配置和网表。

```bash
python3 reconstruction/tsmc7/row_sweep.py \
  reconstruction/results/tsmc7-multirow/current/CMPE42D4/r1/config.json 0 /tmp/cmpe-row-sweep
```

具备 KLayout、Innovus、Pegasus 和 Calibre 的环境可继续执行以下命令。默认对每份不同的 GDS 跑 LVS 和单体 DRC，对每种行数的默认版加做 30 颗阵列详细布线和填充后 DRC。`--arrays all` 对每份候选加做阵列验收。`candidates.tsv` 列出全部文件，`selection.tsv` 分别给出已生成、LVS 正确、阵列验收通过的最窄文件；相应条件尚未满足时不列该项。验收后可直接取 `accepted/` 中对应行数的 GDS 链接。该目录仅发布 LVS、外部连通、详细布线和填充后 DRC 全部通过的最窄实测候选。

```bash
python3 reconstruction/tsmc7/evaluate_rows.py /tmp/cmpe-row-sweep --pdk /home/mengxiang/7nm
```

每行高 240 nm。H240 多行主路径以源漏连接块为单位调用原版的块内布局、分行和全局拼接模型。分行保留原版对最宽行和纵向跨度的目标，全局拼接先最小化宽度，再最小化水平线长。布线器在整颗单元上搜索，器件接入、跨行金属、通孔和供电避让使用同一坐标系。固定当前分行和块内解后，每次未布通均排除该组全局位置与翻转，再解相同的目标。找到可出图布局后归档该布局成功的布线候选。超时或当前模型耗尽时，日志记录退出阶段。

`para.max_metal_layer` 指定多行内部金属上限，默认 2，可选 2、3、4、5。批处理可用 `--max-metal-layer 3` 覆盖。每个候选记录实际最高层、VIA0 至 VIA4 的不同物理孔总数、实际占行数和跨行信号网数。跨行信号网按栅、源、漏统计，去除电源。实际占行不足的 GDS 保留在候选表中，按请求行数挑选通过版时会排除。安装版测试包括原版模型对照、轨道相位测试、2–4 行 LVS 和阵列回归。[本版回归报告](results/tsmc7-native-multirow/report.md)

旧切分路径的结构、测得宽度和验收结果可用于历史对比。[结构对照](results/tsmc7-stdgen-multirow-audit/algorithm-comparison.md) · [旧版 CMPE42D4 通过版](results/tsmc7-row-closure/report.md)

以下命令可直接从项目根目录运行。示例复制网表和配置到临时目录，因为配置中的相对路径按进程工作目录解析。

```bash
generator="$PWD/reconstruction/bin/MGen"
work=$(mktemp -d)
cp reverse/examples/nand2/{cfg.json,nand.cdl} "$work/"
(cd "$work" && "$generator" cfg.json 0 debug)
ls "$work"/*.gds2
```

正常命令为 `MGen CONFIG INDEX`。ASAP7 添加第三个位置参数时同时写出分网调试图。ASAP7 布线有未接通网络时也写调试图，日志标出失败网络，退出码为 255。配置的 `paths.outputPath` 是文件名前缀，作为目录使用时需提供末尾的斜杠并预先创建目录。直接布局分支在工作目录写 `test.smt2`。随机搜索默认取时钟种子，重构版还接受环境变量 `STDGEN_SEED` 以便重复测试。要重现本目录保存的 NAND2 样本，可在命令前设置 `STDGEN_SEED=1`。

### H240 多行限时 SAT 兜底

在双行及以上、最高 M2 的 `population` 配置中，将 `para.H240_SAT_FALLBACK` 设为 `true` 可启用兜底。默认关闭。`H240_SAT_SECONDS` 是单次求解的墙钟上限（默认 180 秒），`H240_SAT_TOP_K` 是不同摆位数上限（默认 3）。主路径使用完整的 `H240_SECONDS`。每次候选调用从触发时起获得自己的 `H240_SAT_SECONDS`。种子批次提前调用 SAT 后，布局和 population 继续使用原有剩余主预算。主预算用尽时，已有候选仍可进入剩余的 Top-K 名额。日志的 `route_s` 记录主路径布线，`sat_s` 单列兜底耗时，`main_s` 与 `sat_s` 之和为搜索墙钟时间 `total_s`。启用后，先尝试原生布线与出图门禁，再将候选按剩余断网数、共栅列数和接点模式排序。SAT 运行需要可在 PATH 中调用的 Python 3.9+ 及 `z3-solver`。启用 `H240_LIBRARY_NEIGHBORS` 时，SAT 同时保护左右镜像的 M2 端距。

自动多行 population 搜索可用环境变量 `STDGEN_SEARCH_CHECKPOINT` 指定本地保存目录。每个器件摆位保存 `devices.tsv`；每个接点模式和种子保存各网的连通状态、接点、分支和线段。再次用同一二进制、网表和目录运行时，布局求解会重新枚举；命中相同摆位、接点模式与种子的已完成失败尝试时读取布线结果，并跳过已判 UNSAT 的同一 SAT 候选。进行中的 Z3 求解和 population 代数从头计算。一次只允许一个进程写同一单元目录。

可选的 `paths.h240LefKit` 指向 T7 工艺根目录，MGen 在归档 GDS 后使用原有导出器生成同名前缀的 LEF。固定底图复测可提供 `paths.h240FixedDevices`（每行依次为器件名、行号、左扩散列、左网、栅网、右网）及 `paths.h240FixedCpo`（每行一个半纳米整数矩形，依次为左、下、右、上）。输入须与 CDL 及固定宽度匹配，信号接点与布线由程序重新生成。[CMPE42D1 实测、命令和签核范围](results/h240-sat-bridge/stage3/README.md)

## 从源代码构建

构建需要 CMake 3.16 或更新版本、C++17 编译器、GNU libstdc++ 的 PBDS 配对堆头文件和 Z3 C++ 开发头文件。源树内含原程序使用的 nlohmann/json 3.11.3。CMake 优先链接项目附带的 Z3 4.13.1，仅向动态加载器提供这一份求解库。编译器所需的 C++ 运行时由系统提供。用户可用 `-DZ3_LIBRARY=/.../libz3.so` 指定其他版本，不同求解器版本可能选择不同的布局。

```bash
cmake -S reconstruction -B /tmp/stdgen-cxx-build -DCMAKE_BUILD_TYPE=Release
cmake --build /tmp/stdgen-cxx-build --parallel 6
cmake --install /tmp/stdgen-cxx-build --prefix /tmp/stdgen-install
```

安装目录的 `bin/MGen` 可在原程序所在目录以外运行。旧脚本可继续使用同目录的 `StdGen` 兼容入口。原版的可执行文件、REA 快照、伪代码以及历史 GDS 均不是构建或运行依赖。[CMake 工程](CMakeLists.txt) · [JSON 库许可证](third_party/nlohmann/LICENSE.MIT)

## 实现和依据

| 阶段 | 重构实现和核对点 |
| --- | --- |
| 入口和配置 | [main.cpp](main.cpp) 解析位置参数，读取原版的两个路径和八个数值参数，保留缺省值、调试输出条件和布线失败返回码。[原版入口](../reverse/pseudocode/415830_main.c) |
| CDL 和拆指 | [placement.cpp](placement.cpp) 读取器件和连接，处理被原版过滤的 dummy 管，保存剩余鳍数并追加并联的两鳍指。[解析对象生命周期](parser_storage.hpp) 和 [内存复用](parser_arena.hpp) 重建前序子电路对网络遍历顺序的影响。[原版拆指](../reverse/pseudocode/419ef0_CDLparser_splitFinger.c) |
| 单块布局 | [single_block.cpp](single_block.cpp) 按器件次序创建 Z3 列、翻转、左右端合并以及同列栅约束，优化宽度和内部网水平跨度。[原版局部模型入口](../reverse/all-functions/placement/SdcPlacement/433940_placement_without_partition.c) |
| 分块和多行 | [placement_blocks.cpp](placement_blocks.cpp) 从非电源的源漏连通分量取得块，做局部布局、行分配和可左右镜像的块级全局布局。栅和电源在不同阶段参与不同目标。[原版分支](../reverse/pseudocode/43c100_placement_with_partition.c) · [行分配](../reverse/all-functions/placement/SdcPlacement/4341a0_block_row_assignment.c) |
| 布线 | [routing.cpp](routing.cpp) 建立按行交替朝向的接点和分层网格，按最小生成树连接端点，执行种群初始化、轮盘选择、空间交叉、局部拆线及重布。评分考虑接通比例和加权布线代价。A* 使用配对堆，在总估价相同时优先已走代价较大的节点。[原版寻路](../reverse/all-functions/routing/SimpleRouter/492ae0_connectPinSets.c) · [原版遗传搜索](../reverse/pseudocode/46fa10_GARouter_run.c) · [原版评分](../reverse/pseudocode/47d130_RouterResult_getFitness.c) |
| GDSII | [gds.cpp](gds.cpp) 按行生成鳍、栅切口、源漏、金属、过孔、电源轨和引脚文本。共享电源轨、空列、奇数栅距和分网图的固定坐标刻度各自处理。数据库单位为 0.25 nm。[原版写图入口](../reverse/pseudocode/415830_main.c) |

作者论文也描述了晶体管聚类、行分配、两级布局和遗传顺序布线。这里的实现以本机二进制中实际被调用的分支、导出的 SMT 以及运行结果为依据。[ISEDA 论文](https://ieeexplore.ieee.org/abstract/document/11101126)

## 重跑验证

回归检查需要 Python 3、KLayout Python API、NetworkX 和 `z3` 命令行。原版测试需要同一项目中的 `StdGen` 和 `libs/`。

```bash
./reconstruction/reproduce.sh
python3 reconstruction/verification/matrix.py reconstruction/bin/MGen /tmp/stdgen-cases-new
```

第一条命令重新编译，并对 NAND2 的主图、调试图及金属连通做对照。第二条命令在一个新目录运行综合用例，保存两边的输入、日志、GDS 和 JSON 结果。对已有库可使用 `--cdl FILE --only CELL1 CELL2`，或用 `--selection reconstruction/results/library.json` 重跑保存的样本名单。对子电路通过实际库内序号取值，包含同名子电路时按各自序号验证。

[电路核对](verification/circuit.py) 从最终 GDS 的栅切口、有源区、扩散接点、金属和过孔提取晶体管连接图，再与输入 CDL 的图做同构检查。比较保留器件极性、鳍数、栅端和外部端口名，允许等效源漏互换。相同名称的多条电源轨按外部理想电源处理。体端按固定阱模板假定接到对应电源，井接触的物理连续性需要工艺提取规则验证。脚本还把重构版求得的器件位置、翻转以及宽度代入原版直接布局分支导出的硬约束。[差分测试程序](verification/matrix.py)

下面的压力用例给定一个已布局网表，使截面布线资源低于跨截面网络数，可单独检查遗传布线多代选择、重布和失败网络标记。

```bash
cmake --build /tmp/stdgen-cxx-build --target routing-capacity-check routing-ties-check
/tmp/stdgen-cxx-build/routing-ties-check
/tmp/stdgen-cxx-build/routing-capacity-check
```

## H240/P57 受控物理集成库

七颗已验证视图的 [受控库使用说明](results/tsmc7-controlled-library/README.md) 包含合并 LEF/GDS、tap 与 filler 流程、DM0 配置和七颗联合实测。针对后端 M2 与 VG 的 [回归记录](results/tsmc7-qualification/backend-repair/report.md) 单列候选及其摆位限制。正常 H240 生成入口启用 H240_LIBRARY_NEIGHBORS；旧镜像阵列的历史二进制保留供复现。

当前 Innovus 受控物理库 v2 含九颗生成单元。AOI21D3 与 AO211D4 已通过修复后全库邻居验证并合并，ND4D2 仍有详细布线 M1 trim 标记。三颗的原库邻居、实际接触、非法摆位及未测组合均可逐项查询。[正式验证报告](results/tsmc7-qualification/repaired-full-library/report.md) · [受控库 v2](results/tsmc7-controlled-library-v2.zip) · [装载与摆位约束](results/tsmc7-controlled-library-v2/README.md)

# MGen 项目交接 · 2026-12-01

## H240 单元 DRC 验证入口 · 2026-12-02

交付 GDS 和 LEF 可按单体 DRC、无接线的邻居拼接、逐信号脚接入进行检查。BUFFD6 试点的 3 处 M1 接缝违规均已独立复现，具体摆法、间距和未覆盖范围见[试点结果](reconstruction/results/tsmc7-qualification/BUFFD6/report.md)。下文涉及 6×5 多实例接线的记录对应历史实验，可用 `--legacy-array` 复现。[入口说明](reconstruction/README.md#h240-单元-drc-与引脚接入)

BUFFD6 已完成 1,122 个原库邻居的实际接触检查。878 个 master 出现确认的 M1 接缝间距违规，98 个有局部标记待归因，146 个通过已测接缝筛查。全库表区分实际型号、无效摆位、未测朝向与偏移。[全库覆盖和原始数据](reconstruction/results/tsmc7-qualification/BUFFD6/full-library/report.md)

## 当前安装版的 H240 多行主路径

安装版已切换到源漏分块、原版局部布局和分行模型、全局拼接及整单元布线。默认内部金属上限为 M2，参数支持 M2–M5。从 2026-12-04 起，每颗、每次生成默认墙钟预算与上限均为 1,800 秒，单行和多行共用该政策。下述历史回归使用 600 秒。7 个原版模型对照、H240 同输入模型回放和多行轨道测试通过。24 组实测中 15 组出图，8 组占满请求行数。27 份不同的 GDS 均通过单体 LVS，完整阵列 DRC 通过 0 份。CMPE42D4 的 2、3、4 行均到时未出图。下文 11 月的通过版和性能数据对应当时的算法与构建。[本版报告、逐组结果及实际标记图](reconstruction/results/tsmc7-native-multirow/report.md)


## 其他双行单元的 DRC 抽测

同一安装版新测 14 个原库双行单元，生成时限每颗 600 秒。12 个出图，默认版 LVS 均正确、阵列均连通，但全部在 30 颗填充后阵列中有几何标记。本轮找到的最小宽度上共有 46 份不同 GDS，仅 INVD18 的同宽电源带加长备选完整通过。12 个默认版均有 M1 对 VIA0 的包围不足，11 个有同掩模平行 M2 间距问题。CMPE42D1 的 8 份同宽版全部未过，最少 1,590 个填充后几何标记。AO22D4、HA1D1 在输入检查阶段退出。[逐颗验收、原库对照与实物图](reconstruction/results/tsmc7-row-survey/report.md)

## CMPE42D4 双行通过完整阵列验收

现安装的 C++ 生成器从原 98 管网表生成 2052 × 480 nm 的已通过双行，生成用时 327.076 秒。默认 GDS 的 LVS 为 correct，详细布线 0、填充后几何标记 0。通过版完整匹配 49 NMOS、49 PMOS 和 12 个端口，30 颗阵列连通，详细布线零违规，填充后 7,277 项 Calibre 检查零几何标记。独立重复运行耗时 326.788 秒，得到 2052 nm 的通过版。求解器从已有连接构造合法的 M2 引脚，使相邻行 M1 切口对齐，并排除密集 VIA0 冲突簇。它使用固定宽度的物理约束，从网表生成到写出候选每种行数仍限 600 秒。原有分行基线程序保存在 `reconstruction/bin/MGen-row-separator-baseline`。[通过版、实图和完整验收](reconstruction/results/tsmc7-row-closure/report.md)

## 多行阵列验收与双行搜索

原批次 82 份不同 GDS 已全部完成 LVS 和 30 颗阵列验收，7 份通过。CMPE42D4 一至四行原有 38 份均未通过。上一版增加按网表单个共享信号分成两行的通用搜索，317.263 秒生成 8 份新双行，均为 2052 × 480 nm，单体 LVS 正确、阵列连通，均有 DRC。双行填充后最少标记从 5441 降为 567，默认版为 621。原库双行为 1767 × 480 nm，同夹具的详细布线和填充后几何标记均为 0。原程序备份在 `reconstruction/bin/MGen-multirow-baseline`。[逐份验收、原库对照与实际间距图](reconstruction/results/tsmc7-row-arrays/report.md)

## TSMC7 多行生成与候选归档

`reconstruction/bin/MGen` 现支持 H240/P57 两鳍 SVT 多行。单独生成一类行数用 `para.NUM_ROWS`，批量生成 1 至 4 行用 `reconstruction/tsmc7/row_sweep.py`。每个单元的每种行数各限 600 秒，按宽度优先，保留所有写出的 GDS 和中间改进解。归档区分默认版、LVS 通过、30 颗阵列通过，保留 Calibre 报告和标记坐标。INVD16 双行的已验收文件为 570 × 480 nm，与原库同尺寸。取通过版优先使用对应的 `accepted/` 入口。此前的单行基线可执行文件保存为 `bin/MGen-h240-single`。[多行实测与候选入口](reconstruction/results/tsmc7-multirow/report.md)

## 此前的复杂单元实验

98 管 CMPE42D4 原版在第 66.605 秒完成局部布局和行分配，在全局拼接用尽 600 秒。实验入口加入双排、多段扩散路径与接点、切口、跨线联合布线，将默认 GDS 的生成时间降到 525.11 秒，尺寸 3477 × 240 nm，单行纯布局下界 3021 nm。Calibre LVS 对齐 49 NMOS 和 49 PMOS，30 颗阵列连通，详细布线 DRC 为 398，填充后几何标记 670，**尚未通过 DRC**。实验程序为 `reconstruction/bin/MGen-complex-preview`，显式启用 `para.H240_COMPLEX_SEARCH=1`。该轮通过基线对应现存的 `bin/MGen-h240-single`。[实验报告和实物间距图](reconstruction/results/tsmc7-complex600/report.md) · [默认 GDS 验证](reconstruction/results/tsmc7-complex600/selected/result.json)


## 当前基线 · 单行 H240，单颗生成预算 600 秒

已安装的新 C++ 生成器在 H240/P57 两鳍 SVT 120a 原库的 1,122 个子电路中生成了管数最多的 DCCKBD24。原网表含 64 只逻辑器件和 60 只接电源的器件，全部参与 LVS。默认 GDS 用时 0.065 秒，3648 × 240 nm，达到单行模型的器件数量下界。96 管的 BUFFD36、ND2D24、NR2D24 也通过默认 GDS 验收，后两颗与原库宽高相同。9 颗新增验收单元均为单体 LVS 正确、阵列连通、详细布线 DRC 为 0、填充后 7,277 项 Calibre 检查仅 1 条核心电压配置提示、几何标记为 0。[600 秒报告及接触条修复实图](reconstruction/results/tsmc7-scale600/report.md) · [逐颗验收及 GDS 哈希](reconstruction/results/tsmc7-scale600/validation.tsv)

同一批原 19 颗单元，新旧版本按 600 秒复跑，10/19 提高至 11/19，通过的最大管数从 24 提高至 32。原先 10 颗的所选 GDS 忽略时间戳后均与已验收结果一致，AOI21D3、ND4D2 仍须取各自同宽备选。规模增益来自按网表配对共享扩散、按网络分配长线和加速双色接点检查。新增快速搜索只在可路由且达到宽度下界时提前完成。该次单行基线 SHA-256 为 `3d2f5182b3538eed6e08477eadb50dbcf8ae75d03e5b5249bf992b6f4318fd7b`。[同样本前后对照](reconstruction/results/tsmc7-scale600/fixed19.tsv) · [扩展真实单元对照](reconstruction/results/tsmc7-scale600/additional.tsv)

## 前一轮基线 · M2 接入与镜像 DRC 修复后

下文保留上一轮 7/10 的记录供前后比较。最新一轮将 **19 颗大单元中已出图的 10 颗全部验收通过**，各颗宽度与此前一致。AO211D4、AOI21D3、ND4D2 分别在 912、627、570 nm 通过，均为 240 nm 单行。所选候选依次为 `primary`、`w11-1.lower`、`primary.m2pin-2`。7 颗原通过单元和小对照 ND4D1 均重跑通过。另 9 颗沿用先前的生成状态。[最新报告及实测示例图](reconstruction/results/tsmc7-m2-access/report.md) · [逐颗验收](reconstruction/results/tsmc7-m2-access/comparison.tsv)

当前安装版 SHA-256 为 `b14ac876fab02a03439ed5c5d5345b10b183e0554898555398766278a6e667bc`。完整验收入口优先使用含通孔着陆垫和投影间距的 LEF，也保留精确实物轮廓的方案，所有候选使用相同通过判据。阵列有实际 M5 走线时，Pegasus 填充扩至 M5。[验收入口](reconstruction/tsmc7/run_h240_fixture.sh)

安装版独立重跑的 11 份所选 GDS 均与实际签核文件一致，比较时仅去除时间戳。另取 16 份早期归档单体 GDS，使用新 LEF 流程复验全部通过。[安装版逐颗复现](reconstruction/results/tsmc7-m2-access/release-replay.tsv) · [历史版图复验](reconstruction/results/tsmc7-m2-access/historical.tsv)

后续汇报 DRC 时，先用实际版图说明哪层的哪两个图形、各属于单元还是外部布线、在哪里相遇、实测间距和工艺要求，再给规则编号。注明首次出现的阶段，区分独立位置、阵列重复和同一位置的多条规则，尽量配有尺寸和图层标识的局部图。根因未定位时明确记录待查项。

## 前一轮基线

工作目录为 `/home/mengxiang/StdGen`。项目从本地 StdGen 二进制重构出独立的 C++17 生成器 MGen，随后增加了面向真实 TSMC7 工艺的后端。当前能从原库晶体管网表生成 GDS，并在真实 EDA 环境验证。最近一轮 19 颗大单元中，10 颗生成 GDS，7 颗通过最终阵列验收。当前任务已收尾，新窗口可从下列基线继续。用户关注通用方法、最小可用宽度以及与原库的实测差距。[最新报告](reconstruction/results/tsmc7-vg/report.md) · [构建和使用](reconstruction/README.md)

## 接手时把握的约定

- 优先搜索最窄宽度，在同宽下比较扩散共享、合法切口、内部 M2 跨线和外部引脚接入。最小值指当前模型及搜索预算找到的可用解。可参考原库分析原因，生成算法按网表、工艺和几何决策，避免按门名写模板或特判。
- TSMC7 后端是 H240/P57、两鳍 SVT，每行 240 nm 高，每站点 57 nm。ASAP7 和 TSMC7 均支持多行，实测范围和验收结果分别记录。对比原库双行单元须同时报宽、高。
- 分别报告能否出图、单体 LVS、外部连通和详细布线 DRC、填充后 Calibre 几何标记。超时单元的最终 DRC 记为未测。比较耗时沿用相同输入、种子 1 和每颗 360 秒总生成预算；EDA 验证耗时另计。

## 已有成果与边界

| 工作 | 接手基线 |
|---|---|
| 原版逆向 | REA 枚举 2,203 个入口，1,991 个本地入口都有反编译文本，1 个有明确控制流缺口。作者原始源码未取得。按模块保存了伪代码、警告、外部导入和跳转入口。[索引](reverse/all-functions/README.md) · [恢复限制](reverse/all-functions/unrecovered.tsv) |
| 可运行的重构 | 通路包括 CDL 解析、拆指、扩散分块、Z3 局部布局、行分配、全局拼接、遗传布线、GDS 输出。曾对齐 FOLDCHAIN 三行案例，以及 AND2x2、OA21x2 单独跑和整库跑的宽度差。等成本布局和走线仍可能与原版不同。[三行案例](reconstruction/results/three-row/alignment.md) · [整库上下文实验](reconstruction/results/parser-context/report.md) |
| TSMC7 宽度和可布线性 | NAND3、AOI21 均达到原库 285 nm。早一批 16 颗 6–14 管单元全部通过阵列验收，其中 15 颗与原库同宽。XOR2 从 855 压至 627 nm，MUX2 仍比原库宽 57 nm。这是此前版本的独立回归，最新批次另有 ND4D1 小单元对照。[16 颗回归](reconstruction/results/tsmc7-minwidth/report.md) |
| 电气验证范围 | 早期 NAND2 专用模板和原库 ND2D1 做过 StarRC PEX 与 HSPICE 对照。TT、0.75 V、25 °C、1 fF 下四条延迟慢 0.53%–0.69%，动态功耗高 0.83%–0.89%，四态漏电在测量精度内相同。PEX 使用有配套寄生表的 15M 栈，历史 DRC 使用 9M 栈。目标 9M 提取、新版大单元和多工艺角 Liberty 表征仍待验证。[模型、寄生栈和数值](reconstruction/results/tsmc7-nand2-pex/report.md) |

## 最新批次与剩余问题

在 19 颗 16–52 管样本中，新旧两版出图的是同样 10 颗，宽度逐颗相同。10 颗默认版的单体 LVS 均正确，VG 双掩模标记在单体、摆放、布线和填充四个阶段均为零。最终通过从 1 颗增至 7 颗，分别为 **BUFFD6、BUFFD8、INVD8、INVD10、INVD12、ND2D4、ND2D6**。这 10 颗的单次生成耗时中位数从 70.99 降至 21.83 秒，AO211D4 则从 178.17 增至 257.49 秒。[逐颗计时、宽度及失败阶段](reconstruction/results/tsmc7-vg/comparison.tsv) · [34 组同宽候选的完整验收统计](reconstruction/results/tsmc7-vg/physical.tsv)

| 已出图未通过 | 宽度 | 已测最好的同宽方案 | 仍需解释的现象 |
|---|---:|---|---|
| AO211D4，24 管 | 912 nm | primary，2 个标记 | Innovus 详细布线 DRC 为 0，最终 Calibre 报 2 个 M2.S.5。已试 M2 线端避让 LEF，仍有 2 个。[逐阶段规则](reconstruction/results/tsmc7-vg/AO211D4/selected/markers.tsv) |
| AOI21D3，18 管 | 627 nm | w11-2，30 个标记；默认 45 个 | M2.CS.0.2、CELL.M2.S.4.1、CELL.M2.CS.5.1 各 10 个，所选方案的详细布线器另报 20 处。[验收记录](reconstruction/results/tsmc7-vg/AOI21D3/selected/result.json) |
| ND4D2，16 管 | 570 × 240 nm | primary，46 个标记 | 三条 M2 规则各 15 个，另有 DM5.S.7 一个，详细布线器报 78 处。原库为 342 × 480 nm 双行。旧版因 LEF 站点和电源轨错误未完成填充后验证。[验收记录](reconstruction/results/tsmc7-vg/ND4D2/selected/result.json) |

**尚未出图的 9 颗。** DELCD1、MUX3D1、XOR3D1、XOR4D1 在单行后端的接点及布线搜索中超时；MUX4D1、INVD16、AOI222D4 在晶体管布局阶段超时。ND4D3 搜索结束仍未找到连通且切口合法的方案；AO33D1 的网表含后端不支持的 dummy 器件。样本中最小的最终 DRC 未过、布线超时、布局超时分别是 16、20、30 管；24 管有通过例，34 管 XOR4D1 也能完成布局。三个数字只表示本批观察值。[网表规模与内部网络数](reconstruction/results/tsmc7-large/benchmark.tsv) · [新版阶段记录](reconstruction/results/tsmc7-vg/comparison.tsv)

## 上一轮具体改了哪里

- **VG/VD 接点与镜像。** 检查两组接点各自能否双掩模着色，覆盖上下行镜像、跨行电源长孔和 tap 按站点错位。布线阶段同宽尝试不同栅接触轨、允许的方孔类型、引脚长度和跨线方案。新旧默认 GDS 逐层比较，BUFFD6 只变了 5 个接点类型，570 nm 宽，单体 VG 从 2 到 0，最终从 109 到 0；ND2D6 只变了 3 个接点类型，798 nm 宽，靠 tap 的 2 处归零。[冲突图和接点分配](reconstruction/tsmc7/gate_coloring.hpp) · [候选选择](reconstruction/routing.cpp) · [GDS 绘制](reconstruction/tsmc7/layout.hpp)
- **LEF 与 GDS 一致性。** 从当前 GDS 标签重建 M1 信号引脚、M0 电源轨和对应站点，消除了误继承原库 M2 输出或双行 VSS 的情况。旧 GDS 配新 LEF 时，BUFFD6 和 ND2D6 分别复现了 109 和 2 个 VG 标记。INVD8 则由 458 降至 72，换新接点才到 0。以后比较算法改进时，保留这个能分清 LEF 与单元几何影响的对照。[LEF 生成](reconstruction/tsmc7/prepare_routed_fixture.py) · [7 组旧 GDS 对照](reconstruction/results/tsmc7-vg/old-gds-new-lef.tsv)

## 可直接复现

以下示例从项目根目录运行。在主机上只生成一颗 BUFFD6 即可核对当前安装版。输入、配置来自本轮归档，输出写入新建的临时目录。

```bash
cd /home/mengxiang/StdGen
project=$PWD
work=$(mktemp -d)
cp "$project"/reconstruction/results/tsmc7-vg/BUFFD6/{single.cdl,n7.json} "$work/"
mkdir "$work/n7"
(cd "$work" && STDGEN_SEED=1 "$project/reconstruction/bin/MGen" n7.json 0 > gen.log)
ls "$work/n7/BUFFD6BWP240H8P57PDSVT.gds2"
```

本次安装版 SHA-256 为 `cb7bad1cf244024fa43c50383d3e67753433c954bec8dda731280f014601b7ee`。此基线下，BUFFD6 清单共 336 项，ND2D6 共 2 项。忽略 GDS 时间戳后，两颗安装版的全部候选均与计时版一致。[运行复核与主图哈希](reconstruction/results/tsmc7-vg/release-replay.tsv)

完整物理验证需要带有 TSMC7 PDK、Calibre、Innovus、Pegasus 和 Python KLayout 的环境。主机 PDK 入口是 `/home/mengxiang/7nm`，此前本地 EDA 容器为 `eda-vm-eda-1`，容器内 PDK 在 `/mnt/raid5/edacontainer/mnt/pdk/TSMC/7nm`。在能访问项目和 EDA 工具的环境中，将 `N7_ROOT` 设为该环境实际可见的 PDK 根目录，再运行：

```bash
lib=tcbn07_bwph240l8p57pd_base_svt_120a
spi="$N7_ROOT/standard_cells/$lib/0F45001_20191218/TSMCHOME/digital/Back_End/spice/$lib/$lib.spi"
run_parent=$(mktemp -d)
STDGEN_SEED=1 bash reconstruction/tsmc7/run_h240_fixture.sh --legacy-array \
  "$N7_ROOT" "$spi" BUFFD6BWP240H8P57PDSVT "$run_parent/verified"
```

验收采用 6 列 × 5 行镜像阵列，含真实 filler、tap、endcap。检查单体 LVS、普通信号连通、详细布线器 DRC、Pegasus M1–M4 填充后的 7,277 项 Calibre 检查，以及站点与电源抽象。通过时 `accepted-profile`、GDS、LEF 和 `result.json` 对应同一候选。最终几何计数只扣除报告中的全局核电压设置提示。常规入口会在详细布线失败时提前淘汰候选；本轮诊断还对部分失败候选继续做了填充后 DRC。[验证入口](reconstruction/tsmc7/run_h240_fixture.sh) · [通过判据](reconstruction/tsmc7/check_fixture_result.py)

## 从哪里继续

若下一项任务是消除剩余 DRC，建议从 **AO211D4 的两个标记**入手。读取 selected 下的阶段计数和填充后标记坐标，叠加单元 GDS、阵列 GDS 和布线引脚 LEF，先确定违规金属属于单元内部、镜像邻居还是外部布线。然后用相同输入 GDS 对比默认与线端避让 LEF，再决定改内部 M2 形状、引脚接入还是外部布线障碍。AO211D4 目前已知的是规则与数量，具体是哪两段金属仍待定位。[标记数据库](reconstruction/results/tsmc7-vg/AO211D4/selected/filled/DRC_RES.db.gz) · [填充后阵列](reconstruction/results/tsmc7-vg/AO211D4/selected/filled/context.gds) · [实际 LEF](reconstruction/results/tsmc7-vg/AO211D4/selected/fixture/generated-macro.lef)

若下一项任务是扩大生成规模，20 管 DELCD1 和 30 管 MUX4D1 可分别作为布线和布局瓶颈的基准。前者约 4.2 秒就完成布局，后者 360 秒内未进入布线。改动后用相同种子和预算比较阶段耗时、出图宽度与最终 DRC，并复查上述 7 颗已通过样本。[DELCD1 阶段记录](reconstruction/results/tsmc7-vg/DELCD1/generation.json) · [MUX4D1 阶段记录](reconstruction/results/tsmc7-vg/MUX4D1/generation.json)

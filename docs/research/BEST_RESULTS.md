# 最佳版图及有潜力的失败候选

## 2026-12-16 · 多行生成回归

E26-config-clean 的安装版 `00122c83` 在下列五个输入上各跑种子 1、60 秒上限。5/5 通过电气回读和 LEF 基本一致性检查。与 `ee1f5af0` 同种子相比，GDS 忽略日期后相同，LEF 逐字节相同。下表保留上一轮双种子选优结果。

E26-retire-final，`ce5e6f51` 对 `ee1f5af0`。M2，种子 1、7，每次上限 60 秒，单布局工位、单布线线程，20 个作业各限 4 逻辑核。两版按种子配对，跨种子选优结果相同。可用 `python3 -B tools/research/memory.py best --binary ee1f5af0 --cap 2` 查上一版。全局 M2 最佳表未变化。

|样本|行数|CPP|加权线长 nm|过孔|浮空|安装版运行 ID|
|---|---:|---:|---:|---:|---:|---|
|BUFFD36|4|14|1440|15|0|run-e5deede830c9abff4fa206d7|
|CKBD16|3|9|1020|9|0|run-a93d71cdd385776d35ca69d4|
|FA1D2|2|10|3538|19|0|run-787459e2377f618ec1f1b8b9|
|FA4|4|21|15254|75|4|run-16d91091a0b9286850cd6e15|
|ND2D1|1|4|560|4|0|run-29395b96ce34b60e697545ea|

本轮只验证清理前后的行为，FA4 最佳图两版都有 4 个浮空位。未重跑一小时大样本、独立 CCI 或正式 T7DRC。

## 2026-12-15 · 纳入 E26-night-search

[历史最佳](catalog/best-m2.tsv)和[隔离填充筛查](catalog/best-m2-isolated.tsv)各 78 组。两表均更新了四行 MID200 和 MUL100 的同面积结果。MID200 为 35 CPP、21636 nm、109 孔，MUL100 为 19 CPP、9024 nm、60 孔，两者均零浮填。此前的 [历史表](catalog/best-m2-before-night.tsv)和[隔离表](catalog/best-m2-isolated-before-night.tsv)保留。历史 T7DRC 结论绑定原先的受测文件。

按二进制汇总的 [R09](catalog/best-m2-1a269307.tsv) 28 组和 [R10](catalog/best-m2-ce5e6f51.tsv) 29 组包含不同预算。等预算比较查 [25 组配对表](catalog/r09-r10-3600.tsv)。独立 CCI 覆盖范围沿用各批记录。

## 2026-12-14 · 历史融合八图 T7DRC

**FACT** 本次受测的八图保留原历史排名和实物编号，均有 T7DRC 残留。不得把成功回读等同于全库合格。内部标记明确的三图为 COL2_PP_2、COL4_PP_2、ALIGN148。其他五图仍有拼接和集成问题。 [结果与复现](handoffs/2026-12-14-t7drc.md)

## 2026-12-13 · R10

[安装版最佳表](catalog/best-m2-ce5e6f51-before-night.tsv) · [实物和独立 CCI](../../research_data/work/01a26f72-r10/delivery/results.tsv) · [实验版与对照](../../research_data/work/01a26f72-r10/supplement/index.tsv) · [近解](../../research_data/work/01a26f72-r10/E26-Jnear/replay.tsv)。384 八行实印 360 行·CPP，82516 nm、298 孔、36 浮填，Jchain 历史快照续搜。旧版 ALIGN148 四行复测 48，跨行比较需保留。详见 [R10](handoffs/2026-12-13-dynamic.md)。

## 2026-12-13 · R09

[安装版 23 组](catalog/best-m2-1a269307-before-night.tsv) · [实物和独立 CCI](../../research_data/work/01a26f72-root/delivery/results.tsv) · [配对、扩种和近解](handoffs/2026-12-13-fusion.md) · [全历史 77 组](catalog/best-m2.tsv) · [隔离填充 77 组](catalog/best-m2-isolated.tsv)。上一轮 71 组保留为 [原资格](catalog/best-m2-before-r09.tsv) 和 [隔离填充](catalog/best-m2-isolated-before-r09.tsv)。FAN132 四行 23，MID200 四行 35，DIA184 四行 34，MUL100 四行 20，ALIGN148 八行 29。E26-Fnear 有 40 张真实回放，13 张末网加深无闭合。

## 2026-12-13 · FAN132 三种单元
[同高优胜与接入备选](handoffs/2026-12-13-fanleaf.md) · [安装版 58 组](catalog/best-m2-01702e96.tsv) · [历史原资格 71 组](catalog/best-m2.tsv) · [填充筛选 71 组](catalog/best-m2-isolated.tsv)。新增 FCICOD1 单行和双行、FCISD1 双行、NR2D1 单行，原索引保留。

## 2026-12-13 · MAC 六组 900 秒
[五组优胜和两张全接入备选](handoffs/2026-12-13-mac6-scale.md) · [安装版 54 组](catalog/best-m2-01702e96-before-fanleaf.tsv) · [历史原资格 67 组](catalog/best-m2-before-fanleaf.tsv) · [填充筛选 67 组](catalog/best-m2-isolated-before-fanleaf.tsv)。四行增加 MUL100、FAN132、MID200，更新 DIA184 和 FA4。旧表见下节。

## 2026-12-13 · MAC 六拓扑扩展

[跨高度最佳图、接入备选和近解](handoffs/2026-12-13-mac6.md) · [安装版 51 组](catalog/best-m2-01702e96-before-mac900.tsv) · [历史原资格 64 组](catalog/best-m2-before-mac900.tsv) · [填充筛选 64 组](catalog/best-m2-isolated-before-mac900.tsv)。本轮增加 7 个行数组合，原表保留在同名加 `-before-mac6` 的文件中。下节 44/57 组为 V15 原交付时点。

## 2026-12-13 · 01702e96

[安装版 M2 的 44 组](catalog/best-m2-01702e96-before-mac6.tsv) · [跨版本隔离填充 57 组](catalog/best-m2-isolated-before-mac6.tsv) · [原资格 57 组](catalog/best-m2-before-mac6.tsv) · [V15 配对、回归及恢复入口](handoffs/2026-12-13-v15.md)

按原 CDL、M2 和行数选优。下列均通过电气回读、LEF、填充筛选和独立 CCI。浮空填充不为零，未做正式 T7DRC。跨版本记录含独立原型。以交接中的安装版配对比较 c21。

|管数|行×CPP|行·CPP|加权 nm|过孔|浮空|运行|
|---|---:|---:|---:|---:|---:|---|
|192|4×37|148|29588|142|8|run-341d08224e01ddcc2b0820c7|
|192|8×19|152|30500|125|8|run-07b49fc3f7ef895f0b421b38|
|384|8×47|376|77596|269|56|run-ea5666108730213541e618dc|
|384|16×27|432|77984|304|88|run-11f2a5d9da9719020e4d51b7|
|768|16×50|800|174806|596|124|run-d047824afb0af666bcc6e7bc|
|768|32×28|896|189118|617|204|run-5a795fbefbfb4fc09f4cde01|

Vsnapshot 的 54 份真快照回验通过，含四行 35 差 2。固定八行 768 的 Vholdout 97 差 4，Vstrip6 曾有 103 差 1。原有历史记录见 [V 之前的隔离筛选](catalog/best-m2-isolated-before-v15.tsv) 与 [原资格](catalog/best-m2-before-v15.tsv)。

## 2026-12-13 · 49dc1db5

[安装版 M2 的 43 组](catalog/best-m2-49dc1db5.tsv)　[跨版本附加填充筛选 56 组](catalog/best-m2-isolated-before-v15.tsv)　[跨版本原资格 56 组](catalog/best-m2-before-v15.tsv)　[真实配对与局限](handoffs/2026-12-13-frontier.md)

下表按正常退出、原网表回读、LEF 和附加填充检查统计，取单布局工位同预算配对中的安装版最佳。跨版本索引还包含固定探针和未合入的实验。未进行全库 T7DRC。

|管数|行×CPP|行·CPP|加权 nm|过孔|浮空|运行|
|---|---:|---:|---:|---:|---:|---|
|192|4×41|164|34392|139|16|run-4a3b6b361293d1a12f928900|
|192|8×22|176|32398|135|20|run-c9074c115d62be0bec51246e|
|384|8×48|384|85526|329|52|run-2c0e12fda4ed80da58157451|
|384|16×26|416|75650|295|82|run-cdf2820a61f6453e85749a01|
|768|32×27|864|179116|615|166|run-54ae5e19b9f58ee8dabf6612|

E26-Ujoint 的 192 管四行 35 CPP 是真实缺一网候选，见 run-2ce4bf574030b5c1d70489fe、trial 53、W4。E26-Uresume 用 53 份已重验树继续修复仍未闭合。E26-Ubalanced 的 768 八行最少缺 1/192。旧六行 CMPE 带一处浮空的 11 CPP 记录需先核查额外 MOS。新索引另有六行无浮空 11 CPP 历史图。

## 之前交付的跨版本快照

[M2 组内最佳 53 条](catalog/best-m2-before-frontier.tsv) 含完整 CDL 摘要、实验、来源路径与运行 ID。[迁移时索引](catalog/best-m2-r00.tsv)另存。下表是历史跨版本的入围实物，包含未合入原型和重复导出。它们证明曾经产生过这些图，不能保证当前二进制能复现，也不能证明通过正式 T7DRC。[入围和排序口径](knowledge/evaluation.md)。

|对象|行×CPP|行·CPP|加权 nm|过孔|浮空|run- 后缀|
|---|---:|---:|---:|---:|---:|---|
|AO33D1|1×11|11|1680|12|0|018a5ef4b982e3e224d9f316|
|AO33D1|2×9|18|1760|12|0|1d378abc30dbe2b451bf3097|
|AN4D8|2×13|26|3552|21|0|1307040f281a78ae6e8b416c|
|CMPE42D4|6×11|66|7240|40|1|9a4e35cd5e77ce0c033882bd|
|FA1OPTCD4|2×20|40|5018|28|0|04b17fcae24ab0bc4b3c5f5d|
|FCSICOND4|2×29|58|11530|56|0|83995ff38623581bc9f63f59|
|P03 原接口|2×28|56|8462|41|0|68e5a5930de264e828c495c9|
|COMP42|2×42|84|16244|96|0|187ee89a0092d50330eb57a6|
|COMP42|4×22|88|13648|92|0|cdcbac2476eb333cfc6ac062|
|CMPE42D4|2×29|58|7588|44|0|a67871532d51e9ea9a7e81de|
|CMPE42D4|4×16|64|4510|38|0|183420e84ea1d1e0c0c2defd|
|COL2_PP_2|4×40|160|32858|129|12|82c9f1641ef2aa43569997e9|
|COL2_PP_2|8×20|160|29676|123|14|05f59f2468f8139842477006|

- COMP42 的 24 个原库实例合计 96 行·CPP，双行省 12.5%，四行省 8.33% 且走线更短。FA1OPTCD4 原库双行 19，FCSICOND4 双行 28，两者仍各宽 1 CPP。原库比较为单元矩形之和，不含单元外布线和布局利用率。
- P03 的旧纪录相对 10766 下降 11.96%。192 管相对原库 148 多 12 行·CPP，八行 18 才能比原库小 2.70%。跨版本最低代价 29676 与旧安装版 30218 分开。无退出状态的独立图 run-ba8970621e32c5044bf3c201 为 8×24，32444，150 过孔，零浮空，多占 32 行·CPP。
- 查询 `python3 -B tools/research/memory.py show run-05f59f2468f8139842477006` 可取 CDL、GDS、LEF、回读及日志路径。用 `compare run-05f59f2468f8139842477006 run-82c9f1641ef2aa43569997e9` 可比较两图。严格、独立实物与二进制筛选见[手册](README.md)。

[共栅对照前索引](catalog/best-m2-before-gates.tsv)与[对照记录](handoffs/2026-12-13-gates.md)。本轮更新的组内纪录均出自探针编译的默认分支。CMPE42D4 六行版仍有一个浮空位，跨高度面积仍以双行为佳。

[连续栅多点接入前索引](catalog/best-m2-before-mtap.tsv)与[实物和后仿](handoffs/2026-12-13-mtap.md)。本次组内最优的面积、加权线长和过孔无变化，同分实物按台账 ID 更新。时序与几何结果独立报告。

[全局协商前索引](catalog/best-m2-before-coopt.tsv)保留上一次 42 组记录。新增 11 组，20 个已有组合的最优运行 ID 变化。CMPE42D4 双行 29 CPP、7588 nm 来自 E26-TtrioNew 的试验版，该次预算调整没有覆盖双行。交付版四行 16 CPP、4510 nm 来自 E26-TlongNew。跨版本索引含电气退化的早期方案，如 E26-Tintegrate 的并联组。不能用历史索引冒充[安装版配对结果](handoffs/2026-12-13-coopt.md)。

## 优先恢复

[最新近解索引](catalog/near-18.tsv)列出有生成日志的候选。独立固定池试布和八行 18 CPP 重构见 [E26 交接](handoffs/2026-12-13-replay.md)。run-bcf2850db7f852c059b9d042 trial 15 初筛及反馈均剩 I9、W10、W5、W8。E26-strata 固定池第 0 组初排 21 剩 I4、W4、W5、W8，属于独立试布。完整输入、坐标、接点、树和供体均已归档。AO33D1 双行上一轮 2580 的旧安装版对照同分。本轮 E26-global-three 默认模式种子 7 在相同面积得到 2460、16 个过孔。全网协商模式双种子最好为 2580、15 个过孔。

历史[三条近解及原行号](catalog/near-18-r00.tsv) 同属 run-e12eeb36c437e21c0c37c68c，退出码 1，trial 49、54、55 的首轮试布各剩 4/54。查 show 的 files.log，用 gzip -cd 读取布局行与结果行 8366→8849、9029→9981、10399→11338。按同一 trial 匹配，49 和 55 的结果前最近布局实际为 50 和 56。缺网集合彼此不同。**没有这三张候选的完整几何或路树**。新重构的候选无法证明与历史几何相同。

同宽其他值得对照的线索可用 runs --source 找到。global-flow/together/192-6 有 36/256 过检，提交 2，最好缺 5。capacity/deepaccess/192-8 有 224/256 过检，回放 20，提交 2，最好缺 7。coopt/redirect/192-6 子块各缺一网，全图最好缺 8。种子与版本不统一，不能据此淘汰某种策略。原表 H-retrospective/REPORT.md。

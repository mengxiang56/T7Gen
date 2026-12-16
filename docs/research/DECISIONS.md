# 决策记录

## 2026-12-16 · T7Gen 与 T7DRC

**DECISION** 生成器统一为 T7Gen，H240 全库邻居验收统一为 [T7DRC](../T7DRC.md)。工艺、算法、预算、评分和五份验收记录要求不变。工作树路径、原厂数据、历史二进制、归档对象、台账 ID、原始路径及哈希保持不变。

- 新命令用 `bin/T7Gen`，安装兼容链接为 `MGen`、`StdGen` 和 `stdgen-rebuilt`。构建目标 `stdgen-rebuilt` 仍可用。原库批测接受旧选项 `--mgen`，新报告使用 `t7gen` 字段。
- 现行程序优先使用 `T7GEN_*`，兼容旧版的 `STDGEN_*` 搜索设置和 `MGEN_*` 快照设置。台账目录改用 `T7GEN_RESEARCH_HOME`。台账摘要用新名称，`show --history` 可查事件原文。
- 归档程序只认识采集时的环境变量。回放须按哈希取回原二进制和输入，不能把兼容链接当作原版本。见[历史回放示例](handoffs/2026-12-16-compression.md)。
- 新验收夹具顶层为 `T7GEN_CONTEXT`，旧夹具按原脚本识别 `MGEN_CONTEXT`。旧版与新版的路由标记均可读取。

## 2026-12-16 · 多行生成配置

**DECISION** 多行默认使用 population，也可选 Pathfinder。配置入口只读取现行参数。保留 C++ Z3、原网表、物理规则、评分和主预算。[配置](../../README.md#多行布线配置) · [布线](knowledge/routing.md)

**FACT** E26-config-clean 的 `00122c83` 为更名前安装版，基线 `0b0cc0d` 加台账 source.patch。Release 开启 -Werror，五项 C++ 目标、19 项 Python 单测、融合归属检查、Z3 安装回归和 NAND2 严格回读通过。早期交接中省略的运行环境细节可查台账 original-docs.tar.gz 和原始运行记录。

前两轮分别将 `de5bcf5e`、`ee1f5af0` 与采集版 `ce5e6f51` 比较。每轮 10 对 GDS 忽略 BGNLIB、BGNSTR 日期后逐字节一致，LEF 逐字节相同。`ee1f5af0` 已修正精修耗时被重复扣除的问题。[样本和限制](BEST_RESULTS.md#2026-12-16--多行生成回归)

## 2026-12-16 · Z3 共享安装

**DECISION** 常规实验共用本机项目 Z3，交付按目标机动态库环境选择 [Runtime 或显式携带库](../../README.md#z3-共享与交付)。旧实验树应保留符号链接，历史安装脚本仍按采集时的规则执行。请先用当前源码重新配置新的实验构建目录。

**FACT** E26-z3-install 在本机分别用项目 4.13.1 和系统 4.8.12 构建，均通过 Release 五项 C++ 测试和安装版 NAND2 严格回读。无库包、共享安装、前缀迁移、显式携带、重装和冲突保护见 `tests/unit/h240_z3_install.py`。两套构建分别依赖 `libz3.so.4.13` 和 `libz3.so.4`。这些检查未评估不同求解器版本对批量搜索结果的影响。

本轮未改生成器算法。主构建安装版 `3084892d` 与 R10 的 54 个目标文件忽略编译器标记段后逐个相同。完成新构建安装与冒烟后，当时本机保留采集版 `ce5e6f51`，复验 run-55ca1ba3b50908d76cfad936 通过。后续从新构建目录重装 Runtime 会更新程序哈希，历史回放仍须使用对应的原程序和 Z3。

## 2026-12-15 · R10 基线

**DECISION** 以 E26-Jgate 的生成器和当前验收工具作为本地研发基线，保留逐批退化及历史 T7DRC 结论。三个旧实验分支已封存并删除，未整体合入其历史快照。恢复入口和验证依据见[交接](handoffs/2026-12-15-main.md)。

## 2026-12-14 · 历史融合八图 T7DRC

**DECISION** 续跑仅复用三阶段门禁合格且路径一致的测量。保护隔开后按实际接触计数。去线、去 DUT 和去端帽对照需结合独立复现与局部接缝几何判读。历史图和报告绑定哈希。 [结果与复现](handoffs/2026-12-14-t7drc.md)

## 2026-12-13 · R10

**DECISION** 保留原始双行候选、增加跨实例功能片，压宽时用共享列表示和有限子集重排。未增加单元名、网名及种子分支。通道软价、预先整块合并、单极迁移和缺网时同宽重排均有反例，不作为默认流程。Jchain 与 Jpriority 的优先压缝另存为研究入口。见 [配对和消融](handoffs/2026-12-13-dynamic.md)。

FACT 表示有可核对证据，HYPOTHESIS 表示待检验推断，DECISION 表示在某个适用范围内的取舍，OPEN 表示尚未回答的问题。新决定应追加日期、替代关系、反例和证据入口，保留旧决定的适用边界。

|日期及编号|类型|结论、范围与理由|证据|
|---|---|---|---|
|2026-12-12 D01|DECISION|当前融合路线坚持真实固定原网表。时序、选通管和逻辑替换退出本轮对照。早期 P03/P07/P08 的等价替换分析只作背景。|H-fedp-large-fixed、用户后续明确范围|
|12-12 D02|DECISION|以每组最佳有效实物判定收益。取代以种子出图率或无浮空为唯一门槛。仍披露失败、时间、面积退化和浮空。|H-best-layout、H-parallel-review|
|12-12 D03|DECISION|统一候选来源与预算，物理规则独立。允许隔离消融，避免长期叠加独立模式。不能依赖单元名或具体网号。|H-unified/unified.patch、当前源码|
|12-12 D04|FACT|粗压力固定诊断的 31 组前三名合计缺网 248→246，首名 265→266，改善有限。|H-capacity/coarse.csv|
|12-13 D05|DECISION|整批重排导致 FA1D2 从 10 到 11 CPP，保护首选仍有 5 组同宽代价变坏。保留更小范围的零继承补树，保护单例。FA1OPTCD4 两对复现 5504→5018。|H-coopt/total-groups.csv、safe-groups.csv、move-by-seed.csv|
|12-13 D06|FACT|最后 76 对按 31 组取最佳，2 组面积减小、2 组金属改善、4 组金属退化、23 组持平。退化为 CKNTWAD20、双行 CMPE42D4、FCICOND2、ND4D8。它们的最佳样本没有采纳平移。|H-coopt/move-groups.csv、REPORT.md|
|12-13 D07|HYPOTHESIS|有价值的组合可能在物理兼容性检查之前丢失。尚无被淘汰者的完整反事实试布。|H-retrospective/screen.csv、R02/R04|
|12-13 D08|OPEN|如何根据竞争通道与必拆内部树做联合分配，怎样把结果反馈给布局和重新分区。|R03，不能因 D05 有收益而关闭|
|12-13 D09|DECISION|研究中间证据、系统协同与最终合入分层。无最终改善的方案可以暂存；生产收益仍需实际 GDS、LEF 与回归验证。|[待办](BACKLOG.md)、[项目约束](../../AGENTS.md)|
|12-13 D10|DECISION|保留相邻双块预检作为软排序研究方向。四池原排序通过 1012/4096，软排序 3923/4096，观察到原过检者均保留。限同一输入与种子，不能升级为硬剪。|E26-pair、order、rank、nofit 的 pool-*.json|
|12-13 D11|FACT|固定池第一组初排 21 缺 4，前二缺 5、6。三份 50 网森林移开 2–3 棵树后，12 次试布仍各缺 4，重布后再度封堵。|E26-strata、E26-release，见[交接](handoffs/2026-12-13-replay.md)|
|12-13 D12|DECISION|D08 的资源竞争信息进入统一协商和初筛时间分配。协商树在已有图后注入，先重验真实接点和切口。第一轮预测不能作为硬剪枝。|E26-Tfixed、Tgeneral、Tguard、Tscreen，见[交接](handoffs/2026-12-13-coopt.md)|
|12-13 D13|DECISION|保留原有面积、实印线长、过孔次序。对所有器件均为跨行并联组的布局，不用额外等宽二次重排集中接入。压宽继续，共栅接入间距保持可选。|E26-Tsim 对三组发现时序退化，Tbsim 复核。仍有引脚及直流风险。|
|12-13 D14|OPEN|递归分区已使大样本进入整图。如何同时处理跨界缺树、内部树、切口和电流路径仍需验证。|E26-Thier、Tcapture，未达到 R06/R07。|
|12-13 D15|DECISION|交付 c21e5928。撤回单线程预留固定比例 Deep 的策略，未证实跨负载稳定收益。逐网争用加价后重分区仅留隔离实验。|E26-TgateNew、TreserveNew、TwideNew、TtrioNew、Tcross。汇总见 E26-Tfinal/paired-best.json。|
|12-13 D16|DECISION|双行沿用共同的布局与路由验收入口，在乘积图同时搜索两极扩散配对与连续段。按工艺和拓扑选择，不识别样本名。|E26-Dual11、DualReplay2、Umixed、Uprod1–3。|
|12-13 D17|DECISION|D14 的层次解改用真实前缀森林。保留跨带网在界面的接点、子树和几何。树替换用于有继承信息的拼接，冷启动不强制。宽度探索保留跨界需求较大的档位。|E26-Uchain、Uroute、Ustack、Ugrow2、Ufull、Uprod3。|
|12-13 D18|FACT|全通可能因排队、耗时或实印失败。384 管一份 16 行固定解的 M1 端点整形由约 236 秒降至 0.227 秒，图形流一致。|E26-Uprefix、Uprint、Ustable、Sfixed。|
|12-13 D19|OPEN|内部回读可将有额外 MOS 的孤立 OD 当作填充。独立 CCI 发现整块 OD 的 PODE 触及带 MP 的 PO 会引入额外器件。配对、单侧和零浮空需分开报告。|E26-Urc1、Uiso、FillSites。|
|12-13 D20|DECISION|按原网表要求补齐印后电气检查。FILL3 两侧的 PODE 若接触有 MP 的同段 PO，拒绝该图，保持单指功能器件豁免。历史查询可附加 --isolated-fill。|独立提交 54fc4f1，E26-Uiso、Uisofix、FillGuard、Uguard、Uindex。|
|12-13 D21|DECISION|统一生成版 49dc1db5 保留双带乘积图、栅匹配预检、跨界森林、整图重验及接点区间索引。保留主预算。Ujoint、Ubalanced 与 Udebt 不合入。|隔离实验在 384 管八行有改善，但 192 管与中型组有丢图或退化，未证实跨组收益。|
|12-13 D22|OPEN|价格和逐出不足以保证末网同时可用。192 管四行 35 CPP 的同一缺网族，允许暂缺三棵额外树能改变状态但没有补齐。|E26-Ujoint、Uresume、Udebt，真实快照 ad69a3d6。|
|12-13 D23|DECISION|整分量模型界仅用于指导构造和归因。多行分段后以双极性端点联合选择片段方向。允许原轨间管参与互补匹配。|E26-Vbound、Vcompact7–8、Vcompact16–17、VareaGate。AO33 否定硬剪。|
|12-13 D24|DECISION|组合前缀保留合法局部树与真实接点，分离低成本试接和多网交换。深栈双列搜索在器件和网双射成立时复用，保留独立解。|E26-Vfront、Vfold、Vhybrid、Vstrip9–12、VmergeGate。|
|12-13 D25|FACT|增量实验旧对象可造成错误归因。Vcompact12–14 不用于证明代码贡献。安装版全新目录重建 51 个目标文件逐字节相同，复原链接路径后重建完整安装摘要。|E26-Vclean、VcompactGate16。|
|12-13 D26|FACT|13 次安装版有零缺网报告仍无图，均有 gate_domains 失败。独立复跑 56 次拒绝皆为 FILL3 端部接触。仍需判断哪些接点能提前换位。|E26-Vdomains、E26-Vrelease/failure-stages.tsv。|
|12-13 D27|DECISION|交付 01702e96，单列固定高度、分批、低负载和跨行结果。36 个共同有效网表面积 8 降 28 平。384、768 有新实物。保留 CMPE 双行退化、同面积线长和时序风险、固定八行 768 与 R06。|E26-Vrelease、Vlight、Vclean、VjoinedEight。|
|12-13 D28|FACT|[六组新增真实 MAC](handoffs/2026-12-13-mac6.md)同预算单例选优，5 组有图，1 组持平、4 组更大。原库抽提叶单元之间取理想连接，不能据此推断最终阵列时序。|Q26-mac-diverse、E26-mac-diverse、E26-mac-edge。|
|12-13 D29|FACT|[六组 900 秒](handoffs/2026-12-13-mac6-scale.md)分开记录历史含八行、同高度、原三种和全 18 种。五组面积超额由 102 降至 18，局部接入仍有限。长搜索中的时间截面只作诊断。|Q26-mac-scale、E26-mac-900。|
|12-13 D30|FACT|[FAN132 叶单元](handoffs/2026-12-13-fanleaf.md)独立生成面积平原库。跨实例连接取理想导线，融合按实际内部 RC。局部接入模型只检查指定层和着陆方式。|Q26-fanleaf、E26-fanleaf。|
|12-13 D31|DECISION|[R09](handoffs/2026-12-13-fusion.md) 用可选源实例归属作为软分区起点，允许打开分量与迁移连续栅列。保留平铺入口，四种子主对照、扩种和原位实验分列。|E26-Fjoint、E26-Fmap、E26-Ffinal、E26-Fextra、E26-Fgate。|
|12-13 D32|FACT|VG 证明复用缩短回放。独立 CCI 电气通过不能推导并发接入或延迟达标。第二组 312 个采样方向中有 302 个慢于原库理想拼接。|E26-Wint9、E26-Fqualified、E26-Frc。|

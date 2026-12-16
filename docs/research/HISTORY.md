# 历史迁移与证据链

迁移于 2026-12-13。这里按决策整理研发史，时间以实验簇为界。历史提示词只作证据，不是当前指令。用 [sources.tsv](catalog/sources.tsv) 的 key 执行 `python3 -B tools/research/memory.py evidence KEY` 获得本机归档路径。实验族 H-xxx 可用 show 查看附件，runs 查询逐次状态。结论必须回到原日志与实物。

## 迁移边界

- Gemini 项目资料来自本机 antigravity/brain 的 30b555e2 和 3178979b 两个目录。归档 70 个非空任务、报告及路线图条目，包括重复副本。旧阶段的工艺、开关和目标可能已经失效。
- 从本机 2026 年 6–12 月会话目录按工作目录、已知线程和技术关键词筛选。12 月 106 份 GPT 日志、313 条相关最终回复，11 月另 1 份、8 条，作为线索。只保存线程标识与主题计数 `R00/thread_topics.json`、`R00/nov_topics.json`，不复制私聊正文、授权信息或内部过程。关键词筛选会漏项，损坏行跳过。以可核对的脚本、报告、拓扑与运行文件支持下列结论。
- 主要运行根为本机 `~/.codex/visualizations/2026/12/11/01a26541-8515-7172-82bf-3b0eb094125a`。另检查了 `~/StdGen-worktrees` 的早期研究，以及 12 月 12 日的 01a2683a、01a26848、01a26858 三个平行线程交接物。收录范围见固定索引，非穷尽的聊天、外部目录和商业库副本。正式 T7DRC 另以实际运行目录为准。
- 收录 **3255 份运行包**，含不同预算、复测、重复导出和不同层上限。2418 份正常退出并通过当前电气回读及 LEF 基本检查，496 非零退出，341 缺配套 LEF。另有 14 份独立实物。112208 条 trial 级部分连通记录仅用作定位。不要用这些数量计算总体出图率。
- [静态证据表](catalog/sources.tsv) 包括 1217 个来源键，涵盖脚本、对照表、日志摘要、分支差量与工作区代码。R00/git 和 R00/workspace 区分提交与本轮之前已存在的未提交源码。运行原件按 show 的 files 取，未保存的历史二进制不能凭摘要重构。

- 对 M2 组内最佳和 18 CPP 失败记录涉及的 19 种程序摘要，从可读研究目录找回 18 种原始二进制，查 `R00/binary/完整SHA256`。未找回 40e25f81 对应的 c00–c07 版本。失败包用的 93c12738 已找到，日志、配置和二进制仍不足以精确重建线程调度和几何。历史二进制仅作为证据，勿覆盖安装版。

## 技术路线演变

|阶段|得到的证据与取舍|来源键或章节|
|---|---|---|
|更早的 TSMC7 阶段|11 月交接已有保留同宽备选、区分生成与物理验收的经验。旧版 19 颗样本的预算、单体和阵列口径已停用。|R00/nov_topics.json 和 archive/docs/MGen-HANDOFF-legacy.md，仅追溯|
|Gemini 早期重构|从 StdGen 工程审计、工艺专用化、CPO.R.7、外部接缝调整到模块拆分。P0/P1/P2 任务推进 SA 布局与接点求解。早期 P03/P08 进入布线只说明突破拼接阶段。|H-lastnet/Gemini/30b555e2/ 下的 t7_fusion_roadmap.md、step3a_report.md、step3b_report.md、p1_report.md、p2_report.md|
|物理边界和布线反馈|383bf48 端点和双 MP，f1326d6 移除指定外接缝，a20b2ec 扩散路径，fd654b4 OD 与局部连线，482314e 冲突反馈，f8ee0db 对角 VIA0 与 CM0，252c9a9 局部 OD、切口和调度。早期锁图失败含生成模型差距，不能一律归为搜索时间不足。|R00/git/ 下相应 patch；H-lastnet/prior/foundry-route-gap/REPORT.md|
|早期盲测与负结果|纯静态组合 11/18。Phase 1 开发集 11→14/18、预留 2→3/6。Phase 2 电气 21→20/29，归档 fe03770。仅按信号流排序，严格 19→19/29、电气 21→21/29。20 条观察到的开路都涉及多块，单网能连不意味着同时可连。|H-lastnet/prior/ 下的 comb-suite-analysis、iter-phase1-verify、iter-phase2-verify、iter-stage-flow-verify、stage-flow-why|
|Gemini 最后任务|六颗近解上的冻结坐标布线、接点引导移动、匹配随机移动均未闭合。四组 28 次记录、4288 次试布。生产组延长到 1800 秒电气 2→4/10，严格仍 1/10。P 与 P0 的候选共享每颗对应组的预算。8/10 条开路有封死接点组，3 条至少关联两个阻挡者。只覆盖冻结父解。|H-lastnet/GEMINI_TASK.txt、H-lastnet/PROTOCOL.md、H-lastnet/LASTNET_REPORT.md、H-lastnet/analysis/decision.md|
|原库与空列|历史 AO33D1 从 23 对照原库 11，FA1OPTCD4、FCSICOND4 两行样本分别宽 4、3。COMP42 两行 46 图有行内空列 16＋20。固定回放能得到 AO 21、FA 19、FCSI 28，不能当作自动成绩。FILL3 结构在部分原库样本可见。|H-seam/h240-area/row-counts.csv、H-seam/h240-area/causes/fixed-readback.csv、H-seam/h240-fill3-reference/controls.csv|
|真实 MAC 范围|早期考虑等价电路。用户后续指定固定晶体管网表、更大同源融合、排除时序与选通管。192/384/768 共用 1024 个叶实例，每档覆盖 12288 管，保留电气端子、负载和尺寸。历史的逻辑重写收益不可混入。|H-fedp-static-rescan/REPORT.md、H-fedp-large-fixed/same-leaves.csv、[同源网表与融合粒度](knowledge/evaluation.md#同源网表与融合粒度)|
|小单元和分区|一次 28 配置对照电气 22→26、零浮空 19→23、电气及 LEF 17→25。后来其他测试出现 26 份带 LEF，不拼接成同一组。192 管 240 秒六种子电气通过仍未省面积。横拼与单行改进让 AO33D1 自动到 11 CPP。|H-h240-small-1212/REPORT.md、H-fusion-192、H-review-next/REPORT.md|
|并行对话|（3）a6b8047 支线关注同构复用、树交换、成本与审计。68 管四接口双行合计面积 184→176，线长反增。（4）71ba91d/bbd5d91 置换与紧凑行有零浮空实物，置换同时改多项，不能归因单项。（5）原始融合与改写结构需分账。独立复核恢复原接口。|H-parallel-review/REPORT.md、H-parallel-review/checks.csv、H-compact-review/REPORT.md|
|统一架构与目标修正|收拢独立开关，保留统一调度、同宽和缩宽改良。出图数量不再决定录用。protect/hold、接点预检、跨候选供体等需按最佳图重审。旧 P03 在升级评价口径后曾被漏记。|H-unified、H-wire-quality、H-best-layout、H-recombine 的 REPORT.md|
|全局调整与联合实验|换行重排、压力估计、缩线和继承回放各有局部证据。全局资源分配仍未闭环。最后 11 个原型 88 次探索，另有 107、72、76 对。最终仅保留给零继承候选补整棵树的部分。|H-global-flow/REPORT.md、H-capacity/REPORT.md、H-coopt/REPORT.md、H-coopt/improve.patch|
|纠错复盘|上一轮 1798 份初筛、259 份同宽竞争图重验，找回 P03。192 管发现旧缺 4 网候选。本轮扩大到不同目录布局、失败状态及独立实物，重新按哈希排名。|H-retrospective/REPORT.md、H-retrospective/checked.csv、[实物](BEST_RESULTS.md)|

不能仅从这些汇总推断组间因果。预算、种子、线路协议和二进制可能不同。原报告事实与当前实现发生冲突时，应标明发生时的版本并重新核对。

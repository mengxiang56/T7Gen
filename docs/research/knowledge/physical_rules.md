# 工艺和验收边界

## 2026-12-14 · 历史融合八图 T7DRC

**FACT** 相邻列 CPO 仅角接会触发 CPO.S.1。异色 37 nm M1 在 20 nm 横向边距、其中一段长 120 nm 时，实测纵向 10、20、50 nm 均能触发 M1.S.3.4。ALIGN148 在路由后延长短段的 7,778 个实例同位标记均消失，未延长的 1,988 个均保留。 [结果与复现](../handoffs/2026-12-14-t7drc.md)

**FACT** [AGENTS](../../../AGENTS.md) 和 [架构](../../ARCHITECTURE.md) 约定供电轨、OD、VG/VD、CPO.R.7 与内部规则。提交 f1326d6 调整的是指定外接缝。当前 [mandatory_double_mp](../../../src/routing/native_rows.cpp) 检查切口端点两侧是否都被迫放栅接点。确定的物理冲突与后续还能换接点的风险分开。任何规则调整要独立提交和单测。

H-seam/h240-fill3-reference/controls.csv 记录原库 FILL3 有 2 处孤立结构，AOI211OPTPAD6 与 OAI211OPTPAD6 各 1，FA1OPTCD4 与 FCSICOND4 均 0。存在原库先例只证明形态可见，不代表任意新增浮空都是合规填充。区分有源电气错连、断路、孤立填充和行宽浪费。严格回读附加零浮空，不能替代布局面积、接入检查或验收。

**DECISION** 正式 T7DRC 依 [手册](../../T7DRC.md) 用对应 DUT 的 GDS 和 LEF 跑全库邻居。验收独立登记并绑定实物摘要、命令和运行目录。核对 run.json、coverage-1122.csv、final-attribution.csv、endcap-controls.csv、summary.json，分别留档。邻居出现、历史小阵列、单体检查和电气回读均不能证明本批通过。

## 2026-12-13 · FILL3 的两端

**FACT**　旧实印检查只保护未归属器件的中心栅。独立 CCI 反例中，左端或右端 PODE 接触带 MP 的连续 PO 时，填充可能多提取一个 MOS。E26-Uisofix 的两对实物仅改变填充 OD 和 PODE，即从 41/40、99/98 器件恢复为 40/40、98/98，均通过原网表 CCI。旧 FA1 的反例在固定有源轮廓上没有合适重排。E26-FillSites 对 316 份风险图仅找到 23 份同面积原位修复候选。

**DECISION**　沿用原始网表，在最终实印 gate_domains_ok 检查扣除切口后的 PO。命中非功能 FILL3 时，中心和两端均不得接 MP。保护真实单指器件并尊重已有 CPO 隔离。内部几何规则和网表不变。候选形成之前的可填充估计不作新的电气硬剪。E26-FillGuard 逐坐标核对了 13921 个位置。Uguard 使用与中心一致的正面积相交，原测集纯接边和正面积命中没有差异。

## V15 安装版的印后分项核查

E26-Vdomains 只在原判定返回处增加诊断。四个行型共十二次复跑，56 次 gate_domains 拒绝均在 fill3_end_contact。确认的是新运行中的具体分支。旧版日志没有保存这些分项，不能把每条旧拒绝都写作同一原因。保持完整 PODE、接触、功能栅和 MP 包围检查。

## V15 两颗融合单元的正式 T7DRC

2026-12-13，使用 `python3 -B tools/research/memory.py search a487c063aded985e` 查找实验编号。两项均正常退出，各 60 个夹具，1,122 个型号中 1,115 个有实际正长度接边，7 个在六种端帽夹具内合法拒摆。实测未穷尽朝向和偏移。台账按单元名前缀分别保留 run.json、coverage-1122.csv、final-attribution.csv、endcap-controls.csv、summary.json 和启动记录。用 `python3 -B tools/research/memory.py show <实验编号>` 查看原始计划和证据路径。

- **TF_COMPRESSOR**，`run-d3a134be7350c194ea7ed2c0`，2×26。填充后 30 个标记，2 个依赖信号布线，27 个移除 DUT 后仍在。余下 1 个 H240.OD.S.29 位于 main-place-0019，Calibre 坐标 (251450,725440;259270,725440)。去线、去端帽对照均保留，移除 DUT 后消失。属于左下边界附近的邻接违例。夹具实物与各阶段核验数据见附件 TF_COMPRESSOR-main-place-0019.tar.gz。
- **COMP42**，`run-53cb617a9dd747c1a04e53ff`，2×42。填充后 110 个标记，86 个依赖信号布线，另 24 个移除 DUT 后仍在、去端帽后消失。依赖 DUT 的标记为 0。

## H240.OD.S.29 的外围填充对照

**FACT · 2026-12-13**　上述 V15 正式验收中，TF_COMPRESSOR 有 1 条依赖 DUT 的标记。后续 E26-od29-cause 固定最终选择的 main-place-0019 内全部 247 个 q_ 实例，含 128 个 DUT。核对每组摆位和布线 GDS 的 DUT 图形异或、标签、位置和朝向，407 条网全部连通。沿用原始工艺规则，按 7,277 项检查分别复核摆位、布线和 DM0 填充后结果。对照只回放一个夹具，正式记录仍按原批次读取。

以 q_2543_0 左下角 (12711, 36240) nm 为原点。下方 FS 行从左至右是自动 FILL8、自动 FILL1、指定 FILL2、自动 FILL1、TAPCELL。面向 DUT 的 OD 带从 FILL8 右端到 TAP 左端空出 24.5 + 4×57 + 138.5 = 391 nm。另一带只有 277 nm。按 Calibre 的 OD 水平和垂直形态闭运算，空洞范围为 x = −138.5 至 252.5 nm、y = −170 至 32 nm。两条 H240.OD.S.1.10 标出原始缺口，两条 H240.OD.S.29 标出派生轮廓上下沿。移除 DUT 后上沿只剩 57 nm，原标记消失，另外三条仍在。去除端帽或外部信号不影响这个缺口。DUT 左下 OD 内缩 24.5 nm，在本次原库双行样本中 451/516 采用相同内缩，另 65 个为 81.5 nm。

|原夹具局部改动|接缝侧空隙 nm|填充后物理标记|WellTap 违例|
|---|---:|---:|---:|
|原样回放|391|4|0|
|左侧 FILL8 + FILL1 等宽换成 3 个 FILL3|334|4|0|
|TAP 左移一站并将 FILL1 移到另一侧|334|4|1|
|左侧重排并左移 TAP|277|0|1|
|左侧重排并原位换 TAPCELLL1R2|277|0|0|
|TAP 右移两站并重排右侧填充|220|0|1|

**FACT**　额外固定原夹具顶层走线与同一份 Pegasus 金属填充，重复单项和联合对照。仅改左侧填充或仅原位更换 TAP 时空隙均为 334 nm，仍各有四条标记。联合后物理标记为零。与重新布线、重新填充的结果一致。可查 [固定走线对照](../../../research_data/work/01a26e92-od29/fixed.json) 和台账 E26-od29-fixed/fixed-controls.tar.gz。

**FACT**　两颗原始 T7DRC 共 120 个首轮夹具，按 6/0 与 6/7 水平截面扫描，24 个超长缝与 Calibre 的 48 个 S.1.10 端点逐一匹配。48 条 S.29 均可对应这些缝且与局部派生水平边一致。现流程回放后剩此处一个长缝。详见 [实测对照](../../../research_data/work/01a26e92-od29/controls.csv)、[几何图](../../../research_data/work/01a26e92-od29/OD29.png) 和 [首轮扫描](../../../research_data/work/01a26e92-od29/scan.csv)。台账附件 E26-od29-cause/od29-controls.tar.gz 保存六组实物、日志、脚本和检查记录。运行根目录为 `/mnt/raid5/edacontainer/mnt/mengxiang/mgen-od29-01a26e92`。

**OPEN**　[现有填充修复](../../../qualification/h240/retile_od_gaps.py)在相邻小填充或大填充配自动 FILL2 上寻找单步替换。此处 FILL2 是指定邻居，左边 FILL8 紧接自动 FILL1，单步移 TAP 仍有长缝。建议按两条带的实际 OD 边沿，对固定请求两侧的自动填充等宽分解与原位合法 TAP 变体联合搜索。中间态按剩余可补长度判断，最终重验两带、邻行、井接触间隔、注入层、摆位、接线和填充。全库回归需保留原邻接请求和拒摆记录，单独统计固定请求下可由外围修复的标记。

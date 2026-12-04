# H240/P57 SVT 受控物理集成库

本包将 BUFFD6、BUFFD8、INVD8、INVD10、INVD12、ND2D4、ND2D6 的交付物理视图放入 N7 H240/P57 SVT 120a 原库。合并库共 1,122 个宏，保留原名。manifest.json 和 views 记录每颗的 GDS 和 LEF、散列、底部电源轨、横向站点相位与朝向。七颗使用原有 Liberty 做 P&R 功能导入。此包的验证范围是物理集成，重新提取和跨 PVT 时序、功耗表征由项目另行完成。

## 装载与使用

1. 在 Innovus 的 init_design 前加载下列文件。tech 是 H240 VHV、M2P40 的 9M 技术 LEF，par 是 120a 原库的 PAR LEF。保留原库边距表、参考 add_tracks 和原库 MMMC。views/cell-library.lef 已包含全部宏。流出时给 streamOut 传入 -units 2000 -merge $mgen_h240::stream_library。
2. BUFFD8 和三颗 INV 使用 N、FN。BUFFD6 和两颗 ND2 依照各自 LEF 允许 N、FN、FS、S，实际摆位还要匹配电源轨、M1 掩模相位和边间距。原有全库邻居数据以单颗生成单元对原库为主，任意两颗生成单元的所有相对位移仍需实际整块 DRC。
3. 在已放置逻辑及端帽的设计中，依次执行下面的 tap、filler 和摆位检查过程。已有 tap 的设计从 filler 步骤接入。9.120 µm 是夹具实测插入间距；工艺项目另有更严约束时须同时满足。敏感注入边至少预留两个站点，可用 mgen_h240::reserve_guard 在已检查的空位固定一颗 0.114 µm 宽的 FILL2，再让工具为剩余空位选型并按 0.277 µm 的 OD 空档条件选择 tap。NOBCM 只接受原库流程现场选型。verifyWellTap、checkFiller 和 checkPlace 均须通过，最终侧翼检查有冲突时调整隔离并复验。

~~~tcl
source /path/to/package/innovus.tcl
set init_lef_file [mgen_h240::lef_files $tech $par]
# 完成项目 init_design、建轨及逻辑和端帽摆位后执行
mgen_h240::insert_taps
mgen_h240::insert_fillers
mgen_h240::select_taps
mgen_h240::check_placement
~~~

4. Innovus 输出最终布线 DEF（2,000 DBU/µm）和合并库的 GDS。在安装 Python KLayout 的主机上使用下列命令。fill.py 先核对实际朝向和 tap 隔离，再生成固定启用 FILL_DM0、UseprBoundary 的 Pegasus 001.13a runset。填充区域取实际 prBoundary。工作目录中放置布线后的 context.gds，将 TOP 替换为实际顶层。此配置沿用本次最高信号层 M5 的测试流，更高金属层需要项目相应的填充配置。

~~~sh
python3 policy/fill.py "$N7_ROOT" routed.def fill.pvl TOP
pegasus261 -mp 2 -mt 2 fill.pvl
python3 policy/fixture_drc_input.py context.gds filled.gds --fill BEOL.gds --top TOP
~~~

5. 对最终 filled.gds 运行项目 Calibre 检查，特别核对 H240.OD.S.1.10、H240.OD.S.29、M0.R.14 和实际布线标记，同时保留整图结果。归因记录不构成芯片级规则豁免。

联合实测中，7 个实例都从 Innovus 成功流出，与各自交付 GDS 逐层 XOR 为零。该示例的详细布线 DRC 为零，普通信号连通检查无问题；开启 DM0 后 Calibre 执行 7,277 项，物理标记为零，另有一条块级电压配置提示。原生导入示例和报告在 smoke/。包供本项目许可环境内使用。

# MGen 架构与模块说明

MGen 是基于 StdGen 重构演进的 C++17 标准单元版图生成器，当前工程面向 **TSMC 7nm（H240/P57、两鳍 SVT）** 下的多行大单元与标准单元融合大 Pattern 自动版图生成，同时保留 ASAP7 回归通路用于原版等价对照。

---

## 1. 目录结构

```text
StdGen/
├── CMakeLists.txt                # 顶层构建与安装配置（产物 MGen / StdGen / 6 个单测）
├── src/
│   ├── core.hpp                  # 核心数据类型（Cell, Placement, Config, NetRoute）与顶层接口
│   ├── model_pool.hpp            # Z3 模型与搜索池辅助
│   ├── io/                       # CLI 入口、CDL 解析存储、GDSII 写图
│   ├── placement/                # 分块、块内布局、行分配、全局拼接
│   ├── routing/                  # 内部头 + 5 个高内聚布线编译单元（静态库 mgen-routing）
│   └── tech/tsmc7/               # H240/P57 物理规则、接点着色、切口、CPO.R.7、多行与 SAT 桥接
├── runtime/
│   ├── h240_sat/                 # 随可执行文件部署的 SAT Python worker（worker.py, parity.py）
│   └── h240_lef/                 # 随可执行文件部署的 LEF 导出与公共模块
├── qualification/
│   └── h240/                     # 正式 MDRC 全库 1,122 邻居验收流水线（catalog_flow、Tcl、配置）
├── tools/                        # 行数扫描 row_sweep、LVS 评估 evaluate_rows、reproduce.sh、受控库打包
├── tests/
│   ├── unit/                     # 6 个 C++ 单元测试源码与夹具数据
│   ├── regression/               # Python 回归脚本（matrix, circuit, placement_models 等）
│   └── fixtures/                 # 活跃 golden fixtures（original, three-row, h240_nand2）
├── third_party/                  # nlohmann/json
├── docs/                         # 当前真源架构文档与 MDRC 手册
├── archive/
│   ├── docs/                     # 历史 MGen-HANDOFF 与旧 README（仅追溯）
│   ├── legacy/                   # 已退役的无活跃引用旧模板与诊断脚本
│   └── results/                  # 历史实验数据与报告（仅追溯）
├── reconstruction/tsmc7/
│   └── run_h240_fixture.sh       # 兼容转发包装脚本（转发至 qualification/h240/run_h240_fixture.sh）
├── reverse/                      # 原版 StdGen 逆向资料与 NAND2 示例（本地保留）
├── StdGen / libs/                # 原版可执行文件与随附 Z3 4.13.1（本地保留，git 忽略）
└── bin/ / lib/                   # 本地安装产物（git 忽略；仓库内安装软链至 libs/libz3.so.4.13）
```

---

## 2. 生成流水线与算法扩展点

核心布局模块（`src/placement/placement_blocks.cpp` 与 `src/placement/single_block.cpp`）已按四阶段清晰划分边界，便于后续接入新算法（如组合/时序分块、欧拉路径块内布局、SA 块级全局布局与跨行共栅，或 Agent 辅助高层规划）：

| 阶段 | 当前实现位置 | 输入 / 输出与扩展方式 |
|---|---|---|
| 1. 晶体管分块 | `src/placement/placement_blocks.cpp` (`components`) | 输入 `Cell` → 输出器件索引分组。后续可在此并行提供“时序纯源漏分块 / 组合按支路或栅输入分块”。 |
| 2. 块内布局 | `src/placement/single_block.cpp` + `partial_placement` | 输入单个块 → 输出块内 `Placement`（含 H240 接点预检）。后续可用欧拉路径 DFS 替换或加速块内 Z3 求解。 |
| 3. 块级行分配 | `src/placement/placement_blocks.cpp` (`assign_rows`) | 输入分块结果 → 输出各块行号与预算配额。 |
| 4. 块级全局拼接 | `src/placement/placement_blocks.cpp` (`global_placement`) | 输入各块局部布局与行号 → 产出整单元器件摆位并通过 `PlacementFeedback::try_route` 对接布线器。后续可在此接入模拟退火（SA）全局优化与跨行共栅评分。 |
| 5. 内部布线 | `src/routing/{detail.hpp, jobs_grid, net_route, search, native_rows, h240_single}.cpp` | 统一封装为静态库 `mgen-routing`。包含网格/MST、A* 与增量切口冲突修复、协商/种群重布、H240 多行整单元调度（含限时 SAT 兜底）及单行搜索。 |
| 6. 物理检查与写图 | `src/tech/tsmc7/{multirow, row_access, native_contacts, cuts, gate_coloring, layout}.*` 与 `src/io/gds.cpp` | 负责 H240 实印几何生成、供电轨检查、OD 预算、CPO.R.7 端点/边界 PODE 复核、GDSII 写出及 `runtime/h240_lef` 自动导出 LEF。 |

---

## 3. 当前 H240 物理规则基线

- **强制保留的单元内部与 FEOL 规则**：
  - 单元内 M0 切口间距、VIA0–cut 净距与偏移求解、VIA0/VIA1 间距；
  - 单元内 M1 离散合法长度（`legal_m1_length`）与同掩模 120 nm 端距；
  - 单元内 M2 同掩模平行间距禁带、116 nm 端距及最小长度/面积；
  - 所有金属矩形严格保持在单元外框 `[0, w] × [0, h]` 内；
  - 完整电源轨（`separate_rails_ok`）、OD 预算、VG/VD 双掩模接点着色；
  - **CPO.R.7 规则**（提交 `383bf48` 合入）：中轨实印 CPO 端点识别、经验证的边界 PODE 开口及 population / SAT 共用双 MP 互斥约束。
- **已移除的外部金属接缝限制**（独立提交 `f1326d6`，可随时追溯或回退）：
  - 移除此前针对外部邻居拼接的 M0/CM0B 边界组宽限制、M1 上下镜像自拼与边界内缩限制、M2 左右镜像 58 nm 端距退让限制，以释放大单元/融合单元内部解空间，邻居兼容性统一交由 [MDRC](MDRC.md) 实测判定。
- **已封存的历史分支标签**（如需回溯可用 `git show <tag>` 查看）：
  - `archive/pre-cleanup-20261208`（整理前 `main` 快照）
  - `archive/branch-h240-cpo-r7-gate`（物理规则已移植至主线，无限 SAT 预算策略未合入）
  - `archive/branch-h240-inline-sat`（实测自动宽度组无剪枝证书且 D1 耗时退化，封存不合入）
  - `archive/branch-h240-population-cut-repair`（核心 cut/VIA0 联合重布已在主线，其余封存）

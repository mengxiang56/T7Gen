# MGen 架构与模块说明

MGen 是 **TSMC 7nm（H240/P57、两鳍 SVT）** 专用的 C++17 标准单元与融合大单元版图生成器，支持单行和多行自动生成。活跃工程已移除历史工艺的生成与回归通路。

---

## 1. 目录结构

```text
StdGen/
├── CMakeLists.txt                # 顶层构建与安装配置（产物 MGen / StdGen / 5 个 H240 单测）
├── src/
│   ├── core.hpp                  # 核心数据类型（Cell, Placement, Config, NetRoute）与顶层接口
│   ├── model_pool.hpp            # Z3 模型与搜索池辅助
│   ├── io/                       # CLI 入口、GDSII 写图
│   ├── placement/                # CDL 解析、分块、块内布局、行分配、全局拼接
│   ├── routing/                  # 内部头 + 5 个高内聚布线编译单元（静态库 mgen-routing）
│   └── tech/tsmc7/               # H240/P57 物理规则、接点着色、切口、CPO.R.7、多行与 SAT 桥接
├── runtime/
│   ├── h240_sat/                 # 随可执行文件部署的 SAT Python worker（worker.py, parity.py）
│   └── h240_lef/                 # 随可执行文件部署的 LEF 导出与公共模块
├── qualification/
│   └── h240/                     # 正式 MDRC 全库 1,122 邻居验收流水线（catalog_flow、Tcl、配置）
├── tools/                        # 行数扫描 row_sweep、LVS 评估 evaluate_rows、受控库打包
├── tests/
│   ├── unit/                     # 5 个 H240 C++ 单元测试源码与夹具数据
│   └── fixtures/                 # H240 NAND2 冒烟夹具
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

H240 单行沿源漏扩散网分块并执行局部布局。多块自动宽度模式用子集动态规划拼接块端面，先在拼接宽度试通道布线，再对各宽度的扩散断口和接点方案排序。单行多块新路径按实印 CM0、VIA0、M1、VIA1 和 M2 复核连通性与端口接入后写出 GDS。多行按整颗网表区分栅与扩散的角色。Z3 布局按 CDL 端口和器件端子的首次出现顺序建立网络索引。

| 阶段 | 当前实现位置 | 输入 / 输出与扩展方式 |
|---|---|---|
| 1. 晶体管分块 | `src/placement/{placement_blocks,h240_blocks}.cpp` | H240 多行沿纯信号扩散网合块并保留等价并联指；单侧超过 8 管时按共栅与共享扩散分组。切开的网按各行 G/D/S 端子数计价。 |
| 2. 块内布局 | `src/placement/{single_block,euler_block}.cpp` | `local_candidates` 对 H240 多行按宽度、扩散断口、共栅数与水平跨度排序，保留最多 4 种宽度与端面组合。每个候选按整颗网表检查跨块扩散接入。每侧至多 4 管的小块及 DFS 无解的块走限时 Z3。多行种群布线还为超过两管的小块保留通过接点检查的 Euler 端面。若分栅路径更窄，SA 分别探索保留原块宽的候选和允许缩短的候选。块内最多搜索 192,000 个 DFS 节点，DFS 与 Z3 共用不超过 60 秒且不超过剩余总预算四分之一的块预算。 |
| 3. 块级行分配 | `src/placement/placement_blocks.cpp` (`assign_rows`) | 双行批量枚举后排序。三行及以上由 <code>src/placement/row_assignment.cpp</code> 按块宽从大到小展开，每层保留 128 种部分分配，按最大行宽、跨行端子数、垂直跨度及行宽平方和排序。所有请求行都要有器件。每种分配先试 4 个拼接候选，预算允许时再加深。 |
| 4. 块级全局拼接 | `src/placement/placement_blocks.cpp` (`global_placement`) | 输入各块局部布局与行号 → 产出整单元器件摆位并通过 `PlacementFeedback::try_route` 对接布线器。H240 多行反馈默认使用 `src/placement/sa_global.cpp`，在固定行分配下退火搜索块序、翻转、局部候选和整站点行偏移。按共扩散、真实共栅、四轨截线负载和线长评分，再用 OD 预算和布线输入实印预筛精排。候选池为空时，重启会在共同宽度上求各行可实印的翻转与平移。自动宽度模式最多汇集四组候选，按实际 CPP 从窄到宽交给布线器，同宽内按候选排名轮流取各组布局。`para.H240_GLOBAL_PLACER="z3"` 可选用 Z3 拼接器。 |
| 5. 内部布线 | `src/routing/{detail.hpp, jobs_grid, net_route, search, native_rows, h240_single}.cpp` | 统一封装为静态库 `mgen-routing`。包含网格/MST、A* 与增量切口冲突修复、协商/种群重布、H240 多行整单元调度（含限时 SAT 兜底）及单行搜索。多行种群先按接入稀缺度布线。若仍有未通网络，按槽位种子重排、提升未通网络的优先级，并用已有的整网路树尝试合法重组。 |
| 6. 物理检查与写图 | `src/tech/tsmc7/{multirow, row_access, native_contacts, cuts, gate_coloring, layout}.*` 与 `src/io/gds.cpp` | 负责 H240 实印几何生成、供电轨检查、OD 预算、CPO.R.7 端点/边界 PODE 复核、GDSII 写出及 `runtime/h240_lef` 自动导出 LEF。 |

---

## 3. 当前 H240 物理规则基线

H240 CDL 保留源、漏同接本侧电源且栅为信号的器件。两个扩散端使用普通电源接点，栅按信号网布线。G/D/S 三端同网的器件继续使用原有 MP 短接处理。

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

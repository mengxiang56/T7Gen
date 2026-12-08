# MGen 项目规范与术语

## 1. 项目核心目标与方向红线

- **最终目标**：面向 TSMC 7nm（H240/P57）工艺，实现**标准单元融合大单元（大 Pattern，重点面向 MAC 阵列等高频算术/时序融合块）**的通用自动版图生成，兼顾面积/线长收益与真实工艺可制造性。
- **严禁按单元名特判**：生成算法只能基于晶体管网表拓扑、工艺规则和几何约束做通用决策；禁止在 `src/` 中按门名/单元名写死布局模板或绕过通用流程。
- **防止陷入无效单点循环**：单颗原库单元的固定布局实验仅用于定位通用物理或算法缺口；定位后必须把有效能力抽象回通用源码并做多单元/大 Pattern 验证，不得长期停留在单颗固定底图实验。
- **真源文档**：了解当前代码结构和基线，一律以 [README.md](README.md)、[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)、[docs/MDRC.md](docs/MDRC.md) 及当前 `src/` 源码为准。`archive/`（含旧 `MGen-HANDOFF-legacy.md` 与历史 `archive/results/`）仅用于追溯历史，不要被其中的旧流程、旧预算或已停用口径误导。

## 2. MDRC 术语与验收口径

**MDRC** 专指本项目的 H240 全库邻居验收流程。用户说“给某颗单元跑 MDRC”时，以该单元的 GDS 和 LEF 为待测输入，使用 `qualification/h240/run_h240_fixture.sh --full-library`（兼容入口 `reconstruction/tsmc7/run_h240_fixture.sh --full-library`）。用户说“给原库单元跑 MDRC”时，待测输入取自原厂库。

判断某颗单元是否跑完 MDRC，要核对该次运行的待测输入（`run.json`）、全库覆盖表（`coverage-1122.csv`）、归因表（`final-attribution.csv`）、端帽对照（`endcap-controls.csv`）和最终报告（`summary.json`）。原库单元出现在邻居列表里，只能说明它被列为邻居。以 MDRC 的运行记录回答验收问题。历史报告中引用的其他测试（单体 DRC、旧 6×5 阵列等）只供追溯。[运行与结果判读](docs/MDRC.md)

## 3. 代码组织、构建与回归纪律

- **模块边界**：
  - 核心 C++ 源码按职责归入 `src/{io,placement,routing,tech/tsmc7}/`，禁止重新堆出单一巨型文件；
  - 随可执行文件分发的 Python 运行时放在 `runtime/{h240_sat,h240_lef}/`；
  - MDRC 验收归 `qualification/h240/`，工程脚本归 `tools/`，测试归 `tests/`；
  - 禁止在仓库根目录或 `src/` 中留存临时 `.smt2`、测试日志、过时二进制或散落实验脚本。
- **编译与回归门禁**：改动 `src/` 或 `CMakeLists.txt` 后，必须满足：
  1. Release 模式 `-Wall -Wextra -Wpedantic` 零警告编译通过；
  2. 全部 6 个 C++ 单元测试目标通过（`routing-capacity-check`、`routing-ties-check`、`gate-coloring-check`、`h240-metal-access-check`、`h240-native-tracks-check`、`h240-block-contacts-check`）；
  3. `./tools/reproduce.sh` 原版 NAND2 精确几何回归通过；
  4. 如更新了默认生成器行为，执行 `cmake --install <build> --prefix .` 同步本地 `./bin/MGen`，避免源码与二进制脱节。
- **物理规则变更透明**：当前主线保留单元内部 DRC、供电轨、OD 预算、VG/VD 着色与 CPO.R.7 规则，已按需移除 M0/M1/M2 外部接缝限制（见提交 `f1326d6`）。后续调整物理约束必须独立提交并附带对应单测。
- **分支纪律**：探索性实验完成后及时收口——确认有效的改动合入 `main`，无效或暂缓的打 `archive/*` 标签封存后删除分支，不留悬空实验分支和失效 worktree。

# H240 正式全库邻居验收（T7DRC）

**T7DRC** 专指本项目的 H240/P57 全库邻居验收流程。它以一颗待测单元（DUT）的 GDS 和 LEF 为输入，与 H240 原库全部 **1,122 个型号**做邻接拼装测试，依次覆盖**摆位（placed）**、**详细布线（routed）**和**显式 DM0 填充后 Calibre 检查（filled）**三个阶段。

> 历史报告中出现过的单体 DRC、6×5 阵列等旧流程已退役，仅作追溯参考。验收结论一律以 T7DRC 运行记录为准。

---

## 启动命令

新夹具统一使用 `T7GEN_CONTEXT`。续跑会从原夹具的 `surround.tcl` 识别顶层名称，按原名称检查 GDS 和报告。保留原目录中的脚本和输入，避免混用不同批次的夹具。

从仓库根目录运行，输出目录应位于宿主机与 EDA 容器同路径可见的共享盘上（首次运行使用新目录）：

```bash
bash qualification/h240/run_h240_fixture.sh --full-library "$N7_ROOT" "$GDS" "$LEF" "$OUT"
```

兼容入口（转发至上述脚本，行为完全一致）：

```bash
bash reconstruction/tsmc7/run_h240_fixture.sh --full-library "$N7_ROOT" "$GDS" "$LEF" "$OUT"
```

- 测试**自生成单元**时，`$GDS` 与 `$LEF` 取自 T7Gen 输出；
- 测试**原库单元**时，`$GDS` 与 `$LEF` 均取自原厂库视图。

### 常用选项
- `--plan-only`：仅编排全库夹具计划与三组作业（`main` / `stagger` / `taps`），不执行 EDA；
- `--resume`：对同一 `$OUT` 目录续跑。只复用所选实物一致且三阶段门禁都有效的测量。同一输出目录同时只允许一个调度器运行。

若调整填充后 WellTap 失败，流程查找此前通过环境检查的摆位，并按实际槽位重新核验。若指定 TAP 紧贴有源区、待测单元无法平移，流程仅在远侧有足够自动填充空间时，尝试将指定 TAP 与已有保护填充平移两站，在近侧补 FILL2。以最终 DEF、GDS 和实际接触统计为准。被隔开的请求不能计作直接拼接通过。无可行修复时保留失败并中止汇总。

---

## 配置文件与实现位置

- 主入口：[qualification/h240/run_h240_fixture.sh](../qualification/h240/run_h240_fixture.sh)
- 调度与汇总：[qualification/h240/full_catalog.py](../qualification/h240/full_catalog.py)、[qualification/h240/catalog_flow/](../qualification/h240/catalog_flow)
- 统一运行参数：[qualification/h240/catalog_config.json](../qualification/h240/catalog_config.json)（控制每图用例数、并行夹具数、Innovus 核数及 Pegasus 进程/线程数）
- Tap 专项清单：[qualification/h240/catalog_tap_cases.json](../qualification/h240/catalog_tap_cases.json)

---

## 结果判读（核验清单）

判断某颗单元是否跑完 T7DRC 以及是否通过，必须同时核对 `$OUT/results/` 下的以下文件：

1. **`run.json`**：确认待测输入 `$GDS` / `$LEF` 的路径、SHA-256 哈希、PDK 路径与实际运行配置；
2. **`coverage-1122.csv`**：确认全部 1,122 个原库邻居型号的覆盖状态、有效/无效摆位及未测朝向偏移；
3. **`final-attribution.csv`**：逐规则查看归因到待测单元（DUT）与外部布线/外围的标记统计；
4. **`endcap-controls.csv`**：核对边界端帽对照结果；
5. **`summary.json`**：读取分阶段最终汇总。

同一夹具的最终标记分成去掉外部走线后消失、移除待测单元后仍在、依赖待测单元三类。端帽对照保持相同填充，单独检验去线后保留的标记，不能作为第四类相加。依赖待测单元的标记还需用局部坐标和单体、邻接对照区分内部缺陷与接缝。每个型号的判定只覆盖实测姿态。详见[八图验收实例](research/handoffs/2026-12-14-t7drc.md)。

> 注意：某颗原库单元出现在别的运行的邻居列表里，只说明它作为邻居参与过拼接，**不代表**该原库单元本身作为 DUT 跑完了 T7DRC。

---

## 局部诊断与受控集成（辅助模式）

同一入口还保留两个非全库辅助子命令（结果**不计作**完成 T7DRC）：

- 局部邻接与单引脚接入诊断：
  ```bash
  bash qualification/h240/run_h240_fixture.sh --qualify "$N7_ROOT" "$GDS" "$LEF" "$OUT"
  ```
- 既有拼接夹具的 Innovus 集成验证：
  ```bash
  bash qualification/h240/run_h240_fixture.sh --integrate-library "$N7_ROOT" "$QUALIFIED_FIXTURES" "$NEW_OUTPUT"
  ```

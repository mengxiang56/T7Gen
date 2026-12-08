# H240 正式全库邻居验收（MDRC）

**MDRC** 专指本项目的 H240/P57 全库邻居验收流程。它以一颗待测单元（DUT）的 GDS 和 LEF 为输入，与 H240 原库全部 **1,122 个型号**做邻接拼装测试，依次覆盖**摆位（placed）**、**详细布线（routed）**和**显式 DM0 填充后 Calibre 检查（filled）**三个阶段。

> 历史报告中出现过的单体 DRC、6×5 阵列等旧流程已退役，仅作追溯参考。验收结论一律以 MDRC 运行记录为准。

---

## 启动命令

从仓库根目录运行，输出目录应位于宿主机与 EDA 容器同路径可见的共享盘上（首次运行使用新目录）：

```bash
bash qualification/h240/run_h240_fixture.sh --full-library "$N7_ROOT" "$GDS" "$LEF" "$OUT"
```

兼容入口（转发至上述脚本，行为完全一致）：

```bash
bash reconstruction/tsmc7/run_h240_fixture.sh --full-library "$N7_ROOT" "$GDS" "$LEF" "$OUT"
```

- 测试**自生成单元**时，`$GDS` 与 `$LEF` 取自 MGen 输出；
- 测试**原库单元**时，`$GDS` 与 `$LEF` 均取自原厂库视图。

### 常用选项
- `--plan-only`：仅编排全库夹具计划与三组作业（`main` / `stagger` / `taps`），不执行 EDA；
- `--resume`：对同一 `$OUT` 目录续跑，自动跳过已完成三阶段测量的夹具（同一输出目录同时只允许一个调度器运行）。

---

## 配置文件与实现位置

- 主入口：[qualification/h240/run_h240_fixture.sh](../qualification/h240/run_h240_fixture.sh)
- 调度与汇总：[qualification/h240/full_catalog.py](../qualification/h240/full_catalog.py)、[qualification/h240/catalog_flow/](../qualification/h240/catalog_flow)
- 统一运行参数：[qualification/h240/catalog_config.json](../qualification/h240/catalog_config.json)（控制每图用例数、并行夹具数、Innovus 核数及 Pegasus 进程/线程数）
- Tap 专项清单：[qualification/h240/catalog_tap_cases.json](../qualification/h240/catalog_tap_cases.json)

---

## 结果判读（核验清单）

判断某颗单元是否跑完 MDRC 以及是否通过，必须同时核对 `$OUT/results/` 下的以下文件：

1. **`run.json`**：确认待测输入 `$GDS` / `$LEF` 的路径、SHA-256 哈希、PDK 路径与实际运行配置；
2. **`coverage-1122.csv`**：确认全部 1,122 个原库邻居型号的覆盖状态、有效/无效摆位及未测朝向偏移；
3. **`final-attribution.csv`**：逐规则查看归因到待测单元（DUT）与外部布线/外围的标记统计；
4. **`endcap-controls.csv`**：核对边界端帽对照结果；
5. **`summary.json`**：读取分阶段最终汇总。

> 注意：某颗原库单元出现在别的运行的邻居列表里，只说明它作为邻居参与过拼接，**不代表**该原库单元本身作为 DUT 跑完了 MDRC。

---

## 局部诊断与受控集成（辅助模式）

同一入口还保留两个非全库辅助子命令（结果**不计作**完成 MDRC）：

- 局部邻接与单引脚接入诊断：
  ```bash
  bash qualification/h240/run_h240_fixture.sh --qualify "$N7_ROOT" "$GDS" "$LEF" "$OUT"
  ```
- 既有拼接夹具的 Innovus 集成验证：
  ```bash
  bash qualification/h240/run_h240_fixture.sh --integrate-library "$N7_ROOT" "$QUALIFIED_FIXTURES" "$NEW_OUTPUT"
  ```

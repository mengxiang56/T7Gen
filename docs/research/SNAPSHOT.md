# R05 候选快照与回放

**已压缩的历史运行** 若目录含 `snapshots/records.zip`，先在项目根目录运行 `python3 -B tools/research/memory.py restore 运行ID`，再按下文从运行目录重验。只需要某个候选时也可以把运行 ID 换成原 JSON 路径。旧二进制要求原始哈希文件名和原始字节。直接枚举压缩目录中的 JSON 会漏掉已归档的候选。[恢复步骤](README.md#恢复压缩的工作文件)

## 已实现的阶段回放（2026-12-13，schema 2）

以下命令适用于 T7Gen。回放更名前的归档时，使用采集版程序及其原始环境变量，见[历史示例](handoffs/2026-12-16-compression.md)。

在实验包目录执行。每次使用独立目录，`T7GEN_BIN` 指向采集时的同一可执行文件，`RECORD` 取日志中 `snapshot ... file=` 的完整文件名。快照含器件、网名及工艺数据，随实验归档到本机台账。导入包后另用 `memory.py attach` 存快照和二进制，见[本轮交接](handoffs/2026-12-13-replay.md)。

```bash
T7GEN_SEED=1 T7GEN_LAYOUT_WORKERS=1 T7GEN_ROUTE_THREADS=1 T7GEN_SNAPSHOT_DIR=snapshots "$T7GEN_BIN" config.json 0
T7GEN_RECHECK="snapshots/$RECORD" "$T7GEN_BIN" config.json 0
T7GEN_ROUTE_THREADS=1 T7GEN_RECHECK="snapshots/$RECORD" T7GEN_RETRY_MS=5000 T7GEN_SNAPSHOT_DIR=retry "$T7GEN_BIN" config.json 0
```

- 关闭时跳过记录。开启后每份 JSON 自包含，文件名是内容 SHA-256，临时文件同步后通过硬链接发布。同名对象逐字节核对。只取完整的 `.json`。遇 `snapshot incomplete` 时查日志，不能把缺失记录当作搜索失败。配置、CDL 按原始字节核对，另验程序、单元序号、工艺、层数和单位。构建来源、资源与计时见实验计划及附件。
- 单行记录最终候选，重画并比较几何。多行限自动布局的 population，记录有路由结果的 screen、feedback、deep。核对原器件及方向、实印宽度、器件矩形、端子域、生成树、障碍、CPO 对、强制切口、路树分支、占用、缺网、接点阻挡与切口见证的最终占用者。输入与输出路树分列。树坐标为路由器内部 x/y/z/col，y 除 18 得轨号，实印矩形单位 0.5 nm。截止时按当时采纳的供体索引复查，避免额外时间改变继承数量。
- 重验成功返回 0。多行可设 1–45000 毫秒，在总截止时间内将重验通过的森林送给同一 Deep 实现，写带父哈希的子快照。续试只生成研究记录。单次重验成功不构成成品入围，成品仍需正常生成、GDS 回读和 LEF。
- E26-v2 388 份通过。早期 E26-capture、E26-pair 等使用各自归档程序，旧格式没有继承子集，部分反馈重验失败，见各自 verification.json。R05 未结部分包括拼接前所有来源的排名轨迹、采样限额、工作量和随机流、单行失败过程。已用 Linux prlimit 限制单文件为 512 字节，验证进程在发布前中断时不产生残缺 JSON，残片不能通过回放，重试可正常发布。历史 trial 49/54/55 仍只有日志。

## 完整接口目标（原提案）

## 数据契约

每次运行先登记实验与构建清单。不可变 manifest 引用以下 SHA-256 对象，使用确定顺序、整数坐标、显式单位。禁止存指针和容器的内存布局。

|对象|必要内容|
|---|---|
|run|schema、工具版本、源码提交与未提交差量、二进制、编译配置、运行时和规则摘要、原始 CDL 及拓扑映射、配置、层限制、种子、线程、预算、平台|
|placement|稳定器件及端子 ID，行序、器件方向、N/P 源栅漏、间隙与填充、块 ID 和坐标变换、分区边、实印框、DBU、网格原点、供电轨和边界|
|prepared|各网端子组、合法接点备选及取舍、轨道、切口和着色、障碍与保留、候选图的节点边及容量摘要、预检结果和冲突见证|
|routes|继承来源、逐网有根树与边和过孔、占用计数、未接端子、阻挡原因、资源竞争者、失败分支、当前阶段的路由顺序与代价|
|event|运行 ID、父候选及几何摘要、阶段、trial、variant、排序分项和并列规则、淘汰原因、当时名次与配额、已消耗工作量和时间、随机流状态及并发顺序|

同一几何、不同接点方案要有不同 prepared 身份。拓扑、工艺和配置进入身份域。生成候选到预检、排序、回放、提交、试布和发布均记录引用。未到达某阶段时明确标记 unavailable，不得以零或空树填补。

## 通用接口与实施顺序

以下为后续接口设计，当前用法见上文。

```text
SnapshotSink.observe(stage, const CandidateView&, const SearchContext&) -> Ref
SnapshotReader.inspect(ref) -> Manifest | Diagnostic
Replay.load(ref, requiredStage, expectedInputDigests) -> ValidatedState | Error
Replay.recheck(state) -> GeometryAndOccupancyDiff
Replay.resume(state, explicitBudget, deterministicOptions) -> NewExperimentRef
```

1. 独立模块只读观察拼接及统一布线入口，默认关闭。先导出 placement 和决策轨迹，接入独立台账附件。逐对象写入临时文件、落盘、原子发布，所有引用完整后才登记 manifest。并发写按哈希去重，进程中断不得发布残缺引用。
2. 补齐 prepared 和 routes。全量只记轻量淘汰事件。按每阶段、宽度和原因分层保留样本，以及最佳、近解、并列和被替换候选。记录采样规则、数量、丢弃和配额耗尽。只读捕获不消费生成器随机数。满盘或写失败需显式告警并标为不完整。
3. 只读校验器从原输入重建网格并比较 ID、接点、树合法性、占用、冲突和缺网。遇版本、单位、哈希、规则、层、端子或占用不一致时拒绝精确回放。允许只校验较早的完整阶段并写清边界。
4. 通过后用同一预检与布线代码固定输入重试，生成新实验和父引用，不覆写旧记录。受控单线程、固定工作量验证确定性。并行和墙钟重试只能报告差异，不承诺逐步一致。

## 验收

单行、多行、小单元、跨区大网表均覆盖。正例检查坐标、接点、占用、失败原因往返和已成功图的电气及 LEF。负例覆盖错误工艺、同名不同网表、损坏对象、遗漏路树、越界坐标和进程中断。关闭时同种子单线程对照生成结果，打开时量化耗时和磁盘成本。完成后才能在 R01–R04 引用为可精确回放。历史 trial 49/54/55 没有这些数据，不能追溯升级。

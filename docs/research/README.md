# 研发记忆操作手册

[从这里接手](STATE.md) · [阶段历史](HISTORY.md) · [最佳实物](BEST_RESULTS.md) · [知识与裁决](DECISIONS.md) · [未完成事项](OPEN_PROBLEMS.md)

五层入口依次为项目长期规范、当前状态与任务、技术知识与决策、实验和实物台账、协作交接。技术知识分为 [布局](knowledge/placement.md)、[分区](knowledge/partition.md)、[布线](knowledge/routing.md)、[工艺](knowledge/physical_rules.md)、[评价](knowledge/evaluation.md)。

## 数据放在哪里

项目约束在 [AGENTS.md](../../AGENTS.md)。状态和技术结论放在本目录，目录下的 catalog 是迁移快照。日常任务、实验、版本事件、原始文件引用和近解保存在本机 SQLite 台账及按 SHA-256 命名的 objects。当前主机默认路径为 `/home/mengxiang/StdGen/research_data`，由 Git common dir 的父目录推导。链接工作树和主工作树共享数据，独立 clone 需显式指定同一个绝对路径 `T7GEN_RESEARCH_HOME`。不能让两台机器在无可靠文件锁的网络盘并发写 SQLite。不同版本的源码仍从各自工作树读取。

数据目录已被 Git 忽略，含工艺与网表实物，不要上传。Git 拉取只会取得文档、工具、种子任务与固定索引。新目录首次打开只装载种子任务，不包含历史运行，命令会提示缺库。应从最近备份恢复或指向原库，**不得将新目录当作最新交接状态**。备份见[V15 交接](handoffs/2026-12-13-v15.md)、[全网协同交接](handoffs/2026-12-13-coopt.md)、[回放交接](handoffs/2026-12-13-replay.md)和[首次迁移](handoffs/2026-12-13.md)。Python 3.10+，历史实物导入另需项目现有的 klayout.db 和 networkx。只读查询与台账测试不依赖生成器。

## 旧提交号查询

2026-12-16 重写了 Git 历史，移除了 `archive/` 和 `reconstruction/results/`。旧交接、原始补丁和实验台账保留采集时的提交号。用[提交映射表](catalog/git-commit-map.tsv)查找对应源码。下面的命令接受唯一的旧提交号前缀，若找不到或不唯一就停止。

```bash
old=ce8d7a0
rev=$(awk -v old="$old" 'NR>1 && index($1,old)==1 {id=$2; n++} END {if(n!=1) exit 1; print id}' docs/research/catalog/git-commit-map.tsv) &&
git show --no-patch --oneline "$rev"
```

`history` 行对应分支或标签可达的提交。`reflog` 行仅在原主机操作记录中可达，常规克隆不携带这条记录。清理前的 `d7af2c0` 对应 `5bb8f1d`，R10 的 `ce8d7a0` 对应 `309ade7`，也可用原标签 `milestone/h240-r10-20261215`。

只换算 Git 提交号。运行 ID、实验指纹、二进制及输入文件的 SHA-256 保持原值。重验快照按[工作文件恢复步骤](#恢复压缩的工作文件)取回原程序和输入。旧报告中的 `git show bd78146:archive/…` 等命令仅适用于清理前的仓库副本。可用 `python3 -B tools/research/memory.py show Q26-git-filter-1216 --history` 查询本机回滚备份及核验记录。

## 查询与核验

以下命令在项目根目录执行。用 `--help` 查看参数。ID 以前缀 R 表示研究任务、H- 表示历史实验族，run- 表示一次导入记录。新增的 ID 可自动生成。每份记录的 `files` 是本地归档的绝对路径，文件名包含完整哈希，日志统一为 gzip。

```bash
mem() { python3 -B tools/research/memory.py "$@"; }
mem status
mem pending
mem show R01 --history
mem search 双
mem search partition
mem best --devices 192 --cap 2 --cdl 948de507 --across-rows
mem best --cap 2 --isolated-fill
mem best --artifacts --devices 192 --strict
mem best --cell TF_COMPRESSOR --cap 2
mem best --binary 8a772c4c --cap 2
mem runs --source coopt/move/ --limit 5
mem near --devices 192 --cpp 18 --missing 4
mem show run-e12eeb36c437e21c0c37c68c
mem evidence H-lastnet/GEMINI_TASK.txt
mem audit --baseline
```

`runs` 与 `best` 输出 TSV，`--source` 按路径片段过滤，`--cdl` 与 `--binary` 按摘要前缀过滤。best 默认只含运行正常且 GDS/LEF 检查通过者，包含历史原型，按原 CDL 字节哈希、层上限和行数分组。用 `--all` 取所有合格候选，`--across-rows` 取消行数分组，`--strict` 另要求零浮空，`--artifacts` 只看无生成状态的独立复核实物。`compare LEFT RIGHT` 比较同 CDL、同层上限、同类的两份入围图。算法归因仍需同预算配对。详见[评价](knowledge/evaluation.md)。

从 49dc1db5 起，历史结果建议同时查看 `best --cap 2 --isolated-fill`。该选项用 KLayout 在归档 GDS 的切后 PO 上重查 FILL3 整块 OD 与已接触 PO 的重叠，先排除风险再选最佳。命令不修改旧记录。详细口径与本轮备份见[跨带交接](handoffs/2026-12-13-frontier.md)。

near 默认列前 20 条，missing 为最多缺网数。只从有 printed_cpp 的 native-layout 及同 trial 的 route-result、feedback-route、deep-route 取任务数为正、部分连通时缺网最少的一行。同一 trial 可能后来成功。反馈可能移动布局，宽度是父候选日志值。这里是历史试布线索，**不能据此还原坐标、宣称最终失败或计算成功率**。用 show 找 log，再用 gzip -cd 和行号回看。多线程日志交错，必须按同一 trial 关联，禁止用最近的上一条布局行代替。没有日志的实物不会冒充近解。

## 恢复压缩的工作文件

2026-12-16 起，部分已结束实验的工作目录用 `native.log.gz`、`cci.log.gz` 和 `snapshots/records.zip` 链接到本机归档对象。归档对象只读使用。不要对链接执行原地写入。已有 `show`、`best`、`near` 和台账备份命令保持原用法。重新导入优先读原日志，缺少原日志时会读相应的 gzip 文件。

运行要求普通文件的历史脚本、枚举 `snapshots/*.json` 或设置 `T7GEN_RECHECK` 之前，先恢复相应运行。下例在项目根目录执行。命令输出恢复路径，校验压缩对象与解压文件的 SHA-256，已存在且内容相同的文件会复用，内容冲突时停止。压缩对象继续保留。

```bash
python3 -B tools/research/memory.py restore run-55ca1ba3b50908d76cfad936
```

也可传入本机台账 `work/` 下的原始文件路径或子目录路径，按需还原单个文件或该目录中的归档文件。目录较大时先检查磁盘余量。直接读日志可用 `gzip -cd native.log.gz`。旧工具扫描整批文件之前应先按批次目录恢复，避免只读到保留的少数未压缩样本。

独立备份使用 `python3 -B tools/research/memory.py --home /绝对路径/备份 restore 运行ID`，输出位于备份的 `work/`。有快照包的运行还可恢复包内留存的配置、原 CDL、状态以及存在的接口和映射文件。仅有日志压缩记录的运行只恢复日志。其余输入和生成器按原实验的 `show` 和 `evidence` 记录取得，回放仍要求对应版本。备份覆盖台账对象和索引，工作目录里其他未入库的文件需另行保管。

[压缩范围、验证和备份](handoffs/2026-12-16-compression.md) · [快照重验](SNAPSHOT.md)

## 每轮工作协议

本机实验在当前源码重新配置的构建目录执行 `cmake --install <build> --prefix <实验前缀>`，默认共享 Z3。复制已有实验树时保留符号链接，例如 `cp -a` 或 `shutil.copytree(src, dst, symlinks=True)`。复制后检查相对链接是否仍有效，必要时从当前构建目录重装 Solver 组件。不要直接沿用历史构建目录的旧安装规则。复现时同时核对原程序 SHA-256 和实际加载的 Z3 版本。[交付和系统库选择](../../README.md#z3-共享与交付)

先核对当前授权、源码差量、机器上真实进程和资源占用。每个 Agent 使用不同的对话 ID 加角色后缀。下面的占位符仅示范，不直接运行。修改时填 show 返回的实际 rev，不能猜测版本。

```bash
mem task --id TASK_ID --owner THREAD_AGENT --title '课题' --note '假设、范围、完成判据'
mem update TASK_ID --owner THREAD_AGENT --rev 1 --state running --scope src/placement --note '基线、控制变量及输出目录'
mem experiment --plan /absolute/path/to/plan.json --id EXP_ID --task TASK_ID --owner THREAD_AGENT --title '对照名称' --note '基线、输入哈希、预算、种子、验证方法'
mem attach EXP_ID before.patch /absolute/path/to/diff
mem update EXP_ID --owner THREAD_AGENT --rev 1 --state running --scope experiments/EXP_ID --note '主机、PID、启动时间、线程、路径、状态检查命令'
mem import EXP_ID /absolute/path/to/finished-batch --workers 4
mem update EXP_ID --owner THREAD_AGENT --rev 2 --state promising --note '结论、反例、失败归因、重启条件' --evidence 'run-ID 或报告'
mem update TASK_ID --owner THREAD_AGENT --rev 2 --state paused --note '已完成步骤、未决依赖和交接入口'
```

- 新实验的 plan.json 用 JSON 对象保存 binary、cdl、config 的完整 SHA-256（多项按固定顺序列出），budget 秒数、seeds 种子数组、environment 线程与开关映射。补充必要的对照、规则与协议字段，排除时间、路径和负责人。规范化键顺序后按全对象 SHA-256 原子查重。不同 ID 的同计划会被拒绝。明确复测时先结束旧计划，在新登记中给 `--repeat-of 旧ID` 并在 note 中说明理由。字段不同、数组顺序不同和旧档无计划的情况要人工用 runs、search 核对。无 plan 的登记只适用于迁移等无法还原计划的情形。
- 先登记再启动。state 是人工登记，工具不启动、监控或终止进程。running 必须有 owner 与 scope，可以多次给 scope。使用统一相对路径或资源名，父子路径对不同负责人互斥。工作树隔离的研究要登记各自目录和共享资源。任务和实验结束、暂停或阻塞后释放占用。旧版号写入、重复 ID、跨负责人覆盖 running 都会报错。SQLite 事务保证领取原子性，不锁实际源码。遇到冲突先重读，不能用换 ID 的方式绕过。
- 正常交接由原负责人记下状态并 paused。失联时协调人要先核实进程身份与启动时间，留存接管说明，以原登记身份及当前版本解除占用，再用新身份接手。owner 属于协作约定，没有认证功能。不要凭 PID 独自决定进程已死亡。
- 任务状态 planned、running、paused、blocked、done、cancelled。实验状态 planned、running、promising、inconclusive、blocked、validated、integrated、rejected、superseded。done、validated、integrated、rejected 必须提交证据引用。每次 update 均保留完整历史。多个代理可独立追加记录，共享 Markdown 和索引仅由汇总人维护。
- 导入结束的目录需有 status.json（整数 rc、exit_code 或 exit）、config.json（para.NUM_ROWS、max_metal_layer，默认 M2）、cell.cdl。建议保留退出前 run.json、二进制摘要、环境、预算和耗时。支持 gds/ 或本层单一 .gds2 或 .gds，lef/generated-macro.lef、本层 generated-macro.lef 或 GDS 同名 .lef，日志 native.log 或 run.log。只读取本地可信任务目录，不执行来源脚本。CDL、配置有声明摘要时必须匹配。目录树中每个 status.json 是一个包。按实验、来源和内容幂等，路径或内容改变会保留新记录。中断后重跑即可补齐。缺 LEF、退出码非零、回读异常均不入围，单次回读设 30 秒保护。无状态的平铺实物用 `mem artifact EXP_ID DIR --rows 8 --cap 2`，要求 cell.cdl、唯一 .gds2 和 generated-macro.lef。
- 历史整批复导仅在独立空目录执行 `T7GEN_RESEARCH_HOME=/absolute/new python3 -B tools/research/migrate.py /absolute/archive`，输入是 HISTORY 所列初始归档树，保留原相对标识。仅重建可导入包与独立实物，不能恢复任务历史和额外附件。首选完整备份。
- 更新最佳图时，先用 `mem best --cap 2` 写入临时 TSV 并复核变动，再由汇总人替换 catalog/best-m2.tsv，保留上次索引。退出口径、层限制或打分改变时要重验历史文件。新结论必须同时更新 STATE 和知识、决策或待办，不得只存在聊天中。

## 审计和恢复

`mem audit` 校验 SQLite 结构、事件版本、运行及近解校验值、附件和实物哈希。日常用 `mem audit --baseline` 同时核对 2026-12-13 初始任务、migration.ids 中全部运行及 sources.tsv 的键和摘要，防止整条删除漏报。固定清单只读，后续新增不改这两份迁移清单。它不等于重新回读、工艺验收或检查原目录是否仍可用。只读实物从归档获取。通过下列方式备份到新的受控位置和验证副本。

```bash
mem backup /absolute/new-backup
python3 -B tools/research/memory.py --home /absolute/new-backup audit --baseline
python3 -B -m unittest discover -s tests/research -v
```

备份先复制数据库一致性快照，再复制只增对象并审计。恢复应复制到新目录后核对，切换 T7GEN_RESEARCH_HOME，确认所有代理使用同一位置。禁止覆盖运行中的台账。临时目录、原始聊天和单一工作树均不能代替备份。

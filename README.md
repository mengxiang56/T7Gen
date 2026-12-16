# T7Gen

T7Gen 是 **TSMC 7nm（H240/P57、两鳍 SVT）** 专用的标准单元与融合大单元版图生成器，面向 MAC 阵列等高频算术和时序融合块，从晶体管网表（CDL）通用生成 GDSII/LEF，并提供全库邻居物理验收（**T7DRC**）。历史工艺的生成与回归通路已从活跃工程中移除。

- 架构、模块边界与算法扩展点见 [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)
- 192、384、768 管融合单元的原库面积和比较方法见[同源网表与融合粒度](docs/research/knowledge/evaluation.md#同源网表与融合粒度)
- 正式全库邻居验收（T7DRC）见 [docs/T7DRC.md](docs/T7DRC.md)
- 工程协作与方向红线见 [AGENTS.md](AGENTS.md)
- 当前研发基线、实物索引和跨会话恢复见 [研发状态](docs/research/STATE.md) 与 [台账手册](docs/research/README.md)
- 早期交接和部分实验资料保留在本机 `archive/`。查询历史源码时，先按[旧提交号查询方法](docs/research/README.md#旧提交号查询)换算版本。

---

## 快速构建与安装

主程序和 CMake 目标均为 `T7Gen`，新脚本统一使用 `T7GEN_*`。原库批测入口为 `python3 -B tools/foundry_row_suite.py --t7gen ./bin/T7Gen`。旧命令和快照的用法见[更名与兼容说明](docs/research/DECISIONS.md#2026-12-16--t7gen-与-t7drc)。

环境要求包括 Linux x86-64、CMake ≥ 3.16、支持 C++17 的 GCC（含 PBDS `libstdc++`）、OpenSSL Crypto 开发包（用于候选 SHA-256）及 Z3 开发头文件（仓库本地 `libs/libz3.so.4.13` 默认自动接入）。

[研究用候选快照与重验](docs/research/SNAPSHOT.md) 默认关闭。使用安装版可执行 `python3 -B tests/unit/h240_snapshot.py` 核验往返与拒绝条件。

```bash
# 1. Release 零警告编译（含全部 5 个 H240 C++ 单元测试目标）
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_FLAGS=-Werror
cmake --build build --parallel 4 --target T7Gen \
  gate-coloring-check h240-metal-access-check h240-native-tracks-check \
  h240-block-contacts-check h240-placement-check

# 2. 安装到仓库根 bin/（同步 T7Gen 与 h240_lef；Z3 使用相对软链）
cmake --install build --prefix .
```

### Z3 共享与交付

使用项目提供的 Z3 时，在仓库根安装保留相对链接。安装到实验目录会链接到本机已有的 Z3 实体文件，移动实验目录后仍可在同机使用。重复安装遇到旧版普通文件时，仅在 SHA-256 一致时将其换成链接。已有构建目录需要先运行上面的 CMake 配置步骤以更新安装规则。

|用途|安装方式|
|---|---|
|本机实验|执行 `cmake --install build --prefix "$experiment_dir"`，直接共享项目库。|
|目标机器已有兼容库|在全新目录执行 `cmake --install build --prefix "$package_dir" --component Runtime`。交付目录只含程序、别名与 Python 运行时。|
|目标机器需要随包提供 Z3|先执行上面的 Runtime 安装，再执行 `cmake --install build --prefix "$package_dir" --component BundledSolver`。只有这一步复制项目库。|

Linux 动态加载器会查找二进制记录的库名。用 `ldd "$package_dir/bin/T7Gen"` 在目标机检查实际解析路径。默认项目版本需要 `libz3.so.4.13`。若目标库位于非系统目录，可在目标机的 `lib/t7gen/` 下为它建链接，或者仅为本次运行设置 `LD_LIBRARY_PATH`。不要把整个仓库的 `libs/` 加入搜索路径，其中还有旧版 C++ 运行库。

如果目标环境提供另一套 Z3 开发库，可在匹配的构建环境中显式指定头文件与动态库，使用独立构建目录。例如下列命令适用于本机的 Debian 系列 x86-64 系统库路径。

```bash
cmake -S . -B build/system-z3 -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_FLAGS=-Werror \
  -DZ3_INCLUDE_DIR=/usr/include -DZ3_LIBRARY=/usr/lib/x86_64-linux-gnu/libz3.so
cmake --build build/system-z3 --parallel 4 --target T7Gen
cmake --install build/system-z3 --prefix "$package_dir" --component Runtime
```

切换库版本要重新验证。不要给不同 ABI 的库强行改名。使用项目库的安装回归可运行 `python3 -B tests/unit/h240_z3_install.py build`，测试会在临时目录验证共享、无库部署、显式复制和旧副本迁移。

---

## 运行回归与验证

回归门禁要求 Release 模式在 `-Wall -Wextra -Wpedantic` 下零警告、全部 H240 C++ 单元测试通过，并使用安装后的 `./bin/T7Gen` 完成 H240 冒烟验证。配置省略 `technology` 时默认使用唯一工艺 `tsmc7-h240-p57-svt`。默认主搜索预算为 3,600 秒（1 小时）。

```bash
# 运行全部 5 个 H240 C++ 单元测试
for t in gate-coloring-check h240-metal-access-check h240-native-tracks-check \
         h240-block-contacts-check h240-placement-check; do
  ./build/$t || exit
done

# H240 单颗试跑示例（输出至临时目录）
generator="$PWD/bin/T7Gen"
work=$(mktemp -d)
cp tests/fixtures/h240_nand2/{nand2.json,nand2.cdl} "$work/"
(cd "$work" && T7GEN_SEED=1 "$generator" nand2.json 0 > run.log && test -s T7GEN_NAND2.gds2)

# H240 批量多行扫描与 LVS 评估（默认主搜索 3600 秒，多行可设 --seconds 0）
python3 tools/row_sweep.py <config.json> 0 <out_dir>
python3 tools/evaluate_rows.py <out_dir> --pdk /home/mengxiang/7nm

# H240 正式全库 1,122 邻居验收（T7DRC）
bash qualification/h240/run_h240_fixture.sh --full-library "$N7_ROOT" "$GDS" "$LEF" "$OUT"
```

### 连续栅极多点接入

可在 JSON 的 `para` 中设置整数 `H240_GATE_TAP_ROWS`，取值为 0 至 `NUM_ROWS`。默认 0 保持原有的整段共用接入。设成 2 时，一根横跨四个有效器件行的信号栅保持连续，布线器分别在下两行和上两行各选至少一个接点。设成 1 时要求每个有效行都有接入。配置控制分组，不指定实际接点数或位置。单行单元不受影响。

这是可选的布线约束。建议用同一批种子分别生成默认和多点版，核验 GDS、LEF、上层线长和寄生延迟。要求更多接点可能增加面积或导致布线失败，生成器不会自动降低本次要求。详见[验证记录](docs/research/handoffs/2026-12-13-mtap.md)。

### 多行布线配置

多行默认使用 `population`，也可设置 `para.H240_ROUTER="pathfinder"`。局部布局、接点检查、单行通道布线及引脚接入仍会使用 Z3。

### 尝试较大的多行组合单元

使用自动宽度、`H240_GLOBAL_PLACER=sa`。在 2、4、6、8 行的合适网表上，生成器同时尝试按扩散连通关系分组、双行预布线、整图拼接和重布。密集的两行和四行网表还可以在同一双行带中横向拼接两个子块。行数由 `NUM_ROWS` 给定。同样的网表可能在两行超时、四行或六行出图。比较面积时要把实印 CPP 乘以行数。

以下是复测大单元时用过的一组可选参数。布局并行度和每个布局的路由线程数分别为 8 和 3，子块求解也会使用线程。源漏分配、联动修复和首解后压紧由生成器自动调度。默认主搜索预算仍为 3,600 秒。

```bash
T7GEN_SEED=1 T7GEN_LAYOUT_WORKERS=8 T7GEN_ROUTE_THREADS=3 \
./bin/T7Gen config.json 0
```

`partition-pair` 是子块成绩，`tile-reuse` 显示整图实际复用的线数。整图缺网清零后还要过几何和引脚检查，核对实际生成的 GDS、LEF 和独立回读。详见[架构说明](docs/ARCHITECTURE.md)。

多行 SA 自动宽度模式在整图通过后保留首解，用原预算的剩余时间再试缩宽。日志 `layout-best` 表示实际发布，`refine` 只表示已筛选的候选。固定宽度、固定器件、Pathfinder 和多候选导出不执行该压紧操作。无需配置面积或行均衡开关。搜索会等待仍在生成的候选，可能用满主预算。

跨种子比较时固定网表、工艺、线程和合计搜索预算，各次运行使用独立输出目录。用同一 CDL 重新回读，保留最优实印面积和布线取舍。

```bash
python3 tools/h240_readback.py run1/cell.gds2 cell.cdl --compare run2/cell.gds2 run3/cell.gds2 --out comparison.json
```

`best` 是通过回读的首选 GDS 路径，`geometry_frontier` 是面积、M1 和上层金属的非支配候选。另行核对 LEF 和 T7DRC。

### 复测和回读

`tools/row_sweep.py` 默认保留配置指定的候选和精修方式。需要枚举备选与宽度中间结果时加 `--mode enumerate`。多行固定宽度实验在配置中设置 `para.H240_FIXED_WIDTH_NM`，取不小于 114 的 57 nm 整数倍。比较多个固定宽度时，每个宽度分别运行并使用独立输出目录。

每次运行先写 `run.json`，结束后核对 `generation.json`、实印宽度和产物。初筛、反馈和 Deep 的最佳记录分别列出，空任务不计。布局变化可能改变任务分母。

安装 Python 的 `klayout` 和 `networkx` 后可独立复查平铺 GDS 和原 CDL。按实际配置填写金属上限，支持 2、3、4。可用原库 GDS 对浮空位置逐点归因，保留未豁免的严格计数。

```bash
python3 tools/h240_readback.py "$GDS" "$CDL" --rows 4 --max-metal-layer 2 \
  --fill-library "$H240_BASE_GDS" --out readback.json
python3 -B tests/unit/h240_sweeps.py
python3 -B tests/unit/h240_readback_check.py
T7GEN_TEST_H240_KIT="$N7_ROOT" python3 -B tests/unit/h240_lef_interface.py
```

默认退出码反映电气回读，`--require-strict` 还要求零浮空。工具合并同名电源并核对体端标记，未提取完整衬底。正式 T7DRC 使用待测单元自己的 GDS 和 LEF，按 [T7DRC 手册](docs/T7DRC.md) 独立验收。

### 让分区使用融合前的实例关系

可选配置 `paths.h240FusionMap` 指向一个 JSON 文件，路径相对于启动目录。下例说明一个四管网表如何标记两个原实例。

```json
{"cell":"TOP","instances":[{"devices":["MN0","MP0"]},{"devices":["MN1","MP1"]}]}
```

`cell` 须匹配所选子电路。每个有效器件名必须且只能出现一次，区分大小写。大于两鳍的管子按读取后的指名列全，例如四鳍 `MN0` 列为 `MN0` 和 `MN0_1`。空组、漏列、重复或未知名字会报错。连接、体端、栅极和信号端口均从 CDL 读取，无需原单元的 GDS、尺寸或引脚坐标。

此映射给多行自动宽度搜索提供分区起点。双行子块求解时，可将共享输入或存在驱动关系的不同实例片段拼成新的互补通路。压缩已通版图时，可同时打开两三行中的短区段，按目标宽度重新分配器件列。实例归属影响搜索顺序，整图仍按原 CDL 生成。省略映射时，分区和压缩仍可使用网表拓扑。

建议在 4、6、8 行、至少 64 管、SA、M2 的融合任务上比较有无映射的最佳结果。对同一网表、行数和预算使用相同的多组种子，比较实际导出的 GDS 和配套 LEF。

### 为自定义融合单元导出 LEF

同时生成 GDS 与 LEF 时，在配置的 `paths` 里设置 `h240LefKit` 指向含有 `standard_cells` 的目录。融合单元还可用 `h240PoweredVerilog` 指定带电源和体端的接口文件。路径相对于启动目录。导出器按选中的 CDL 子电路核对模块名、端口集合和实印几何，使用接口里的端口方向。使用普通标量端口列表，在模块体内分别声明 `input`、`output` 和 `inout`。未提供接口文件时从原库读取方向。

已有 GDS 时，也可以单独导出 LEF。

```bash
python3 bin/h240_lef/prepare_routed_fixture.py "$N7_ROOT" "$GDS" "$OUT" \
  --cdl cell.cdl --powered-verilog interface_pwr.v
test -s "$OUT/generated-macro.lef"
```

GDS 写出、晶体管网表回读、LEF 导出和 T7DRC 各自有独立的通过条件，详见[架构说明](docs/ARCHITECTURE.md)和[验收说明](docs/T7DRC.md)。

---

## 仓库目录速览

| 目录 | 职责 |
|---|---|
| `src/` | C++17 生成器核心源码（`io/`、`placement/`、`routing/`、`tech/tsmc7/`） |
| `runtime/` | 运行时随二进制部署的 `h240_lef/` Python 模块 |
| `qualification/h240/` | 正式 T7DRC 全库邻居验收，统一由 [run_h240_fixture.sh](qualification/h240/run_h240_fixture.sh) 启动 |
| `tools/` | 行数扫描、原库对照、LVS 评估、电气回读与研发记忆管理 |
| `tests/` | 5 个 H240 C++ 单元测试及 [H240 NAND2 冒烟夹具](tests/fixtures/h240_nand2/) |
| `docs/` | 当前有效的架构说明与 T7DRC 手册 |
| `archive/` | 本机可选的历史资料，Git 忽略。部分重复实物使用硬链接，修改前先复制到独立目录 |

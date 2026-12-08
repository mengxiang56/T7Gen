# MGen（StdGen 重构演进版）

MGen 是 **TSMC 7nm（H240/P57、两鳍 SVT）** 专用的标准单元与融合大单元版图生成器，面向 MAC 阵列等高频算术和时序融合块，从晶体管网表（CDL）通用生成 GDSII/LEF，并提供全库邻居物理验收（**MDRC**）。历史工艺的生成与回归通路已从活跃工程中移除。

- 架构、模块边界与算法扩展点见 [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)
- 正式全库邻居验收（MDRC）见 [docs/MDRC.md](docs/MDRC.md)
- 工程协作与方向红线见 [AGENTS.md](AGENTS.md)
- 历史交接文档与实验产物归档于 [archive/](archive)（仅作追溯）

---

## 快速构建与安装

环境要求：Linux x86-64、CMake ≥ 3.16、支持 C++17 的 GCC（含 PBDS `libstdc++`）及 Z3 开发头文件（仓库本地 `libs/libz3.so.4.13` 默认自动接入）。

```bash
# 1. Release 零警告编译（含全部 5 个 H240 C++ 单元测试目标）
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_FLAGS=-Werror
cmake --build build --parallel 4 --target stdgen-rebuilt \
  gate-coloring-check h240-metal-access-check h240-native-tracks-check \
  h240-block-contacts-check h240-placement-check

# 2. 安装到仓库根 bin/（同步 MGen / StdGen、h240_sat 与 h240_lef；Z3 使用相对软链）
cmake --install build --prefix .
```

---

## 运行回归与验证

回归门禁要求 Release 模式在 `-Wall -Wextra -Wpedantic` 下零警告、全部 H240 C++ 单元测试通过，并使用安装后的 `./bin/MGen` 完成 H240 冒烟验证。配置省略 `technology` 时默认使用唯一工艺 `tsmc7-h240-p57-svt`。默认主搜索预算为 3,600 秒（1 小时）。

```bash
# 运行全部 5 个 H240 C++ 单元测试
for t in gate-coloring-check h240-metal-access-check h240-native-tracks-check \
         h240-block-contacts-check h240-placement-check; do
  ./build/$t || exit
done

# H240 单颗试跑示例（输出至临时目录）
generator="$PWD/bin/MGen"
work=$(mktemp -d)
cp tests/fixtures/h240_nand2/{nand2.json,nand2.cdl} "$work/"
(cd "$work" && STDGEN_SEED=1 "$generator" nand2.json 0 > run.log && test -s MGEN_NAND2.gds2)

# H240 批量多行扫描与 LVS 评估（默认主搜索 3600 秒，多行可设 --seconds 0）
python3 tools/row_sweep.py <config.json> 0 <out_dir>
python3 tools/evaluate_rows.py <out_dir> --pdk /home/mengxiang/7nm

# H240 正式全库 1,122 邻居验收（MDRC）
bash qualification/h240/run_h240_fixture.sh --full-library "$N7_ROOT" "$GDS" "$LEF" "$OUT"
```

---

## 仓库目录速览

| 目录 | 职责 |
|---|---|
| `src/` | C++17 生成器核心源码（`io/`、`placement/`、`routing/`、`tech/tsmc7/`） |
| `runtime/` | 运行时随二进制部署的 `h240_sat/` 与 `h240_lef/` Python 模块 |
| `qualification/h240/` | 正式 MDRC 全库邻居验收流水线（`reconstruction/tsmc7/run_h240_fixture.sh` 保留为兼容转发入口） |
| `tools/` | `row_sweep.py`、`evaluate_rows.py` 与受控库打包工具 |
| `tests/` | 5 个 H240 C++ 单元测试及 H240 NAND2 冒烟夹具 |
| `docs/` | 当前有效的架构说明与 MDRC 手册 |
| `archive/` | 历史交接日志、退役旧脚本及历史实验产物（非当前开发真源） |

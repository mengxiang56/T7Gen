# StdGen / MGen

MGen 根据晶体管网表生成标准单元版图。生成器的 C++ 源码、构建配置和验证工具位于 [reconstruction](reconstruction/README.md)。历次实验的结论见 [MGen 交接记录](MGen-HANDOFF.md)。

**MDRC** 是本项目的 H240 全库邻居验收流程。它以一颗待测单元的 GDS 和 LEF 为输入，与原库 1,122 个型号做邻接测试，统一从 `run_h240_fixture.sh --full-library` 启动。[运行说明](reconstruction/README.md#h240-正式全库邻居验收) · [运行配置](reconstruction/tsmc7/catalog_config.json)

## 构建与试跑

在 Linux 上准备 CMake 3.16 或以上版本、支持 C++17 的 GCC、含 PBDS 的 libstdc++ 和 Z3 开发包。历史基线使用 Z3 4.13.1，其他版本可能得到不同布局。在仓库根目录执行以下命令，输出保存在新建的临时目录中。

```bash
work=$(mktemp -d)
cmake -S reconstruction -B "$work/build" -DCMAKE_BUILD_TYPE=Release
cmake --build "$work/build" --parallel 4
cp reverse/examples/nand2/{cfg.json,nand.cdl} "$work/"
(cd "$work" && STDGEN_SEED=1 ./build/MGen cfg.json 0 debug > run.log)
ls "$work"/*.gds2
```

## 版本与本地资料

Git 保存生成器、验证脚本、实验报告以及 NAND2 和三行布局的小型回归夹具。报告中引用的大型版图、签核输出和原始逆向资料保存在原工作目录。复现原版对照需要另备原始 StdGen 和配套运行库，完整工艺验证还需要相应 PDK、原库及 EDA 工具。

可用 `git log --oneline` 查找版本。要在独立目录查看和运行旧版，同时保留当前工作目录，执行 `git worktree add --detach ../StdGen-restore <提交号>`。

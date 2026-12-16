# 2026-12-16 · 历史实验压缩与回放

Q26-pack-1216，E26-pack-replay。基线 `ce8d7a0`，安装版 `ce5e6f51`。生成器、评分、实物和历史运行记录保持原样。

## 如何接手

先查 `memory.py show 运行ID`。历史运行目录含 `snapshots/records.zip` 时，直接扫描 JSON 只能看到未压缩或已还原的部分。旧程序读取普通文件，先按运行恢复，也可只恢复某一份日志、快照或一个目录。下面使用 R10 的真实样本，在仓库根执行。脚本打印恢复路径，保留已有同内容文件，遇内容冲突即停止。

```bash
run_dir=$(python3 -B tools/research/memory.py restore run-55ca1ba3b50908d76cfad936) || exit 1
generator=$(mktemp -d)/T7Gen
install -m 755 "$(python3 -B tools/research/memory.py evidence E26-Jgate/MGen)" "$generator" || exit 1
echo "ce5e6f513a631726fa4c2a4da380cdbd80e8523ada636bb4ec8d17b43fda5bdf  $generator" | sha256sum -c - || exit 1
solver="$PWD/lib/t7gen"
record=01d90cd0a743695dd41accd30fb24031fa0125d287751f022ac6c366c4c323c0.json
(cd "$run_dir" && STDGEN_SEED=4 STDGEN_LAYOUT_WORKERS=1 STDGEN_ROUTE_THREADS=1 \
  LD_LIBRARY_PATH="$solver" MGEN_RECHECK="snapshots/$record" "$generator" config.json 0)
```

上例要求生成器仍为 `ce5e6f51`，原程序可查 `E26-Jgate/MGen`。其他版本应按各自归档二进制和输入恢复。复用旧批次目录前先恢复该批次，新运行使用独立目录。[操作手册](../README.md#恢复压缩的工作文件)

独立备份在 `/home/mengxiang/.codex/visualizations/2026/12/15/01a279ba-d867-7db1-96a3-900f461c64e9/mgen-pack-1216-backup`。备份保留压缩索引、归档对象、对应台账快照及单独的 `recovery/` 工具。可在备份目录执行 `python3 -B recovery/tools/research/memory.py --home "$PWD" restore run-55ca1ba3b50908d76cfad936`。只恢复本次归档范围。运行输入取自压缩时实际存在的文件，其他材料按原交接记录取得。不要对归档链接原地写入。

## 范围与复核

- 已登记结束、状态文件与台账一致的运行中，9,857 份 native.log 复用逐字节核实的台账 gzip 对象。另压缩 323 份有完成标记的 CCI 日志。小于 8 KiB、未核实的日志保留原样。
- 460 个 ZIP 包保存 82,606 份至少 64 KiB 的候选快照，原文件名与内容 SHA-256 一致。保留小快照、已识别的显式引用样例、单独的回放输入和未确认的文件。ZIP 同时保留配置、原 CDL 及存在的接口、归属、运行和退出记录。
- 移除明文前逐文件比对解压字节、原件和摘要，并核对独立备份中的压缩对象。10,640 个链接均已核实。路径和元数据清单见 `memory.py evidence Q26-pack-1216/work-index-v1.json.gz`。工作目录从 37.23 降至 7.28 GiB，计入新增归档对象后减少约 26.09 GiB。独立备份另占约 7.76 GiB。
- 三份历史未闭合候选分别在压缩前、独立备份恢复后和主台账单文件恢复后通过原程序核验。下表的缺网数是历史候选本身的状态。三份记录从压缩日志重新读取后运行 ID 保持一致。全量 M2 最佳表和前 100 条近解查询与压缩前逐字节相同。

|版本|运行 ID|阶段|CPP|继承 / 总任务|缺网|
|---|---|---|---:|---:|---:|
|R10|`run-55ca1ba3b50908d76cfad936`|screen|76|77 / 194|117|
|R09|`run-ee044db6a6207618bb058243`|feedback|48|71 / 72|1|
|V15|`run-c1394e6dfb970cb1032eb76a`|screen|76|74 / 193|119|

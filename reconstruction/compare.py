"""Compare the two NAND2 runs using the GDS on disk (KLayout Python API)."""
import argparse
from collections import Counter, defaultdict
from dataclasses import dataclass
from pathlib import Path
import re

import klayout.db as kdb


@dataclass
class View:
    shapes: dict
    texts: dict
    unit_nm: float


def load(path, net_ids=None):
    layout = kdb.Layout()
    layout.read(str(path))
    top = layout.top_cell()
    if top is None or top.name != "NAND2" or any(top.each_inst()):
        raise ValueError(f"expected a flat NAND2 GDS in {path}")
    shapes, texts = defaultdict(list), defaultdict(list)
    for index in layout.layer_indices():
        info = layout.get_info(index)
        key = (info.layer, info.datatype)
        # Debug GDS assigns net IDs in routing order; those IDs can change across runs.
        if net_ids is not None and info.layer in range(6) and info.datatype != 251:
            key = (info.layer, net_ids[info.datatype])
        for shape in top.shapes(index).each():
            if shape.is_text():
                t = shape.text
                texts[key].append((t.string, t.x, t.y, str(t.trans), t.halign, t.valign))
            elif shape.is_box():
                shapes[key].append(shape.box)
            else:
                raise ValueError(f"unexpected non-rectangle in {path}: {shape}")
    return View(shapes, texts, layout.dbu * 1000)


@dataclass
class Run:
    width: int
    rows: list
    devices: dict
    main: View
    debug: View


def run(folder):
    log = (folder / "run.log").read_text()
    ids = {int(i): net for i, net in re.findall(r"^(\d+) : (\S+) - 1\s*$", log, re.M)}
    fets = {name: (int(x), flip) for name, x, flip in
            re.findall(r"^(\S+) : (\d+) - (true|false)\b", log, re.M)}
    rows = log.split("---SdcPlacement::printResult() : NAND2\n")[1].splitlines()[:2]
    return Run(int(re.search(r"Cell width: (\d+)", log)[1]), [r.split() for r in rows], fets,
               load(folder / "NAND2.gds2"), load(folder / "NAND2_routing.gds2", ids))


def region(boxes):
    result = kdb.Region()
    for box in boxes:
        result.insert(box)
    return result


def counts(view):
    return sum(map(len, view.shapes.values())) + sum(map(len, view.texts.values()))


def differences(a, b):
    if a.unit_nm != b.unit_nm:
        raise ValueError("GDS coordinate units differ")
    element_diff = unchanged = 0
    areas = {}
    for key in a.shapes.keys() | b.shapes.keys():
        lhs, rhs = a.shapes.get(key, []), b.shapes.get(key, [])
        lc, rc = Counter(map(str, lhs)), Counter(map(str, rhs))
        unchanged += sum((lc & rc).values())
        element_diff += sum((lc - rc).values()) + sum((rc - lc).values())
        xor = (region(lhs) ^ region(rhs)).area()
        if xor:
            areas[key] = xor * a.unit_nm**2
    text_diff = 0
    for key in a.texts.keys() | b.texts.keys():
        lc, rc = Counter(a.texts.get(key, [])), Counter(b.texts.get(key, []))
        unchanged += sum((lc & rc).values())
        text_diff += sum((lc - rc).values()) + sum((rc - lc).values())
    return unchanged, element_diff, text_diff, areas


def inside(box, x, y):
    return box.left <= x <= box.right and box.bottom <= y <= box.top


def trace(report):
    """Connect individual shapes on the final metals and cuts, independent of net IDs."""
    main, debug = report.main, report.debug
    layer_order = [18, 19, 21, 20, 25, 30]
    pieces = [(stage, b) for stage, layer in enumerate(layer_order)
              for b in main.shapes[layer, 0]]
    groups = list(range(len(pieces)))

    def root(i):
        while groups[i] != i:
            groups[i] = groups[groups[i]]
            i = groups[i]
        return i

    def components(stage, x, y):
        return {root(i) for i, (s, b) in enumerate(pieces) if s == stage and inside(b, x, y)}

    for i, (sa, a) in enumerate(pieces):
        for j, (sb, b) in enumerate(pieces[:i]):
            if (sa == sb and a.touches(b)) or (abs(sa - sb) == 1 and a.overlaps(b)):
                groups[root(i)] = root(j)
    owners = defaultdict(set)
    port_positions = {}
    for layer, stage in [(30, 5), (19, 1)]:
        for net, x, y, *_ in main.texts[layer, 251]:
            roots = components(stage, x, y)
            if len(roots) != 1 or net in port_positions:
                raise ValueError(f"missing/ambiguous GDS port {net}")
            port_positions[net] = (x, y, roots.pop())
            owners[port_positions[net][2]].add(net)
    points = defaultdict(list)
    for net, x, y, *_ in debug.texts[0, 251]:
        points[net].append((x, y))
    stats = {}
    for net, terms in points.items():
        if net not in port_positions:
            raise ValueError(f"{net} has no labelled external pin in this NAND2")
        px, py, net_root = port_positions[net]
        reached = 0
        for x, y in terms:
            access = any(inside(b, x, y) for layer in (16, 17) for b in main.shapes[layer, 0])
            if access and components(0, x, y) == {net_root}:
                reached += 1
        if net_root in owners and owners[net_root] != {net}:
            reached = 0
        # On this debug grid the square pad width is 18 nm. A merged wire run
        # contributes its length along the preferred axis minus the two half-pads.
        length = 0
        for layer in (1, 3, 5):
            for polygon in region(debug.shapes[layer, net]).each_merged():
                box = polygon.bbox()
                if polygon.area() != box.area():
                    raise ValueError("non-rectangular merged debug route on unidirectional layer")
                extent = box.height() if layer == 3 else box.width()
                length += extent * debug.unit_nm - 18
        via_count = sum(len(debug.shapes[z, net]) for z in (2, 4))
        stats[net] = (sorted(terms), px, py, reached, length, via_count)
    return stats, [sorted(names) for names in owners.values() if len(names) > 1], set(port_positions)


def fmt_point(x, y, scale):
    return f"({x*scale:g}, {y*scale:g})"


def compare(original, rebuilt, dest, require_exact=False):
    for name in ("nand.cdl", "cfg.json"):
        if (original/name).read_bytes() != (rebuilt/name).read_bytes():
            raise ValueError(f"different input bytes: {name}")
    a, b = run(original), run(rebuilt)
    geom, debug = differences(a.main, b.main), differences(a.debug, b.debug)
    raw_debug = differences(load(original / "NAND2_routing.gds2"), load(rebuilt / "NAND2_routing.gds2"))
    stats_a, shorts_a, ports_a = trace(a)
    stats_b, shorts_b, ports_b = trace(b)
    unit = a.main.unit_nm
    lines = ["# NAND2 原版与 C++ 重构对比", "",
             "两次运行使用字节相同的 cfg.json 和 nand.cdl。器件位置取自各自运行日志，图形、引脚和连通关系由 KLayout 重新读取输出文件测得。", "",
             "| 布局 | 原版 | 重构 |", "| --- | --- | --- |",
             f"| 求解器宽度（半栅距列） | {a.width} | {b.width} |"]
    for label, ra, rb in zip(["NMOS 行", "PMOS 行"], a.rows, b.rows):
        lines.append(f"| {label} | {' · '.join(ra)} | {' · '.join(rb)} |")
    for d in sorted(set(a.devices) | set(b.devices)):
        def device(run):
            if d not in run.devices:
                return "缺失"
            x, flip = run.devices[d]
            return f"x={x}，" + ("翻转" if flip == "true" else "原向")
        lines.append(f"| {d} | {device(a)} | {device(b)} |")
    for r in [a, b]:
        if len(r.main.shapes[100, 0]) != 1:
            raise ValueError("expected one 100/0 boundary")
    def dimensions(r):
        box = r.main.shapes[100, 0][0]
        return f"{unit*box.width():g} × {unit*box.height():g} nm"
    lines.append(f"| 100/0 边界 | {dimensions(a)} | {dimensions(b)} |")
    lines += ["", "## 信号布线", "",
              "按调试图的端点文字定位器件接点，再从主 GDS 的 18/0 接点穿过 19、21、20、25、30 层追到同名端口，并检查端口之间有无短接。横纵线长从调试图合并后的金属中心线计算，过孔数统计金属层间的 2、4 级。表内各对数值依次为原版、重构。", "",
              "| 网络 | 已连接端点 / 端点总数 | 外部引脚中心 (nm) | 金属线长 (nm) | 过孔数 |",
              "| --- | --- | --- | --- | --- |"]
    for net in sorted(set(stats_a) | set(stats_b)):
        def cells(stats):
            if net not in stats:
                return ["缺失"] * 4
            terms, x, y, reached, length, vias = stats[net]
            return [f"{reached}/{len(terms)}", fmt_point(x, y, unit), f"{length:g}", str(vias)]
        pairs = [" → ".join(p) for p in zip(cells(stats_a), cells(stats_b))]
        lines.append("| " + " | ".join([net] + pairs) + " |")
    lines += ["", f"标注端口间的金属短接，原版 {len(shorts_a)} 组，重构 {len(shorts_b)} 组。端口包含电源轨 VDD、VSS。内部 N 通过 NMOS 共扩散连接。",
              "", "## GDS 几何", "",
              "| 视图 | 原版图元 | 重构图元 | 完全相同的图元 | 矩形差异¹ | 文字差异¹ | 逐层异或总面积 (nm²) |",
              "| --- | ---: | ---: | ---: | ---: | ---: | ---: |"]
    for title, av, bv, (match, rects, labels, area) in [
            ("完整版图", a.main, b.main, geom), ("分网调试图", a.debug, b.debug, debug)]:
        lines.append(f"| {title} | {counts(av)} | {counts(bv)} | {match} | {rects} | {labels} | {sum(area.values()):g} |")
    lines += ["", "¹ 矩形按层、用途、四边坐标和重复次数匹配，文字按层、用途、内容、位置、朝向和对齐方式匹配。差异数为两边未匹配项之和。面积按各层掩膜几何并集的对称差统计。分网调试图用网络名称对齐 datatype。比较忽略时间戳及记录顺序。"]
    lines += ["", f"保留调试图原始网络编号时，共有 {raw_debug[0]} 个图元匹配，矩形差异 {raw_debug[1]} 个，文字差异 {raw_debug[2]} 个。"]
    for title, diff in [("完整版图", geom), ("分网调试图", debug)]:
        if diff[3]:
            details = "，".join(f"{k}/{d} {ar:g}" for (k, d), ar in sorted(diff[3].items()))
            lines += ["", f"{title}的逐层异或面积（nm²）为 {details}。"]
    lines += ["", "验证范围为此单行、双鳍 NAND2 的布局和信号金属连通性。未使用晶圆厂 DRC、LVS 或寄生提取规则。"]
    dest.write_text("\n".join(lines) + "\n")
    expected_terms = {"A": 1, "B": 1, "Y": 2}
    def connected(stats):
        return {n: (len(v[0]), v[3]) for n, v in stats.items()} == {n:(c,c) for n,c in expected_terms.items()}
    return (a.width == b.width and a.rows == b.rows and a.devices == b.devices and len(a.devices) == 4
            and connected(stats_a) and connected(stats_b) and not shorts_a and not shorts_b
            and ports_a == ports_b == {"A","B","Y","VDD","VSS"}
            and (not require_exact or all(d[1:3] == (0, 0) and not d[3] for d in (geom, debug, raw_debug))))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for arg in ("original", "rebuilt", "report"):
        parser.add_argument(arg, type=Path)
    parser.add_argument("--require-exact", action="store_true", help="also require identical physical and named-net GDS geometry")
    args = parser.parse_args()
    if not compare(args.original, args.rebuilt, args.report, args.require_exact):
        raise SystemExit("Comparison failed; see " + str(args.report))

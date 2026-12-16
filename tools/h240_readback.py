#!/usr/bin/env python3
"""Audit a flat T7Gen H240 GDS against its CDL using KLayout and NetworkX.

This diagnostic covers signal devices and routing through M4 (default cap M2).
It joins labelled supply rails and checks body labels. It does not extract
substrate connectivity and cannot replace signoff LVS.
The optional reference library is used only for floating-site attribution.
"""
import argparse
from collections import Counter, defaultdict
import json
from pathlib import Path

import klayout.db as db
import networkx as nx

if __package__:
    from .h240_fill import attribute, layers
    from .sweep_records import sha256
else:
    from h240_fill import attribute, layers
    from sweep_records import sha256


# Only the upper metal masks and via families emitted by physical_tracks.hpp.
UPPER = {(52, 290), (33, 315), (33, 316), (53, 330), (34, 330)}


def read_cdl(path, cell):
    """Return labelled pins and (polarity, gate, diffusion, diffusion) fingers."""
    lines = []
    for line in path.read_text().splitlines():
        line = line.partition("$")[0].strip()
        if not line or line.startswith("*"):
            continue
        if line.startswith("+") and lines:
            lines[-1].extend(line[1:].split())
        else:
            lines.append(line.split())
    offsets = [i for i, f in enumerate(lines) if f[0].lower() == ".subckt" and f[1] == cell]
    if len(offsets) != 1:
        raise ValueError(f"expected one .SUBCKT {cell} in {path}")
    start = offsets[0]
    pins = set(lines[start][2:])
    if not {"VDD", "VSS", "VPP", "VBB"} <= pins:
        raise ValueError("missing H240 supply or body pin")
    devices = []
    for fields in lines[start + 1:]:
        if fields[0].lower() == ".ends":
            if (len(fields) > 1 and fields[1] != cell) or not devices:
                raise ValueError(f"invalid .ENDS or empty {cell}")
            return pins, devices
        name, drain, gate, source, body, *tail = fields
        if tail and tail[0] == "/":
            tail = tail[1:]
        model, *params = [f.lower() for f in tail]
        values = dict(p.split("=", 1) for p in params)
        fins = int(values.get("nfin", 0))
        if (model not in ("pch_svt_mac", "nch_svt_mac")
                or body != ("VPP" if model[0] == "p" else "VBB")
                or set(values) != {"l", "nfin"} or values["l"] not in ("8n", "8e-9", "8e-09")
                or fins <= 0 or fins % 2):
            raise ValueError(f"unsupported H240 transistor {name}")
        devices.extend([(model[0], gate, drain, source)] * (fins // 2))
    raise ValueError(f"missing .ENDS for {cell}")


def device_graph(devices, pins, compress):
    graph = nx.Graph()
    normalized = [(p, g, *sorted((a, b), key=str)) for p, g, a, b in devices]
    # Parallel fingers are equivalent under permutation. Collapse them before
    # graph matching to avoid a factorial number of identical permutations.
    groups = Counter(normalized).items() if compress else ((fet, 1) for fet in normalized)
    for index, ((pol, gate, left, right), count) in enumerate(groups):
        key = ("fet", index)
        graph.add_node(key, device=pol, multiplicity=count)
        for net in {gate, left, right}:
            graph.add_node(net, pin=net if net in pins else None)
            graph.add_edge(key, net, gate=gate == net, diffusions=(left == net) + (right == net))
    return graph


def same_circuit(actual, expected, pins):
    if len(actual) != len(expected):
        return False
    graphs = [device_graph(fets, pins, True) for fets in (actual, expected)]
    # Refine candidate classes jointly, starting from pin, polarity and
    # multiplicity. VF2 still checks exact isomorphism including every edge.
    # Without these restrictions, shuffled repeated blocks can take minutes.
    for graph in graphs:
        for data in graph.nodes.values():
            data["color"] = (data.get("device", ""), data.get("pin") or "", data.get("multiplicity", 0))
    prior = 0
    while True:
        classes = {}
        counts = []
        for graph in graphs:
            colors = {}
            for node, data in graph.nodes.items():
                neighbors = tuple(sorted((tuple(edge.items()), graph.nodes[n]["color"])
                                         for n, edge in graph[node].items()))
                colors[node] = classes.setdefault((data["color"], neighbors), len(classes))
            counts.append(Counter(colors.values()))
            nx.set_node_attributes(graph, colors, "color")
        if counts[0] != counts[1]:
            return False
        if len(classes) == prior:
            break
        prior = len(classes)
    return nx.is_isomorphic(*graphs, node_match=lambda a, b: a == b, edge_match=lambda a, b: a == b)


def extract(cell, regions):
    """Join printed conductors using positive-area overlap at contacts."""
    def metal(layer):
        return regions[layer, 255] + regions[layer, 256] + regions[layer, 250]

    od, po = regions[6, 0], regions["PO"]
    conductors = dict(OD=od - po, PO=po, MD=regions["MD"],
                      MP=regions[84, 2], VC=regions[179, 250] + regions[179, 270],
                      M0=(regions[180, 255] - regions[180, 109]) + (regions[180, 256] - regions[180, 110]),
                      V0=regions[159, 250], M1=metal(31), V1=regions[51, 250], M2=metal(32),
                      V2=regions[52, 290], M3=regions[33, 315] + regions[33, 316],
                      V3=regions[53, 330], M4=regions[34, 330])
    pieces = {name: list(reg.each_merged()) for name, reg in conductors.items()}
    links = nx.Graph()
    for layer, polygons in pieces.items():
        links.add_nodes_from((layer, i) for i in range(len(polygons)))
    for a, b in (("OD", "MD"), ("PO", "MP"), ("MD", "MP"), ("MD", "VC"), ("MP", "VC"),
                 ("VC", "M0"), ("M0", "V0"), ("V0", "M1"), ("M1", "V1"), ("V1", "M2"),
                 ("M2", "V2"), ("V2", "M3"), ("M3", "V3"), ("V3", "M4")):
        boxes = [p.bbox() for p in pieces[b]]
        for i, p in enumerate(pieces[a]):
            box = p.bbox()
            for j, other in enumerate(boxes):
                if box.overlaps(other) and not (db.Region(p) & db.Region(pieces[b][j])).is_empty():
                    links.add_edge((a, i), (b, j))
    owner = {node: index for index, comp in enumerate(nx.connected_components(links)) for node in comp}

    def lookup(layer, pt):
        values = {owner[layer, i] for i, p in enumerate(pieces[layer]) if p.inside(pt)}
        if len(values) != 1:
            raise ValueError(f"missing or ambiguous {layer} at {pt}")
        return values.pop()

    names = defaultdict(set)
    bodies = set()
    for dt, level in ((31, "M1"), (32, "M2"), (180, "M0"), (2, "VBB"), (3, "VPP")):
        index = cell.layout().find_layer(202, dt)
        if index is None:
            continue
        for shape in cell.shapes(index).each():
            if not shape.is_text():
                continue
            text = shape.text
            if dt in (2, 3):
                if text.string == level:
                    bodies.add(level)
            else:
                point = text.trans.disp
                names[lookup(level, db.Point(point.x, point.y))].add(text.string)
    if any(len(labels) > 1 for labels in names.values()):
        raise ValueError("short between labelled nets")
    labels = {n: next(iter(v)) for n, v in names.items()}
    for net, count in Counter(labels.values()).items():
        if count > 1 and net not in {"VDD", "VSS"}:
            raise ValueError(f"disconnected signal {net}")

    def net(layer, x, y):
        index = lookup(layer, db.Point(x, y))
        return labels.get(index, ("wire", index))

    devices, sites = [], []
    for poly in ((od & po) - regions[206, 28]).each_merged():
        center = poly.bbox().center()
        x, y = center.x, center.y
        pol = "n" if (db.Region(poly) & regions[3, 0]).is_empty() else "p"
        sites.append(dict(row=y // 480, pol=pol, x_nm=x / 2, y_nm=y / 2))
        devices.append((pol, net("PO", x, y), net("OD", x - 20, y), net("OD", x + 20, y)))
    # Track upper wiring by physical component. A labelled supply on an
    # upper layer must not be counted as additional signal-routing capacity.
    terminals = {n for _, gate, left, right in devices for n in (gate, left, right)}
    stats = dict(highest_metal=0, highest_signal_metal=0, highest_supply_metal=0,
                 upper_orphans=0, upper_broken_vias=0)
    for level in range(1, 5):
        name = f"M{level}"
        lengths = dict(signal=0, supply=0, orphan=0)
        for i, polygon in enumerate(pieces[name]):
            index = owner[name, i]
            wire = labels.get(index, ("wire", index))
            role = "supply" if wire in ("VDD", "VSS") else "signal" if wire in terminals else "orphan"
            box = polygon.bbox()
            lengths[role] += (box.height() if level % 2 else box.width()) / 2
            stats["highest_metal"] = level
            if role != "orphan":
                stats[f"highest_{role}_metal"] = level
            elif level > 2:
                stats["upper_orphans"] += 1
        stats[f"m{level}_nm"] = sum(lengths.values())
        if level > 2:
            stats[f"m{level}_nm_by_role"] = lengths
            via = f"V{level - 1}"
            for i in range(len(pieces[via])):
                if {n[0] for n in links.neighbors((via, i))} != {f"M{level-1}", name}:
                    stats["upper_broken_vias"] += 1
    stats["via_count"] = sum(len(pieces[f"V{i}"]) for i in range(4))
    return devices, sites, set(labels.values()) | bodies, stats


def row_packing(active_sites, rows, cpp):
    """Measure live fingers, excluding both boundary PODEs and all filler.

    For the current island order each break takes two gate pitches. The
    remaining slack need not be removable after contact and routing checks.
    """
    if rows < 1 or cpp <= 2:
        return None
    bands = [[[], []] for _ in range(rows)]
    for site in active_sites:
        col, rem = divmod(round(2 * site["x_nm"]) - 171, 114)
        if rem or not 0 <= col < cpp - 2 or not 0 <= site["row"] < rows:
            return None  # Not a regular T7Gen site grid. Preserve electrical readback.
        bands[site["row"]][site["pol"] == "p"].append(col)
    result = []
    for row, pair in enumerate(bands):
        widths, gaps, loads = [], [], []
        for band in pair:
            band.sort()
            breaks = sum(b-a > 1 for a, b in zip(band, band[1:]))
            loads.append(len(band))
            gaps.append(2 * breaks)
            widths.append(len(band) + 2 * breaks)
        occupied = set(pair[0]) | set(pair[1])
        result.append(dict(row=row, n=loads[0], p=loads[1], useful_cpp=max(widths),
                           empty_columns=cpp-2-len(occupied), break_sites=sum(gaps),
                           slack_sites=2*(cpp-2)-sum(widths)))
    capacity = 2 * rows * (cpp-2)
    widths = [r["useful_cpp"] for r in result]
    return dict(row_cpp=rows*cpp, capacity=capacity, occupied=len(active_sites),
                vacant=capacity-len(active_sites), utilization=len(active_sites)/capacity,
                useful_spread=max(widths)-min(widths), per_row=result)


def check(gds, cdl, rows=None, fill_library=None, max_metal_layer=2):
    if max_metal_layer not in (2, 3, 4):
        raise ValueError("readback supports M2, M3 and M4 caps")
    digest = sha256(gds)
    cdl_digest = sha256(cdl)
    layout = db.Layout()
    layout.read(str(gds))
    cell = layout.top_cell()
    if not cell or cell.child_cells() or abs(layout.dbu - 0.0005) > 1e-12:
        raise ValueError("expected one flat H240 cell on the 0.5nm grid")
    pins, expected = read_cdl(cdl, cell.name)
    regions = layers(cell, UPPER)
    bounds = regions[108, 0].bbox()
    if (bounds.empty() or bounds.left or bounds.bottom or bounds.width() % 114 or bounds.height() % 480):
        raise ValueError("invalid H240 footprint")
    height = bounds.height() // 480
    above, rejected = [], []
    for i in layout.layer_indexes():
        spec = layout.get_info(i)
        layer = spec.layer
        if (33 <= layer <= 45 or 52 <= layer <= 62) and not cell.shapes(i).is_empty():
            above.append(str(spec))
            level = layer - 30 if layer < 50 else layer - 49
            if level > max_metal_layer or (layer, spec.datatype) not in UPPER:
                rejected.append(str(spec))
    devices, sites, labels, stats = extract(cell, regions)
    connected = device_graph(devices, pins, False)
    live = set().union(*(comp for comp in nx.connected_components(connected) if not pins.isdisjoint(comp)))
    active = [fet for i, fet in enumerate(devices) if ("fet", i) in live]
    floating = [site for i, site in enumerate(sites) if ("fet", i) not in live]
    active_sites = [site for i, site in enumerate(sites) if ("fet", i) in live]
    row_load = [sum(site["row"] == r for site in active_sites) for r in range(height)]
    matched = same_circuit(active, expected, pins)
    ok = (matched and not rejected and not stats["upper_orphans"] and not stats["upper_broken_vias"]
          and (rows is None or rows == height) and all(row_load) and pins <= labels)
    attribution = attribute(regions, floating, fill_library)
    if digest != sha256(gds) or cdl_digest != sha256(cdl):
        raise ValueError("input changed during readback")
    return dict(path=str(gds.resolve()), sha256=digest, cdl_sha256=cdl_digest, cell=cell.name,
                electrical=ok, strict=ok and not floating, mos=len(active), expected_mos=len(expected),
                cpp=bounds.width() // 114, rows=height, row_load=row_load, spice_iso=matched,
                packing=row_packing(active_sites, height, bounds.width() // 114),
                missing_labels=sorted(pins - labels), above_m2=above, rejected_layers=rejected,
                max_metal_layer=max_metal_layer, floating=len(floating),
                floating_sites=floating, attribution=attribution, **stats)


def geometry_costs(report):
    """Physical dimensions for the area vs routing tradeoff, before weighting."""
    upper = sum(report.get(f"m{i}_nm", 0) for i in range(2, 5))
    return report["packing"]["row_cpp"], report.get("m1_nm", 0), upper


def geometry_frontier(eligible):
    """Keep alternatives that trade a larger footprint for less metal or vice versa."""
    costs = [geometry_costs(r) for r in eligible]
    return [r["path"] for r, cost in zip(eligible, costs)
            if not any(other != cost and all(a <= b for a, b in zip(other, cost)) for other in costs)]


def packing_rank(report):
    """Compare electrically verified candidates across row counts and seeds."""
    packing = report["packing"]
    rows = packing["per_row"]
    # A gap cannot improve a score by lengthening a shorter row.
    # Keep row spread and slack as diagnostics only.
    # Same area-first ordering and metal weights as the multi-row publisher.
    area, m1, upper = geometry_costs(report)
    return (area, m1 + 2 * upper, report.get("via_count", 0), max(r["useful_cpp"] for r in rows),
            sum(r["break_sites"] for r in rows), report["floating"])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("gds", type=Path)
    parser.add_argument("cdl", type=Path)
    parser.add_argument("--rows", type=int, help="expected occupied row count")
    parser.add_argument("--max-metal-layer", type=int, choices=(2, 3, 4), default=2)
    parser.add_argument("--fill-library", type=Path, help="H240 library GDS containing the FILL3 reference")
    parser.add_argument("--out", type=Path, help="write a JSON report instead of printing it")
    parser.add_argument("--require-strict", action="store_true", help="fail also for isolated fill sites")
    parser.add_argument("--compare", type=Path, nargs="+", metavar="GDS",
                        help="also check these layouts against the same CDL and rank eligible layouts by area")
    args = parser.parse_args()
    report = check(args.gds, args.cdl, args.rows, args.fill_library, args.max_metal_layer)
    required = "strict" if args.require_strict else "electrical"
    passed = report[required]
    if args.compare:
        candidates = [report]
        for gds in args.compare:
            other = check(gds, args.cdl, args.rows, args.fill_library, args.max_metal_layer)
            if other["cdl_sha256"] != report["cdl_sha256"] or other["cell"] != report["cell"]:
                parser.error("comparison requires one unchanged CDL and the same cell")
            candidates.append(other)
        eligible = [r for r in candidates if r[required] and r["packing"] is not None]
        eligible.sort(key=packing_rank)
        passed = bool(eligible)
        report = dict(required=required, best=eligible[0]["path"] if eligible else None,
                      geometry_frontier=geometry_frontier(eligible),
                      ranked=eligible, excluded=[r for r in candidates if not r[required] or r["packing"] is None])
    text = json.dumps(report, indent=2) + "\n"
    if args.out:
        args.out.write_text(text)
    else:
        print(text, end="")
    return int(not passed)


if __name__ == "__main__":
    raise SystemExit(main())

"""Extract the observed StdGen device/metal template and compare its net graph to CDL.

This is a structural regression oracle for the recovered GDS layers, not a foundry LVS deck.
"""
from collections import defaultdict
from pathlib import Path

import klayout.db as k
import networkx as nx


def circuit_graph(devices, ports):
    graph = nx.MultiGraph()
    for net, names in ports.items():
        graph.add_node(("net", net), label=("net", tuple(sorted(names))))
    for index, (polarity, fins, gate, left, right, body) in enumerate(devices):
        device = ("device", index)
        graph.add_node(device, label=(polarity, fins))
        for net, pin in [(gate, "G"), (left, "SD"), (right, "SD"), (body, "B")]:
            node = ("net", net)
            graph.add_node(node, label=("net", tuple(sorted(ports.get(net, ())))))
            graph.add_edge(device, node, role=pin)
    return graph


def schematic(cdl, name, index=None):
    subcircuit = -1
    selected = False
    devices = []
    ports = {}
    for line in Path(cdl).read_text().splitlines():
        fields = line.split()
        if not fields:
            continue
        if fields[0].lower() == ".subckt":
            subcircuit += 1
            selected = fields[1] == name and (index is None or subcircuit == index)
            if selected:
                ports = {n: (n,) for n in fields[2:]}
        elif fields[0].lower() == ".ends":
            selected = False
        elif selected and len(fields) >= 7 and fields[0][0] not in ".*+":
            _, drain, gate, source, body, *args = fields
            if args[0] == "/":
                args = args[1:]
            model, *params = args
            polarity = "p" if model.lower() in {"pmos_rvt","pmos_lvt","pmos_slvt","pch_svt_mac","pch_ulvt_mac"} else "n"
            fins = int(next(t.split("=")[1] for t in params if t.lower().startswith("nfin=")))
            if gate == "GATEDUMMY" or drain == source and source in ("VSS","VDD"):
                continue
            while fins > 0:
                devices.append((polarity, min(fins, 2), gate, drain, source, body))
                fins -= 2
    return circuit_graph(devices, ports)


def extract(path):
    layout = k.Layout()
    layout.read(str(path))
    cell = layout.top_cell()
    if cell is None or any(cell.each_inst()):
        raise ValueError("expected a flat GDS top")
    def shapes(layer, dtype=0):
        index = layout.find_layer(layer, dtype)
        return list(cell.shapes(index).each()) if index is not None else []

    def metal(layer):
        result = k.Region()
        for shape in shapes(layer):
            result.insert(shape.polygon)
        return result

    # Gate cuts divide a drawn poly stripe into separately connected segments.
    levels = (7, 88, 16, 17, 18, 19, 21, 20, 25, 30)
    polys = {z: list(((metal(7) - metal(10)) if z == 7 else metal(z)).each_merged()) for z in levels}
    pieces = {z: [(i, p, k.Region(p)) for i, p in enumerate(polys[z])] for z in levels}
    graph = nx.Graph()
    for z in levels:
        graph.add_nodes_from((z, i) for i, _, _ in pieces[z])
    for lower, upper in [(7,16),(88,17),(16,18),(17,18),(18,19),(19,21),(21,20),(20,25),(25,30)]:
        for i, p, a in pieces[lower]:
            for j, q, b in pieces[upper]:
                if p.bbox().overlaps(q.bbox()) and not (a & b).is_empty():
                    graph.add_edge((lower, i), (upper, j))
    ports = defaultdict(list)
    for z in (19, 30):
        for shape in shapes(z, 251):
            t = shape.text
            matches = [i for i, p, _ in pieces[z] if p.inside(k.Point(t.x, t.y))]
            if len(matches) != 1:
                raise ValueError(f"port {t.string} has {len(matches)} labels-to-metal matches")
            ports[t.string].append((z, matches[0]))
    for name, sites in ports.items():
        for site in sites:
            graph.add_edge(("port", name), site)
    roots = {node: i for i, comp in enumerate(nx.connected_components(graph)) for node in comp}
    names = defaultdict(list)
    for name in ports:
        names[roots["port", name]].append(name)
    if any(len(n) > 1 for n in names.values()):
        raise ValueError(f"shorted ports {[n for n in names.values() if len(n)>1]}")
    pfet = metal(13)
    devices = []
    for shape in shapes(11):
        active = shape.box
        area = k.Region(active)
        contacts = {}
        for z in (7, 88):
            contacts[z] = [roots[z, i] for i,p,region in pieces[z]
                           if active.overlaps(p.bbox()) and not (area & region).is_empty()]
        if len(contacts[7]) != 1 or len(contacts[88]) != 2:
            raise ValueError(f"device {active} has {len(contacts[7])} gates, {len(contacts[88])} diffusion sites")
        fins = round(active.height()*layout.dbu*1000/27)
        polarity = "n" if (area & pfet).is_empty() else "p"
        # The fixed well template assumes the standard body supplies. This
        # checks CDL against that assumption, without asserting well-tap continuity.
        body = roots["port", "VDD" if polarity == "p" else "VSS"]
        devices.append((polarity, fins, contacts[7][0], *contacts[88], body))
    return circuit_graph(devices, names)


def equivalent(gds, cdl, cell, index=None):
    match_role = nx.algorithms.isomorphism.categorical_multiedge_match("role", "")
    return nx.is_isomorphic(extract(gds), schematic(cdl, cell, index),
                            node_match=lambda a,b: a["label"] == b["label"], edge_match=match_role)

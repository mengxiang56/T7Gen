"""Decide multi-net routing by parity-labeled flows on native routing resources."""
from collections import defaultdict
import z3


def encode(graph, frozen=None, fixed_sites=None):
    frozen = frozen or set()
    fixed_sites = fixed_sites or {}
    solver = z3.SolverFor("QF_BV")
    owner_bits = max(1,len(graph.groups).bit_length())
    owner = {site: z3.BitVec(f"n{site}", owner_bits) for site in graph.nodes}
    for site, index in fixed_sites.items():
        owner[site] = z3.BitVecVal(index + 1, owner_bits)
    for index in frozen:
        for site in graph.nodes.keys() - fixed_sites.keys():
            solver.add(owner[site] != index + 1)
    used = {site: owner[site] != 0 for site in graph.nodes}
    width = max(len(groups) for groups in graph.groups.values())
    port_bit = 1 << (width - 1)
    requirements, labels = [], {}
    incident = defaultdict(list)
    hub = -1

    def edge(a, b):
        flow = z3.BitVec(f"f{a}_{b}", width)
        incident[a].append(flow)
        incident[b].append(flow)
        solver.add(z3.Implies(flow != 0, z3.And(owner[a] != 0, owner[a] == owner[b])))

    for index, (name, groups) in enumerate(graph.groups.items(), 1):
        if index - 1 in frozen:
            continue
        required = z3.Bool("require_" + name)
        requirements.append(required)
        root_label = (1 << (len(groups) - 1)) - 1
        if name in graph.ports:
            root_label += port_bit
        for i, group in enumerate(groups):
            owner[hub] = z3.BitVecVal(index, owner_bits)
            labels[hub] = (required, root_label if i == 0 else 1 << (i - 1))
            for site in group:
                if site not in fixed_sites:
                    edge(site, hub)
            hub -= 1

    for a, neighbors in graph.adj.items():
        for b in sorted(neighbors):
            if a < b and a not in fixed_sites and b not in fixed_sites:
                edge(a, b)

    # In a connected component internal edge labels cancel pairwise. Every
    # required terminal injects its own bit, which only its root can cancel.
    for site, flows in incident.items():
        balance = flows[0]
        for flow in flows[1:]:
            balance = balance ^ flow
        if site < 0:
            required, label = labels[site]
            solver.add(balance == z3.If(required, z3.BitVecVal(label, width), z3.BitVecVal(0, width)))
        elif site % 6 == 3:
            pin = z3.Bool(f"pin{site}")
            solver.add(balance == z3.If(pin, z3.BitVecVal(port_bit, width), z3.BitVecVal(0, width)))
            eligible = [owner[site] == i for i, net in enumerate(graph.groups, 1) if net in graph.ports]
            solver.add(z3.Implies(pin, z3.Or(eligible)))
        else:
            solver.add(balance == 0)
        if site >= 0:
            solver.add(z3.Implies(used[site], z3.Or([f != 0 for f in flows])))

    for site in graph.nodes.keys() - incident.keys() - fixed_sites.keys():
        solver.add(owner[site] == 0)

    for (a, b), (foreign_conflict, same_conflict) in graph.conflicts.items():
        allowed = [z3.Not(used[a]), z3.Not(used[b])]
        if not same_conflict:
            allowed.append(owner[a] == owner[b])
        if not foreign_conflict:
            allowed.append(owner[a] != owner[b])
        solver.add(z3.Or(allowed))
    return solver, owner, requirements

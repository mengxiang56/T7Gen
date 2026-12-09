"""H240 population fallback. Audited parity-flow A model on the caller's live grid.
Coordinates are in half nm. This process consumes no reference layouts or witnesses.
"""
from collections import defaultdict
from itertools import combinations, product
import json
from pathlib import Path
import sys
from types import SimpleNamespace

import z3
from parity import encode


def odd_cycle(edges):
    """Return vertices witnessing an odd cycle in the active VG graph."""
    adj = defaultdict(list)
    for a, b in edges:
        adj[a].append(b)
        adj[b].append(a)
    mask, parent = {}, {}
    for start in adj:
        if start in mask:
            continue
        mask[start] = False
        parent[start] = None
        todo = [start]
        while todo:
            a = todo.pop()
            for b in adj[a]:
                if b not in mask:
                    mask[b] = not mask[a]
                    parent[b] = a
                    todo.append(b)
                elif mask[a] == mask[b]:
                    ancestors = set()
                    v = a
                    while v is not None:
                        ancestors.add(v)
                        v = parent[v]
                    cycle = set()
                    while b not in ancestors:
                        cycle.add(b)
                        b = parent[b]
                    while a != b:
                        cycle.add(a)
                        a = parent[a]
                    return cycle | {b}
    return set()


class ContactColoring:
    def __init__(self, solver, owner, row):
        self.sites = row['sites']
        self.base = {tuple(edge) for edge in row['edges']}
        self.seams = [(mirror, added, set(map(tuple, removed)))
                      for mirror, added, removed in row['seams']]
        self.vg = {}
        self.verified = set()
        colors = {}
        for a, b in self.base:
            active = []
            for i in (a, b):
                site = self.sites[i]
                if i not in colors:
                    color = z3.FreshConst(z3.BitVecSort(2), 'contact')
                    colors[i] = color
                    family_vg = z3.Extract(1, 1, color) == 0
                    if site < 0:
                        solver.add(family_vg)
                    else:
                        self.vg[i] = z3.And(owner[site] != 0, family_vg)
                if site >= 0:
                    active.append(owner[site] != 0)
            solver.add(z3.Implies(z3.And(active), colors[a] != colors[b]))

    def seam_conflict(self, true):
        # A signal isolated in the base graph can always use VD. Only a
        # family's membership carries across scenarios, never its mask bits.
        signals = frozenset(i for i, expr in self.vg.items() if true(expr))
        if signals in self.verified:
            return None
        count = len(self.sites)
        vg = signals.union(i for i, site in enumerate(self.sites) if site < 0)
        base = {(a, b) for a, b in self.base if a in vg and b in vg}
        mirror_vg = vg.union(i + count for i in vg)
        taps_vg = vg.union((count, count + 1))
        mirror_base = base.union((a + count, b + count) for a, b in base)
        for mirror, added, removed in self.seams:
            active = mirror_vg if mirror else taps_vg
            extra = {(a, b) for a, b in added if a in active and b in active}
            if not extra:
                continue
            edges = mirror_base if mirror else base
            cycle = odd_cycle((edges - removed) | extra)
            if cycle:
                if mirror:
                    cycle = {i % count for i in cycle}
                return z3.Or([z3.Not(self.vg[i]) for i in cycle if i in signals])
        self.verified.add(signals)
        return None


def solve(q):
    assert q['version']==2
    width,rows,last=q['width'],q['rows'],q['last']
    h=480*rows
    def local(t):
        return 10-t%12 if t//12%2 else t%12
    def x(c):
        return 114+57*c
    def y(t):
        return 40+40*t
    graph=SimpleNamespace(nodes={},adj=defaultdict(set),groups={},ports=set(),conflicts={})
    for v,*site in q['sites']:
        graph.nodes[v]=site
    for name,port,groups in q['nets']:
        if not all(groups):return dict(status='unsat',detail='empty physical terminal group '+name)
        graph.groups[name]=groups
        if port:graph.ports.add(name)
    for a,b in q['edges']:
        graph.adj[a].add(b);graph.adj[b].add(a)
    graph.conflicts={(a,b):(other,own) for a,b,other,own in q['conflicts']}
    window=q.get('window_repair', {})
    frozen=set(window.get('frozen', []))
    fixed_sites=dict(window.get('owners', []))
    fixed_pins=dict(window.get('pins', []))
    s,owner,requirements=encode(graph, frozen, fixed_sites)
    for v,index in fixed_sites.items():
        if graph.nodes[v][2]==3:
            s.add(z3.Bool('pin'+str(v)) == (fixed_pins[index]==v))
    for v in graph.nodes:s.add(z3.ULE(owner[v],len(graph.groups)))
    for a, b in q.get('cpo_pairs', []):
        if a in owner and b in owner:
            s.add(z3.Or(owner[a] == 0, owner[b] == 0))
    keys={(c,t,z):v for v,(c,t,z,*_) in graph.nodes.items()}
    levels=defaultdict(list)
    for v,site in graph.nodes.items():levels[site[2]].append(v)
    def box(v):return graph.nodes[v][5:]
    def gap(a,b):
        return max(a[0]-b[2],b[0]-a[2]),max(a[1]-b[3],b[1]-a[3])
    selected=lambda v:owner[v]!=0
    coloring = [ContactColoring(s, owner, row) for row in q['contact_rows']]
    # Real perforation geometry, not nominal column preferences.
    choices={v:z3.BitVec('offset'+str(v),2) for v in levels[2]}
    shift=[0,-5,5]
    for v,d in window.get('offsets', []):
        s.add(choices[v]==shift.index(d))
    for flag in choices.values():s.add(flag!=3)
    for a,b in combinations(levels[2],2):
        ca,ta=graph.nodes[a][:2];cb,tb=graph.nodes[b][:2]
        if abs(ca-cb)>3 or abs(ta-tb)>4:continue
        for i,j in product(range(3),repeat=2):
            dx=abs(x(ca)+shift[i]-x(cb)-shift[j])-40;dy=abs(y(ta)-y(tb))-40
            own,alien=(64,84) if dx>=0 and dy<0 else (40,88) if dy>=0 and dx<0 else (100,100)
            d=max(0,dx)**2+max(0,dy)**2
            if d<alien**2:
                guards=[selected(a),selected(b),choices[a]==i,choices[b]==j]
                if d>=own**2:guards.append(owner[a]!=owner[b])
                s.add(z3.Not(z3.And(guards)))
    # Reproduce the native MD contour automaton for each row.
    terms={v for gs in graph.groups.values() for group in gs for v in group}
    for row in range(rows):
        states=[z3.BitVec(f'md{row}_{c}',2) for c in range(0,last+1,2)]
        for i,state in enumerate(states):
            s.add(state!=3)
            if not q['planned']:s.add(state==0)
            for c in (2*i-1,2*i,2*i+1):
                for t,side in ((4,1),(6,2)):
                    gt=row*12+(10-t if row%2 else t)
                    v=keys.get((c,gt,0))
                    if v in terms:s.add(z3.Implies(selected(v),state==side if c%2==0 else state!=side))
        mature=states[0]!=0
        for a,b in zip(states,states[1:]):
            s.add(z3.Implies(a!=b,mature),z3.Or(a==0,b==0,a==b));mature=a==b
        s.add(z3.Or(states[-1]!=0,mature))
    by_gate=defaultdict(list)
    for v in terms:
        c,t=graph.nodes[v][:2]
        if c%2:by_gate[t//12,c].append(selected(v))
    for flags in by_gate.values():s.add(z3.AtMost(*flags,1))

    cuts={}
    for row in range(rows):
        for pair,locals_ in enumerate(((2,6),(4,8))):
            tracks=[12*row+(10-t if row%2 else t) for t in locals_]
            for t in tracks:
                prev=None
                for c in range(last+1):
                    v=keys.get((c,t,1))
                    cut=z3.Bool(f'cut{t}_{c}');cuts[t,c]=cut
                    piece=z3.BitVec(f'm0_{t}_{c}',max(1,len(graph.groups).bit_length()))
                    if prev is not None:s.add(z3.Implies(z3.Not(z3.Or(cut,cuts[t,c-1])),piece==prev))
                    prev=piece
                    for leaf in (v,keys.get((c,t,2))):
                        if leaf is not None:s.add(z3.Implies(selected(leaf),z3.And(z3.Not(cut),owner[leaf]==piece)))
                    for k in range(max(c-1,0),min(c+1,last)+1):
                        hole=keys.get((k,t,2))
                        if hole is None:continue
                        for j,d in enumerate(shift):
                            if abs(x(k)+d-x(c))<62:s.add(z3.Or(z3.Not(cut),owner[hole]==0,choices[hole]!=j))
            patterns={}
            for c in range(last+1):
                u,v=[cuts[t,c] for t in tracks];anycut=z3.Or(u,v);long_b=z3.And(u,v) if pair==0 else False
                patterns[c]=(anycut,long_b)
                # Fixed CM0 cuts printed at both sides belong to this cell.
                edge_gap=min(x(c),width-x(c))
                if edge_gap<228:s.add(z3.Implies(anycut,long_b if edge_gap==171 else False))
                for k in range(max(0,c-3),c):
                    other,long_other=patterns[k]
                    s.add(z3.Implies(z3.And(anycut,other),z3.And(long_b,long_other) if c-k==3 else False))

    for t,c,value in window.get('cuts', []):
        s.add(cuts[t,c] == value)

    stems=defaultdict(list)
    for v in levels[3]:stems[graph.nodes[v][0]].append(v)
    # Pin access coupons use the production cut/pad halos, including same-mask M2 forbidden bands.
    for c,vs in stems.items():
        axis=x(c);windows={}
        for k in range(40,h,80):
            if axis-80<0 or axis+80>width:continue
            other=[]
            for v in levels[4]:
                r=box(v);dx,dy=gap((axis-20,k-20,axis+20,k+20),r)
                if max(0,dx)**2+max(0,dy)**2<(188 if graph.nodes[v][4]==graph.nodes[vs[0]][4] else 100)**2:
                    other.append(v)
            for v in levels[5]:
                dx,dy=gap((axis-80,k-20,axis+80,k+20),box(v))
                same=graph.nodes[v][4]==(255 if (k//80)%2 else 256)
                corner=dx>=0 and dy>=0 and dx<(200 if same else 120) and dy<(200 if same else 120)
                if (corner or (dx<40 and dy<40) or (same and ((dy<0 and dx<232) or
                     (dx<0 and ((dy<280 and dy not in (120,124,128)) or 374<=dy<=438 or 514<=dy<=598 or 674<=dy<=758))))):
                    other.append(v)
            windows[k]=z3.And([owner[v]==0 for v in other])
        # Ends of the connected union of printed pads. Overlapping pads
        # belonging to different owners are already forbidden by the halo.
        ordered=sorted(vs,key=lambda v:(box(v)[1],box(v)[3],v))
        def ends(order,lower):
            result={}
            for v in order:
                edge=box(v)[1 if lower else 3]
                value=z3.BitVecVal(edge,h.bit_length())
                for u in reversed(list(result)):
                    if box(u)[3]<box(v)[1] or box(u)[1]>box(v)[3]:break
                    value=z3.If(owner[u]==owner[v],result[u],value)
                extent=z3.BitVec(('bottom' if lower else 'top')+str(v),h.bit_length())
                s.add(extent==value)
                result[v]=extent
            return result
        bottoms,tops=ends(ordered,True),ends(reversed(ordered),False)
        for a in vs:
            # Frozen population pins keep their raw M1 site until the merged
            # route is shaped and audited. Their metal still blocks other nets.
            index=fixed_sites.get(a)
            if index in frozen and fixed_pins[index]==a:
                continue
            available=[z3.And(free,z3.ULE(bottoms[a],k-80),z3.UGE(tops[a],k+80))
                       for k,free in windows.items() if 0<=k-80 and k+80<=h]
            s.add(z3.Implies(z3.Bool('pin'+str(a)),z3.PbGe([(f,1) for f in available],2) if len(available)>=2 else False))
    s.set(random_seed=1)
    iteration=0
    while True:
        result=s.check(*requirements)
        if result!=z3.sat:
            detail=(', core='+','.join(str(a).removeprefix('require_') for a in s.unsat_core())) if result==z3.unsat else (', '+s.reason_unknown())
            return dict(status=str(result),detail=f'{result}, refinements={iteration}'+detail)
        m=s.model()
        def true(e):return z3.is_true(m.eval(e,model_completion=True))
        conflicts = [clause for row in coloring if (clause := row.seam_conflict(true)) is not None]
        if conflicts:
            s.add(*conflicts)
            iteration += 1
            continue
        assignment={v:m.eval(o,model_completion=True).as_long() for v,o in owner.items() if v>=0}
        nets=[];refine=[]
        for i,(name,groups) in enumerate(graph.groups.items(),1):
            used={v for v,n in assignment.items() if n==i}
            adj={v:graph.adj[v]&used for v in used}
            for group in groups:
                eq=used.intersection(group)
                for v in eq:adj[v].update(eq)
            reached=set();todo=[next(iter(used.intersection(groups[0])))]
            while todo:
                a=todo.pop()
                if a not in reached:reached.add(a);todo.extend(adj[a]-reached)
            left=used-reached
            if left:
                frontier=set.union(*(graph.adj[a] for a in left))-left
                for group in groups:
                    if left.intersection(group):frontier.update(set(group)-left)
                escape=z3.Or([owner[n]==i for n in sorted(frontier)])
                refine.extend(z3.Implies(owner[n]==i,escape) for n in sorted(left))
            pin=next((v for v in sorted(used) if v%6==3 and true(z3.Bool('pin'+str(v)))),-1)
            nets.append(dict(name=name,sites=sorted(used),pin=pin,shifts={
                str(v):shift[m.eval(choices[v]).as_long()] for v in used if v%6==2}))
        for c,vs in stems.items():
            intervals=[]
            for v in sorted((v for v in vs if assignment[v]),key=lambda v:box(v)[1]):
                lo,hi=box(v)[1],box(v)[3]
                if intervals and lo<=intervals[-1][1]:intervals[-1][1]=max(intervals[-1][1],hi)
                else:intervals.append([lo,hi])
            bad=[(lo,hi) for lo,hi in intervals if hi-lo not in (200,240,280) and hi-lo<360]
            bad.extend((a,d) for (a,b),(e,d) in zip(intervals,intervals[1:]) if e-b<240)
            for lo,hi in bad:
                refine.append(z3.Or([selected(v)!=(assignment[v]!=0) for v in vs if box(v)[3]>=lo and box(v)[1]<=hi]))
        if not refine:
            return dict(status='sat',detail=f'rooted, refinements={iteration}',nets=nets,cuts=[p for p,f in cuts.items() if true(f)])
        s.add(*refine);iteration+=1


if __name__=='__main__':
    answer=solve(json.loads(Path(sys.argv[1]).read_text()))
    Path(sys.argv[2]).write_text(json.dumps(dict(version=2,**answer)))

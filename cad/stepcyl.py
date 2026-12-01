"""List cylindrical faces along one axis: body, centre, radius, extent along axis.
usage: stepcyl.py FILE x|y|z [scale] [rmin] [rmax] [name-filter]"""
import re, sys, collections
path, axis = sys.argv[1], "xyz".index(sys.argv[2])
SC = float(sys.argv[3]) if len(sys.argv) > 3 else 1.0
rmin = float(sys.argv[4]) if len(sys.argv) > 4 else 0
rmax = float(sys.argv[5]) if len(sys.argv) > 5 else 1e9
flt = sys.argv[6] if len(sys.argv) > 6 else ""
text = open(path, errors="replace").read()
text = text[text.index("DATA;") + 5:]
e = {int(m.group(1)): (m.group(2), m.group(3).replace("\n", "")) for m in re.finditer(r"#(\d+)\s*=\s*([A-Z0-9_]*)\s*\((.*?)\)\s*;", text, re.S)}
refs = lambda s: [int(x) for x in re.findall(r"#(\d+)", s)]
nums = lambda s: [float(x) for x in re.findall(r"-?\d+\.?\d*(?:[eE][-+]?\d+)?", s.split("(", 1)[1])]
pt = lambda i: [v * SC for v in nums(e[i][1])]
u, v = [i for i in range(3) if i != axis]
for bid, (typ, args) in e.items():
    if typ != "MANIFOLD_SOLID_BREP": continue
    name = re.match(r"\s*'([^']*)'", args).group(1)
    if flt and flt not in name: continue
    agg = collections.defaultdict(lambda: [1e9, -1e9])
    for sid in refs(args):
        if e[sid][0] != "CLOSED_SHELL": continue
        for fid in refs(e[sid][1]):
            r = refs(e[fid][1]); surf = r[-1]
            if e[surf][0] != "CYLINDRICAL_SURFACE": continue
            rad = float(e[surf][1].rsplit(",", 1)[1]) * SC
            if not rmin <= rad <= rmax: continue
            pr = refs(e[refs(e[surf][1])[0]][1]); loc = pt(pr[0]); ax = nums(e[pr[1]][1])
            if abs(ax[axis]) < 0.999: continue
            lo, hi = 1e9, -1e9
            for b in r[:-1]:
                for oe in refs(e[refs(e[b][1])[0]][1]):
                    if e[oe][0] != "ORIENTED_EDGE": continue
                    for vx in refs(e[refs(e[oe][1])[0]][1])[:2]:
                        c = pt(refs(e[vx][1])[0])[axis]; lo, hi = min(lo, c), max(hi, c)
            k = (round(loc[u], 2), round(loc[v], 2), round(rad, 3))
            agg[k][0] = min(agg[k][0], lo); agg[k][1] = max(agg[k][1], hi)
    for (a, b, rad), (lo, hi) in sorted(agg.items()):
        print(f"{name[:24]:24s} {'xyz'[u]}={a:8.2f} {'xyz'[v]}={b:8.2f} r={rad:6.3f} {'xyz'[axis]}[{lo:7.2f},{hi:7.2f}]")

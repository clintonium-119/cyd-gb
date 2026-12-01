"""Cylinders of named bodies in a flat Onshape assembly STEP, in assembly coords (mm).
usage: asmcyl.py FILE rmin rmax NAME_SUBSTR..."""
import re, sys
path, rmin, rmax, subs = sys.argv[1], float(sys.argv[2]), float(sys.argv[3]), sys.argv[4:]
text = open(path, errors="replace").read()
text = text[text.index("DATA;") + 5:]
e = {int(m.group(1)): (m.group(2), m.group(3).replace("\n", "")) for m in re.finditer(r"#(\d+)\s*=\s*([A-Z0-9_]*)\s*\((.*?)\)\s*;", text, re.S)}
refs = lambda s: [int(x) for x in re.findall(r"#(\d+)", s)]
nums = lambda s: [float(x) for x in re.findall(r"-?\d+\.?\d*(?:[eE][-+]?\d+)?", s.split("(", 1)[1])]
def frame(i):  # AXIS2_PLACEMENT_3D -> origin, x, y, z
    r = refs(e[i][1]); o = [v * 1000 for v in nums(e[r[0]][1])]; z = nums(e[r[1]][1]); x = nums(e[r[2]][1])
    y = [z[1]*x[2]-z[2]*x[1], z[2]*x[0]-z[0]*x[2], z[0]*x[1]-z[1]*x[0]]
    return o, x, y, z
xf = {}  # shape rep id -> placement in assembly
for i, (t, a) in e.items():
    if t == "" and "REPRESENTATION_RELATIONSHIP_WITH_TRANSFORMATION" in a:
        r = refs(a); xf[r[0]] = frame(refs(e[r[2]][1])[1])
brep2rep = {}
for i, (t, a) in e.items():
    if t == "SHAPE_REPRESENTATION_RELATIONSHIP":
        r = refs(a)
        for s in refs(e[r[1]][1]):
            if e[s][0] == "MANIFOLD_SOLID_BREP": brep2rep[s] = r[0]
for bid, rep in brep2rep.items():
    name = re.match(r"\s*'([^']*)'", e[rep][1]).group(1)
    if not any(s in name for s in subs): continue
    o, X, Y, Z = xf[rep]
    T = lambda p: [o[k] + X[k]*p[0] + Y[k]*p[1] + Z[k]*p[2] for k in range(3)]
    D = lambda d: [X[k]*d[0] + Y[k]*d[1] + Z[k]*d[2] for k in range(3)]
    seen = set()
    for sid in refs(e[bid][1]):
        if e[sid][0] != "CLOSED_SHELL": continue
        for fid in refs(e[sid][1]):
            surf = refs(e[fid][1])[-1]
            if e[surf][0] != "CYLINDRICAL_SURFACE": continue
            rad = float(e[surf][1].rsplit(",", 1)[1]) * 1000
            if not rmin <= rad <= rmax: continue
            pr = refs(e[refs(e[surf][1])[0]][1])
            c = T([v * 1000 for v in nums(e[pr[0]][1])]); ax = D(nums(e[pr[1]][1]))
            k = (name, round(rad, 2), tuple(round(abs(v)) for v in ax), tuple(round(v, 1) for i, v in enumerate(c) if abs(ax[i]) < 0.5))
            if k in seen: continue
            seen.add(k)
            print(f"{name[:20]:20s} r={rad:5.2f} axis={[round(v,2) for v in ax]} at {[round(v,2) for v in c]}")

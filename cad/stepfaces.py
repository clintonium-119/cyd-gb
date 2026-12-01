"""List planar faces of each solid in a STEP file whose normal is along one axis.

usage: stepfaces.py FILE AXIS(x|y|z) [min_area]
Prints: body, outward normal sign, plane coordinate, approx area, bbox of the outer loop.
ponytail: areas use the loop's vertices only (arcs become chords), and no assembly
transforms are applied; good for finding walls, not for exact areas.
"""
import re
import sys


def parse(path):
    text = open(path, errors="replace").read()
    text = text[text.index("DATA;") + 5:]
    ents = {}
    for m in re.finditer(r"#(\d+)\s*=\s*([A-Z0-9_]*)\s*\((.*?)\)\s*;", text, re.S):
        ents[int(m.group(1))] = (m.group(2), m.group(3).replace("\n", ""))
    return ents


def refs(s):
    return [int(x) for x in re.findall(r"#(\d+)", s)]


SCALE = float(sys.argv[4]) if len(sys.argv) > 4 else 1.0


def nums(s):
    return [float(x) * SCALE for x in re.findall(r"-?\d+\.?\d*(?:[eE][-+]?\d+)?", s.split("(", 1)[1])]


def main():
    path, axis = sys.argv[1], "xyz".index(sys.argv[2])
    min_area = float(sys.argv[3]) if len(sys.argv) > 3 else 20.0
    e = parse(path)
    u, v = [i for i in range(3) if i != axis]

    def point(i):
        return nums(e[i][1])

    def loop_pts(bound_id):
        loop = refs(e[bound_id][1])[0]
        pts = []
        for oe in refs(e[loop][1]):
            if e[oe][0] != "ORIENTED_EDGE":
                continue
            ec = refs(e[oe][1])[0]
            v1, v2 = refs(e[ec][1])[:2]
            a, b = (v1, v2) if ".T." in e[oe][1] else (v2, v1)
            pts.append(point(refs(e[a][1])[0]))
        return pts

    def area(pts):
        s = 0.0
        for i in range(len(pts)):
            p, q = pts[i], pts[(i + 1) % len(pts)]
            s += p[u] * q[v] - q[u] * p[v]
        return abs(s) / 2

    for bid, (typ, args) in e.items():
        if typ not in ("MANIFOLD_SOLID_BREP", "SHELL_BASED_SURFACE_MODEL", "BREP_WITH_VOIDS"):
            continue
        name = re.match(r"\s*'([^']*)'", args).group(1)
        faces = []
        for sid in refs(args):
            if e[sid][0] in ("CLOSED_SHELL", "OPEN_SHELL"):
                faces += refs(e[sid][1])
        rows = []
        for fid in faces:
            ftyp, fargs = e[fid]
            if ftyp != "ADVANCED_FACE":
                continue
            r = refs(fargs)
            surf = r[-1]
            if e[surf][0] != "PLANE":
                continue
            place = refs(e[surf][1])[0]
            pr = refs(e[place][1])
            loc, nrm = point(pr[0]), point(pr[1])
            if abs(nrm[axis]) < 0.999:
                continue
            sign = (1 if nrm[axis] > 0 else -1) * (1 if fargs.rstrip().endswith(".T.") else -1)
            bounds = r[:-1]
            outer = [b for b in bounds if e[b][0] == "FACE_OUTER_BOUND"] or bounds[:1]
            op = loop_pts(outer[0])
            if len(op) < 2:
                continue
            a = area(op) - sum(area(loop_pts(b)) for b in bounds if b != outer[0])
            if a < min_area:
                continue
            rows.append((a, sign, loc[axis], min(p[u] for p in op), max(p[u] for p in op),
                         min(p[v] for p in op), max(p[v] for p in op)))
        print(f"== {name or bid}: {len(faces)} faces")
        for a, sign, c, u0, u1, v0, v1 in sorted(rows, reverse=True):
            print(f"  n={'+' if sign > 0 else '-'}{'xyz'[axis]} at {c:8.3f}  area~{a:8.1f}  "
                  f"{'xyz'[u]}[{u0:7.2f},{u1:7.2f}] {'xyz'[v]}[{v0:7.2f},{v1:7.2f}]")


main()

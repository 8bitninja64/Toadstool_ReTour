"""Looks up USA addresses in a portmap.py result: lookup.py <portmap.json> [TAG:]ADDR ... (TAG: the unit that refers to it)"""
import json
import sys

m = json.load(open(sys.argv[1]))['units']


def look(tag, a):
    u = m[tag]
    k = f'{a:08X}'
    out = []
    if k in u['functions']:
        e, how, r = u['functions'][k]
        out.append(f'fn {e} ({how}, {r})')
    if k in u['insns']:
        out.append(f'insn {u["insns"][k]}')
    if k in u['refs']:
        out.append('refs ' + ' '.join(f'{y}x{n}' for y, n in u['refs'][k]))
    if not out:  # nearest referenced neighbours, for fields of one object
        ks = sorted(u['refs'])
        near = [x for x in ks if abs(int(x, 16) - a) <= 0x400]
        near.sort(key=lambda x: abs(int(x, 16) - a))
        out.append('near ' + ' '.join(f'{x}->{u["refs"][x][0][0]}x{u["refs"][x][0][1]}' for x in near[:4]))
    return '; '.join(out)


for s in sys.argv[2:]:
    tag, _, a = s.rpartition(':')
    a = int(a, 16)
    for t in [tag] if tag else list(m):
        r = look(t, a)
        if r != 'near ':
            print(f'{a:08X} [{t}] {r}')

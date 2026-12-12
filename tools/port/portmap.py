"""Maps addresses of the USA executable (GFTE01) to another region's (GFTP01).

Both are built from the same source, so functions are paired by their code with the addresses masked, then by
what paired functions call and by order; inside a pair the instructions are aligned and every address they
form (bl, lis/addi, r13/r2) votes for one address pair. Reads the player's own discs; writes addresses only.

  python -I tools/port/portmap.py orig config/code_ranges.txt orig_eu config/eu/code_ranges.txt build/portmap_eu.json \
      CLV=C/L/V,D/F/V BUC=B/U/C,B/A/L
"""
import collections
import difflib
import json
import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'recomp'))
import analyze
import mgmodule
from dol import Dol

LOADS = {'lwz', 'lbz', 'lhz', 'lha', 'lfs', 'lfd', 'stw', 'stb', 'sth', 'stfs', 'stfd', 'lwzu', 'lbzu', 'lhzu', 'lhau',
         'lfsu', 'lfdu', 'stwu', 'stbu', 'sthu', 'stfsu', 'stfdu', 'lmw', 'stmw'}


def s16(v):
    v &= 0xFFFF
    return v - 0x10000 if v & 0x8000 else v


class Unit:
    """One linked image: functions, masked instruction tokens, and the addresses each instruction forms."""

    def __init__(self, name, img, r13, r2):
        self.name = name
        self.img = img
        self.an = (analyze.ModuleAnalysis if hasattr(img, 'link_base') else analyze.Analysis)(img)
        self.funcs = sorted((f['addr'], f['addr'] + f['size']) for f in self.an.run())
        self.starts = {a: i for i, (a, _) in enumerate(self.funcs)}
        self.r13, self.r2 = r13, r2
        self.cache = {}

    def code(self, i):
        """[(addr, token, refs)] of function i; refs = address values this instruction forms or uses."""
        if i in self.cache:
            return self.cache[i]
        lo, hi = self.funcs[i]
        out, reg = [], {}
        for a in range(lo, hi, 4):
            ins = self.an.insns.get(a)
            if ins is None:
                break
            op, refs, imm = ins.op, (), ins.imm
            if op in ('b', 'bc'):
                if lo <= ins.imm < hi:
                    imm = 'in'
                else:
                    imm, refs = 'ext', (('code', ins.imm),)
            elif op == 'addis' and ins.ra == 0 and (0x8000 <= (imm & 0xFFFF) < 0x8180):
                reg[ins.rd] = (imm & 0xFFFF) << 16
                imm = 'hi'
                out.append((a, (op, ins.rd, ins.ra, ins.rb, imm), ()))
                continue
            elif (op in LOADS or op in ('addi', 'ori')) and ins.ra in (13, 2) and op != 'ori':
                refs = (('data', (self.r13 if ins.ra == 13 else self.r2) + s16(imm)),)
                imm = 'sda'
            elif op in LOADS and ins.ra in reg and ins.ra != 0:
                refs = (('data', (reg[ins.ra] + s16(imm)) & 0xFFFFFFFF),)
                imm = 'lo'
            elif op == 'addi' and ins.ra in reg and ins.ra != 0:
                v = (reg[ins.ra] + s16(imm)) & 0xFFFFFFFF
                refs = (('data', v),)
                imm = 'lo'
            elif op == 'ori' and ins.rd in reg and ins.rb == 0:
                imm = 'lo'
            for w in analyze.gpr_writes(ins):
                reg.pop(w, None)
            if op in ('b', 'bc', 'bclr', 'bcctr') and ins.lk:
                for r in analyze.VOLATILE:
                    reg.pop(r, None)
            out.append((a, (op, ins.rd, ins.ra, ins.rb, imm, ins.mb, ins.me, ins.spr), refs))
        self.cache[i] = out
        return out

    def key(self, i):
        return tuple(t for _, t, _ in self.code(i))


class Matcher:
    """Pairs the functions of two units. `votes` (shared by all units) collects address pairs."""

    def __init__(self, a, b, votes):
        self.a, self.b, self.votes = a, b, votes
        self.pair, self.back, self.how = {}, {}, {}
        self.done = set()

    def add(self, i, j, how):
        if i in self.pair or j in self.back:
            return False
        self.pair[i], self.back[j], self.how[i] = j, i, how
        return True

    def ratio(self, i, j):
        x, y = self.a.key(i), self.b.key(j)
        if x == y:
            return 1.0
        if not x or not y or min(len(x), len(y)) / max(len(x), len(y)) < 0.4:
            return 0.0
        return difflib.SequenceMatcher(None, x, y, autojunk=False).ratio()

    def unique(self):
        ha, hb = collections.defaultdict(list), collections.defaultdict(list)
        for u, h in ((self.a, ha), (self.b, hb)):
            for i in range(len(u.funcs)):
                h[u.key(i)].append(i)
        for k, v in ha.items():
            if len(k) >= 6 and len(v) == 1 and len(hb.get(k, ())) == 1:
                self.add(v[0], hb[k][0], 'exact')

    def align(self, i):
        """Aligned instruction pairs of a matched function."""
        ca, cb = self.a.code(i), self.b.code(self.pair[i])
        ka, kb = [t for _, t, _ in ca], [t for _, t, _ in cb]
        if ka == kb:
            return list(zip(ca, cb))
        out = []
        for m in difflib.SequenceMatcher(None, ka, kb, autojunk=False).get_matching_blocks():
            if m.size >= 2:
                out += zip(ca[m.a:m.a + m.size], cb[m.b:m.b + m.size])
        return out

    def vote(self):
        """New matched functions: their references vote; called functions pair up."""
        new = False
        for i in [i for i in self.pair if i not in self.done]:
            self.done.add(i)
            for (_, _, ra), (_, _, rb) in self.align(i):
                for (ka, va), (kb, vb) in zip(ra, rb):
                    self.votes[va][vb] += 1
                    if ka == 'code' and va in self.a.starts and vb in self.b.starts:
                        x, y = self.a.starts[va], self.b.starts[vb]
                        if x not in self.pair and y not in self.back and (
                                self.a.key(x) == self.b.key(y) or self.ratio(x, y) > 0.5):
                            new |= self.add(x, y, 'call')
        return new

    def order(self, floor):
        """Between two neighbouring pairs, functions in the same order: best non-crossing similar pairs."""
        new = False
        ks = sorted(self.pair)
        bounds = [(-1, -1)] + [(i, self.pair[i]) for i in ks] + [(len(self.a.funcs), len(self.b.funcs))]
        for (i0, j0), (i1, j1) in zip(bounds, bounds[1:]):
            n, m = i1 - i0 - 1, j1 - j0 - 1
            if n <= 0 or m <= 0 or n * m > 6000:
                continue
            g = [[0.0] * (m + 1) for _ in range(n + 1)]
            r = {}
            for x in range(n - 1, -1, -1):
                for y in range(m - 1, -1, -1):
                    q = self.ratio(i0 + 1 + x, j0 + 1 + y)
                    r[x, y] = q
                    g[x][y] = max(g[x + 1][y], g[x][y + 1], g[x + 1][y + 1] + (q if q >= floor else 0))
            x = y = 0
            while x < n and y < m:
                q = r[x, y]
                if q >= floor and g[x][y] == g[x + 1][y + 1] + q:
                    new |= self.add(i0 + 1 + x, j0 + 1 + y, f'order {q:.2f}')
                    x, y = x + 1, y + 1
                elif g[x][y] == g[x + 1][y]:
                    x += 1
                else:
                    y += 1
        return new

    def run(self):
        self.unique()
        for floor in (0.9, 0.75, 0.6):
            while True:
                again = self.vote()
                again |= self.order(floor)
                if not again:
                    break
        self.vote()


def load(root, ranges, fixed):
    dol = Dol(os.path.join(root, 'main.dol'), ranges)
    r13, r2 = dol.small_data()
    mgmodule.use_small_data(r13, r2)
    units = {'DOL': Unit('DOL', dol, r13, r2)}
    for tag, path in fixed.items():
        data = open(os.path.join(root, 'files', *path.split('/')), 'rb').read()
        units[tag] = Unit(tag, mgmodule.ModuleImage(tag, 0, data, fixed=True), r13, r2)
    return units


def main():
    """portmap.py <orig dir> <ranges> <other dir> <ranges> <out.json> TAG=path,path ..."""
    ra, ca, rb, cb, out = sys.argv[1:6]
    fixed = [(t.split('=')[0], *t.split('=')[1].split(',')) for t in sys.argv[6:]]
    ua = load(ra, ca, {t: x for t, x, _ in fixed})
    ub = load(rb, cb, {t: y for t, _, y in fixed})
    votes = collections.defaultdict(collections.Counter)
    res = {'units': {}, 'data': {}}
    for tag in ua:
        # Addresses of the overlay window mean different things in each fixed module: separate votes.
        v = collections.defaultdict(collections.Counter)
        m = Matcher(ua[tag], ub[tag], v)
        m.run()
        a, b = ua[tag], ub[tag]
        how = collections.Counter(h.split()[0] for h in m.how.values())
        print(f'{tag}: {len(m.pair)}/{len(a.funcs)} functions paired with {len(b.funcs)}: {dict(how)}')
        insn = {}
        for i in m.pair:
            for x, y in m.align(i):
                insn[x[0]] = y[0]
        res['units'][tag] = {
            'functions': {f'{a.funcs[i][0]:08X}': [f'{b.funcs[j][0]:08X}', m.how[i], round(m.ratio(i, j), 3)]
                          for i, j in sorted(m.pair.items())},
            'insns': {f'{x:08X}': f'{y:08X}' for x, y in sorted(insn.items())},
            'refs': {f'{x:08X}': [[f'{y:08X}', n] for y, n in c.most_common(3)] for x, c in sorted(v.items())},
        }
    with open(out, 'w') as f:
        json.dump(res, f)


if __name__ == '__main__':
    main()

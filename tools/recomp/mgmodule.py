"""Mario Golf: Toadstool Tour (GFTE01) disc files and code modules (overlays): the game's LZ format,
file ids and relocation tables. Format notes: docs/OVERLAYS.md (verified against the game's loader
8000B214 / LzDecode 8000A16C / ApplyRelocs 80009FC8 and a RAM dump).
"""
import struct


def lz_decode(buf, pos, size_hint=None):
    """Decode the LZ stream at buf[pos:]. Returns (bytes, pos_after_end_marker)."""
    out = bytearray()
    n = len(buf)
    while pos < n:
        flags = buf[pos]; pos += 1
        for bit in range(7, -1, -1):
            if not (flags >> bit) & 1:
                out.append(buf[pos]); pos += 1
                continue
            b0 = buf[pos]; b1 = buf[pos + 1]
            dist = ((b0 >> 4) << 8) | b1
            if dist == 0:
                return bytes(out), pos + 2
            if b0 & 15:
                ln = (b0 & 15) + 1; pos += 2
            else:
                ln = buf[pos + 2] + 17; pos += 3
            src = len(out) - dist
            if src < 0:
                raise ValueError(f'bad distance {dist} at out {len(out):#x}')
            for k in range(ln):
                out.append(out[src + k])
    raise ValueError('no end marker')


def decompress_file(data):
    """Returns (type, decompressed bytes, offset of the byte after the LZ end marker)."""
    typ = data[0]
    size = struct.unpack('>I', data[0:4])[0] & 0xFFFFFF
    if typ not in (1, 2):
        raise ValueError(f'not a compressed file (type byte {typ:#x})')
    out, end = lz_decode(data, 4)
    if len(out) != size:
        raise ValueError(f'size mismatch: header {size:#x}, got {len(out):#x}')
    return typ, out, end


def path_for_id(fid):
    """Game file id -> disc path (8001BBF0): n = id >> 1, three base-26 letters; bit 0 = 'compressed'."""
    n = fid >> 1
    return f'{chr(65 + n // 676)}/{chr(65 + n // 26 % 26)}/{chr(65 + n % 26)}'


def id_for_path(p):
    a, b, c = [ord(x) - 65 for x in p.replace('\\', '/').split('/')[-3:]]
    return ((a * 676 + b * 26 + c) << 1) | 1


R13, R2 = 0x802DFA60, 0x802DF480  # the USA executable; use_small_data() sets the disc's own
TNAME = {0: 'ADDR32', 1: 'REL24', 2: 'ADDR16_HA', 3: 'ADDR16_LO', 8: 'EMB_SDA21', 9: 'REL32'}


def use_small_data(r13, r2):
    global R13, R2
    R13, R2 = r13, r2


def parse_relocs(data, lz_end):
    p = (lz_end + 7) & ~7
    rel = []
    while True:
        w0, w1 = struct.unpack_from('>II', data, p)
        p += 8
        t = w0 >> 24
        if t == 0xFF:
            break
        rel.append((t, w0 & 0x00FFFFFC, w1))
    return rel, p


def s16ok(v):
    v = (v + 0x8000) & 0xFFFFFFFF
    return v <= 0xFFFF


def apply_relocs(img, rel, base):
    img = bytearray(img)
    for t, off, val in rel:
        absf = bool(t & 4) or bool(val >> 31)
        t &= ~4
        P = base + off
        old = struct.unpack_from('>I', img, off)[0]
        S = val if absf else (val + base) & 0xFFFFFFFF
        if t == 0:
            new = S
        elif t == 1:
            new = (old & 0xFC000003) | ((S - P) & 0x03FFFFFC)
        elif t == 2:
            new = (old & 0xFFFF0000) | (((S + 0x8000) >> 16) & 0xFFFF)
        elif t == 3:
            new = (old & 0xFFFF0000) | (S & 0xFFFF)
        elif t == 8:
            if s16ok(val - R13):
                new = (old & 0xFFE00000) | 0x000D0000 | ((val - R13) & 0xFFFF)
            elif s16ok(val - R2):
                new = (old & 0xFFE00000) | 0x00020000 | ((val - R2) & 0xFFFF)
            elif s16ok(val):
                new = (old & 0xFFE00000) | (val & 0xFFFF)
            else:
                continue
        elif t == 9:
            new = (S - P) & 0xFFFFFFFF
        else:
            continue
        struct.pack_into('>I', img, off, new & 0xFFFFFFFF)
    return bytes(img)


# --- module images for the recompiler ------------------------------------------------------------

FIXED_BASE = 0x80400000


def is_absolute(rtype, value):
    """ApplyRelocs treats a value as absolute when the type has bit 2 set or the value has bit 31 set."""
    return bool(rtype & 4) or bool(value >> 31)


class ModuleImage:
    """A code module, duck-type compatible with dol.Dol for analyze.py / recomp.py.

    Relocatable modules are laid out at link base 0 with the relocations applied for base 0, so absolute
    HA/LO/SDA21 immediates are final and module-relative ones hold the module offset; `relmap` tells the
    recompiler which instructions need the run-time base. Fixed modules are absolute at `base`.
    """

    def __init__(self, tag, fid, data, fixed=False, base=FIXED_BASE):
        self.tag = tag
        self.fid = fid
        typ, img, lz_end = decompress_file(data)
        self.fixed = fixed
        self.relocatable = not fixed
        self.link_base = base if fixed else 0
        self.relocs = parse_relocs(data, lz_end)[0] if typ == 2 else []
        if fixed and self.relocs:
            raise ValueError(f'{tag}: fixed module with relocations')
        if not fixed and typ != 2:
            raise ValueError(f'{tag}: relocatable module is type {typ}')
        self.raw = bytes(img)
        self.image = apply_relocs(img, self.relocs, 0) if self.relocs else bytes(img)
        self.size = len(img)
        # relmap: instruction/data offset -> (kind, absolute, value)
        self.relmap = {}
        for t, off, val in self.relocs:
            kind = {0: 'ADDR32', 1: 'REL24', 2: 'HA', 3: 'LO', 8: 'SDA', 9: 'REL32'}.get(t & ~4)
            if kind:
                self.relmap[off] = (kind, is_absolute(t, val), val)
        self.data_sites = {o for o, (k, _, _) in self.relmap.items() if k in ('ADDR32', 'REL32')}
        end = len(self.image.rstrip(b'\0'))
        self.text_end = (end + 3) & ~3
        b = self.link_base
        self.entry = b + 8
        self.sections = [('.text', b + 8, self.image[8:self.text_end], True),
                         ('.image', b, self.image, False)]
        # entry stubs: consecutive 'b' words from +8
        self.stubs = []
        o = 8
        while o < self.text_end and (self.word(b + o) >> 26) == 18 and not self.word(b + o) & 3:
            self.stubs.append(b + o)
            o += 4

    def word(self, a):
        o = a - self.link_base
        return int.from_bytes(self.image[o:o + 4], 'big') if 0 <= o <= len(self.image) - 4 else None

    def text_sections(self):
        return [s for s in self.sections if s[3]]

    def data_sections(self):
        return [s for s in self.sections if not s[3]]

    def section_of(self, addr):
        for s in self.sections:
            if s[1] <= addr < s[1] + len(s[2]):
                return s
        return None

    def is_text(self, addr):
        return self.link_base + 8 <= addr < self.link_base + self.text_end

    def read32(self, addr):
        return self.word(addr)

    def patch_insns(self, insns):
        """Absolute REL24 targets (DOL / fixed module) cannot be decoded from the base-0 image."""
        for off, (kind, absolute, val) in self.relmap.items():
            if kind == 'REL24' and absolute and off in insns:
                insns[off].imm = val

    def ctor_dtor_targets(self):
        out = []
        for hdr in (0, 4):
            p = self.word(self.link_base + hdr)
            while p is not None and p and self.word(self.link_base + p if self.relocatable else p):
                f = self.word(self.link_base + p if self.relocatable else p)
                out.append(f)
                p += 4
        return out

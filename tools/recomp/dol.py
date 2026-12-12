"""DOL executable loader."""
import os
import struct
import sys

# r13 (the small data base) of the executable -> configuration folder under config/. Anything else: config itself,
# the USA disc. Not a hash of the file: a modified disc keeps its program's layout.
REGIONS = {0x80390A80: 'eu'}  # GFTP01, Europe


class Dol:
    def __init__(self, path, code_ranges=None):
        d = open(path, 'rb').read()
        offs = struct.unpack('>18I', d[0:0x48])
        addrs = struct.unpack('>18I', d[0x48:0x90])
        sizes = struct.unpack('>18I', d[0x90:0xD8])
        self.bss_addr, self.bss_size, self.entry = struct.unpack('>3I', d[0xD8:0xE4])
        self.sections = []  # (name, addr, bytes, is_text)
        for i in range(18):
            if sizes[i]:
                text = i < 7
                name = f'.text{i}' if text else f'.data{i - 7}'
                self.sections.append((name, addrs[i], d[offs[i]:offs[i] + sizes[i]], text))
        self._apply_code_ranges(code_ranges or os.path.join(self.config_dir(), 'code_ranges.txt'))

    def _apply_code_ranges(self, path):
        """Split text sections that also hold data. Mario Golf's linker put .ctors, .rodata, .data and
        .bss into the single text section after the code; config/code_ranges.txt lists the real code
        ranges (from __init_data's _rom_copy_info table) and the rest of each text section becomes data."""
        if not os.path.exists(path):
            return
        ranges = []
        for line in open(path):
            line = line.split('#')[0].split()
            if len(line) >= 2:
                ranges.append((int(line[0], 16), int(line[1], 16)))
        if not ranges:
            return
        out = []
        for name, addr, data, text in self.sections:
            if not text:
                out.append((name, addr, data, text))
                continue
            end = addr + len(data)
            cuts = sorted({addr, end} | {x for r in ranges for x in r if addr < x < end})
            for k, (a, b) in enumerate(zip(cuts, cuts[1:])):
                code = any(lo <= a and b <= hi for lo, hi in ranges)
                out.append((f'{name}.{k}' if len(cuts) > 2 else name, a, data[a - addr:b - addr], code))
        self.sections = out

    def config_dir(self):
        """The folder with hooks.txt, symbols, overlays.txt and code_ranges.txt for this executable."""
        root = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'config')
        return os.path.normpath(os.path.join(root, REGIONS.get(self.small_data()[0], '')))

    def small_data(self):
        """(r13, r2), from the lis/ori pairs in __start's register setup."""
        hi, out = {}, {}
        for a in range(self.entry, self.entry + 0x400, 4):
            w = self.read32(a)
            rd, ra = (w >> 21) & 31, (w >> 16) & 31
            if w >> 26 == 15 and ra == 0:
                hi[rd] = (w & 0xFFFF) << 16
            elif w >> 26 == 24 and ra == rd and rd in (2, 13) and rd in hi:
                out.setdefault(rd, hi[rd] | (w & 0xFFFF))
        return out.get(13, 0), out.get(2, 0)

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
        s = self.section_of(addr)
        return s is not None and s[3]

    def read32(self, addr):
        s = self.section_of(addr)
        if s is None:
            return None
        o = addr - s[1]
        if o + 4 > len(s[2]):
            return None
        return struct.unpack_from('>I', s[2], o)[0]


if __name__ == '__main__':  # dol.py <main.dol>: prints its configuration folder (config or config/<region>)
    region = REGIONS.get(Dol(sys.argv[1]).small_data()[0])
    print(f'config/{region}' if region else 'config')

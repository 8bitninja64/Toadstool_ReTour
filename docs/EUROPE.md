# The European disc (GFTP01)

Added 2026-12-12 for [issue 3](https://github.com/8bitninja64/Toadstool_ReTour/issues/3). The USA disc has English text
only, so the languages come from the European disc, which is a different executable: other addresses, some other
struct layouts, 27 code modules instead of 22.

## Facts
- main.dol sha256 830f9968f95888640e76c1cb72b827b2e0186559c17b48afb52c94af74813a48; code 0x80003100..0x800BD980;
  r13 0x80390A80, r2 0x80390460. Disc: 1459978240 bytes, CRC32 126a6db1.
- Fixed modules: D/F/V (= USA C/L/V, the match) and B/A/L (= B/U/C, the front end) at 0x80400000; only here: A/S/V
  (0x80500000), A/S/W (0x804B0000), A/S/X and A/S/Z (0x80400000). 21 relocatable ones. See config/eu/overlays.txt.
- 60 Hz: the program follows VIGetTvFormat and has the NTSC path; the runtime reports NTSC.
- Language word 0x80389028 (r13-0x7A58): 0 English, 1 French, 2 German, 3 Italian, 4 Spanish. GetMessage (0x80025158)
  adds 1725 x language to the message index in every bank. First value from OSGetLanguage (our `language` setting or
  the system locale), then the title screen's X selector; kept in the save, which wins over the setting.
- Struct changes: window 0x2FC -> 0x340 bytes (state +0x682, lines +0x818); player record stride 0x5204 -> 0x44E4
  (power shots +0x44E0, mulligans +0x44E1); text buffer 288 -> 384 bytes; text pool 832 -> 1088 nodes. SetMessage also
  shrinks text until it fits the window.
- Saves: `EUR/Card A` in the user folder.

## How the addresses were found
1. `tools/port/portmap.py` pairs functions of both programs by code with the addresses masked out, then lets the paired
   functions vote on every address they mention: 2773 of 2799 DOL functions, 1915 of 2224 C/L/V, 509 of 517 B/U/C.
2. `tools/port/port_config.py` writes config/eu/{hooks,symbols,sdk_symbols}.txt from the USA files and that map.
3. `tools/port/lookup.py` answers single addresses for the runtime's `region::Addr{usa, eur}` pairs. Struct offsets do
   not come out of the map: compare the two functions' disassembly.

`Dol.config_dir()` in tools/recomp/dol.py picks the configuration from the executable (r13), so the build scripts are
the same for both discs. analyze.py now starts a function at every pointer to a stack-frame prologue: one European
function is reached only through a pointer (the USA function list did not change).

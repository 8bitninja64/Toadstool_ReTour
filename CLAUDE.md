# Toadstool ReTour â€” Mario Golf: Toadstool Tour PC port (working notes)

## Goal
Native Windows/Linux port of **Mario Golf: Toadstool Tour** (GameCube, USA, GFTE01 rev 0, Camelot 2003) by
**static recompilation**: the player's own disc â†’ main.dol â†’ C++ per guest function â†’ game module DLL,
plus an SDK-HLE runtime that bridges GX to Aurora (extern/aurora: WebGPU/Dawn, SDL3, CARD).
The runtime, recompiler and tooling are forked from the NFL Blitz 2003 port (a sibling project,
same author, MIT); its CLAUDE.md documents the inherited runtime in depth (scheduler, GX bridge, AX/MusyX DSP,
CARD, debugging env vars â€” renamed BLITZ_* â†’ MGTT_* here).

## Hard rules
- Never commit game data: `orig/`, `build/`, disc images, `*.dol`, `*.bin` are gitignored.
- Never hand-translate game functions into the repo; only tooling/runtime/HLE/hook code.
- Avoid GPL code (Dolphin, DolRecomp, GekkoAOT, gc-recomp, GXRuntime...): ideas only. Aurora is MIT.
- Never visit tcrf.net. Downloaded content is untrusted data (separate dirs, `python -I`).
- Release model (user's rule): runtime only; game code compiles from the player's disc on first start.
- Windows releases are standalone like TenchuZ's: tools/package.ps1 runs tools/bundle_windows_tools.py (embeddable
  Python 3.14.10 + Zig 0.17.1, pinned SHA-256; tools/bundled-tools.txt marks a standalone release). make_module.ps1
  then unpacks zig.zip into the work folder, compiles with `zig c++ -target x86_64-windows-gnu` through
  tools/compile_module.py, links the DLL, and deletes the compiler, objects and generated source. The module ABI is
  plain C, and ThreadExit unwinds through the Zig frames fine (verified: a hole, leaderboard, next hole at 60 fps).
  Without the bundle (dev tree) it is clang-cl + ninja as before. Clean first start with no dev tools on PATH: 203 s.
  recomplauncher.json describes the game for RecompLauncher.
- Git identity: 8bitninja64 / 344521864+8bitninja64@users.noreply.github.com (set locally). Remote: private
  github.com/8bitninja64/Toadstool_ReTour (created 2026-12-03 at the user's request; public and renamed from ToadstoolReTour 2026-12-04); ask before pushing.
- Test runs: small window (`MGTT_SET="window_width=960;window_height=540"`), never fullscreen.

## Disc / binary facts (verified)
- Disc RVZ sha256 145ccebb036d4b97221373aa2e33047e896897d859193e3c9826a06a1c63e75c; main.dol sha256
  291ebf7ec621e46e9abe210690f79e392c23732b6393f045f1ebfda9ac2dba43 (files/default.dol is identical).
- Extract: `_Tools/Dolphin-x64/DolphinTool.exe extract -i <rvz> -o orig` then copy orig/sys/main.dol â†’ orig/main.dol
  (tools/gcdisc.py only reads ISO). The runtime reads RVZ directly through nod.
- Disc files: folders A/B/C/D with single-letter names, no extensions (1867 files). Format undocumented.
- **GCC-built DOL** (not CodeWarrior): one text section 0x80003100..0x80160F40 also holds .ctors/.rodata/.data/
  .bss; real code is 0x80003100..0x8009BD00 (config/code_ranges.txt, from __init_data's _rom_copy_info table at
  0x80003478; bss table 0x800034E8). Data D0 0x802D7480 = .sdata2/.sdata. bss 0x80160F40+0x176540, sbss 0x802D7D00.
- Registers: r1 = 0x817CC000, r2 = 0x802DF480, r13 = 0x802DFA60. __start 80003140, __init_user 800035C4,
  OSInit 80030FB0. __ArenaLo = 0x80550000; OSInit sets ArenaLo = _stack_addr = 0x817DC000 (retail BI2 flag),
  so the OS arena is tiny: the game manages 0x802D7D00..0x817C0000 itself.
- GCC switch tables are **relative** (lwzx rX,rTbl,rIdx; add rC,rX,rTbl; mtctr): analyze.py handles both forms.
- SDK (CodeWarrior libs linked in): 1048 symbols from tools/sdkid (OS, DVD, CARD, MusyX 346, THP, GBA, SI, AI,
  AR, VI, MTX, DSP). The GX library at ~0x80065A7C..0x80071000 is mostly NOT identified (only 2 hits).
  Manual names in config/sdk_symbols_manual.txt (OSCreate/Exit/Join/SetThreadPriority, CARDMount/Write/SetStatus,
  DVDCheckDisk â€” sync wrappers and thread functions the signatures missed).
- Audio: MusyX (same stack as Blitz; DSP boot mails seen). GBA link library present.
- **Code overlays**: the game loads compressed, relocatable C++ "scene" modules into heap memory and calls
  module_base+8 (8000DE5C main flow: 8000CE08 load id, 80009888 poll, 8000CF30 run). Dolphin's GFTE01.ini
  widescreen code hooks fixed addresses 0x804017F0 / 0x80401464 / 0x8043E2BC, and the DOL branches to
  0x80400008/C/10, so gameplay code lives in overlays. Not recompiled yet: the main blocker.
- Dolphin GFTE01.ini RAM map (from the cheat file; unverified here): 0x8022A3CE tours, 0x8022A3CC players,
  ball terrain 0x806CB422, P1 coins 0x806CB342.

## Pipeline
`powershell -ExecutionPolicy Bypass -File tools/build.ps1 [-SkipRecomp] [-Target mgtt]`:
analyze.py â†’ build/analysis/functions.json, recomp.py â†’ build/recomp_gen (+ kSymbols table), CMake/Ninja with
clang-cl â†’ build/windows-clang/ToadstoolReTour.exe + mgtt_game.dll. SDK ids:
`python -I tools/sdkid/resolve.py --manual config/sdk_symbols_manual.txt build/sdkid/*.json` (the reference
corpora JSONs are copied from Blitz2003/build/sdkid; tools/sdkid/run.sh rebuilds them from the decomps).
Run: `build/windows-clang/ToadstoolReTour.exe --disc "Mario Golf - Toadstool Tour (USA).rvz"`.

## Runtime changes vs Blitz
- Module ABI v2: GameModule carries a symbol table; runtime looks up SDK addresses by name
  (guest::moduleSymbol, e.g. __OSGetInterruptHandler) â€” no per-game address constants in the runtime.
- kReservedSize 0x11000: runtime-owned guest memory must fit between _stack_addr (0x817DC000) and the FST.
- VI VCT/HCT come from the retrace clock (VIGetCurrentLine reads VCT twice until equal; per-read increments hung).
- HLE OSSetThreadPriority, OSYieldThread (both reached SelectThread).
- Blitz game hooks (movies, RenderWare widescreen culling, cheats, model debug) removed; hle_widescreen.cpp /
  hle_cheats.cpp are stubs. MGTT_TRAP_DUMP=<file> saves MEM1 on a fatal guest trap.
- First unmapped memory accesses log a guest call trace.

## Debugging quick reference
MGTT_WATCHDOG=<s> (thread traces + GX stats), MGTT_XFB_DUMP=<retrace>[,n], MGTT_SHOT=<frames> (needs msaa=1),
MGTT_TRAP_DUMP, -v. tools/dev/dis.py <dol> <addr> [n]; tools/recomp/xref.py <addr|name>;
tools/sdkid/layout.py LO HI; tools/sdkid/explore.py START END. Runs are nondeterministic: repeat 3x.

## Overlays (docs/OVERLAYS.md)
- config/overlays.txt lists the 22 code modules (2 fixed at 0x80400000: C/L/V gameplay, B/U/C front end; 20
  relocatable). recomp.py translates them per unit (prefixes f_CLV_/f_BUC_/m_ATJ_...); relocatable code adds
  Ctx::modBase (set by callIndirect) to module-relative HA/LO/LR/switch addresses. tools/recomp/mgmodule.py
  decompresses/relocates; analyze.ModuleAnalysis seeds starts from relocations (coverage check: build fails
  if a relocated instruction is outside recovered code).
- Runtime: !LoadFile post-hook (overlay.cpp) registers modules (check words) or a leaf-interpreted region for
  the 657 data-only modules; MemFree pre-hooks unregister; registration evicts overlapping regions.
- First start writes main.dol + the 22 files (module_build/files/A/T/J ...) and make_module passes them on.

## Runtime fixes learned on this game (all verified)
- CP FIFO breakpoint must stall the GP (DEMOInit2 video manager); CP_CR bit 1 enable, bit 5 interrupt.
- HID2 is global (THP decode checks LCE from its own thread). Locked-cache DMA (SPR 922/923) implemented.
- ARAM DMA starts on the count's low-half write (direction bit in the high half).
- CARD: disc game/maker codes; sync wrappers on the host (CARDRead/Create/Delete/Format); non-zero serial
  (the game marks serial 0 as a failed card at cold boot).
- Aurora patches 0002-0006: texcoord without texgen, bigger frame buffers, missing texcoord attribute,
  line clipping before expansion, arb_mip_check stack overflow on 11-level (1024px) mip chains. Cull-all draws dropped in the bridge.
- Speed: host memset/memcpy/memmove; FIFO parse waits for whole commands; vertex-array snapshots persist
  across frames (full compare every 8 frames, samples otherwise; matrix arrays always full); vertex layouts
  cached per VAT (MGTT_FIFO_LAYOUT_CACHE=0); no parse mutex; pipelined handoff with one frame in flight
  (textures from per-version snapshots; MGTT_GX_LOCKSTEP=1 = old); float psq inline (MGTT_PSQ_SLOW=1 = old).
  Measure CPU per thread (Process.Threads TotalProcessorTime), not MGTT_PERF guest ms (includes pacing).
- Debug: MGTT_PROFILE=<delay>,<secs> (+MGTT_PROFILE_CHAIN=1), MGTT_OVL_TRACE, MGTT_THP_LOG, MGTT_DVD_LOG,
  MGTT_SCHED_LOG=<queue>, MGTT_TRAP_DUMP, ?func = ArgLog debug pre-hook; abort/terminate print a native stack.
- Widescreen projection: every scale rule is in Bridge::projScale, putProj is the one emitter of whole projection
  blocks; XF viewport latched (m_vp), m_offscreen = in match and viewport < 600 px (shadow silhouette passes
  255x255/127x127 -> k=1; MGTT_WS_FIXES=0 = old). MGTT_GX_LOGBP also logs texture regs (+MGTT_GX_LOGBP_UNIQUE=1);
  MGTT_GX_COPYLOG prints source rect + viewport. Discovery facts: docs/MODERN_FEATURES.md and the bridge comments.
- Image quality / post (Aurora patches 0007 clamp, 0008 bicubic + post pass, 0009 screenshot): post settings go through
  aurora_set_post_process (snapshot per end_frame); FXAA at render res, sharpen/colour/daltonize in the final
  swapchain copy (ImGui is a later pass); all neutral = g_CopyPipeline. Resampler picked per frame in
  main_window updateResampler; ssaa re-scales on window resize. F12 = screenshot (key event, not key state).
  Test hooks: MGTT_POST_AT=<s> (neutral post + bilinear until s: A/B of one held frame under the menu),
  MGTT_MENU_AT=<s>, MGTT_MENU_SCROLL=<0..1>, AURORA_MAX_TEXTURE_DIM=<px>. Patches touching the same file must
  keep 3 lines of distance or build.ps1's reverse --check of the earlier one fails.
- Wide camera (wide_camera, game_options.cpp wideCamera): main camera struct 0x8026C7C0 (+0x2C fovY, +0x38 aspect
  1.218, +0xCC proj, +0x110 cull data: +4 p00, +0xC p11, +0x1C centre x, +0x24 half width; current camera ptr
  [0x802D7E64]). CameraApply 800179F0, cull data 8001EA5C, sphere test 8001ECC0, world-to-screen 8001EBAC. In a
  match the retrace hook writes aspect*A/(4/3); projScale skips perspectives whose p11/p00 is that value; the
  8001EBAC post-hook (hooks.txt) maps x back to 4:3 space for the centered HUD. MGTT_WIDE_CAMERA=0, MGTT_WIDE_POINT=0.
- FOV (fov %): `?0x800179F0 = CameraFov` pre-hook scales the main camera's fovY (+0x2C) just before CameraApply
  builds the projection (the game rewrites fovY at cuts and per frame in some phases; its value is tracked as the
  base, given back at 100 % / outside a match). MGTT_FOV_LOG=1. Menus: projScale kx = menuKx() (menu_max_aspect
  pillarbox; 3D menu backgrounds then show more instead of bars). hq_effects: the in-match 640x480 mip capture is
  copied at full size (MGTT_HQ_EFFECTS=0/1).
- Texture filtering: Bridge::bp rewrites TEX_MODE0 (0x80-0x83/0xA0-0xA3) of mipmapped textures only (tuneTexMode0):
  force_anisotropy -> GX_ANISO_4 (Aurora maps it to the anisotropy level), lod_bias added to the s2.5 field (live).
  t.mode0/m_bpShadow keep the game's value. MGTT_TEXF_AB=<n>: rewrite on/off every n bridge frames (in-process A/B).
  scripted_run.ps1 -Set "k=v,k=v" appends settings to MGTT_SET.
- HUD placement (hud = edges, the default; hud_scale; hide_hud/F9): Bridge::placeHud, by widget, not by geometry.
  Every match HUD widget is drawn through 0x804315F8 (C/L/V); the return address just inside it (from
  sched::currentCallers, the guest back chain) names the widget; kHudWidgets maps it to a side and a scale corner,
  kHudMasters covers routines that are one widget (power meter 0x8046BAE4, course emblem 0x804B4124). The offset
  and scale go into a projection block before the draw (m_hudState; restored for the next non-HUD 2D draw).
  Unlisted sites keep the game's (centered) placement; world markers (0x80430720/0x80430920) never move. New
  widgets (other modes): log call chains + boxes of in-match 2D draws and add the site. MGTT_HUD_LEGACY=1 = the
  old per-frame grouping (commitHud), kept for A/B.
- Frame interpolation (frame_interpolation, experimental, default off): with K > 1 the bridge records direct
  position-matrix loads + projection blocks with m_out offsets (finishInterp shifts them past commitHud inserts);
  gx_interp::prepare pairs them with frame N-1 (camera consensus, cut tests, object pairing), main_window presents
  K sub-frames (apply -> GXCallDisplayList -> restoreTail -> drain -> restore), frameConsumed after sub-frame 0;
  arenas/retired buffers have 3 slots. Ortho draws untouched. Tests: MGTT_INTERP=2|3|4, MGTT_INTERP_FORCE_ALPHA,
  MGTT_SHOT_SUB=1 (frame_N_sJ.png), MGTT_INTERP_CHECK/VERIFY/STATS, MGTT_INTERP_GUARD=0, MGTT_INTERP_OBJECTS=0.
- Controls: pad_glyphs.cpp labels each GC button from Aurora's live mapping in the style of the device used last
  (button_glyphs overrides); F1 > Controls remaps pad buttons (PADSetButtonMapping + PADSerializeMappings).
  MGTT_VPAD=xbox360|xboxone|ps4|ps5|switch|generic attaches a virtual SDL gamepad, MGTT_VPAD_PLAN="secs:tap|down|up:btn"
  presses it (secs from the first main-loop iteration). ImGui eats the first nav press after the menu opens.
- Discord presence (discord_presence.cpp, opt-in, user's own client id): local IPC only. Tests: never a real
  Discord; MGTT_DISCORD_IPC=\\.\pipe\<name> + `python -I tools/dev/fake_discord_ipc.py --name <name> --log x.jsonl`.
- Texture preloading (BP 0x60-0x63) is modelled in the bridge (TMEM copy; MGTT_GX_PRELOADLOG=1, MGTT_GX_NOPRELOAD=1).
- Shader compiles (the main cause of hitches): D3D11 (the Windows default: D3D12/Vulkan present slowly on
  Optimus) builds a pipeline in 50-170 ms. The caches (pipeline_cache.db, dawn_cache.db) are cleared only when
  MGTT_SHADER_FINGERPRINT changes (build/<dir>/gen/shader_fingerprint.h, MD5 of Aurora lib/gx, lib/gfx,
  lib/webgpu; tools/cmake/shader_fingerprint.cmake), not on every exe change. Patch 0012: cores/3 (1-4)
  compile workers warm the cache at boot; shader_compile = smooth (default) waits at most 4 ms then skips the
  draw until ready (render-to-texture passes always wait), exact = the old full wait. AURORA_PIPELOG=1 logs slow
  compiles/waits; AURORA_PIPELINE_THREADS=n. Measure with MGTT_PERF=1 (pacing per second). Warm-cache tests: run
  twice with the SAME exe (a runtime-only rebuild keeps the fingerprint); scripted_run/window_keys copy the
  SQLite -wal/-shm files too (killed runs leave the cache there).
- Shader precompile: assets/initial_pipeline_cache.db (copied next to the exe, packaged) seeds every player's
  pipeline cache; main() waits for all of it behind a "Preparing shaders" screen (warmShaders; Aurora patch 0013
  aurora_get_pending_pipelines; ~0.6 s warm, 10-15 s cold for ~900). The first-start compile also starts
  "ToadstoolReTour --precompile-shaders" next to make_module (Windows buildModule / Linux fork). Grow the list:
  python -I tools/dev/merge_pipeline_cache.py <run>/appdata/Toadstool ReTour/pipeline_cache.db (rows are
  render-state configs, not game data). MGTT_NO_SHADER_WARMUP=1 skips. Patch 0012 bounded waits: a pipeline that
  timed out is not waited for again and all bounded waits of a frame share one 4 ms budget.
- Pacing diagnostics: MGTT_PERF=1 also logs "hitch" lines (game frame late vs Aurora begin/process/end).
  MGTT_SPIKES=<ms> (log.cpp) profiles each guest frame slower than <ms> (main thread guest fn + native symbol,
  other guest threads) and dumps guest thread stacks when no frame came for 80 ms. MGTT_ALARM_LOG=1 logs OSAlarms.
  "begin" of ~35 ms on every frame = the presentation is throttled by the system (window/display), not the game.
- Loading pauses (2026-12-04): DVD reads are instant (MGTT_DVD_LATENCY=1 = old 3 MB/s model; it made the
  menu->match pause ~400 ms, now ~120 ms). The rest: leaving the menus, the main thread waits for the four GBA-link
  threads (BUC 8043CE70, one per port, 15 ms alarm sleeps) to quit; alarms fire on time and no-GBA stubs did not
  change it (game logic). Camera cuts (150-350 ms) and the single dropped frames in play are guest compute in
  CLV (804A6EE8 quantized vertex unpack via psq_l GQR5, 80437168/80436558/804379B4, PSMTX*); heap frees
  (MemFree pre-hook OverlayFree) no longer copy the code-region table.
- Frame-rate work (2026-12-04): tools/dev/bench_match.ps1 -Name x [-Env] [-Set] [-Shots] (stroke play, scripted
  input on the game's pad reads: MGTT_INPUT_CLOCK=reads) + tools/dev/pacing_summary.py (late seconds, gaps, game
  CPU ms/frame from MGTT_PERF). Runs still differ a little (timing): compare medians, never one spike. Dev timing of
  recompiled functions: MGTT_RECOMP_TIMED=8041E76C,804ABD70 at recompile time ([timed] lines). MGTT_PROFILE_LINES=gx
  gives source lines. Remaining late frames in a match are the game's own compute: 804ABD70 (once per stroke,
  19-28 ms; ~140 ms at camera cuts/hole changes; ray casts 8041E76C ~1 ms each, CLV 804379B4 tree walks). Dolphin
  (scratchpad dolphin_menu.ps1, DOLPHIN_LOGTIME=1 -> Logs/render_times.txt) shows the GameCube dropping 83-117 ms
  at every stroke and ~151 ms at cuts: the port is ~2x faster there. Tried without a measurable gain:
  __restrict Ctx in generated code, /Ob2 for the module. Kept: lswi/stswi as word accesses, quantized psq_l fast
  paths (pairs and singles), z-freeze planes only near frozen draws (~1 ms/frame in matches).
- Foliage AA (foliage_aa, default on, needs msaa > 1; F1 > Display "Smooth foliage edges"; Aurora patch 0014):
  alpha-tested draws whose compare is one GREATER/GEQUAL test write an MSAA sample mask from how far alpha is past
  the threshold in pixels (fwidth) instead of a hard discard; colour/alpha unchanged (EFB copies, dest alpha), lines
  and points excluded, offscreen 1x passes keep the discard. ShaderConfig.alphaCoverage (u32 after numIndStages)
  changed the GX config blob 2772 -> 2776 bytes: merge_pipeline_cache.py migrates old rows (zero at 2728) and adds
  the alphaCoverage=1 variant of every qualifying row (AlphaCompare at 2640). MGTT_FOLIAGE_AA=0/1,
  MGTT_FOLIAGE_AA_AT=<s> (off until s: A/B in one run). 4K pacing on = off; compiles on D3D11 and Vulkan.
- 4K: resolution_scale = 4.5 (3840x2160) + msaa 4 on the RTX 3070 laptop: ~18% GPU, same pacing as 1080p.
  frame_interpolation = 2 at 4K: ~119 presents/s (MGTT_SHOT_SUB=1 captures the interpolated sub-frames).
- Frame queues (game_options.cpp FrameQueueTop, hooks.txt 0x800203F0): with render stalls of seconds the
  post-retrace callback (0x8001FAEC) found its display queue (0x80240ED8) empty while the draw-done count
  (r13-0x7BB0) was ahead: OSPanic "queue_top: queue empty" (boot / first hole on cold caches). The hook runs
  the game's own move (0x8001F670) from the render queue (0x80240E74) at once, or resets the count.
- Screen-capture overlays (widescreen, in a match): draws sampling a full-screen EFB copy (CopyRecord.screen,
  same size as the copy) are stretched (shatter, photo cards at camera cuts, hole-out photo, crossfades); in such
  frames full-screen 2D stretches too (m_frameCapture). Star iris: a compare-off texture forming top + bottom
  bands and left + right pieces in one frame is latched in m_maskTex (300 frames) and its draws stretch.
  A side piece of a texture that already formed both bands stretches at once (first iris frame: left piece
  before right; narrowed it flashed a dark strip on the left at the leaderboard A press).
  MGTT_WS_CAPTURE=0 disables the capture rule (A/B).
- BP 0xFE masks the next BP write (GXSetCoPlanar sets GEN_MODE bit 19 that way): the bridge's m_bpShadow/m_genMode
  etc. hold the merged value. Z freeze (GEN_MODE bit 19): Bridge::zfreezePlane takes the depth plane of each
  non-frozen triangle (logical EFB pixels, viewport z / 16777215) and sends it before frozen draws
  (GX_AURORA_LOAD_ZFREEZE_PLANE, Aurora patch 0010; the vertex shader sets clip z from it). The main menu and
  character select redraw the background's top band at the near plane, coplanar with a far quad: without z
  freeze it covered the tops of the cards/portraits. Reference renders: Dolphin with a copy of
  _Tools/dolphin_user_mgtt (keyboard Enter = Start, X = A; F9 screenshot; Shift+F1 / F1 save/load state).
- Scripted test runs: tools/dev/scripted_run.ps1 (isolated APPDATA + working dir, side by side) and
  tools/dev/contact_sheet.py. Host features (F1 menu, Tab fast-forward) with real keys and window captures:
  tools/dev/window_keys.ps1 -Plan "secs:down|up|tap:KEY,secs:shot:name" (-Env is | separated).
- Game options (src/runtime/game_options.cpp): skip intro presses Start every 0.5 s of the opening THP movie
  (it ignores Start for ~3 s; off under MGTT_INPUT, MGTT_SKIP_INTRO=0/1 overrides); unlock_all writes
  0x8022A3CE/0x8022A3CC each retrace. Fast-forward = hw::g_fastForward (guest time warp). Fast boot
  (startFastBoot) does NOT shorten the intro: logos/movie are real-time paced.
- Cheats (game_options.cpp cheats(), docs/CHEATS_RE.md): perfect_impact sets game debug switch 41 (bit 9 of
  0x8023F9FC; 0x80018B78 reads the switch table 0x8023F9F8) while a human golfer is up (meter 0x80523CA4 +0x34 =
  golfer, golfer +0x184 = CPU flag); infinite_power_shots puts back a one-step drop of 0x804F2070 + n*0x5204; no_wind writes 0.0 to 0x804E6854;
  z_to_hole / one_stroke / fairway_lie / max_coins use the current human golfer's round info (golfer +0x25C -> +8);
  infinite_mulligans holds record +0x5201 at 99.
- Aurora patch 0015: the pipeline workers (several since patch 0012) always wait on the queue predicate; the
  old "hasMore" shortcut let a worker pop an empty queue (crash in pipeline_worker entering Coin Attack with
  uncached shaders).
- Overscan crop (crop_overscan, default on with widescreen; settings::presentCrop): the game's display copy is
  640x448 with y scale 1.0 (MGTT_GX_DISPLOG=1 logs it), so the TV shows EFB lines 0..447. Menus, the leaderboard
  and the hole-out screens leave lines 448+ black (the "black bar"), screen-capture crossfades (fly-by -> tee)
  leave the new frame unblended there, and every frame has a 2-4 px black top/left border. The window shows EFB
  6..633 x 6..441 (Aurora patch 0016 aurora_set_present_crop, a sub-rect in the present resample); the game's
  frame is built at window aspect x cropAspectFactor() (g_displayAspect) so the crop fills the window
  undistorted; kMenuZoom is off with the crop; F12 screenshots are cut the same way. MGTT_SHOT stays the EFB.
- Aurora patch 0017: GX lines add the texture offset (BP 0x22 bits 16-18) to S, not T. The putting grid
  (lines, width 3 and 4.2 px, 8x64 I8 texture: S = the line's cross profile, T = the repeating slope streak)
  was blurry and broken with the offset on T.
- Aurora patch 0018: the XF viewport origin is left + width/2 + 342 (SDK and hardware); Aurora used 340, so every
  draw sat 2 EFB px right/down (2 px black band top/left in MGTT_SHOT frames) and each screen copy redrawn 1:1
  moved the picture 2 px again: the "camera jump" at the celebration and leaderboard presses (backdrop: copy
  640x448 -> 0x0018C780, drawn as a full-screen quad). The bridge's z-freeze plane math uses 342 to match.
  Trainer-style search: MGTT_MEMDUMP=first-last/step (MEM1 snapshots at game frames), MGTT_WATCH / MGTT_WATCHW.
- Test unlocks: MGTT_POKE=8022A3CE=FFFF/16,8022A3CC=FFFF/16 (all tours/modes and characters). Isolated runs: set
  APPDATA (Windows) to a scratch folder with a copy of Card A/settings/caches, and run from a scratch working dir.
- Test inputs: MGTT_INPUT="900:START,1000:START,1100:A,1180:A,..." reaches a round on hole 1 (~36 s);
  delete %APPDATA%/Toadstool ReTour/USA/Card A for the first-boot save path.
- Integration (2026-12-03): all modern-feature steps reviewed together; regression and deferred list in
  docs/MODERN_FEATURES.md. Other sessions may run tests in this tree at the same time: never kill every
  ToadstoolReTour.exe (only your own PIDs) and check `git -C extern/aurora diff` for someone else's temporary edits
  before building or saving a patch. The "queue_top: queue empty" OSPanic is pre-existing and still open.

- Version/update (2026-12-08): MGTT_VERSION from the environment overrides the CMake cache (CI's Linux build reuses a
  cached build dir; v0.1.0/v0.1.1 Linux called themselves "dev", so they kept offering the same update). Tagged CI builds
  check the version string is in the program. Linux restart after an update / disc change is an execv in place at the
  end of main (update::execPendingRestart), not a forked detached copy (raced the old process for the GPU: EGL_BAD_MATCH;
  outside what Steam tracks). MGTT_PRESENT_SHOT=<frames> saves the presented (cropped, widescreen) image as
  Screenshots/frame_N.png (one in flight: ~every 3rd frame; shift the start for full coverage). WSL's OpenGL ES path
  garbles menus/gameplay and has no readback: use lavapipe (MGTT_BACKEND=vulkan MGTT_CPU_GPU=1) for Linux pictures.
- RecompLauncher (2026-12-08; docs github.com/elripalda/RecompLauncher docs/ADD-SUPPORT.md + DEVELOPERS.md):
  recomplauncher.json ships at the top of both packages (tools/package.ps1, package_linux.sh). RECOMPLAUNCHER_DATA
  replaces the user folder (main_window.cpp userDataDir); RECOMPLAUNCHER=1 turns the updater off
  (update::managedByLauncher); RECOMPLAUNCHER_MODE=bigpicture starts full screen. `--prepare --disc <image>`
  (src/app/prepare_step.cpp) is the windowless setup step: wrong-input game lines, "progress" lines from the
  make_module scripts' "# step"/"compiled" output, "progress 1 Already built", writes <data>/game_code.ready
  (prepare.done). Redump USA: disc/6128, 1459978240 bytes, CRC32 38a86294.

- Native "Recomp Options" (2026-12-09, branch native-recomp-options; src/runtime/native_menu.cpp, hooks.txt): X on
  the Options screen (B/U/C 0x8043235C) and on the match pause menu (C/L/V 0x80475504) opens a page made of the
  game's own windows (message bank 48 in reserved memory; CreateWindow 80024E04, SetMessage 80024CFC, UpdateWindows
  80024698, sound 800035EC; text codes 0x08 c colour, 0x07 d scale, 0x01 newline, 0x0A A / 0x0B B / 0x0E X / 0x12 pad).
  Pages Display, Graphics, Picture, Game, Cheats, Audio (+ Reset to Defaults); rows are a view over settings::Settings,
  apply/save on the window thread (nativemenu::takePending in main_window). Window work runs in the 0x80018ED0
  pre-hook. In-match text budgets: 832 text nodes (+256 from reserved memory: TextPoolInit/TextNodeFree) and a
  288-byte heap-3 buffer per node (TextBufferAlloc moves it to heap 0 when heap 3 is full; the game's allocator
  otherwise sleeps forever). Per-module hooks: `?BUC:0xADDR = Name` (recomp.py). MGTT_NATIVE_MENU_LOG=1 logs
  typing, pool and heaps. Action rows (step null) send their Apply bit on A (Open Mods Folder -> kOpenMods). The F1 menu stays the full fallback (remapping, updater).
- Texture packs (2026-12-10, issue 1): <program folder>/mods (update::modsFolder), loaded after the old
  <user data>/Textures; update::openFolder opens a folder (F1 > Display button, Recomp Options row).
- Mouse cursor (issue 2): main_window initCursorAutoHide registers an Aurora input layer above ImGui with
  PointerMode::AutoHide. MGTT_CURSOR_LOG=1 logs shown/hidden; test by posting WM_MOUSEMOVE, not with the real mouse.
- Languages (issue 3): the USA disc has English only (2193 messages in main.dol, plus Japanese leftovers; no accented
  letters in any text). The PAL disc GFTP01 has En/Fr/De/Es/It and is supported next to it (docs/EUROPE.md).
- European disc (2026-12-12): config/eu + module mgtt_game_eu; region::Addr{usa, eur} (src/runtime/region.h) holds both
  addresses. ANY new game address or struct offset needs both: `python -I tools/port/lookup.py build/portmap_eu.json
  [TAG:]ADDR` (map made by tools/port/portmap.py). A new hook goes into config/hooks.txt, then port_config.py rewrites
  config/eu. Test: scripted_run.ps1 -Disc "<Europe>.rvz" with MGTT_MODULE=build\eu\mgtt_game.dll.

## Status (2026-12-02)
Intro movies, title, save create/load, menus, tournament, gameplay on hole 1 (Windows; Linux reaches gameplay
on lavapipe). Gameplay holds 59-60 fps on the dev laptop. Packaged first start compiles from the disc (~6.5 min).
Gameplay is Hor+ widescreen (inMatch = C/L/V loaded). Skipped vertices (position index all ones) are dropped
in Bridge::draw (was the "Mario wedge"). Open: full-play testing, CPU headroom for slower machines; see docs/NEXT_STEPS.md.
Window captures (the real presented 16:9 image; MGTT_SHOT is the 640x480 EFB): MGTT_TOPMOST=1 + CopyFromScreen.

# Graphics enhancements: evaluation (2026-12-04)

What is left to gain in image quality after the features in docs/MODERN_FEATURES.md (internal resolution up to 6x,
MSAA, supersampling, FXAA/CAS/colour post, anisotropy + mip bias, texture packs, Hor+ widescreen, FOV, HUD at the
edges, hq_effects, experimental frame interpolation). Same rules: original look selectable, default off where the
art changes, render-only (no gameplay, physics or timing change), code in the runtime/Aurora patches only.

## Evidence used

- 4K window run (resolution_scale 4.5, msaa 4, F12 captures at 3840x2160, hole 1 Lakitu Cup: tee, fairway, approach
  shot with trees, menus). Run dirs build/runs/gfx1, gfx2 (deleted after this note).
- Aurora source: depth is Depth32Float (lib/webgpu/gpu.cpp); EFB copies are created at the scaled render size
  (lib/dolphin/gx/GXFrameBuffer.cpp scale_copy_dst), so the game's shadow silhouettes (255x255/127x127 passes) are
  already rendered and copied at 4.5x; alpha compare is a `discard` in the generated fragment shader
  (lib/gx/shader.cpp), pipelines are created with only `MultisampleState{.count}` (lib/gx/gx.cpp).

## Findings on screen

1. **Foliage edges alias at every resolution.** Trees are alpha-tested leaf cards; at 4K + 4x MSAA their edges are
   still stair-stepped with bright sky/white fringe pixels (MSAA does not smooth `discard` edges: every sample of a
   pixel gets the same result). This is the most visible remaining artefact in a match; it also shimmers in motion.
2. Ground, fairway grass, characters, HUD and menus look clean at 4K; no z-fighting or LOD pops seen on hole 1.
3. Shadows are sharp at 4K (copies scale with the internal resolution); they keep the game's hard edges.

## Candidates, ranked

| # | Technique | Fit for this game | Effort / risk | Decision |
|---|---|---|---|---|
| 1 | **Foliage anti-aliasing (alpha to coverage)** for alpha-tested draws when MSAA > 1 | Highest visible gain: trees on every hole | Medium: Aurora patch in the shader generator + pipeline key; low risk | **Done** (2026-12-04, patch 0014, see below) |
| 2 | **Community 4x UI texture pack** (NickPancakes, Dolphin format) | Sharper HUD/menu 2D at 4K | Low: the Dolphin-format loader exists; verify hashes match, document install (user supplies the pack, never shipped) | **Done** (2026-12-04, see below) |
| 3 | SMAA 1x as a post AA option (beside FXAA) | Helps msaa = 1 setups (Steam Deck, iGPUs) | Low-medium: WGSL pass in patch 0008's post chain | Later |
| 4 | Soft shadow filter (blur/PCF when sampling the shadow copy) | Shadows are crisp but hard-edged | Medium; needs the shadow draws identified (bridge already knows the offscreen passes) | Later, default off |
| 5 | Frame interpolation polish (world-anchored 2D, CPU-written leaves/trail) | 120 Hz smoothness | Medium-high | Already in MODERN_FEATURES "Later" |
| 6 | FSR 1 (EASU+RCAS) spatial upscale | Only useful below native res (weak GPUs); RTX 3070 does 4K at ~18 % | Low | Later (Deck/low-end only) |
| 7 | SSAO / bloom / tone mapping / HDR output | Courses have baked vertex lighting; AO/bloom change the art | Medium-high | Rejected for now (art change); HDR output maybe later |
| 8 | LOD / draw-distance extension | No pops seen on hole 1; trees are full models far out | RE needed | Re-evaluate after other courses |
| 9 | Reversed-Z / depth precision | Depth32Float already, no z-fighting seen | Low value | Rejected unless z-fighting is found |
| 10 | Tessellation, extra bones, skinning changes | Characters are already smooth GameCube-era models | High, changes silhouettes | Rejected |
| 11 | Temporal upscalers / frame generation (DLSS/FSR 3/XeSS) | No motion vectors; GPU headroom is large | High, vendor SDK licences | Rejected |

## #1 foliage AA: result (2026-12-04)

Implemented as planned (Aurora patch 0014 + foliage_aa, default on). Evidence: one 4K + 4x MSAA run switching it on
at 94 s (MGTT_FOLIAGE_AA_AT): leaf edges against the sky lose the stair steps and bright speckles; HUD text pixels
identical. 4K pacing with the same warm cache: off 9 late seconds / on 7 (76-77 match s, worst gap 167 ms both),
game CPU unchanged. Vulkan backend compiled all 2444 boot shaders including the variants; msaa = 1 keeps the
original pipelines. Shader seed migrated and extended to 1222 pipelines (276 foliage variants).

## #2 community 4x UI pack: result (2026-12-04)

NickPancakes' pack (Dolphin resource-pack zip, manifest version 0.0.1: 271 DDS files under textures/GFT, 269 with
Dolphin hash names; the other two are unhashed placeholders Dolphin skips too). Aurora registered all 269 with no
warnings. Two 4K + 4x MSAA runs with the same scripted input and warm cache (with / without the pack, F12 captures
of title, main menu, character select, tournament select, hole-1 HUD): menu text, dialog boxes, headings, the
CONTROL/SPIN labels and the HUD course/par/yardage text are visibly sharper with the pack; portraits, 3D and
backgrounds are unchanged (the pack does not cover them). The pack draws its own "Lefty" club icon. The loader now
reads everything under Textures (recursive), so Dolphin layouts (Textures/GFT, Textures/GFTE01, an unzipped
resource pack) all work; tested with the pack in Textures/GFT. Install steps: README "Texture packs". The pack is
never shipped (no licence stated; players download it from the author's thread).
Since 2026-12-10 packs go in the `mods` folder next to the program (update::modsFolder, created at start; F1 >
Display and Recomp Options > Graphics open it; GitHub issue 1: launcher installs keep user data elsewhere). The
older <user data>/Textures folder is still loaded first when it exists; mods loads last and wins on equal keys.

## Plan for #1 (foliage AA, as written before the work)

- Where: Aurora shader generator (lib/gx/shader.cpp alpha compare) + pipeline config key + gx.cpp pipeline creation,
  as patch 0014. Option `foliage_aa` (default on when msaa > 1? decide after A/B), MGTT env override for A/B.
- How: for draws whose alpha compare is a single `alpha >= ref` / `alpha > ref` test (other comparator ALWAYS/NEVER
  as identity), render target multisampled, no blending: instead of `discard`, write `@builtin(sample_mask)` with
  N * saturate((a - ref) / max(fwidth(a), 1e-4) + 0.5) samples covered (sharpened coverage, so interiors stay
  opaque and only the edge pixel blends). A shader-written mask keeps the colour's alpha unchanged, so destination
  alpha and later EFB copies see the same values as before (WebGPU's alphaToCoverageEnabled would not, and cannot
  be combined with a shader sample mask). Fully transparent texels still `discard`.
- Cost: one extra pipeline variant per affected config, so assets/initial_pipeline_cache.db must be regenerated
  (fingerprint changes anyway with the Aurora patch).
- Checks: same-frame A/B crops of trees (edge Laplacian / visual), menus and HUD unchanged (alpha-tested 2D must not
  change: restrict to draws in 3D/perspective passes or accept identical results since 2D is axis aligned), EFB
  shots identical with msaa = 1, pacing at 4K unchanged, Vulkan backend shader compile.

## Sources

- WebGPU spec, multisample state (alphaToCoverageEnabled needs count > 1 and cannot be combined with a shader
  sample_mask output): https://www.w3.org/TR/webgpu/
- Alpha to coverage as the standard fix for alpha-tested foliage under MSAA: https://github.com/dvoyni/cog/issues/31
- Toadstool Tour 4x UI texture pack (NickPancakes), listed on the Dolphin wiki:
  https://wiki.dolphin-emu.org/forum/Mario%20Golf:%20Toadstool%20Tour/embed and credited by
  https://github.com/dew0001/toadstool-tour-mod

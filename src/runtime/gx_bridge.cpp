#include "gx_bridge.h"

#include "gx_fifo.h"
#include "gx_interp.h"
#include "hw.h"
#include "log.h"
#include "memory.h"
#include "guest_sched.h"
#include "region.h"
#include "settings.h"
#include "widescreen.h"

#include <dolphin/gx/GXAurora.h>
#include <dolphin/gx/GXCommandList.h>
#include <dolphin/gx/GXTexture.h>
#define XXH_STATIC_LINKING_ONLY
#include <xxhash.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <algorithm>

namespace gxbridge {

namespace {

uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
uint32_t field(uint32_t v, int bits, int shift) { return (v >> shift) & ((1u << bits) - 1); }

// Texture filtering (BP TEX_MODE0, 0x80-0x83 / 0xA0-0xA3) for mipmapped textures only: min filter
// bits 5-7 = 1, 2, 5, 6 (*_MIP_*). Textures without mips (HUD, fonts, EFB copies) are never touched.
// - force_anisotropy: max_aniso (bits 19-20) -> GX_ANISO_4, which Aurora maps to the anisotropy setting.
//   The game itself asks for ANISO_4 on some in-match textures and ANISO_1 on the rest.
// - lod_bias: added to the s2.5 lod_bias field (bits 9-16; the game writes 0 everywhere), which Aurora
//   passes to textureSampleBias. Negative = sharper.
// MGTT_TEXF_AB=<frames>: debug A/B, the rewrite is on for <frames> bridge frames, then off as long, etc.
uint32_t tuneTexMode0(uint32_t v, uint64_t frame) {
  const uint32_t minf = field(v, 3, 5);
  if (minf != 1 && minf != 2 && minf != 5 && minf != 6) return v;
  static const int ab = getenv("MGTT_TEXF_AB") ? atoi(getenv("MGTT_TEXF_AB")) : 0;
  if (ab > 0 && (frame / (uint64_t)ab) % 2 == 1) return v;
  const settings::Settings& st = settings::get();
  if (st.forceAnisotropy && st.anisotropy > 1) v = (v & ~(3u << 19)) | (2u << 19);
  const int add = (int)lroundf(st.lodBias * 32.0f);
  if (add != 0) {
    int b = (int)(int8_t)field(v, 8, 9) + add;
    b = b < -128 ? -128 : b > 127 ? 127 : b;
    v = (v & ~(0xFFu << 9)) | ((uint32_t)(uint8_t)b << 9);
  }
  return v;
}

uint8_t* hostPhys(uint32_t phys) { return guest::g_mem + (phys & guest::kMemMask); }

// Copies of guest memory for the frame being built. Aurora reads vertex arrays and TLUTs when it
// processes the frame, after the game may have reused that memory (it does: skinned vertices
// and palettes change between draws), while the hardware reads them when the GP executes the
// command. Blocks stay valid until Aurora has consumed the frame.
class Arena {
public:
  uint8_t* copy(const uint8_t* src, size_t size) {
    size_t aligned = (size + 31) & ~size_t(31);
    if (m_block >= m_blocks.size() || m_used + aligned > m_blocks[m_block].size) {
      if (m_block < m_blocks.size()) m_block++;
      while (m_block < m_blocks.size() && m_blocks[m_block].size < aligned) m_block++;
      if (m_block >= m_blocks.size()) {
        size_t n = aligned > kBlock ? aligned : kBlock;
        m_blocks.push_back({std::make_unique<uint8_t[]>(n), n});
        m_block = m_blocks.size() - 1;
      }
      m_used = 0;
    }
    uint8_t* p = m_blocks[m_block].data.get() + m_used;
    memcpy(p, src, size);
    m_used += aligned;
    return p;
  }
  void reset() { m_block = 0, m_used = 0; }

private:
  static constexpr size_t kBlock = 8 << 20;
  struct Block {
    std::unique_ptr<uint8_t[]> data;
    size_t size;
  };
  std::vector<Block> m_blocks;
  size_t m_block = 0, m_used = 0;
};

class Bridge final : public gxfifo::Sink {
public:
  void command(const uint8_t* p, uint32_t size) override;

  // Frame handoff (guest thread <-> Aurora thread).
  std::mutex mutex;
  std::condition_variable cv;
  std::vector<uint8_t> ready;
  bool hasReady = false;
  bool consumed = true;
  bool shutdown = false;
  // Frame interpolation (gx_interp.h): the matrix/projection records of the frame in `ready`.
  gxinterp::FrameMeta readyMeta;
  std::atomic<bool> interpWanted{false};  // set by the app (interpolation active); latched per frame

private:
  std::vector<uint8_t> m_out;

  // Output helpers (big-endian, as Aurora's reader expects).
  void put8(uint32_t v) { m_out.push_back((uint8_t)v); }
  void put16(uint32_t v) {
    put8(v >> 8);
    put8(v);
  }
  void put32(uint32_t v) {
    put16(v >> 16);
    put16(v);
  }
  void put64(uint64_t v) {
    put32((uint32_t)(v >> 32));
    put32((uint32_t)v);
  }
  void putRaw(const uint8_t* p, uint32_t n) { m_out.insert(m_out.end(), p, p + n); }
  void aurora(uint16_t sub) {
    put8(GX_AURORA);
    put16(sub);
  }

  void bp(uint32_t v, const uint8_t* raw);
  void xf(const uint8_t* p, uint32_t size);
  uint32_t m_projType = 0;  // last XF 0x1026 (0 perspective, 1 orthographic)
  // Frame interpolation records (only while m_interpOn): matrix loads / projection blocks with their
  // offsets in m_out, the record live in each matrix row, and the commitHud insertion points.
  gxinterp::FrameMeta m_meta;
  int16_t m_liveRec[64] = {};  // -1 filled at every frame end (only read while m_interpOn)
  bool m_interpOn = false, m_interpBad = false;
  std::vector<size_t> m_hudIns;
  static inline const bool kInterpVerify = getenv("MGTT_INTERP_VERIFY") != nullptr;
  void recordMtx(const uint8_t* p, uint32_t first, uint32_t count);
  void recordProj(size_t start);
  void noteDraw(const uint8_t* p, uint32_t count, const gxfifo::Attr* attrs, uint32_t stride);
  void finishInterp();
  // Widescreen with centered 2D: full-screen 2D draws (fades, flashes, clears) still cover the
  // whole screen. Needs the guest's position matrices and unpatched projection.
  uint32_t m_xfMtx[0x100] = {};  // XF matrix memory 0x000-0x0FF (position/texture matrices)
  uint32_t m_proj[7] = {};       // XF 0x1020-0x1026 as the game wrote them
  uint32_t m_mtxIdxA = 0;        // XF 0x1018
  bool m_frameHas3d = false;     // a perspective draw happened earlier in this frame
  bool m_frameCapture = false;   // a screen capture was drawn earlier in this frame (samplesScreenCapture)
  // Mask textures (the star iris): texture address -> last bridge frame an edge bar used it. Every
  // compare-off 2D draw with such a texture is stretched, so the quad and its bars scale together.
  std::unordered_map<uint32_t, uint64_t> m_maskTex;
  std::unordered_map<uint32_t, uint8_t> m_maskEdges;  // this frame: texture -> edges its pieces covered
  bool m_menuMode = false;       // this frame is a front-end menu to stretch (latched per frame)
  // Menu art keeps out of the top/bottom ~12 lines (TV overscan); without the overscan crop
  // (settings::presentCrop) this zoom fills those bars.
  static constexpr float kMenuZoom = 1.05f;
  bool isFullScreen2d(const uint8_t* p, uint32_t count, const gxfifo::Attr* attrs, uint32_t vat);
  bool samplesScreenCapture() const;
  // Projection scaling: every widescreen rule lives in projScale, and putProj is the only emitter of
  // a whole projection block (XF 0x1020-0x1026) that the bridge makes up itself.
  uint32_t m_vp[6] = {};     // XF 0x101A-0x101F as the game wrote them (scale x/y/z, offset x/y/z)
  bool m_offscreen = false;  // in a match with a viewport narrower than the screen (render to texture)
  bool m_inMatch = false;    // widescreen::inMatch(), latched per frame in endFrame
  float m_projKx = 1.0f, m_projKy = 1.0f;  // scale emitted with the current projection
  void updateOffscreen();
  void projScale(uint32_t type, float& kx, float& ky) const;
  bool isWideCamera() const;
  void putProj(float kx, float ky);
  // In-match HUD placement by widget (hud = edges, hud_scale, hidden HUD): see hudWidget / placeHud.
  struct HudState {
    bool on = false;  // a HUD projection (not the game's own) is in effect
    float ax = 1, bx = 0, ay = 1, by = 0;
  } m_hudState;
  void placeHud(const uint8_t* p);
  static float menuKx();  // menu pillarbox on ultrawide screens (menu_max_aspect)
  void cp(uint8_t reg, uint32_t v, const uint8_t* raw);
  void draw(const uint8_t* p, uint32_t size);
  void indexedXf(const uint8_t* p);
  void endFrame();

  // In-match HUD placement (hud = edges, hud_scale, hidden HUD): every in-match 2D draw of a frame with
  // 3D is recorded with its byte range in m_out and its box in the game's NDC. At the end of the frame
  // the records are grouped (boxes that touch), each group gets an anchor, and projection blocks are
  // inserted into m_out around runs of draws that move: the moved projection before, the one in effect
  // after. Nothing is inserted when no record moves (hud = centered: the stream is unchanged).
  struct HudRec {
    size_t start, end;      // bytes in m_out (start before the draw's texture loads)
    float x0, x1, y0, y1;   // NDC box under the game's own projection
    uint32_t proj[7];       // the game's projection at the draw
    float kx, ky;           // the scale emitted with it (projScale)
    uint32_t seq0, seq1, drawIdx, count, tex, blend, prim, fmt;  // seq before / after the draw
    bool after3d, scissored, veto, world;
    bool moving = false;    // not at the same place last frame (scrolling text, sliding panels, cursors)
    bool attached = false;  // overlaps a wide bar (the power meter): bx0..bx1 is the bar's x range
    float bx0 = 0, bx1 = 0;
  };
  std::vector<HudRec> m_hud;
  struct HudPrev {
    uint32_t tex, count, prim;
    float x0, x1, y0, y1;
  };
  std::vector<HudPrev> m_hudPrev;  // last frame's records (moving test)
  uint32_t m_hudSeq = 0;  // +1 on every projection write and every draw: equal seq = nothing in between
  uint32_t m_scis0 = 0, m_scis1 = 0;  // BP 0x20/0x21 (scissor top-left / bottom-right, +342)
  uint32_t m_bp22 = 0;                // line width (bits 0-7) / point size (bits 8-15), 1/6 pixel
  std::string m_vpLog;                // MGTT_HUD_LOG: viewports of the frame
  std::vector<widescreen::ScreenPoint> m_points, m_pointsPrev;  // world-to-screen points (hle_widescreen)
  bool hudRecording() const;
  static bool hudHidden() { return settings::get().hideHud; }
  bool ndcBox(const uint8_t* p, uint32_t count, const gxfifo::Attr* attrs, uint32_t vat, float& x0, float& x1,
              float& y0, float& y1) const;
  bool zfreezePlane(const uint8_t* p, uint32_t count, const gxfifo::Attr* attrs, uint32_t vat, float out[3]) const;
  float m_zfPlane[3] = {0.0f, 0.0f, 1.0f};  // depth plane of the last triangle drawn with z freeze off
  float m_zfSent[3] = {0.0f, 0.0f, 1.0f};   // the plane Aurora has (its default: far)
  uint32_t m_zfSeenFrame = 0;               // frame of the last frozen draw (planes are worked out near it)
  void commitHud();

  // Vertex arrays (CP array numbering: 0 POS, 1 NRM, 2-3 CLR, 4-11 TEX, 12-15 XF arrays).
  struct Array {
    uint32_t base = 0, stride = 0;
    uint32_t emittedBase = 0, emittedSize = 0;  // the snapshot Aurora was last given
    const uint8_t* snapshot = nullptr;
    uint32_t checkedFrame = ~0u, checkedSize = 0;  // fully compared against guest RAM in this frame
  } m_arrays[16];
  uint32_t m_frameSerial = 0;
  // Pipelined handoff: the guest builds frame N while Aurora still processes N-1, so everything Aurora
  // reads by pointer must stay valid for two frames: the arena and the retired buffers are double-buffered
  // (index m_cur = the frame being built), and textures are read from immutable per-version snapshots
  // instead of guest RAM. MGTT_GX_LOCKSTEP=1: the old lockstep handoff (A/B).
  // Three slots, not two: with frame interpolation the app presents frame N again after it has released
  // the guest (frameConsumed after N's first sub-frame), so N's buffers must outlive the N+1 handoff.
  // They are reused at the N+2 handoff, which needs consumed(N+1), signalled only after N's last sub-frame.
  static constexpr int kSlots = 3;
  Arena m_arenas[kSlots];
  int m_cur = 0;
  Arena& arena() { return m_arenas[m_cur]; }
  static inline const bool kLockstep = getenv("MGTT_GX_LOCKSTEP") != nullptr;
  void ensureArray(int i, uint32_t needed);
  // Vertex array snapshots kept across frames by guest address (Aurora has read the previous frame by the
  // time the guest builds the next one): course geometry is copied once, not every frame. A snapshot whose
  // guest data changed is replaced; the old buffer is freed after the frame's handoff.
  struct Snap {
    std::unique_ptr<uint8_t[]> data;
    uint32_t size = 0, checkedFrame = ~0u, checkedSize = 0, lastUsed = 0, sampledFrame = ~0u;
  };
  std::unordered_map<uint32_t, Snap> m_snaps;
  std::vector<std::unique_ptr<uint8_t[]>> m_retired[kSlots];  // replaced while building frame m_cur / the others
  // Texture data by (guest address, size): a copy per content version, pointer-stable while the version
  // holds. Aurora reads texture bytes whenever its cache misses, possibly while the guest rewrites them.
  struct TexSnap {
    std::unique_ptr<uint8_t[]> data;
    uint32_t version = 0, lastUsed = 0;
  };
  std::unordered_map<uint64_t, TexSnap> m_texSnaps;

  // Texture maps.
  struct TexMap {
    uint32_t mode0 = 0, mode1 = 0, image0 = 0, image1 = 0, image2 = 0, image3 = 0, tlut = 0;
    bool dirty = false;
  } m_tex[8];
  void flushTextures();

  // Texture preloading (BP 0x60-0x63, GXPreLoadEntireTexture): the GP copies RAM into TMEM, and maps whose
  // image1 has the preloaded bit sample TMEM, not RAM (the game may free or reuse the RAM afterwards).
  // TMEM is modelled here; a preloaded map's texture is rebuilt from it in RAM layout.
  static constexpr uint32_t kTmemSize = 1u << 20;
  std::vector<uint8_t> m_tmem = std::vector<uint8_t>(kTmemSize);
  uint32_t m_preloadSrc = 0, m_preloadEven = 0, m_preloadOdd = 0;
  uint32_t m_tmemSerial = 0;  // bumped by every preload
  struct PreloadedTex {
    uint32_t serial = ~0u, version = 0;
    std::vector<uint8_t> data;  // RAM layout, rebuilt from TMEM
  };
  std::unordered_map<uint64_t, PreloadedTex> m_preloaded;  // (even << 40 | odd << 20 | bytes) -> rebuilt
  void preload(uint32_t v);
  const PreloadedTex& preloadedTexture(const TexMap& t, uint32_t format, uint32_t bytes);

  // TLUT loads by TMEM offset, and their Aurora slots.
  uint32_t m_tlutSrc = 0;  // BP 0x64
  struct TlutLoad {
    uint32_t phys = 0, entries = 0;
    std::vector<uint8_t> tmem;  // copied at load time, as the hardware does (TMEM keeps it)
    uint32_t version = 0;
  };
  std::unordered_map<uint32_t, TlutLoad> m_tlutLoads;
  uint32_t m_tlutSlotOffset[20];
  struct TlutCopy {  // this frame's arena copy per Aurora slot (one pointer while unchanged)
    const uint8_t* data = nullptr;
    uint32_t tmem = 0, version = 0;
  } m_tlutCopies[20];
  int m_tlutSlotNext = 0;
  int tlutSlot(uint32_t tmemOffset);

  // EFB copy registers.
  uint32_t m_copySrc = 0, m_copySize = 0, m_copyDest = 0;
  // Aurora keeps EFB copies on the GPU, keyed by destination, until told to drop them; guest RAM
  // at the destination is untouched. When the game later puts something else there (the helmet
  // sphere map landed on an old copy of the team-select background), RAM no longer matches what
  // it held at copy time and the copy is stale, as it would be on hardware.
  struct CopyRecord {
    uint32_t size;
    uint64_t ramHash;
    bool screen = false;  // copied from (nearly) the whole screen: a capture of the frame as shown
    uint32_t width = 0, height = 0;  // the copy's texture size (a texture of another size there is not it)
  };
  std::unordered_map<uint32_t, CopyRecord> m_copies;  // by destination (physical)
  uint64_t ramHash(uint32_t phys, uint32_t size) {
    phys &= guest::kMemMask;
    if (phys >= guest::kMem1Size) return 0;
    if (phys + size > guest::kMem1Size) size = guest::kMem1Size - phys;
    return XXH3_64bits(hostPhys(phys), size);
  }

  bool m_dumpTextures = false;
  uint64_t m_arrayBytes = 0, m_arrayLoads = 0;  // per frame
  uint64_t m_invalidates = 0, m_invalidatedBytes = 0;
  uint32_t m_tevC0 = 0, m_tevA0 = 0;  // BP C0/C1 (MGTT_GX_PAINT)
  uint32_t m_bpShadow[256] = {};       // last value of every BP register (debug overrides restore it)
  uint32_t m_bpMask = 0xFFFFFF;        // BP 0xFE: bits the next BP write changes
  uint32_t m_drawInFrame = 0;
  std::vector<uint8_t> m_skipBuf;  // draw() with skipped (index 0xFFFF) vertices removed
  uint32_t m_genMode = 0, m_bp40 = 0, m_bp41 = 0, m_bpF3 = 0, m_bp42 = 0, m_bp43 = 0;
  std::unordered_map<uint64_t, uint32_t> m_blendHist;
  std::deque<std::pair<uint32_t, std::vector<uint8_t>>> m_ring;  // MGTT_GX_RING
  std::string m_arrayLog;  // MGTT_GX_DUMP: guest base + content hash of each array load, in stream order
  // MGTT_GX_HAZARD: memory a draw referenced that changed before Aurora reads it.
  struct Use {
    uint64_t hash;
    int kind;
  };
  std::unordered_map<uint64_t, Use> m_uses;  // (host offset << 24 | size) -> last hash
  uint32_t m_hazardMid[18] = {}, m_hazardLate[18] = {};
  void noteUse(int kind, uint32_t phys, uint32_t size);

  // Per-frame content hashes (texture/TLUT versions).
  std::unordered_map<uint64_t, uint32_t> m_hashes;
  uint32_t contentVersion(uint32_t phys, uint32_t size);
};

Bridge g_bridge;

uint32_t Bridge::contentVersion(uint32_t phys, uint32_t size) {
  uint64_t key = (uint64_t)phys << 32 | size;
  auto it = m_hashes.find(key);
  if (it != m_hashes.end()) return it->second;
  if ((phys & guest::kMemMask) + size > guest::kMem1Size) size = guest::kMem1Size - (phys & guest::kMemMask);
  uint32_t v = (uint32_t)XXH3_64bits(hostPhys(phys), size) | 1;
  m_hashes.emplace(key, v);
  return v;
}

// BP 0x63: count (32-byte lines, bits 0-14) and type (bits 15-16). Type 3 (RGBA8) splits each 64-byte
// tile: the first 32 bytes (AR) go to the even bank, the next 32 (GB) to the odd bank.
void Bridge::preload(uint32_t v) {
  const uint32_t count = field(v, 15, 0), type = field(v, 2, 15);
  if (!count) return;
  uint32_t src = (field(m_preloadSrc, 21, 0) << 5) & guest::kMemMask;
  uint32_t even = field(m_preloadEven, 15, 0) << 5, odd = field(m_preloadOdd, 15, 0) << 5;
  static const bool logPreload = getenv("MGTT_GX_PRELOADLOG") != nullptr;  // debugging
  if (logPreload) LOG_INFO("GX preload %08X -> even %05X odd %05X: %u lines type %u", src, even, odd, count, type);
  auto line = [&](uint32_t tmemAddr, uint32_t ram) {
    if (ram + 32 > guest::kMem1Size) return;
    memcpy(&m_tmem[tmemAddr & (kTmemSize - 32)], hostPhys(ram), 32);
  };
  for (uint32_t i = 0; i < count; i++) {
    if (type == 3) {
      line(even + 32 * i, src + 64 * i);
      line(odd + 32 * i, src + 64 * i + 32);
    } else {
      line(even + 32 * i, src + 32 * i);
    }
  }
  m_tmemSerial++;
  for (TexMap& t : m_tex) t.dirty = true;
}

// A preloaded map's texture in RAM layout (all mip levels back to back). image1 bits 0-14 = even-bank
// line, image2 = odd-bank line. Mip levels alternate banks (GXPreLoadEntireTexture: level 0 at the even
// base, level 1 at the odd base, level 2 after level 0, ...). RGBA8 uses both banks for every level:
// each 64-byte tile has its AR half in the even bank and its GB half in the odd one.
const Bridge::PreloadedTex& Bridge::preloadedTexture(const TexMap& t, uint32_t format, uint32_t bytes) {
  const uint32_t even = field(t.image1, 15, 0) << 5, odd = field(t.image2, 15, 0) << 5;
  const bool split = format == GX_TF_RGBA8;
  PreloadedTex& pt = m_preloaded[(uint64_t)even << 40 | (uint64_t)odd << 20 | bytes];
  if (pt.serial == m_tmemSerial && pt.data.size() == bytes) return pt;
  pt.data.assign(bytes, 0);
  const uint32_t w0 = field(t.image0, 10, 0) + 1, h0 = field(t.image0, 10, 10) + 1;
  const uint32_t maxLod = field(t.mode1, 8, 8), levels = maxLod ? maxLod / 16 + 1 : 1;
  uint32_t bank[2] = {even, odd}, out = 0;
  auto copyLine = [&](uint32_t tmemAddr, uint32_t dst, uint32_t n) {
    if (dst >= bytes) return;
    if (dst + n > bytes) n = bytes - dst;
    memcpy(pt.data.data() + dst, &m_tmem[tmemAddr & (kTmemSize - 32)], n);
  };
  for (uint32_t l = 0; l < levels && out < bytes; l++) {
    const uint32_t w = w0 >> l ? w0 >> l : 1, h = h0 >> l ? h0 >> l : 1;
    const uint32_t size = GXGetTexBufferSize((u16)w, (u16)h, format, GX_FALSE, 1);
    if (split) {
      for (uint32_t off = 0; off < size; off += 64) {
        copyLine(bank[0] + off / 2, out + off, 32);
        copyLine(bank[1] + off / 2, out + off + 32, 32);
      }
      bank[0] += size / 2;
      bank[1] += size / 2;
    } else {
      uint32_t& b = bank[l & 1];
      for (uint32_t off = 0; off < size; off += 32) copyLine(b + off, out + off, 32);
      b += size;
    }
    out += size;
  }
  pt.serial = m_tmemSerial;
  pt.version = (uint32_t)XXH3_64bits(pt.data.data(), pt.data.size()) | 1;
  static const bool logPreload = getenv("MGTT_GX_PRELOADLOG") != nullptr;  // debugging
  if (logPreload) {
    static int logged = 0;
    uint32_t zero = 0;
    for (uint32_t off = 0; off + 32 <= bytes; off += 32) {
      bool z = true;
      for (int k = 0; k < 32 && z; k++) z = pt.data[off + k] == 0;
      zero += z;
    }
    if (logged++ < 300)
      LOG_INFO("GX preloaded tex %ux%u fmt %u mode1 %06X img1 %06X img2 %06X: %u bytes, %u of %u lines zero",
               field(t.image0, 10, 0) + 1, field(t.image0, 10, 10) + 1, format, t.mode1 & 0xFFFFFF, t.image1 & 0xFFFFFF,
               t.image2 & 0xFFFFFF, bytes, zero, bytes / 32);
  }
  return pt;
}

int Bridge::tlutSlot(uint32_t tmemOffset) {
  for (int i = 0; i < 20; i++)
    if (m_tlutSlotOffset[i] == tmemOffset + 1) return i;
  int slot = m_tlutSlotNext;
  m_tlutSlotNext = (m_tlutSlotNext + 1) % 20;
  m_tlutSlotOffset[slot] = tmemOffset + 1;
  return slot;
}

// kind: 0-11 vertex arrays, 12-15 indexed XF arrays, 16 texture, 17 TLUT.
void Bridge::noteUse(int kind, uint32_t phys, uint32_t size) {
  phys &= guest::kMemMask;
  if (phys >= guest::kMem1Size || size == 0) return;
  if (phys + size > guest::kMem1Size) size = guest::kMem1Size - phys;
  uint64_t key = (uint64_t)phys << 24 | (size & 0xFFFFFF);
  uint64_t h = XXH3_64bits(hostPhys(phys), size);
  auto [it, inserted] = m_uses.try_emplace(key, Use{h, kind});
  if (!inserted && it->second.hash != h) {
    m_hazardMid[kind]++;
    it->second.hash = h;
  }
}

void Bridge::ensureArray(int i, uint32_t needed) {
  Array& a = m_arrays[i];
  uint32_t phys = a.base & guest::kMemMask;
  uint32_t limit = phys < guest::kMem1Size ? guest::kMem1Size - phys : 0;
  if (needed > limit) needed = limit;
  // A snapshot is reused while the guest data still matches it: fully compared once every 8 frames,
  // otherwise the head, the tail and spread samples (thousands of draws share the course's big arrays;
  // full compares were a third of the guest thread's time). A buffer the game refills (skinned characters,
  // effects) differs in the samples at once; a change the samples miss is caught within 8 frames.
  // MGTT_GX_FULLCHECK=1: always full (A/B).
  static const bool fullCheck = getenv("MGTT_GX_FULLCHECK") != nullptr;
  const uint8_t* cur = hostPhys(phys);
  auto it = m_snaps.find(phys);
  Snap* s = it != m_snaps.end() ? &it->second : nullptr;
  bool reuse = false;
  if (s && s->data && needed <= s->size) {
    bool recent = s->checkedFrame != ~0u && m_frameSerial - s->checkedFrame < 8;
    // Indexed XF arrays (12-15: skinning matrices) are small and rewritten per model: always compared fully.
    if (!fullCheck && i < 12 && recent && needed <= s->checkedSize) {
      auto same = [&](uint32_t off, uint32_t len) {
        if (off >= needed) return true;
        if (off + len > needed) len = needed - off;
        return memcmp(s->data.get() + off, cur + off, len) == 0;
      };
      reuse = same(0, 64) && same(needed > 64 ? needed - 64 : 0, 64);
      // Spread samples once per frame per snapshot; later draws of the frame check the ends only.
      if (reuse && s->sampledFrame != m_frameSerial) {
        const uint32_t step = needed / 32 + 1;
        for (uint32_t off = 0; reuse && off < needed; off += step) reuse = same(off, 32);
        if (reuse) s->sampledFrame = m_frameSerial;
      }
    } else {
      // Verify the whole snapshot, not just this draw's range: draws of one array need different ranges,
      // and a full check per range would run every frame.
      uint32_t all = s->size < limit ? s->size : limit;
      if (memcmp(s->data.get(), cur, all) == 0) {
        reuse = true;
        s->checkedFrame = m_frameSerial;
        s->checkedSize = all;
      } else if (memcmp(s->data.get(), cur, needed) == 0) {
        reuse = true;  // this draw's range is unchanged (the tail is not: a later draw replaces it)
      }
    }
  }
  if (!reuse) {
    if (needed > 0x01000000) LOG_ERROR("GX: vertex array %d needs %u bytes (base %08X stride %u)", i, needed, a.base, a.stride);
    uint32_t size = (needed + 255) & ~255u;
    if (s && s->size > size) size = s->size;
    if (size > limit) size = limit;
    Snap& n = m_snaps[phys];
    if (n.data) m_retired[m_cur].push_back(std::move(n.data));  // earlier draws / the frame in flight may use it
    n.data = std::make_unique<uint8_t[]>(size);
    memcpy(n.data.get(), cur, size);
    n.size = size;
    n.checkedFrame = m_frameSerial;
    n.checkedSize = size;
    s = &n;
    m_arrayBytes += size;
    m_arrayLoads++;
  }
  s->lastUsed = m_frameSerial;
  if (a.snapshot == s->data.get() && a.emittedBase == a.base && a.emittedSize >= needed) return;  // still bound
  a.snapshot = s->data.get();
  a.emittedBase = a.base;
  a.emittedSize = s->size;
  aurora(GX_AURORA_LOAD_ARRAYBASE + i);
  if (kInterpVerify && m_interpOn) m_meta.buffers.push_back({a.snapshot, s->size});
  put64((uint64_t)(uintptr_t)a.snapshot);
  put32(s->size);
  put8(0);  // big-endian data
  static const bool logArrays = getenv("MGTT_GX_DUMP") != nullptr;
  if (logArrays) {
    char line[80];
    snprintf(line, sizeof(line), "%d %08X %u %016llX\n", i, a.base, s->size,
             (unsigned long long)XXH3_64bits(a.snapshot, needed));
    m_arrayLog += line;
  }
}

void Bridge::flushTextures() {
  static const bool noTex = getenv("MGTT_GX_NOTEX") != nullptr;  // debugging
  if (noTex) return;
  static const bool hazard = getenv("MGTT_GX_HAZARD") != nullptr;
  for (int id = 0; id < 8; id++) {
    TexMap& t = m_tex[id];
    if (!t.dirty) continue;
    t.dirty = false;
    uint32_t width = field(t.image0, 10, 0) + 1, height = field(t.image0, 10, 10) + 1;
    uint32_t format = field(t.image0, 4, 20);
    // Preloaded (image1 bit 21): the texture lives in TMEM; image3 is stale. A pseudo address keys it.
    static const bool noPreload = getenv("MGTT_GX_NOPRELOAD") != nullptr;  // A/B: read image3's RAM
    const bool preloaded = field(t.image1, 1, 21) && !noPreload;
    uint32_t phys = preloaded ? 0xF0000000u | field(t.image1, 15, 0) << 5 : field(t.image3, 24, 0) << 5;
    static const bool copyLog = getenv("MGTT_GX_COPYLOG") != nullptr;
    if (copyLog && m_copies.count(phys & guest::kMemMask)) {
      static int logged = 0;
      if (logged++ < 50)
        LOG_INFO("GX bind of copy address %08X (%ux%u fmt %u): RAM %s", phys, width, height, format,
                 ramHash(phys, m_copies[phys & guest::kMemMask].size) == m_copies[phys & guest::kMemMask].ramHash ? "unchanged" : "changed");
    }
    if (auto copy = m_copies.find(phys & guest::kMemMask); !preloaded && copy != m_copies.end() &&
                                                        ramHash(phys, copy->second.size) != copy->second.ramHash) {
      aurora(GX_AURORA_DESTROY_COPY_TEX);
      put64((uint64_t)(uintptr_t)hostPhys(phys));
      m_copies.erase(copy);
    }
    uint32_t maxLod = field(t.mode1, 8, 8);
    bool mips = maxLod > 0;
    uint32_t bytes = GXGetTexBufferSize((u16)width, (u16)height, format, mips, (u8)(maxLod / 16 + 1));
    uint32_t tlut = 0;
    if (format == GX_TF_C4 || format == GX_TF_C8 || format == GX_TF_C14X2) {
      uint32_t tmem = field(t.tlut, 10, 0);
      uint32_t tlutFmt = field(t.tlut, 2, 10);
      int slot = tlutSlot(tmem);
      auto it = m_tlutLoads.find(tmem);
      if (it != m_tlutLoads.end()) {
        aurora(GX_AURORA_LOAD_TLUT);
        put8(slot);
        TlutCopy& copy = m_tlutCopies[slot];
        if (!copy.data || copy.tmem != tmem || copy.version != it->second.version)
          copy = {arena().copy(it->second.tmem.data(), it->second.tmem.size()), tmem, it->second.version};
        if (kInterpVerify && m_interpOn) m_meta.buffers.push_back({copy.data, (uint32_t)it->second.tmem.size()});
        put64((uint64_t)(uintptr_t)copy.data);
        put32(tlutFmt);
        put16(it->second.entries);
        put32(it->second.phys | 0x80000000u);
        put32(it->second.version);
        if (hazard) noteUse(17, it->second.phys, it->second.entries * 2);
        if (m_dumpTextures) {
          char name[96];
          snprintf(name, sizeof(name), "build/tlut_%08X_%u_f%u.bin", it->second.phys, it->second.entries, tlutFmt);
          if (FILE* f = fopen(name, "wb")) {
            fwrite(it->second.tmem.data(), 1, it->second.tmem.size(), f);
            fclose(f);
          }
        }
      }
      tlut = (uint32_t)slot;
    }
    const PreloadedTex* pre = preloaded ? &preloadedTexture(t, format, bytes) : nullptr;
    if (m_dumpTextures && width > 1) {
      char name[96];
      snprintf(name, sizeof(name), "build/tex_%08X_%ux%u_f%u.bin", phys, width, height, format);
      if (FILE* f = fopen(name, "wb")) {
        fwrite(pre ? pre->data.data() : hostPhys(phys), 1, bytes, f);
        fclose(f);
      }
    }
    const uint32_t version = pre ? pre->version : contentVersion(phys, bytes);
    const uint8_t* data = pre ? pre->data.data() : hostPhys(phys);
    // EFB copy destinations stay keyed by their guest address (Aurora finds copy textures by pointer).
    // Preloaded textures always get a snapshot (the rebuilt buffer changes with TMEM).
    if (uint32_t p = pre ? phys : phys & guest::kMemMask;
        pre || (!kLockstep && p < guest::kMem1Size && !m_copies.count(p))) {
      TexSnap& s = m_texSnaps[(uint64_t)p << 32 | bytes];
      if (!s.data || s.version != version) {
        if (s.data) m_retired[m_cur].push_back(std::move(s.data));  // the frame in flight may still read it
        uint32_t n = pre || p + bytes <= guest::kMem1Size ? bytes : guest::kMem1Size - p;
        s.data = std::make_unique<uint8_t[]>(bytes + 32);  // Aurora reads `bytes` (same mip count)
        memcpy(s.data.get(), data, n);
        memset(s.data.get() + n, 0, bytes + 32 - n);
        s.version = version;
      }
      s.lastUsed = m_frameSerial;
      data = s.data.get();
      if (kInterpVerify && m_interpOn) m_meta.buffers.push_back({data, bytes});
    }
    aurora(GX_AURORA_LOAD_TEXOBJ);
    put8(id);
    put64((uint64_t)(uintptr_t)data);
    put32(width);
    put32(height);
    put32(format);
    put32(tlut);
    put8(mips ? 1 : 0);
    put32((uint32_t)XXH3_64bits_withSeed(&phys, 4, (uint64_t)width << 32 | height << 4 | format));
    put32(version);
    if (hazard && !pre) noteUse(16, phys, bytes);
  }
}

void Bridge::bp(uint32_t v, const uint8_t* raw) {
  uint32_t reg = v >> 24;
  // BP 0xFE masks the next register write (GXSetCoPlanar writes GEN_MODE bit 19 that way): the shadows keep
  // the value the register ends up with. Aurora applies the mask itself, so the raw bytes go through.
  if (reg == 0xFE) {
    m_bpMask = v & 0xFFFFFF;
  } else {
    m_bpShadow[reg] = (m_bpShadow[reg] & ~m_bpMask) | (v & m_bpMask & 0xFFFFFF);
    m_bpMask = 0xFFFFFF;
  }
  // MGTT_GX_LOGBP=f6,fe,...: log writes to these BP registers (first 200; texture map registers too).
  // MGTT_GX_LOGBP_UNIQUE=1: only the first write of each distinct value (with the frame number).
  static const char* logBp = getenv("MGTT_GX_LOGBP");
  if (logBp) {
    static int logged = 0;
    static const bool unique = getenv("MGTT_GX_LOGBP_UNIQUE") != nullptr;
    static std::unordered_set<uint32_t> seen;
    char key[8];
    snprintf(key, sizeof(key), "%02x", reg);
    if (logged < (unique ? 600 : 200) && strstr(logBp, key) && (!unique || seen.insert(v).second)) {
      logged++;
      LOG_INFO("GX BP %02X = %06X (frame %llu)", reg, v & 0xFFFFFF, (unsigned long long)m_frameSerial);
    }
  }
  // Texture map registers: 0x80-0x9B (maps 0-3) and 0xA0-0xBB (maps 4-7).
  if ((reg >= 0x80 && reg < 0x9C) || (reg >= 0xA0 && reg < 0xBC)) {
    uint32_t idx = reg - 0x80;
    uint32_t kind = (idx & 0x1F) / 4;
    int map = (int)(idx & 3) + (idx >= 0x20 ? 4 : 0);
    TexMap& t = m_tex[map];
    switch (kind) {
    case 0: t.mode0 = v; break;
    case 1: t.mode1 = v; break;
    case 2: t.image0 = v; t.dirty = true; break;
    case 3: t.image1 = v; t.dirty = true; break;
    case 4: t.image2 = v; t.dirty = true; break;
    case 5: t.image3 = v; t.dirty = true; break;
    case 6: t.tlut = v; t.dirty = true; break;
    }
    if (kind == 0) {  // the game's value stays in t.mode0 / m_bpShadow; Aurora gets the tuned one
      const uint32_t nv = tuneTexMode0(v, m_frameSerial);
      if (nv != v) {
        const uint8_t fixed[5] = {0x61, (uint8_t)(nv >> 24), (uint8_t)(nv >> 16), (uint8_t)(nv >> 8), (uint8_t)nv};
        putRaw(fixed, 5);
        return;
      }
    }
    putRaw(raw, 5);
    return;
  }
  // MGTT_GX_BPREPL=<reg>:<value>:<replacement>[,...]: substitute BP register values (debugging).
  static const char* bpRepl = getenv("MGTT_GX_BPREPL");
  if (bpRepl) {
    for (const char* q = bpRepl; q && *q; q = strchr(q, ',') ? strchr(q, ',') + 1 : nullptr) {
      unsigned r = 0, from = 0, to = 0;
      if (sscanf(q, "%x:%x:%x", &r, &from, &to) == 3 && r == reg && (v & 0xFFFFFF) == from) {
        uint32_t nv = reg << 24 | (to & 0xFFFFFF);
        const uint8_t fixed[5] = {0x61, (uint8_t)(nv >> 24), (uint8_t)(nv >> 16), (uint8_t)(nv >> 8), (uint8_t)nv};
        return bp(nv, fixed);
      }
    }
  }
  switch (reg) {
  case 0x60: m_preloadSrc = v; return;   // preload source (RAM address >> 5)
  case 0x61: m_preloadEven = v; return;  // TMEM even bank (32-byte lines)
  case 0x62: m_preloadOdd = v; return;   // TMEM odd bank
  case 0x63: preload(v); return;         // count + type: starts the copy
  case 0x64: m_tlutSrc = v; return;  // TLUT load source (Aurora gets LOAD_TLUT instead)
  case 0x65: {
    uint32_t tmem = field(v, 10, 0);
    uint32_t phys = (field(m_tlutSrc, 21, 0) << 5) & guest::kMemMask;
    uint32_t entries = field(v, 11, 10) * 16;
    if (phys + entries * 2 > guest::kMem1Size) entries = (guest::kMem1Size - phys) / 2;
    TlutLoad& load = m_tlutLoads[tmem];
    load.phys = phys;
    load.entries = entries;
    load.tmem.assign(hostPhys(phys), hostPhys(phys) + entries * 2);
    load.version = (uint32_t)XXH3_64bits(load.tmem.data(), load.tmem.size()) | 1;
    for (TexMap& t : m_tex) t.dirty = true;
    return;
  }
  case 0x59: {
    // Scissor box offset: hardware subtracts it (the SDK writes (x + 342) / 2); Aurora's
    // encoding adds a signed offset, so negate both 10-bit halves.
    uint32_t x = (0u - field(v, 10, 0)) & 0x3FF, y = (0u - field(v, 10, 10)) & 0x3FF;
    uint32_t nv = 0x59000000u | y << 10 | x;
    const uint8_t fixed[5] = {0x61, (uint8_t)(nv >> 24), (uint8_t)(nv >> 16), (uint8_t)(nv >> 8), (uint8_t)nv};
    putRaw(fixed, 5);
    return;
  }
  case 0x4F:
  case 0x50:
    // The game clears to white; with 2D screens centered in a wider frame the cleared
    // margins would show, so clear them to black instead (the alpha byte is kept).
    if (settings::get().widescreen && (settings::get().hud != settings::Hud2D::Stretched || menuKx() < 1.0f)) {
      uint32_t nv = reg == 0x4F ? (v & 0xFFFFFF00u) : (v & 0xFF000000u);
      const uint8_t fixed[5] = {0x61, (uint8_t)(nv >> 24), (uint8_t)(nv >> 16), (uint8_t)(nv >> 8), (uint8_t)nv};
      putRaw(fixed, 5);
      return;
    }
    break;
  case 0x00:
    m_genMode = m_bpShadow[0x00];
    // MGTT_ZFREEZE=0: z freeze (bit 19) never reaches Aurora (A/B tests of patch 0010).
    if (static const bool noZf = getenv("MGTT_ZFREEZE") && atoi(getenv("MGTT_ZFREEZE")) == 0; noZf && (v & (1u << 19))) {
      const uint32_t nv = v & ~(1u << 19);
      const uint8_t fixed[5] = {0x61, (uint8_t)(nv >> 24), (uint8_t)(nv >> 16), (uint8_t)(nv >> 8), (uint8_t)nv};
      putRaw(fixed, 5);
      return;
    }
    break;
  case 0x20: m_scis0 = m_bpShadow[0x20]; break;
  case 0x22: m_bp22 = m_bpShadow[0x22]; break;
  case 0x21: m_scis1 = m_bpShadow[0x21]; break;
  case 0xC0: m_tevC0 = m_bpShadow[0xC0]; break;
  case 0xC1: m_tevA0 = m_bpShadow[0xC1]; break;
  case 0x40: m_bp40 = m_bpShadow[0x40]; break;
  case 0x41: m_bp41 = m_bpShadow[0x41]; break;
  case 0xF3: m_bpF3 = m_bpShadow[0xF3]; break;
  case 0x42: m_bp42 = m_bpShadow[0x42]; break;
  case 0x43: m_bp43 = m_bpShadow[0x43]; break;
  case 0x49: m_copySrc = v; break;
  case 0x4A: m_copySize = v; break;
  case 0x4B: m_copyDest = field(v, 24, 0) << 5; break;
  case 0x52: {
    if (v & (1u << 14)) {  // display copy: end of the guest frame
      static const bool dispLog = getenv("MGTT_GX_DISPLOG") != nullptr;
      if (dispLog) {
        static uint32_t last = ~0u;
        const uint32_t key = m_copySrc ^ (m_copySize << 1) ^ (m_bpShadow[0x4E] << 3) ^ v;
        if (key != last)
          LOG_INFO("GX display copy: src %u,%u size %ux%u yscale %06X cmd %06X match %d", field(m_copySrc, 10, 0),
                   field(m_copySrc, 10, 10), field(m_copySize, 10, 0) + 1, field(m_copySize, 10, 10) + 1,
                   m_bpShadow[0x4E] & 0xFFFFFF, v & 0xFFFFFF, (int)m_inMatch);
        last = key;
      }
      endFrame();
      return;
    }
    static const bool noCopy = getenv("MGTT_GX_NOCOPY") != nullptr;  // debugging
    if (noCopy) return;
    uint32_t left = field(m_copySrc, 10, 0), top = field(m_copySrc, 10, 10);
    uint32_t w = field(m_copySize, 10, 0) + 1, h = field(m_copySize, 10, 10) + 1;
    // 2D drawn under a small copy (a sampled spot, an element rendered to a texture) must stay where the
    // game put it: the copy reads those pixels. Full-screen captures read the frame as shown and do not
    // pin anything. The rect is the game's own (640x480 EFB pixels).
    static const bool hudLog = getenv("MGTT_HUD_LOG") != nullptr;
    if (hudLog && m_vpLog.size() < 4000) {
      char b[96];
      snprintf(b, sizeof b, " [copy d%u %u,%u %ux%u after %zu recs]", m_drawInFrame, left, top, w, h, m_hud.size());
      m_vpLog += b;
    }
    if (!m_hud.empty() && w * h < 320 * 240) {
      const float nx0 = left / 320.0f - 1, nx1 = (left + w) / 320.0f - 1;
      const float ny1 = 1 - top / 240.0f, ny0 = 1 - (top + h) / 240.0f;
      for (HudRec& r : m_hud)
        if (r.x0 < nx1 && nx0 < r.x1 && r.y0 < ny1 && ny0 < r.y1) r.veto = true;
    }
    bool mip = v & (1u << 9);
    uint32_t pe = field(v, 3, 4) | (field(v, 1, 3) << 3);
    bool intensity = v & (1u << 15);
    uint32_t fmt;
    if (intensity && pe < 4) fmt = pe;                    // I4, I8, IA4, IA8
    else if (pe >= 4 && pe <= 6 && !intensity) fmt = pe;  // RGB565, RGB5A3, RGBA8
    else fmt = 0x20 | pe;                                 // GX_CTF_* copy formats
    aurora(GX_AURORA_LOAD_COPY_SRC);
    put32(left);
    put32(top);
    put32(w);
    put32(h);
    // hq_effects: the game's per-frame screen capture (640x480 -> 320x240 RGB565 with the box filter, read
    // back through projective texgens: the glass-shatter camera transition and other screen effects) is
    // resolved at the full internal resolution instead of half. Aurora finds copy textures by address and
    // samples them with normalized coordinates, so the texture object's 320x240 still works; the RAM-hash
    // bookkeeping below keeps the game's size. MGTT_HQ_EFFECTS=0/1 overrides (A/B tests).
    bool full = false;
    if (mip && m_inMatch && !m_offscreen && w >= 600 && h >= 440) {
      static const char* hqEnv = getenv("MGTT_HQ_EFFECTS");
      full = hqEnv ? *hqEnv == '1' : settings::get().hqEffects;
    }
    aurora(GX_AURORA_LOAD_COPY_DST);
    put32(mip && !full ? w / 2 : w);
    put32(mip && !full ? h / 2 : h);
    put32(fmt);
    put8(mip ? 1 : 0);
    aurora(GX_AURORA_LOAD_COPY_DEST);
    put64((uint64_t)(uintptr_t)hostPhys(m_copyDest));
    {
      uint32_t cw = mip ? w / 2 : w, ch = mip ? h / 2 : h;
      uint32_t size = (fmt & 0x20) || fmt == 6 ? cw * ch * 4 : cw * ch * 2;  // upper bound per format
      m_copies[m_copyDest & guest::kMemMask] = {size, ramHash(m_copyDest, size), w >= 600 && h >= 440, cw, ch};
      static const bool copyLog = getenv("MGTT_GX_COPYLOG") != nullptr;
      if (copyLog) {
        float vp[6];
        memcpy(vp, m_vp, sizeof(vp));
        LOG_INFO("GX copy -> %08X %ux%u fmt %X (%u bytes) from %u,%u %ux%u; viewport %.0fx%.0f at %.0f,%.0f%s proj %u%s",
                 m_copyDest, cw, ch, fmt, size, left, top, w, h, 2 * fabsf(vp[0]), 2 * fabsf(vp[1]),
                 vp[3] - 342 - fabsf(vp[0]), vp[4] - 342 - fabsf(vp[1]), m_offscreen ? " (offscreen)" : "", m_projType, full ? " (full res)" : "");
      }
    }
    break;
  }
  }
  putRaw(raw, 5);
}

void Bridge::cp(uint8_t reg, uint32_t v, const uint8_t* raw) {
  if (reg >= 0xA0 && reg < 0xB0) {  // array base: Aurora takes host pointers instead
    m_arrays[reg & 15].base = v & 0x03FFFFFF;
    return;
  }
  if (reg >= 0xB0 && reg < 0xC0) m_arrays[reg & 15].stride = v & 0xFF;
  putRaw(raw, 6);
}

void Bridge::draw(const uint8_t* p, uint32_t size) {
  // Cull mode "all" (GEN_MODE bits 14-15 = 3) rasterizes nothing; WebGPU has no such mode (Aurora aborts
  // building the pipeline). Mario Golf's gameplay module issues such draws.
  if (field(m_genMode, 2, 14) == 3) return;
  const uint32_t vat = p[0] & 7;
  const gxfifo::Attr* attrs = gxfifo::vertexLayoutRef(vat);
  uint32_t count = (uint32_t)p[1] << 8 | p[2];
  // One pass over the vertices: indexed attributes only (offset, array, index width and count), for the
  // highest index each array needs. A vertex whose position index is all ones (0xFF / 0xFFFF) is skipped
  // by the hardware vertex loader: the primitive goes on with the next vertex. Mario Golf pads character
  // strips with such vertices; drawn, they read far past the position array (a wedge from Mario across
  // the screen in swings). They are removed from the draw and do not count for the array sizes.
  struct Indexed {
    uint32_t offset, arr, wide, n;
  } indexed[12];
  int nIndexed = 0;
  uint32_t stride = 0, posOffset = 0;
  for (int i = 0; i < gxfifo::kNumAttrs; i++) {
    if (i == gxfifo::kAttrPos) posOffset = stride;
    if (i >= gxfifo::kAttrPos && attrs[i].type >= 2)
      indexed[nIndexed++] = {stride, (uint32_t)(i - gxfifo::kAttrPos), attrs[i].type == 3, attrs[i].indices};
    stride += attrs[i].size;
  }
  static const bool noSkip = getenv("MGTT_GX_NOSKIP") != nullptr;  // A/B: draw skipped vertices
  const uint32_t posType = attrs[gxfifo::kAttrPos].type;
  const bool canSkip = posType >= 2 && !noSkip && 3 + count * stride <= size;
  auto skipped = [&](const uint8_t* v) {
    return posType == 2 ? v[posOffset] == 0xFF : v[posOffset] == 0xFF && v[posOffset + 1] == 0xFF;
  };
  uint32_t maxIndex[12] = {}, kept = 0;
  bool used[12] = {};
  for (int k = 0; k < nIndexed; k++) used[indexed[k].arr] = true;
  if (nIndexed || canSkip) {
    const uint8_t* v = p + 3;
    for (uint32_t n = 0; n < count; n++, v += stride) {
      if (canSkip && skipped(v)) continue;
      kept++;
      for (int k = 0; k < nIndexed; k++) {
        const Indexed& ix = indexed[k];
        const uint8_t* q = v + ix.offset;
        uint32_t& mx = maxIndex[ix.arr];
        for (uint32_t j = 0; j < ix.n; j++) {
          uint32_t idx = ix.wide ? (uint32_t)q[2 * j] << 8 | q[2 * j + 1] : q[j];
          if (idx > mx) mx = idx;
        }
      }
    }
    if (canSkip && kept < count) {
      m_skipBuf.resize(3 + (size_t)kept * stride);
      memcpy(m_skipBuf.data(), p, 3);
      uint8_t* out = m_skipBuf.data() + 3;
      const uint8_t* in = p + 3;
      for (uint32_t n = 0; n < count; n++, in += stride) {
        if (skipped(in)) continue;
        memcpy(out, in, stride);
        out += stride;
      }
      m_skipBuf[1] = (uint8_t)(kept >> 8);
      m_skipBuf[2] = (uint8_t)kept;
      p = m_skipBuf.data();
      size = (uint32_t)m_skipBuf.size();
      count = kept;
    }
  }
  // Too few vertices for the primitive draws nothing on hardware; Aurora would underflow its
  // primitive count (a 0-vertex strip allocated an 8 GB index buffer).
  {
    uint32_t prim = (p[0] >> 3) & 7;  // 0 quads, 1 quads2, 2 tris, 3 strip, 4 fan, 5 lines, 6 linestrip, 7 points
    static const uint8_t kMin[8] = {4, 4, 3, 3, 3, 2, 2, 1};
    if (count < kMin[prim]) {
      static const bool dropLog = getenv("MGTT_GX_DROPLOG") != nullptr;
      static int logged = 0;
      if (dropLog && count > 0 && logged++ < 50) LOG_INFO("GX dropped draw: prim %u with %u vertices", prim, count);
      return;
    }
    // Z freeze (GEN_MODE bit 19): triangles drawn with it off set the plane; drawn with it on, Aurora takes
    // their depth from that plane (zfreezePlane).
    // The planes are only worked out while frozen draws come up (the menus): ~1 ms a frame in a match
    // otherwise. The first frozen draw after a quiet spell (600 frames) uses the plane of the draws after it.
    if (prim < 5) {
      if (!field(m_genMode, 1, 19)) {
        float pl[3];
        if (m_frameSerial - m_zfSeenFrame < 600 && zfreezePlane(p, count, attrs, vat, pl)) memcpy(m_zfPlane, pl, sizeof pl);
      } else if (m_zfSeenFrame = m_frameSerial, memcmp(m_zfPlane, m_zfSent, sizeof m_zfSent) != 0) {
        memcpy(m_zfSent, m_zfPlane, sizeof m_zfSent);
        aurora(GX_AURORA_LOAD_ZFREEZE_PLANE);
        for (float f : m_zfSent) {
          uint32_t bits;
          memcpy(&bits, &f, 4);
          put32(bits);
        }
      }
    }
  }
  // MGTT_GX_SKIPBLEND=<hex>: drop draws whose blend mode (BP 0x41 low 16 bits) matches (debugging).
  static const long skipBlend = getenv("MGTT_GX_SKIPBLEND") ? strtol(getenv("MGTT_GX_SKIPBLEND"), nullptr, 16) : -1;
  if (skipBlend >= 0 && (long)(m_bp41 & 0xFFFF) == skipBlend) return;
  // MGTT_GX_SKIPFMT=<fmt>[,...]: drop draws whose texture map 0 has this format (debugging).
  static const char* skipFmt = getenv("MGTT_GX_SKIPFMT");
  if (skipFmt) {
    char key[8];
    snprintf(key, sizeof(key), ",%u,", field(m_tex[0].image0, 4, 20));
    std::string list = std::string(",") + skipFmt + ",";
    if (list.find(key) != std::string::npos) return;
  }
  const size_t outStart = m_out.size();
  flushTextures();
  // MGTT_BLEND_LOG: per-frame histogram of (blend mode BP 0x41, alpha compare BP 0xF3, pixel format BP 0x43).
  static const bool blendLog = getenv("MGTT_BLEND_LOG") != nullptr;
  if (blendLog) m_blendHist[(uint64_t)(m_bp41 & 0xFFFF) << 32 | (m_bpF3 & 0xFFFFFF)]++;
  static const bool hazard = getenv("MGTT_GX_HAZARD") != nullptr;
  for (int arr = 0; arr < 12; arr++) {
    if (!used[arr]) continue;
    uint32_t astride = m_arrays[arr].stride;
    uint32_t elem = astride ? astride : 4;
    ensureArray(arr, maxIndex[arr] * astride + elem);
    static const bool nrmStats = getenv("MGTT_GX_NRMSTATS") != nullptr;  // debugging
    if (nrmStats && arr == 1 && astride >= 12) {
      static int logged = 0;
      if (logged < 40) {
        logged++;
        float mn = 1e9f, mx = 0;
        for (uint32_t k = 0; k <= maxIndex[1] && k < 64; k++) {
          const uint8_t* e = hostPhys(m_arrays[1].base + k * astride);
          float c[3];
          for (int j = 0; j < 3; j++) {
            uint32_t bits = be32(e + 4 * j);
            memcpy(&c[j], &bits, 4);
          }
          float len = std::sqrt(c[0] * c[0] + c[1] * c[1] + c[2] * c[2]);
          mn = len < mn ? len : mn, mx = len > mx ? len : mx;
        }
        LOG_INFO("GX normals: draw of %u verts, array %08X stride %u, |n| %.3f..%.3f", count, m_arrays[1].base, astride, mn, mx);
      }
    }
    if (hazard) noteUse(arr, m_arrays[arr].base, maxIndex[arr] * astride + elem);
  }
  // MGTT_GX_POSLOG=<stages>: log indexed positions of draws with this many TEV stages (debugging).
  static const int posLogStages = getenv("MGTT_GX_POSLOG") ? atoi(getenv("MGTT_GX_POSLOG")) : 0;
  static const uint32_t posLogCount = getenv("MGTT_GX_POSLOG_N") ? (uint32_t)atoi(getenv("MGTT_GX_POSLOG_N")) : 0;
  if (posLogStages && (int)field(m_genMode, 4, 10) + 1 >= posLogStages && attrs[gxfifo::kAttrPos].type >= 2 &&
      (!posLogCount || posLogCount == count)) {
    static int logged = 0;
    if (logged < 60) {
      logged++;
      const Array& pa = m_arrays[0];
      uint32_t offset = 0;
      for (int i = 0; i < gxfifo::kAttrPos; i++) offset += attrs[i].size;
      std::string line;
      const uint8_t* v = p + 3 + offset;
      uint32_t stride = 0;
      for (int i = 0; i < gxfifo::kNumAttrs; i++) stride += attrs[i].size;
      for (uint32_t n = 0; n < count && n < 3; n++, v += stride) {
        uint32_t idx = attrs[gxfifo::kAttrPos].type == 2 ? v[0] : (uint32_t)v[0] << 8 | v[1];
        const uint8_t* e = hostPhys(pa.base + idx * pa.stride);
        float c[3];
        for (int j = 0; j < 3; j++) {
          uint32_t bits = be32(e + 4 * j);
          memcpy(&c[j], &bits, 4);
        }
        char b[96];
        snprintf(b, sizeof(b), " [%u]=(%.2f %.2f %.2f)", idx, c[0], c[1], c[2]);
        line += b;
      }
      float m3;
      memcpy(&m3, &m_xfMtx[(m_mtxIdxA & 63) * 4 + 3], 4);
      // GX depth range of the draw: eye z from the position matrix, then the projection.
      auto f32 = [](uint32_t b) {
        float f;
        memcpy(&f, &b, 4);
        return f;
      };
      const uint32_t* m = &m_xfMtx[(m_mtxIdxA & 63) * 4];
      float p4 = f32(m_proj[4]), p5 = f32(m_proj[5]), dmin = 9, dmax = -9;
      float p0 = f32(m_proj[0]), p1 = f32(m_proj[1]), p2 = f32(m_proj[2]), p3 = f32(m_proj[3]);
      float xmin = 9, xmax = -9, ymin = 9, ymax = -9;
      const uint8_t* vv = p + 3 + offset;
      for (uint32_t n = 0; n < count; n++, vv += stride) {
        uint32_t idx = attrs[gxfifo::kAttrPos].type == 2 ? vv[0] : (uint32_t)vv[0] << 8 | vv[1];
        const uint8_t* e = hostPhys(pa.base + idx * pa.stride);
        float x = f32(be32(e)), y = f32(be32(e + 4)), z = f32(be32(e + 8));
        float ez = f32(m[8]) * x + f32(m[9]) * y + f32(m[10]) * z + f32(m[11]);
        float d = m_projType ? 1 + p4 * ez + p5 : 1 + (p4 * ez + p5) / -ez;
        float ex = f32(m[0]) * x + f32(m[1]) * y + f32(m[2]) * z + f32(m[3]);
        float ey = f32(m[4]) * x + f32(m[5]) * y + f32(m[6]) * z + f32(m[7]);
        float nx = m_projType ? p0 * ex + p1 : (p0 * ex + p1 * ez) / -ez;
        float ny = m_projType ? p2 * ey + p3 : (p2 * ey + p3 * ez) / -ez;
        xmin = nx < xmin ? nx : xmin, xmax = nx > xmax ? nx : xmax, ymin = ny < ymin ? ny : ymin, ymax = ny > ymax ? ny : ymax;
        dmin = d < dmin ? d : dmin, dmax = d > dmax ? d : dmax;
      }
      LOG_INFO("pos stages=%u n=%u base %08X stride %u mtx %u tx %.1f depth %.5f..%.5f ndc x %.2f..%.2f y %.2f..%.2f:%s",
               field(m_genMode, 4, 10) + 1, count, pa.base, pa.stride, m_mtxIdxA & 63, m3, dmin, dmax, xmin, xmax, ymin,
               ymax, line.c_str());
    }
  }
  const settings::Settings& st = settings::get();
  bool stretch = st.widescreen && !m_menuMode && !m_offscreen && st.hud != settings::Hud2D::Stretched && m_projType == 1 &&
                 isFullScreen2d(p, count, attrs, vat);
  // Screen-capture effects (the glass shatter at a tee shot, the photo cards that fly off at camera cuts, the
  // hole-out photo, the iris into a match): the game copies the whole frame and draws it on shards or a
  // card in its 4:3 space. The copy holds the full-width frame, so these draws are stretched over the window
  // like the frame they show; narrowed they squeezed it into a 4:3 area. MGTT_WS_CAPTURE=0 = old (A/B).
  static const bool captureStretch = !getenv("MGTT_WS_CAPTURE") || atoi(getenv("MGTT_WS_CAPTURE")) != 0;
  if (captureStretch && st.widescreen && m_inMatch && !m_menuMode && !m_offscreen && samplesScreenCapture()) {
    stretch = true;
    m_frameCapture = true;  // full-screen 2D over it (the iris mask into a match) stretches with it
  }
  if (st.widescreen && m_inMatch && !m_menuMode && !m_offscreen && st.hud != settings::Hud2D::Stretched &&
      m_projType == 1) {
    // (The mask check runs for already stretched draws too: its full-width bands are full-screen 2D.)
    float x0, x1, y0, y1;
    const bool zOff = !(m_bp40 & 1), textured = field(m_bpShadow[0x28], 1, 6);
    if (zOff && textured && !field(m_tex[field(m_bpShadow[0x28], 3, 0)].image1, 1, 21) &&  // preloaded: image3 stale
        ndcBox(p, count, attrs, vat, x0, x1, y0, y1)) {
      // A screen mask (the star iris): a quad with the shape plus bars that fill the rest of the 4:3 frame,
      // all one texture, depth compare off. Its signature in one frame: that texture on a full-width band at the
      // top, one at the bottom, a piece against the left edge and one against the right edge. The texture is
      // then stretched for 5 s, so the quad (drawn before its bars) and the next iris match the bars.
      {
        const uint32_t tex = (field(m_tex[field(m_bpShadow[0x28], 3, 0)].image3, 24, 0) << 5) & guest::kMemMask;
        const bool full = x0 <= -0.98f && x1 >= 0.98f;
        uint8_t edges = 0;
        if (full && y1 >= 0.98f && y0 > -0.8f) edges |= 1;   // top band
        if (full && y0 <= -0.85f && y1 < 0.9f) edges |= 2;   // bottom band
        if (x0 <= -0.98f && x1 < 0.9f) edges |= 4;           // left piece
        if (x1 >= 0.98f && x0 > -0.9f) edges |= 8;           // right piece
        if (edges && (m_maskEdges[tex] |= edges) == 15) m_maskTex[tex] = m_frameSerial;
        // The first iris frame: the left piece comes before the right one, so the signature is not complete yet.
        // A side piece of a texture that already formed both bands is part of the mask: narrowed, its dark edge
        // showed as a one-frame strip on the left (pressing A on the leaderboard).
        if ((edges & 12) && (m_maskEdges[tex] & 3) == 3) stretch = true;
        auto it = m_maskTex.find(tex);
        if (it != m_maskTex.end()) {
          if (m_frameSerial - it->second <= 300) stretch = true;
          else m_maskTex.erase(it);
        }
      }
    }
  }
  if (m_projType == 0) m_frameHas3d = true;
  static const bool forceDirty = getenv("MGTT_GX_FORCEDIRTY") != nullptr;  // experiment
  if (forceDirty) {
    put8(0x61);
    put32(0x41000000u | ((m_bp41 ^ 0x4) & 0xFFFFFF));
    put8(0x61);
    put32(0x41000000u | m_bp41);
  }
  // MGTT_GX_DRAWSTACK=<vertex count>[,...]: log the guest call stack of draws with these vertex counts
  // (the parser runs inside the game's FIFO writes, so it is the code that issued the draw).
  static const char* drawStack = getenv("MGTT_GX_DRAWSTACK");
  if (drawStack) {
    static int logged = 0;
    char keyN[16];
    snprintf(keyN, sizeof(keyN), ",%u,", count);
    if (logged < 60 && (std::string(",") + drawStack + ",").find(keyN) != std::string::npos) {
      logged++;
      LOG_INFO("GX draw of %u verts: %s", count, sched::currentBacktrace().c_str());
    }
  }
  // MGTT_GX_PAINT=<draw index>|n<vertex count>[,...]: draw these draws (per frame) solid white, opaque
  // (debugging; draw order varies from run to run, vertex counts do not).
  static const char* paint = getenv("MGTT_GX_PAINT");
  uint32_t drawIndex = m_drawInFrame++;
  const uint32_t seq0 = m_hudSeq++;
  if (paint) {
    char key[16], keyN[16];
    snprintf(key, sizeof(key), ",%u,", drawIndex);
    snprintf(keyN, sizeof(keyN), ",n%u,", count);
    char keyS[16];
    snprintf(keyS, sizeof(keyS), ",s%u,", field(m_genMode, 4, 10) + 1);  // s<TEV stages>
    std::string list = std::string(",") + paint + ",";
    if (list.find(key) != std::string::npos || list.find(keyN) != std::string::npos ||
        list.find(keyS) != std::string::npos) {
      auto bpw = [&](uint32_t val) {
        put8(0x61);
        put32(val);
      };
      bpw(0x00000000u | (m_genMode & ~(0xFu << 10)));  // one TEV stage
      bpw(0xC0000000u | 0x08FFFCu);                       // color = 1
      bpw(0xC1000000u | 0x08FFE0u);                       // alpha = konst (1)
      bpw(0x41000000u | 0x00011Du);                       // replace
      putRaw(p, size);
      bpw(0x00000000u | m_genMode);
      bpw(0xC0000000u | m_tevC0);
      bpw(0xC1000000u | m_tevA0);
      bpw(0x41000000u | m_bp41);
      return;
    }
  }
  // MGTT_GX_DRAWBP=<draw index>|s<TEV stages>:<reg>=<value>[;<reg>=<value>...]: BP overrides for one draw,
  // or for every draw with that many TEV stages (debugging).
  static const char* drawBp = getenv("MGTT_GX_DRAWBP");
  if (drawBp && (drawBp[0] == 's' ? (uint32_t)atoi(drawBp + 1) == field(m_genMode, 4, 10) + 1
                                  : (uint32_t)atoi(drawBp) == drawIndex)) {
    std::vector<uint32_t> regs;
    for (const char* q = strchr(drawBp, ':'); q && *q; q = strchr(q, ';')) {
      q++;
      unsigned r = 0, val = 0;
      if (sscanf(q, "%x=%x", &r, &val) == 2) {
        put8(0x61);
        put32(r << 24 | (val & 0xFFFFFF));
        regs.push_back(r);
      }
    }
    putRaw(p, size);
    for (uint32_t r : regs) {  // restore what the game set
      uint32_t val = r == 0x00 ? m_genMode : r == 0x41 ? m_bp41 : r == 0xC0 ? m_tevC0 : r == 0xC1 ? m_tevA0 : m_bpShadow[r];
      put8(0x61);
      put32(r << 24 | val);
    }
    return;
  }
  if (m_interpOn) noteDraw(p, count, attrs, stride);
  if (!stretch && m_projType == 1) placeHud(p);
  if (!stretch) {
    const bool rec = m_projType == 1 && hudRecording();
    putRaw(p, size);
    float x0, x1, y0, y1;
    const uint32_t prim = (p[0] >> 3) & 7;
    if (rec && m_hud.size() < 4096 && ndcBox(p, count, attrs, vat, x0, x1, y0, y1)) {
      // All vertices on one spot draws nothing (the game issues such strips between its sprites):
      // not recorded, and a run of moved draws may go on across it.
      if (x0 == x1 && y0 == y1 && prim < 5) {
        m_hudSeq = seq0;
        return;
      }
      // Points and lines: the box grows by half the point size / line width (BP 0x22, 1/6 pixel units).
      if (prim >= 5) {
        const float half = (prim == 7 ? field(m_bp22, 8, 8) : field(m_bp22, 8, 0)) / 12.0f;
        x0 -= half / 320.0f, x1 += half / 320.0f, y0 -= half / 240.0f, y1 += half / 240.0f;
      }
      static const bool hudLog = getenv("MGTT_HUD_LOG") != nullptr;
      const uint32_t fmtInfo = hudLog ? attrs[gxfifo::kAttrPos].type << 12 | gxfifo::vatReg(0, vat) & 0x1FF | (attrs[0].type ? 0x800 : 0) : 0;
      HudRec r{outStart, m_out.size(), x0, x1, y0, y1, {}, m_projKx, m_projKy, seq0, m_hudSeq, drawIndex, count,
               m_tex[0].image0, m_bp41 & 0xFFFF, prim, fmtInfo, m_frameHas3d, false, false, false};
      // Scissor: x in bits 12-22, y in bits 0-10, both +342; full = the 640x480 EFB.
      const int sx0 = (int)field(m_scis0, 11, 12) - 342, sy0 = (int)field(m_scis0, 11, 0) - 342;
      const int sx1 = (int)field(m_scis1, 11, 12) - 342, sy1 = (int)field(m_scis1, 11, 0) - 342;
      r.scissored = sx0 > 2 || sy0 > 2 || sx1 < 637 || sy1 < 477;
      memcpy(r.proj, m_proj, sizeof r.proj);
      m_hud.push_back(r);
    }
    return;
  }
  float kx, ky;
  projScale(m_projType, kx, ky);
  if (kx == 1.0f) {  // already full width (stretched HUD setting, wide camera)
    putRaw(p, size);
    return;
  }
  putProj(1.0f, ky);
  putRaw(p, size);
  putProj(kx, ky);
}

// A TEV stage of this draw samples a copy of the whole screen (CopyRecord::screen) that RAM still holds.
bool Bridge::samplesScreenCapture() const {
  if (m_copies.empty()) return false;
  const uint32_t stages = field(m_genMode, 4, 10) + 1;
  for (uint32_t s = 0; s < stages; s++) {
    const uint32_t order = m_bpShadow[0x28 + s / 2], sh = (s & 1) ? 12 : 0;
    if (!field(order, 1, sh + 6)) continue;  // no texture on this stage
    const TexMap& t = m_tex[field(order, 3, sh)];
    if (field(t.image1, 1, 21)) continue;  // preloaded into TMEM: not a copy
    auto it = m_copies.find((field(t.image3, 24, 0) << 5) & guest::kMemMask);
    // The record outlives the copy until the texture is next flushed; a texture of another size at that
    // address (a CMPR map loaded over an old capture) is not the capture.
    if (it != m_copies.end() && it->second.screen && field(t.image0, 10, 0) + 1 == it->second.width &&
        field(t.image0, 10, 10) + 1 == it->second.height)
      return true;
  }
  return false;
}

// A 2D draw over the whole 640-wide screen whose job is to cover it: a fade/flash over the 3D
// scene, or a clear quad (depth test "always" with depth writes). Pure 2D screens stay 4:3.
bool Bridge::isFullScreen2d(const uint8_t* p, uint32_t count, const gxfifo::Attr* attrs, uint32_t vat) {
  bool clearLike = (m_bp40 & 0x1F) == 0x1F;  // enabled, ALWAYS, update
  if (!m_frameHas3d && !clearLike && !m_frameCapture) return false;
  // Any position format (the course fly-by's darkening filter is not direct F32), indexed or per-vertex
  // matrices: ndcBox decodes them all.
  float lo, hi, y0, y1;
  if (!ndcBox(p, count, attrs, vat, lo, hi, y0, y1)) return false;
  static const bool dbg = getenv("MGTT_GX_FSDEBUG") != nullptr;
  if (dbg && count >= 4 && !clearLike && hi - lo > 1.5f && (m_bp41 & 0xFFFF) != 0x04BD) {
    static int logged = 0;
    if (logged++ < 300)
      LOG_INFO("2D draw n=%u blend %04X 3d=%d clear=%d mtx %u x %.3f..%.3f y %.3f..%.3f", count, m_bp41 & 0xFFFF,
               m_frameHas3d, clearLike, m_mtxIdxA & 63, lo, hi, y0, y1);
  }
  return lo <= -0.98f && hi >= 0.98f;
}

// The scale for the game's projection of this type (0 perspective, 1 orthographic). In a match
// the game's 4:3 projections are narrowed horizontally by (4/3) / aspect: perspective (3D) sees
// more to the sides (Hor+) and orthographic (2D) ends up centered at 4:3, or stays stretched if
// the user prefers. In the front-end menus (stretch_menus) the whole 4:3 frame is stretched to the
// window instead and zoomed vertically over the margins the menu art leaves for TV overscan; 2D
// and 3D stay aligned (team select draws 3D players inside 2D frames).
// The current perspective projection was built from the wide camera aspect (p00 at 0x1020, p11 at 0x1022).
bool Bridge::isWideCamera() const {
  float p00, p11;
  memcpy(&p00, &m_proj[0], 4);
  memcpy(&p11, &m_proj[2], 4);
  return widescreen::isWideCameraProjection(p00, p11);
}

void Bridge::projScale(uint32_t type, float& kx, float& ky) const {
  kx = ky = 1.0f;
  const settings::Settings& st = settings::get();
  if (!st.widescreen) return;
  // Render-to-texture passes (shadow silhouettes into a square) keep the game's own projection:
  // narrowing them squashed the shadows with a centered HUD. MGTT_WS_FIXES=0 = old (A/B tests).
  static const bool wsFixes = !getenv("MGTT_WS_FIXES") || atoi(getenv("MGTT_WS_FIXES")) != 0;
  if (m_offscreen && wsFixes) return;
  if (m_menuMode) {
    ky = settings::cropAspectFactor() < 1.0f ? 1.0f : kMenuZoom;
    kx = menuKx();
    return;
  }
  if (type == 1 && st.hud == settings::Hud2D::Stretched) return;
  // Wide camera (game_options.cpp): the game built this perspective at the window's aspect already
  // (p11/p00 = the aspect we wrote into its camera), so narrowing it again would shrink the image.
  if (type == 0 && isWideCamera()) return;
  kx = (4.0f / 3.0f) / settings::g_displayAspect.load();
}

// Stretched menus on an ultrawide screen: the 4:3 frame is stretched at most to menu_max_aspect (16:9 by
// default) and pillarboxed beyond it (the margins are cleared black, BP 0x4F/0x50). 1 = fill the window.
float Bridge::menuKx() {
  // g_displayAspect is the whole frame's; the window shows the overscan crop of it (cropAspectFactor).
  const float cap = settings::get().menuMaxAspect * settings::cropAspectFactor(), a = settings::g_displayAspect.load();
  return cap > 0.0f && a > cap * 1.001f ? cap / a : 1.0f;
}

// Emits the whole projection block (Aurora only accepts all 7 registers) with the horizontal terms
// scaled by kx and the vertical ones by ky (1 = the game's own bits).
void Bridge::putProj(float kx, float ky) {
  m_projKx = kx, m_projKy = ky;
  m_hudState.on = false;
  m_hudSeq++;  // a HUD run must not span a projection the bridge emitted itself
  if (m_interpOn) recordProj(m_out.size());
  put8(0x10);
  put32(0x00061020);
  for (int i = 0; i < 7; i++) {
    uint32_t bits = m_proj[i];
    float k = i < 2 ? kx : i < 4 ? ky : 1.0f;
    if (k != 1.0f) {
      float f;
      memcpy(&f, &bits, 4);
      f *= k;
      memcpy(&bits, &f, 4);
    }
    put32(bits);
  }
}

// HUD placement (see HudRec). Records are taken for in-match 2D outside render-to-texture passes, and
// only when a setting moves something (or MGTT_HUD_LOG asks): hud = centered at 100% records nothing.
bool Bridge::hudRecording() const {
  static const bool legacy = getenv("MGTT_HUD_LEGACY") != nullptr;  // the old per-frame grouping (A/B tests)
  if (!legacy) return false;
  if (!m_inMatch || m_menuMode || m_offscreen) return false;
  static const bool log = getenv("MGTT_HUD_LOG") != nullptr;
  if (log || hudHidden()) return true;
  const settings::Settings& st = settings::get();
  if (st.hud == settings::Hud2D::Stretched) return false;
  return (st.widescreen && st.hud == settings::Hud2D::Edges) || st.hudScale != 100;
}

// The NDC box of a 2D draw under the game's own (orthographic) projection, with the position matrix
// current at the draw (direct or indexed positions, per-vertex PNMTXIDX).
bool Bridge::ndcBox(const uint8_t* p, uint32_t count, const gxfifo::Attr* attrs, uint32_t vat, float& x0, float& x1,
                    float& y0, float& y1) const {
  const gxfifo::Attr& pos = attrs[gxfifo::kAttrPos];
  if (!pos.type || count == 0) return false;
  const uint32_t vatA = gxfifo::vatReg(0, vat), fmt = field(vatA, 3, 1);
  if (fmt > 4) return false;
  const int comps = field(vatA, 1, 0) ? 3 : 2;
  const float q = 1.0f / float(1u << field(vatA, 5, 4));
  static const int csz[5] = {1, 1, 2, 2, 4};
  uint32_t off = 0, stride = 0;
  for (int i = 0; i < gxfifo::kNumAttrs; i++) {
    if (i < gxfifo::kAttrPos) off += attrs[i].size;
    stride += attrs[i].size;
  }
  auto f32 = [](uint32_t b) {
    float f;
    memcpy(&f, &b, 4);
    return f;
  };
  auto comp = [&](const uint8_t* e, int c) -> float {
    e += c * csz[fmt];
    switch (fmt) {
    case 0: return e[0] * q;
    case 1: return (int8_t)e[0] * q;
    case 2: return (uint16_t)(e[0] << 8 | e[1]) * q;
    case 3: return (int16_t)(e[0] << 8 | e[1]) * q;
    default: return f32(be32(e));
    }
  };
  const float p0 = f32(m_proj[0]), p1 = f32(m_proj[1]), p2 = f32(m_proj[2]), p3 = f32(m_proj[3]);
  x0 = y0 = 1e9f, x1 = y1 = -1e9f;
  const uint8_t* v = p + 3;
  for (uint32_t n = 0; n < count; n++, v += stride) {
    const uint8_t* e;
    if (pos.type == 1) e = v + off;
    else {
      const uint32_t idx = pos.type == 2 ? v[off] : (uint32_t)v[off] << 8 | v[off + 1];
      e = hostPhys(m_arrays[0].base + idx * m_arrays[0].stride);
    }
    const float x = comp(e, 0), y = comp(e, 1), z = comps == 3 ? comp(e, 2) : 0.0f;
    const uint32_t row = attrs[0].type ? (v[0] & 63) : (m_mtxIdxA & 63);
    const uint32_t* m = &m_xfMtx[row * 4];
    const float ex = f32(m[0]) * x + f32(m[1]) * y + f32(m[2]) * z + f32(m[3]);
    const float ey = f32(m[4]) * x + f32(m[5]) * y + f32(m[6]) * z + f32(m[7]);
    float cx = p0 * ex + p1, cy = p2 * ey + p3;
    if (m_projType == 0) {  // perspective: p1/p3 multiply eye z, then the divide by -z
      const float ez = f32(m[8]) * x + f32(m[9]) * y + f32(m[10]) * z + f32(m[11]);
      if (!(ez < 0.0f)) return false;
      cx = (p0 * ex + p1 * ez) / -ez, cy = (p2 * ey + p3 * ez) / -ez;
    }
    x0 = std::min(x0, cx), x1 = std::max(x1, cx), y0 = std::min(y0, cy), y1 = std::max(y1, cy);
  }
  return std::isfinite(x0) && std::isfinite(x1) && std::isfinite(y0) && std::isfinite(y1);
}

// Z freeze (GEN_MODE bit 19, GXSetCoPlanar): on hardware a primitive drawn with it on takes its depth from the
// plane of the last triangle drawn with it off. Mario Golf's main menu and character select draw the top band
// of the background again at the near plane, coplanar with a far quad drawn just before it, so the band stays
// behind the menu cards; drawn at its own depth it covered their tops. The plane of this draw's first triangle:
// depth (viewport z / 16777215, 0 near) = a * x + b * y + c in EFB pixels of Aurora's logical viewport space
// (left = xOrig - 342 - width / 2), with the projection scale in effect (widescreen) applied to x and y.
bool Bridge::zfreezePlane(const uint8_t* p, uint32_t count, const gxfifo::Attr* attrs, uint32_t vat,
                          float out[3]) const {
  const gxfifo::Attr& pos = attrs[gxfifo::kAttrPos];
  if (!pos.type || count < 3) return false;
  const uint32_t vatA = gxfifo::vatReg(0, vat), fmt = field(vatA, 3, 1);
  if (fmt > 4) return false;
  const int comps = field(vatA, 1, 0) ? 3 : 2;
  const float q = 1.0f / float(1u << field(vatA, 5, 4));
  static const int csz[5] = {1, 1, 2, 2, 4};
  uint32_t off = 0, stride = 0;
  for (int i = 0; i < gxfifo::kNumAttrs; i++) {
    if (i < gxfifo::kAttrPos) off += attrs[i].size;
    stride += attrs[i].size;
  }
  auto f32 = [](uint32_t b) {
    float f;
    memcpy(&f, &b, 4);
    return f;
  };
  auto comp = [&](const uint8_t* e, int c) -> float {
    e += c * csz[fmt];
    switch (fmt) {
    case 0: return e[0] * q;
    case 1: return (int8_t)e[0] * q;
    case 2: return (uint16_t)(e[0] << 8 | e[1]) * q;
    case 3: return (int16_t)(e[0] << 8 | e[1]) * q;
    default: return f32(be32(e));
    }
  };
  const float p0 = f32(m_proj[0]), p1 = f32(m_proj[1]), p2 = f32(m_proj[2]), p3 = f32(m_proj[3]);
  const float p4 = f32(m_proj[4]), p5 = f32(m_proj[5]);
  const float vsx = f32(m_vp[0]), vsy = f32(m_vp[1]), vsz = f32(m_vp[2]);
  const float vox = f32(m_vp[3]), voy = f32(m_vp[4]), voz = f32(m_vp[5]);
  float sx[3], sy[3], d[3];
  const uint8_t* v = p + 3;
  for (int n = 0; n < 3; n++, v += stride) {
    const uint8_t* e;
    if (pos.type == 1) e = v + off;
    else {
      const uint32_t idx = pos.type == 2 ? v[off] : (uint32_t)v[off] << 8 | v[off + 1];
      e = hostPhys(m_arrays[0].base + idx * m_arrays[0].stride);
    }
    const float x = comp(e, 0), y = comp(e, 1), z = comps == 3 ? comp(e, 2) : 0.0f;
    const uint32_t row = attrs[0].type ? (v[0] & 63) : (m_mtxIdxA & 63);
    const uint32_t* m = &m_xfMtx[row * 4];
    const float ex = f32(m[0]) * x + f32(m[1]) * y + f32(m[2]) * z + f32(m[3]);
    const float ey = f32(m[4]) * x + f32(m[5]) * y + f32(m[6]) * z + f32(m[7]);
    const float ez = f32(m[8]) * x + f32(m[9]) * y + f32(m[10]) * z + f32(m[11]);
    float cx, cy, cz;
    if (m_projType == 0) {  // perspective: w = -z
      if (!(ez < 0.0f)) return false;
      cx = (p0 * ex + p1 * ez) / -ez, cy = (p2 * ey + p3 * ez) / -ez, cz = (p4 * ez + p5) / -ez;
    } else {
      cx = p0 * ex + p1, cy = p2 * ey + p3, cz = p4 * ez + p5;
    }
    sx[n] = vox - 342.0f + vsx * cx * m_projKx;
    sy[n] = voy - 342.0f + vsy * cy * m_projKy;
    d[n] = (voz + vsz * cz) / 16777215.0f;
  }
  const float e1x = sx[1] - sx[0], e1y = sy[1] - sy[0], e1d = d[1] - d[0];
  const float e2x = sx[2] - sx[0], e2y = sy[2] - sy[0], e2d = d[2] - d[0];
  const float nz = e1x * e2y - e1y * e2x;  // twice the screen area
  if (!(std::fabs(nz) > 1e-3f)) return false;
  const float a = -(e1y * e2d - e1d * e2y) / nz, b = -(e1d * e2x - e1x * e2d) / nz;
  out[0] = a, out[1] = b, out[2] = d[0] - a * sx[0] - b * sy[0];
  return std::isfinite(out[0]) && std::isfinite(out[1]) && std::isfinite(out[2]);
}

// In-match HUD placement by widget. Every HUD element of a match is drawn through one master routine in the
// gameplay module (C/L/V, linked at 0x80400000): 0x804315F8 calls a routine per widget, and the return address
// in that call (the frame just inside 0x804315F8) names the widget whatever it is doing on screen (sliding in,
// pulsing, being rebuilt). The power meter has its own master (0x8046BAE4). Mapped from MGTT_HUD_SITES-style
// logs of call chains and screen boxes over two holes (stroke play): which side of the 4:3 frame each widget
// lives on, and the corner its size scales around. Anything not listed keeps the game's placement (centered).
namespace {
enum class HudSide : int8_t { Left = -1, None = 0, Right = 1 };
struct HudWidget {
  region::Addr site;  // return address inside 0x804315F8 (or 0x8046BAE4 for the meter)
  HudSide side;       // edge it moves to (hud = edges)
  float pivotY;       // y it scales around (hud_scale): +1 top, -1 bottom
  bool fixed;         // world-anchored or full-screen: never moved or scaled (still hidden by F9)
};
constexpr HudWidget kHudWidgets[] = {
    {{0x80430AC0, 0x80432CC4}, HudSide::Left, 1, false},   // hole number / par (top left)
    {{0x80430B64, 0x80432EF0}, HudSide::Left, 1, false},   //   par line
    {{0, 0x80432E10}, HudSide::Left, 1, false},  // the European version draws both again
    {{0, 0x80432F94}, HudSide::Left, 1, false},
    {{0x80430928, 0x80432B0C}, HudSide::Left, 1, false},   //   its banner
    {{0x80430738, 0x80432914}, HudSide::Left, -1, false},  // club and shot panel (left)
    {{0x80430730, 0x8043290C}, HudSide::Left, -1, false},  // shot type (bottom left)
    {{0x80430918, 0x80432AF8}, HudSide::Right, 1, false},  // wind and score (top right)
    {{0x8043075C, 0x8043293C}, HudSide::Right, 1, false},  // PIN distance (top right)
    {{0x80430728, 0x80432904}, HudSide::Right, -1, false}, // ball lie / Toad (right)
    {{0x80431188, 0x804336CC}, HudSide::Right, -1, false}, // ball (bottom right)
    {{0x80431208, 0x804337D4}, HudSide::Right, -1, false}, //   its marks
    {{0x80431264, 0x804337D4}, HudSide::Right, -1, false}, //   its marks
    {{0x8043126C, 0x804337DC}, HudSide::None, -1, false},  // centre messages
    {{0x80430720, 0x804328FC}, HudSide::None, 0, true},    // world markers (pin, landing point, distances)
    {{0x80430920, 0x80432B04}, HudSide::None, 0, true},    // shot path markers (world)
    {{0x80430718, 0x804328F4}, HudSide::None, 0, true},    // full-screen layer
};
constexpr region::Addr kHudMaster{0x804315F8, 0x80433B74};
// Routines that draw one widget on their own (any call inside them is that widget).
constexpr HudWidget kHudMasters[] = {
    {{0x8046BAE4, 0x8047300C}, HudSide::None, -1, false},  // power meter (bottom centre)
    {{0x804B4124, 0x804B9DE4}, HudSide::Left, 1, false},   // course emblem (top left, next to the hole number)
};
}  // namespace
static void encodeProj(uint8_t* out, const uint32_t proj[7], float ax, float bx, float ay, float by);

void Bridge::placeHud(const uint8_t* p) {
  (void)p;
  const settings::Settings& st = settings::get();
  const bool hidden = hudHidden(), edges = st.widescreen && st.hud == settings::Hud2D::Edges,
             scaled = st.hudScale != 100 && st.hud != settings::Hud2D::Stretched;
  bool want = false;
  float ax = 1, bx = 0, ay = 1, by = 0;
  if (m_inMatch && !m_menuMode && !m_offscreen && (hidden || edges || scaled)) {
    uint32_t ra[10];
    const int n = sched::currentCallers(ra, 10);
    const HudWidget* w = nullptr;
    bool hud = false;
    for (int i = 1; i < n && !hud; i++) {
      for (const HudWidget& m : kHudMasters)
        if (ra[i] == m.site) w = &m, hud = true;
      if (hud || ra[i] != kHudMaster) continue;
      hud = true;
      for (const HudWidget& h : kHudWidgets)
        if (h.site == ra[i - 1]) w = &h;
    }
    if (hud && hidden) {
      want = true, bx = 10.0f;  // far off the right side: clipped
    } else if (w && !w->fixed) {
      float kx, ky;
      projScale(1, kx, ky);  // the narrowing in effect for 2D (centered HUD)
      const float s = scaled ? st.hudScale / 100.0f : 1.0f;
      const float side = (float)w->side, pivotX = side;
      ax = kx * s;
      bx = kx * pivotX * (1 - s) + (edges ? side * (1 - kx) : 0.0f);
      ay = s;
      by = w->pivotY * (1 - s);
      want = ax != kx || bx != 0 || ay != 1 || by != 0;
    }
  }
  if (want) {
    if (m_hudState.on && m_hudState.ax == ax && m_hudState.bx == bx && m_hudState.ay == ay && m_hudState.by == by)
      return;
    m_hudSeq++;
    if (m_interpOn) recordProj(m_out.size());
    uint8_t block[5 + 4 * 7];
    encodeProj(block, m_proj, ax, bx, ay, by);
    putRaw(block, sizeof block);
    m_hudState = {true, ax, bx, ay, by};
    m_projKx = ax, m_projKy = ay;
  } else if (m_hudState.on) {
    float kx, ky;
    projScale(m_projType, kx, ky);
    putProj(kx, ky);  // back to the game's projection (narrowed as usual)
  }
}

// Writes a whole projection block: words 0-1 as p*ax (+bx on the offset), 2-3 as p*ay (+by), 4-6 as the
// game wrote them. With bx = by = 0 the bytes equal putProj(ax, ay).
static void encodeProj(uint8_t* out, const uint32_t proj[7], float ax, float bx, float ay, float by) {
  out[0] = 0x10;
  const uint32_t hdr = 0x00061020;
  for (int b = 0; b < 4; b++) out[1 + b] = (uint8_t)(hdr >> (24 - 8 * b));
  for (int i = 0; i < 7; i++) {
    uint32_t bits = proj[i];
    if (i < 4) {
      const float k = i < 2 ? ax : ay, add = i == 1 ? bx : i == 3 ? by : 0.0f;
      if (k != 1.0f || add != 0.0f) {
        float f;
        memcpy(&f, &bits, 4);
        if (k != 1.0f) f *= k;
        if (add != 0.0f) f += add;
        memcpy(&bits, &f, 4);
      }
    }
    for (int b = 0; b < 4; b++) out[5 + 4 * i + b] = (uint8_t)(bits >> (24 - 8 * b));
  }
}

void Bridge::commitHud() {
  m_hudIns.clear();
  m_pointsPrev.swap(m_points);
  widescreen::takePoints(m_points);
  if (m_hud.empty()) return;
  // MGTT_HUD_LOG=<every n frames>[,<from frame>]: records, groups and inserts of those frames (60 at most).
  static const int logEvery = getenv("MGTT_HUD_LOG") ? std::max(1, atoi(getenv("MGTT_HUD_LOG"))) : 0;
  static const uint32_t logFrom =
      getenv("MGTT_HUD_LOG") && strchr(getenv("MGTT_HUD_LOG"), ',') ? (uint32_t)atoi(strchr(getenv("MGTT_HUD_LOG"), ',') + 1) : 0;
  static int logged = 0;
  const bool log = logEvery && m_frameSerial >= logFrom && m_frameSerial % (uint32_t)logEvery == 0 && logged < 60;
  if (!m_frameHas3d) {  // pure 2D in-match screens (play select, results) stay as they are
    if (log) LOG_INFO("HUD frame %u: %zu 2D draws, no 3D: unchanged", m_frameSerial, m_hud.size());
    m_hud.clear();
    m_hudPrev.clear();
    return;
  }
  // The playing HUD comes with labels placed on world points (PIN marker, aim distances): frames whose
  // 2D has none of those (the hole intro over a still of the course, transitions) stay as the game made
  // them, as they are composed for the 4:3 frame.
  if (m_points.empty() && m_pointsPrev.empty()) {
    if (log) LOG_INFO("HUD frame %u: %zu 2D draws, no world points: unchanged", m_frameSerial, m_hud.size());
    m_hud.clear();
    m_hudPrev.clear();
    return;
  }
  const settings::Settings& st = settings::get();
  // Thresholds in game NDC (the 4:3 frame is -1..1 both ways), tuned on MGTT_HUD_LOG dumps of hole 1
  // (tee, swing, flight, green, putting, messages). MGTT_HUD_* override them for tuning.
  auto envf = [](const char* k, float d) { return getenv(k) ? (float)atof(getenv(k)) : d; };
  static const float gap = envf("MGTT_HUD_GAP", 0.006f);    // boxes this close are one element
  static const float dead = envf("MGTT_HUD_DEAD", 0.30f);   // groups centred within it stay put
  static const float ramp = envf("MGTT_HUD_RAMP", 0.30f);   // ...and get the full edge shift beyond dead + ramp
  static const float bigW = envf("MGTT_HUD_WIDE", 1.6f), bigH = envf("MGTT_HUD_TALL", 1.2f);
  const size_t n = m_hud.size();
  // World-anchored 2D: a box holding a point the world-to-screen function returned this or last frame.
  for (HudRec& r : m_hud)
    for (const auto* pts : {&m_points, &m_pointsPrev})
      for (const widescreen::ScreenPoint& pt : *pts) {
        const float px = pt.x / 320.0f - 1, py = 1 - pt.y / 240.0f;
        if (px >= r.x0 - 0.02f && px <= r.x1 + 0.02f && py >= r.y0 - 0.02f && py <= r.y1 + 0.02f) r.world = true;
      }
  // Groups of draws that form one element. Boxes join when they overlap or nearly touch; wide bars (the
  // power meter, message bands) only on a real overlap; draws of one text line (text-sized, similar
  // height, overlapping rows) also across the space between words. Full-screen draws (fades, backdrops)
  // join nothing and never move. Two rules keep separate elements apart where they touch:
  // - moving draws (not at the same place last frame: scrolling messages, sliding panels, meter cursors)
  //   join only each other, or a resting bar they lie on (the cursor on the meter);
  // - a draw lying on a bar (the golfer icon at the meter's end) joins other draws only when their
  //   centre is within the bar's span, so the club panel beside the meter stays a separate element.
  auto screen = [](const HudRec& r) { return r.x1 - r.x0 >= 1.9f && r.y1 - r.y0 >= 1.9f; };
  auto big = [&](const HudRec& r) { return r.x1 - r.x0 >= bigW || r.y1 - r.y0 >= bigH; };
  auto isBar = [&](const HudRec& r) { return r.x1 - r.x0 >= 0.8f && !screen(r); };
  auto overlaps = [](const HudRec& a, const HudRec& b) { return a.x0 <= b.x1 && b.x0 <= a.x1 && a.y0 <= b.y1 && b.y0 <= a.y1; };
  for (HudRec& r : m_hud) {
    r.moving = true;
    for (const HudPrev& q : m_hudPrev)
      if (q.tex == r.tex && q.count == r.count && q.prim == r.prim && std::fabs(q.x0 - r.x0) < 0.002f &&
          std::fabs(q.x1 - r.x1) < 0.002f && std::fabs(q.y0 - r.y0) < 0.002f && std::fabs(q.y1 - r.y1) < 0.002f) {
        r.moving = false;
        break;
      }
  }
  m_hudPrev.clear();
  for (const HudRec& r : m_hud) m_hudPrev.push_back({r.tex, r.count, r.prim, r.x0, r.x1, r.y0, r.y1});
  for (HudRec& r : m_hud) {
    if (isBar(r) || screen(r)) continue;
    for (const HudRec& b : m_hud)
      if (&b != &r && isBar(b) && b.moving == r.moving && overlaps(r, b)) {
        r.bx0 = r.attached ? std::min(r.bx0, b.x0) : b.x0, r.bx1 = r.attached ? std::max(r.bx1, b.x1) : b.x1;
        r.attached = true;
      }
  }
  std::vector<uint32_t> parent(n);
  for (uint32_t i = 0; i < n; i++) parent[i] = i;
  auto find = [&](uint32_t i) {
    while (parent[i] != i) i = parent[i] = parent[parent[i]];
    return i;
  };
  auto joins = [&](const HudRec& a, const HudRec& b) {
    const bool barA = isBar(a), barB = isBar(b);
    if (a.moving != b.moving) {  // only a moving draw on a resting bar
      const HudRec& rest = a.moving ? b : a;
      const HudRec& mov = a.moving ? a : b;
      return isBar(rest) && !isBar(mov) && overlaps(a, b);
    }
    if (barA || barB) return overlaps(a, b);
    if (a.attached != b.attached) {
      const HudRec& att = a.attached ? a : b;
      const HudRec& other = a.attached ? b : a;
      const float cx = (other.x0 + other.x1) / 2;
      if (cx < att.bx0 || cx > att.bx1) return false;
    }
    if (a.x0 <= b.x1 + gap && b.x0 <= a.x1 + gap && a.y0 <= b.y1 + gap && b.y0 <= a.y1 + gap) return true;
    const float ha = a.y1 - a.y0, hb = b.y1 - b.y0;
    if (ha > 0.01f && hb > 0.01f && ha < 0.12f && hb < 0.12f && ha < 2 * hb && hb < 2 * ha) {
      const float yov = std::min(a.y1, b.y1) - std::max(a.y0, b.y0), hmin = std::min(ha, hb);
      const float xgap = std::max(a.x0, b.x0) - std::min(a.x1, b.x1);
      return yov >= 0.5f * hmin && xgap <= 0.8f * hmin;
    }
    return false;
  };
  for (uint32_t i = 0; i < n; i++) {
    const HudRec& a = m_hud[i];
    if (screen(a) || !a.after3d) continue;
    for (uint32_t j = i + 1; j < n; j++) {
      const HudRec& b = m_hud[j];
      if (screen(b) || !b.after3d) continue;
      if (joins(a, b)) parent[find(i)] = find(j);
    }
  }
  struct Group {
    float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
    bool hold = false, world = false, big = false, screen = false, before3d = false;
    float shift = 0;  // edge HUD: the move toward the screen edge as a fraction of (1 - k), -1..1
    float px = 0, py = 0;  // scaling pivot in game NDC
    uint32_t draws = 0;
  };
  std::unordered_map<uint32_t, Group> groups;
  for (uint32_t i = 0; i < n; i++) {
    Group& g = groups[find(i)];
    const HudRec& r = m_hud[i];
    g.x0 = std::min(g.x0, r.x0), g.x1 = std::max(g.x1, r.x1), g.y0 = std::min(g.y0, r.y0), g.y1 = std::max(g.y1, r.y1);
    g.hold |= r.veto || r.scissored;
    g.world |= r.world;
    g.big |= big(r);
    g.screen |= screen(r);
    g.before3d |= !r.after3d;
    g.draws++;
  }
  // The shift and the pivot follow the group's centre continuously, so panels that slide in or out
  // and scrolling messages move smoothly instead of jumping between centre and edge.
  auto ramp01 = [](float v) { return v <= 0 ? 0.0f : v >= 1 ? 1.0f : v; };
  for (auto& [id, g] : groups) {
    const float cx = (g.x0 + g.x1) / 2, cy = (g.y0 + g.y1) / 2;
    g.shift = (cx < 0 ? -1.0f : 1.0f) * ramp01((std::fabs(cx) - dead) / ramp);
    g.px = std::max(-1.0f, std::min(1.0f, cx / (dead + ramp)));
    g.py = std::max(-1.0f, std::min(1.0f, cy / (dead + ramp)));
  }
  // A tall panel over the course (the pause menu, the scorecard) makes the frame a menu: everything
  // stays where the game puts it, also with the hidden HUD (the menu must stay usable).
  bool menu = false;
  for (auto& [id, g] : groups)
    if (!g.screen && g.y1 - g.y0 >= bigH && g.x0 > -1.5f && g.x1 < 1.5f) menu = true;
  const bool hidden = hudHidden() && !menu;
  const bool edges = st.widescreen && st.hud == settings::Hud2D::Edges;
  const float h = st.hud == settings::Hud2D::Stretched ? 1.0f : st.hudScale / 100.0f;
  // The projection terms for record i: x' = ax * x + bx, y' = ay * y + by on the game's NDC (before the
  // emitted scale k). Returns false when the record keeps the projection in effect.
  auto xform = [&](uint32_t i, float& ax, float& bx, float& ay, float& by) {
    const HudRec& r = m_hud[i];
    const Group& g = groups[find(i)];
    ax = r.kx, bx = 0, ay = r.ky, by = 0;
    if (!r.after3d || g.before3d || r.veto || g.screen || menu) return false;
    if (hidden) {  // photo mode: the HUD goes far off the right side of the screen (clipped)
      bx = 8.0f;
      return true;
    }
    if (g.hold || g.world || g.big) return false;
    // Scale about the group's pivot in game NDC, then move toward the screen edge:
    // X = k * (h * x + px * (1 - h)) + shift * (1 - k).
    ax = r.kx * h;
    bx = r.kx * g.px * (1 - h) + (edges ? g.shift * (1 - r.kx) : 0.0f);
    ay = r.ky * h;
    by = r.ky * g.py * (1 - h);
    return ax != r.kx || bx != 0 || ay != r.ky || by != 0;
  };
  if (log) {
    logged++;
    LOG_INFO("HUD frame %u: %zu 2D draws, %zu points (+%zu prev), %zu groups%s", m_frameSerial, n, m_points.size(),
             m_pointsPrev.size(), groups.size(), menu ? " (menu: unchanged)" : "");
    for (const auto* pts : {&m_points, &m_pointsPrev})
      for (const widescreen::ScreenPoint& pt : *pts) LOG_INFO("HUD   point %.1f,%.1f", pt.x, pt.y);
    for (uint32_t i = 0; i < n; i++) {
      const HudRec& r = m_hud[i];
      LOG_INFO("HUD   rec %u draw %u n %u p%u v%04X tex %ux%u f%u blend %04X x %.3f..%.3f y %.3f..%.3f grp %u%s%s%s%s k %.3f%s%s", i,
               r.drawIdx, r.count, r.prim, r.fmt, field(r.tex, 10, 0) + 1, field(r.tex, 10, 10) + 1, field(r.tex, 4, 20), r.blend, r.x0,
               r.x1, r.y0, r.y1, find(i), r.after3d ? "" : " pre3d", r.scissored ? " scis" : "", r.veto ? " veto" : "",
               r.world ? " world" : "", r.kx, r.moving ? " mov" : "", r.attached ? " att" : "");
    }
    LOG_INFO("HUD   viewports:%s", m_vpLog.c_str());
    for (auto& [id, g] : groups)
      LOG_INFO("HUD   grp %u: %u draws x %.3f..%.3f y %.3f..%.3f shift %.2f%s%s%s%s%s", id, g.draws, g.x0, g.x1, g.y0, g.y1,
               g.shift, g.hold ? " hold" : "", g.world ? " world" : "", g.big ? " big" : "", g.screen ? " screen" : "",
               g.before3d ? " pre3d" : "");
  }
  // Insertions: the moved projection before each run of consecutive moved draws with the same transform
  // and game projection, the projection in effect after it.
  struct Ins {
    size_t at;
    uint8_t bytes[33];
  };
  std::vector<Ins> ins;
  float pax = 0, pbx = 0, pay = 0, pby = 0;
  bool open = false;
  for (uint32_t i = 0; i < n; i++) {
    float ax, bx, ay, by;
    const bool moves = xform(i, ax, bx, ay, by);
    const HudRec& r = m_hud[i];
    const bool joins = open && moves && i > 0 && r.seq0 == m_hud[i - 1].seq1 && ax == pax && bx == pbx && ay == pay &&
                       by == pby;
    if (open && !joins) {  // close the previous run
      const HudRec& q = m_hud[i - 1];
      ins.push_back({q.end, {}});
      encodeProj(ins.back().bytes, q.proj, q.kx, 0, q.ky, 0);
      open = false;
    }
    if (moves && !open) {
      ins.push_back({r.start, {}});
      encodeProj(ins.back().bytes, r.proj, ax, bx, ay, by);
      open = true;
    }
    pax = ax, pbx = bx, pay = ay, pby = by;
  }
  if (open) {
    const HudRec& q = m_hud[n - 1];
    ins.push_back({q.end, {}});
    encodeProj(ins.back().bytes, q.proj, q.kx, 0, q.ky, 0);
  }
  for (const Ins& in : ins) m_hudIns.push_back(in.at);  // frame interpolation shifts its offsets
  // In place, back to front: only the bytes after the first insertion point move.
  if (!ins.empty()) {
    const size_t old = m_out.size(), grow = ins.size() * 33;
    m_out.resize(old + grow);
    size_t src = old, dst = old + grow;
    for (size_t k = ins.size(); k-- > 0;) {
      const size_t len = src - ins[k].at;
      dst -= len;
      memmove(&m_out[dst], &m_out[ins[k].at], len);
      src = ins[k].at;
      dst -= 33;
      memcpy(&m_out[dst], ins[k].bytes, 33);
    }
  }
  if (log) LOG_INFO("HUD frame %u: %zu projection inserts", m_frameSerial, ins.size());
  m_hud.clear();
}

// Frame interpolation: a direct position-matrix load (GXLoadPosMtxImm: 12 words at a row boundary) is
// recorded with the offset of its first value word; any other write to rows 0x00-0x77 ends the row's record.
void Bridge::recordMtx(const uint8_t* p, uint32_t first, uint32_t count) {
  if (count == 12 && (first & 3) == 0 && first + 12 <= 0x78) {
    gxinterp::MtxRec r;
    r.off = (uint32_t)m_out.size() + 5;
    r.row = (uint8_t)(first >> 2);
    for (int k = 0; k < 12; k++) {
      r.bits[k] = be32(p + 5 + 4 * k);
      memcpy(&r.m[k], &r.bits[k], 4);
    }
    const int idx = (int)m_meta.mtx.size();
    if (idx >= 0x7FFF) {
      m_interpBad = true;
      return;
    }
    m_meta.mtx.push_back(r);
    for (int k = 0; k < 3; k++) m_meta.lastRow[r.row + k] = (int16_t)idx, m_liveRec[r.row + k] = (int16_t)idx;
    return;
  }
  const uint32_t last = std::min(first + count, 0x78u);
  for (uint32_t row = first >> 2; row * 4 < last; row++) m_meta.lastRow[row] = -1, m_liveRec[row] = -1;
}

// A whole projection block about to be emitted at m_out[start] (the bytes are read back after it is out).
void Bridge::recordProj(size_t start) {
  gxinterp::ProjRec r;
  r.off = (uint32_t)start + 5;
  m_meta.lastProj = (int32_t)m_meta.proj.size();
  m_meta.proj.push_back(r);
}

// Which matrix records the draw uses, and with which projection kind; the first draw keys the record.
void Bridge::noteDraw(const uint8_t* p, uint32_t count, const gxfifo::Attr* attrs, uint32_t stride) {
  const bool persp = m_projType == 0;
  auto mix = [](uint64_t h, uint64_t v) { return h ^ (v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2)); };
  const uint64_t k2 = mix(mix(mix(mix(mix(p[0], count), m_tex[0].image3 & 0xFFFFFF), m_tex[0].image0),
                              field(m_genMode, 4, 10)), m_bp41 & 0xFFFF);
  const uint64_t k1 = mix(k2, m_arrays[0].base);
  auto mark = [&](uint32_t row) {
    const int i = m_liveRec[row & 63];
    if (i < 0) {
      if (persp) m_meta.unkeyedPersp++;
      return;
    }
    gxinterp::MtxRec& r = m_meta.mtx[i];
    r.flags |= persp ? gxinterp::kPersp : gxinterp::kOrtho;
    if (!(r.flags & gxinterp::kKeyed)) {
      r.flags |= gxinterp::kKeyed;
      r.key1 = mix(k1, r.row);
      r.key2 = mix(k2, r.row);
    }
  };
  if (attrs[0].type == 1) {  // per-vertex PNMTXIDX (the row id 0, 3, 6, ...)
    uint64_t seen = 0;
    const uint8_t* v = p + 3;
    for (uint32_t n = 0; n < count; n++, v += stride) seen |= 1ull << (v[0] & 63);
    for (int r = 0; r < 64; r++)
      if (seen >> r & 1) mark((uint32_t)r);
  } else {
    mark(m_mtxIdxA & 63);
  }
}

// End of the frame (after commitHud): fill in the projection words, shift the offsets past commitHud's
// insertions, and decide whether the frame can be interpolated at all.
void Bridge::finishInterp() {
  if (!m_interpOn) return;
  if (!m_hudIns.empty()) {  // positions before the insertions -> after
    std::sort(m_hudIns.begin(), m_hudIns.end());
    auto shift = [&](uint32_t& off) {
      off += 33u * (uint32_t)(std::upper_bound(m_hudIns.begin(), m_hudIns.end(), (size_t)off) - m_hudIns.begin());
    };
    for (gxinterp::MtxRec& r : m_meta.mtx) shift(r.off);
    for (gxinterp::ProjRec& r : m_meta.proj) shift(r.off);
  }
  for (gxinterp::ProjRec& r : m_meta.proj)
    if (r.off + 28 <= m_out.size())
      for (int k = 0; k < 7; k++) r.bits[k] = be32(&m_out[r.off + 4 * k]);
    else
      m_interpBad = true;
  m_meta.serial = m_frameSerial;
  m_meta.eligible = !m_interpBad && m_inMatch && !m_menuMode && m_frameHas3d &&
                    hw::g_fastForward.load(std::memory_order_relaxed) == 1;
}

// A viewport narrower than the 640-wide screen in a match is a render-to-texture pass (the shadow
// silhouettes render into a small square, then copy it out).
void Bridge::updateOffscreen() {
  float sx;
  memcpy(&sx, &m_vp[0], 4);
  float w = 2.0f * fabsf(sx);
  m_offscreen = m_inMatch && w > 0.0f && w < 600.0f;
}

void Bridge::indexedXf(const uint8_t* p) {
  int arr = 12 + (p[0] - 0x20) / 8;
  uint32_t index = (uint32_t)p[1] << 8 | p[2];
  uint32_t len = (p[3] >> 4) + 1;
  ensureArray(arr, index * m_arrays[arr].stride + len * 4);
  static const bool hazard = getenv("MGTT_GX_HAZARD") != nullptr;
  if (hazard) noteUse(arr, m_arrays[arr].base + index * m_arrays[arr].stride, len * 4);
  uint32_t addr = (uint32_t)(p[3] & 0x0F) << 8 | p[4];
  const uint8_t* src = hostPhys(m_arrays[arr].base + index * m_arrays[arr].stride);
  for (uint32_t k = 0; k < len && addr + k < 0x100; k++) m_xfMtx[addr + k] = be32(src + 4 * k);
  if (m_interpOn && arr == 12 && addr < 0x78) m_interpBad = true;  // indexed position loads: not recorded
  putRaw(p, 5);
}

// MGTT_GX_DROP=bp43,xf1018,cp30,...: drop register loads (bridge debugging).
static bool dropped(const uint8_t* p) {
  static const char* env = getenv("MGTT_GX_DROP");
  if (!env) return false;
  char key[16];
  if (p[0] == 0x61) snprintf(key, sizeof(key), "bp%02x", p[1]);
  else if (p[0] == 0x08) snprintf(key, sizeof(key), "cp%02x", p[1]);
  else if (p[0] == 0x10) snprintf(key, sizeof(key), "xf%04x", (unsigned)(be32(p + 1) & 0xFFFF));
  else return false;
  return strstr(env, key) != nullptr;
}

// Widescreen: the content framebuffer has the window's aspect (Aurora STRETCH policy); the game's
// projections are rescaled per projScale. A whole GXSetProjection block is re-emitted by putProj,
// partial writes are patched in place.
void Bridge::xf(const uint8_t* p, uint32_t size) {
  uint32_t header = be32(p + 1);
  uint32_t first = header & 0xFFFF, count = (header >> 16) + 1;
  // MGTT_GX_XFAND=<addr>:<mask>[,...]: AND XF register values with a mask (debugging).
  static const char* xfAnd = getenv("MGTT_GX_XFAND");
  if (xfAnd) {
    static std::vector<uint8_t> patched;
    patched.assign(p, p + size);
    for (const char* q = xfAnd; q && *q; q = strchr(q, ',') ? strchr(q, ',') + 1 : nullptr) {
      unsigned addr = 0, mask = 0;
      if (sscanf(q, "%x:%x", &addr, &mask) != 2 || addr < first || addr >= first + count) continue;
      uint8_t* w = patched.data() + 5 + 4 * (addr - first);
      uint32_t val = be32(w) & mask;
      w[0] = (uint8_t)(val >> 24), w[1] = (uint8_t)(val >> 16), w[2] = (uint8_t)(val >> 8), w[3] = (uint8_t)val;
    }
    p = patched.data();
  }
  bool touchesVp = false;
  for (uint32_t k = 0; k < count && 5 + 4 * k + 4 <= size; k++) {
    uint32_t addr = first + k, val = be32(p + 5 + 4 * k);
    if (addr < 0x100) m_xfMtx[addr] = val;
    else if (addr >= 0x1020 && addr <= 0x1026) m_proj[addr - 0x1020] = val;
    else if (addr >= 0x101A && addr <= 0x101F) m_vp[addr - 0x101A] = val, touchesVp = true;
    else if (addr == 0x1018) m_mtxIdxA = val;
  }
  bool wasOffscreen = m_offscreen;
  if (touchesVp) {
    updateOffscreen();
    static const bool hudLog = getenv("MGTT_HUD_LOG") != nullptr;
    if (hudLog && m_vpLog.size() < 2000) {
      float vp[6];
      memcpy(vp, m_vp, sizeof vp);
      char b[96];
      snprintf(b, sizeof b, " [d%u %.0fx%.0f at %.0f,%.0f]", m_drawInFrame, 2 * fabsf(vp[0]), 2 * fabsf(vp[1]),
               vp[3] - 342 - fabsf(vp[0]), vp[4] - 342 - fabsf(vp[1]));
      m_vpLog += b;
    }
  }
  bool touchesProj = first <= 0x1026 && first + count > 0x1020;
  if (touchesProj) m_hudSeq++, m_hudState.on = false;
  if (touchesProj && first + count > 0x1026 && 5 + 4 * (0x1026 - first) + 4 <= size)
    m_projType = be32(p + 5 + 4 * (0x1026 - first));
  float kx = 1.0f, ky = 1.0f;
  if (!touchesProj) {
    if (m_interpOn && first < 0x78) recordMtx(p, first, count);
    putRaw(p, size);
    // The viewport moved into or out of an offscreen pass after the projection was set: re-emit
    // the projection with the scale the new state wants.
    if (m_offscreen != wasOffscreen) {
      projScale(m_projType, kx, ky);
      if (kx != m_projKx || ky != m_projKy) putProj(kx, ky);
    }
    return;
  }
  projScale(m_projType, kx, ky);
  m_projKx = kx, m_projKy = ky;
  const bool wholeProj = first == 0x1020 && count == 7 && size == 5 + 4 * 7;
  if (m_interpOn && !wholeProj) m_interpBad = true;  // partial projection writes are not recorded
  if (kx == 1.0f && ky == 1.0f) {
    if (m_interpOn && wholeProj) recordProj(m_out.size());
    putRaw(p, size);
    return;
  }
  if (first == 0x1020 && count == 7 && size == 5 + 4 * 7) {
    putProj(kx, ky);
    return;
  }
  uint8_t buf[5 + 4 * 64];
  if (size > sizeof(buf)) {
    putRaw(p, size);
    return;
  }
  memcpy(buf, p, size);
  for (uint32_t reg : {0x1020u, 0x1021u, 0x1022u, 0x1023u}) {
    float k = reg < 0x1022u ? kx : ky;
    if (reg < first || reg >= first + count || k == 1.0f) continue;
    uint8_t* w = buf + 5 + 4 * (reg - first);
    uint32_t bits = be32(w);
    float f;
    memcpy(&f, &bits, 4);
    f *= k;
    memcpy(&bits, &f, 4);
    w[0] = (uint8_t)(bits >> 24);
    w[1] = (uint8_t)(bits >> 16);
    w[2] = (uint8_t)(bits >> 8);
    w[3] = (uint8_t)bits;
  }
  putRaw(buf, size);
}

void Bridge::command(const uint8_t* p, uint32_t size) {
  uint8_t op = p[0];
  if (dropped(p)) return;
  switch (op) {
  case 0x10: xf(p, size); return;
  case 0x61: bp(be32(p + 1), p); return;
  case 0x08: cp(p[1], be32(p + 2), p); return;
  case 0x20:
  case 0x28:
  case 0x30:
  case 0x38: indexedXf(p); return;
  case 0x44: return;  // not understood by Aurora; no visible effect
  case 0x48:
    m_invalidates++;
    for (const Array& a : m_arrays) m_invalidatedBytes += a.emittedSize;
    putRaw(p, size);
    return;
  default:
    if (op >= 0x80) draw(p, size);
    else putRaw(p, size);
  }
}

void Bridge::endFrame() {
  noteGuestFrame();
  commitHud();
  finishInterp();  // after commitHud: its insertions shift the recorded offsets
  m_vpLog.clear();
  if (m_arrayBytes > 0x00600000) {  // Aurora stages 8 MiB of storage (arrays) per frame
    static int reported = 0;
    if (reported++ < 20)
      LOG_ERROR("GX: frame uploads %llu MB of vertex arrays in %llu loads", (unsigned long long)(m_arrayBytes >> 20),
                (unsigned long long)m_arrayLoads);
  }
  if (m_invalidatedBytes > 0x02000000) {
    static int reported2 = 0;
    if (reported2++ < 20)
      LOG_ERROR("GX: %llu vertex cache invalidations, %llu MB of arrays to re-upload",
                (unsigned long long)m_invalidates, (unsigned long long)(m_invalidatedBytes >> 20));
  }
  m_arrayBytes = m_arrayLoads = 0;
  m_invalidates = m_invalidatedBytes = 0;
  m_frameSerial++;
  if (m_out.size() > 0x04000000) LOG_ERROR("GX: frame stream is %zu bytes", m_out.size());
  static uint32_t frameNo = 0;
  // MGTT_GX_DUMP=<frame>[,<count>[,<step>]]: save translated streams (+ textures of the first).
  static const char* dump = getenv("MGTT_GX_DUMP");
  static uint32_t dumpFirst = 0, dumpCount = 1, dumpStep = 1;
  if (dump && !dumpFirst && dump[0]) {
    int a = 0, b = 1, c = 1;
    sscanf(dump, "%d,%d,%d", &a, &b, &c);
    dumpFirst = (uint32_t)a;
    dumpCount = b > 0 ? (uint32_t)b : 1;
    dumpStep = c > 0 ? (uint32_t)c : 1;
  }
  auto dumpThis = [](uint32_t n) {
    return dump && n >= dumpFirst && (n - dumpFirst) % dumpStep == 0 && (n - dumpFirst) / dumpStep < dumpCount;
  };
  if (dumpThis(frameNo)) {
    char name[64];
    snprintf(name, sizeof(name), "build/gxframe_%u.bin", frameNo);
    if (FILE* f = fopen(name, "wb")) {
      fwrite(m_out.data(), 1, m_out.size(), f);
      fclose(f);
      LOG_INFO("wrote %s (%zu bytes)", name, m_out.size());
    }
    snprintf(name, sizeof(name), "build/gxarrays_%u.txt", frameNo);
    if (FILE* f = fopen(name, "wb")) {
      fwrite(m_arrayLog.data(), 1, m_arrayLog.size(), f);
      fclose(f);
    }
    // ...and guest MEM1 at the end of the frame (offline geometry checks).
    snprintf(name, sizeof(name), "build/gxmem_%u.bin", frameNo);
    if (FILE* f = fopen(name, "wb")) {
      fwrite(hostPhys(0), 1, guest::kMem1Size, f);
      fclose(f);
    }
  }
  // MGTT_GX_RING=<n>: keep the last n streams; creating build/gxdump.trigger writes them out
  // (build/ring/gxframe_N.bin) and dumps the next frame's textures. Catches rare effects.
  m_arrayLog.clear();
  static const int ringSize = getenv("MGTT_GX_RING") ? atoi(getenv("MGTT_GX_RING")) : 0;
  bool ringTriggered = false;
  if (ringSize > 0) {
    m_ring.emplace_back(frameNo, m_out);
    if ((int)m_ring.size() > ringSize) m_ring.pop_front();
    if (frameNo % 10 == 0 && std::filesystem::exists("build/gxdump.trigger")) {
      std::error_code ec;
      std::filesystem::remove("build/gxdump.trigger", ec);
      std::filesystem::create_directories("build/ring", ec);
      for (auto& [n, data] : m_ring) {
        char name[64];
        snprintf(name, sizeof(name), "build/ring/gxframe_%u.bin", n);
        if (FILE* f = fopen(name, "wb")) {
          fwrite(data.data(), 1, data.size(), f);
          fclose(f);
        }
      }
      LOG_INFO("wrote GX ring: frames %u..%u", m_ring.front().first, m_ring.back().first);
      ringTriggered = true;
    }
  }
  if (!m_uses.empty()) {
    for (auto& [key, use] : m_uses)
      if (XXH3_64bits(hostPhys((uint32_t)(key >> 24)), (size_t)(key & 0xFFFFFF)) != use.hash) m_hazardLate[use.kind]++;
    m_uses.clear();
    std::string line;
    for (int k = 0; k < 18; k++)
      if (m_hazardMid[k] || m_hazardLate[k]) line += " " + std::to_string(k) + ":" + std::to_string(m_hazardMid[k]) + "/" + std::to_string(m_hazardLate[k]);
    if (!line.empty()) LOG_INFO("GX hazards frame %u (kind:changed between uses/after last use):%s", frameNo, line.c_str());
    for (int k = 0; k < 18; k++) m_hazardMid[k] = m_hazardLate[k] = 0;
  }
  if (!m_blendHist.empty()) {
    std::string line;
    for (auto& [k, n] : m_blendHist) {
      char b[64];
      snprintf(b, sizeof(b), " cm0=%04X ac=%06X x%u", (unsigned)(k >> 32), (unsigned)(k & 0xFFFFFF), n);
      line += b;
    }
    LOG_INFO("blend frame %u pe=%06X cm1=%06X:%s", frameNo, m_bp43, m_bp42, line.c_str());
    m_blendHist.clear();
  }
  frameNo++;
  hw::g_framesBuilt.store(frameNo);
  static auto lastEnd = std::chrono::steady_clock::now();
  static double sumWait = 0, sumGuest = 0;
  auto t0 = std::chrono::steady_clock::now();
  sumGuest += std::chrono::duration<double, std::milli>(t0 - lastEnd).count();
  m_dumpTextures = (dump && frameNo == dumpFirst) || ringTriggered;
  hw::g_handoffSince.store(std::chrono::duration_cast<std::chrono::nanoseconds>(t0.time_since_epoch()).count());
  {
    std::unique_lock lk(mutex);
    // Wait for Aurora to finish the previous frame before handing over this one...
    cv.wait(lk, [&] { return consumed || shutdown; });
    ready.swap(m_out);
    m_out.clear();
    readyMeta.swap(m_meta);
    hasReady = true;
    consumed = false;
    cv.notify_all();
    // ...and (lockstep only) until it has consumed this one.
    if (kLockstep) cv.wait(lk, [&] { return consumed || shutdown; });
  }
  hw::g_handoffSince.store(0);
  lastEnd = std::chrono::steady_clock::now();
  sumWait += std::chrono::duration<double, std::milli>(lastEnd - t0).count();
  static const bool perf = getenv("MGTT_PERF") != nullptr;
  if (perf && frameNo % 100 == 0) {
    LOG_INFO("gx frames: guest %.1f ms, handoff wait %.1f ms per frame", sumGuest / 100, sumWait / 100);
    sumWait = sumGuest = 0;
  }
  m_hashes.clear();
  // Draws wait for their pipeline to compile. With Aurora's default (skip a draw until its pipeline
  // is ready) the jersey number/collar panels of players never appeared. MGTT_DRAWS_ASYNC=1 restores it.
  static const bool async = getenv("MGTT_DRAWS_ASYNC") != nullptr;
  if (!async) {
    // 1: wait for a pipeline still compiling. Smooth shaders (default): wait at most 4 ms, then skip the draw
    // until it is ready (Aurora still waits in render-to-texture passes, whose result may be kept).
    aurora(GX_AURORA_SET_DRAWS_BLOCKING);
    put8(settings::get().smoothShaders ? 4 : 1);
  }
  // Aurora has consumed the previous frame (pipelined) or this one (lockstep): the buffers only those
  // frames used can be reused.
  m_cur = (m_cur + 1) % kSlots;
  m_arenas[m_cur].reset();
  m_retired[m_cur].clear();
  if (kLockstep) {
    for (int k = 0; k < kSlots; k++) {
      m_arenas[k].reset();
      m_retired[k].clear();
    }
  }
  m_meta.clear();
  for (int16_t& r : m_liveRec) r = -1;
  m_interpBad = false;
  m_interpOn = interpWanted.load(std::memory_order_relaxed) && !kLockstep;
  m_drawInFrame = 0;
  // The quarter-break loading screen (no 3D) runs while the game still reports the match: a frame
  // without 3D there is a menu too.
  const settings::Settings& st = settings::get();
  m_inMatch = widescreen::inMatch();
  updateOffscreen();
  m_menuMode = st.widescreen && st.stretchMenus && (!m_inMatch || (widescreen::inQuarterBreak() && !m_frameHas3d));
  m_frameHas3d = false;
  m_frameCapture = false;
  m_maskEdges.clear();
  for (TlutCopy& c : m_tlutCopies) c.data = nullptr;
  for (Array& a : m_arrays) a.snapshot = nullptr, a.emittedSize = 0;
  // Snapshots unused for 10 s are freed (no frame in flight can use them).
  for (auto it = m_snaps.begin(); it != m_snaps.end();) {
    if (m_frameSerial - it->second.lastUsed > 600) it = m_snaps.erase(it);
    else ++it;
  }
  for (auto it = m_texSnaps.begin(); it != m_texSnaps.end();) {
    if (m_frameSerial - it->second.lastUsed > 600) it = m_texSnaps.erase(it);
    else ++it;
  }
  for (TexMap& t : m_tex) t.dirty = true;
}

}  // namespace

void init() { gxfifo::setSink(&g_bridge); }

bool takeFrame(std::vector<uint8_t>& out, int timeoutMs) { return takeFrame(out, nullptr, timeoutMs); }

bool takeFrame(std::vector<uint8_t>& out, gxinterp::FrameMeta* meta, int timeoutMs) {
  std::unique_lock lk(g_bridge.mutex);
  if (!g_bridge.cv.wait_for(lk, std::chrono::milliseconds(timeoutMs), [] { return g_bridge.hasReady; })) return false;
  out.swap(g_bridge.ready);
  if (meta) meta->swap(g_bridge.readyMeta);
  g_bridge.hasReady = false;
  return true;
}

void setInterpolation(bool on) { g_bridge.interpWanted.store(on, std::memory_order_relaxed); }

void frameConsumed() {
  std::lock_guard lk(g_bridge.mutex);
  g_bridge.consumed = true;
  g_bridge.cv.notify_all();
}

void shutdown() {
  std::lock_guard lk(g_bridge.mutex);
  g_bridge.shutdown = true;
  g_bridge.cv.notify_all();
}

}  // namespace gxbridge

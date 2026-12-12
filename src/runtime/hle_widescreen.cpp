// Game-specific widescreen state for the GX bridge. Mario Golf: Toadstool Tour runs its rounds from the
// gameplay code module C/L/V (fixed at 0x80400000; the front end is B/U/C at the same address): while it is
// loaded the 3D is Hor+ at the window's aspect and the 2D HUD stays 4:3 (or stretched, per settings);
// otherwise the 4:3 front-end frame is shown whole (stretched when stretch_menus is on).
#include "widescreen.h"

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

#include "ctx.h"
#include "func_table.h"
#include "hle.h"
#include "hw.h"
#include "log.h"
#include "region.h"
#include "settings.h"

namespace widescreen {

std::atomic<float> g_camAspectWide{0.0f}, g_camAspectPrev{0.0f}, g_camAspectBase{0.0f};

namespace {
std::mutex g_pointMutex;
std::vector<ScreenPoint> g_points;  // since the last takePoints()
}  // namespace

void notePoint(float x, float y) {
  std::lock_guard lk(g_pointMutex);
  if (g_points.size() < 256) g_points.push_back({x, y});
}
void takePoints(std::vector<ScreenPoint>& out) {
  std::lock_guard lk(g_pointMutex);
  out.swap(g_points);
  g_points.clear();
}

bool inMatch() {
  guest::DynamicCode d;
  return guest::findDynamicCode(0x80400008, &d) && strcmp(d.name, "CLV") == 0;
}
bool inQuarterBreak() { return false; }

// Post-hook of 0x8001EBAC, the game's world-to-screen projection (r3 = 0 when the point is behind the
// camera, else the screen x/y/z written to the original r4, here r5). It projects through the current
// camera's cull data (+0x110: +4 p00, +8 p02, +0xC p11, +0x1C screen centre x, +0x24 half width). Its 6
// in-match callers place 2D things on world points (the PIN label, sun/flare sampling). With the wide
// camera the result is in the wide view; the 4:3-centered HUD then narrows those 2D draws a second time
// and pulls them toward the centre. So for the centered HUD the x is given back in the game's own 4:3
// space (exactly what the unwidened camera returned); the stretched HUD keeps the wide x, which lines
// up with the 3D. MGTT_WIDE_POINT=0 turns this off (A/B tests).
static constexpr region::Addr kCurrentCamera{0x802D7E64, 0x803890A4};  // pointer
static void wideScreenPoint(guest::Ctx& c);
HLE(WideScreenPoint) {
  if (!c.r[3]) return;
  wideScreenPoint(c);
  // The point as the 2D will be placed (4:3 640x480 space for the centered and edge HUDs): the HUD
  // classifier in the bridge keeps 2D drawn on such points (world-anchored labels) away from the edges.
  const uint32_t out = c.r[5];
  notePoint(guest::asF32(guest::rd32(out)), guest::asF32(guest::rd32(out + 4)));
}

static void wideScreenPoint(guest::Ctx& c) {
  static const bool off = getenv("MGTT_WIDE_POINT") && *getenv("MGTT_WIDE_POINT") == '0';
  if (off) return;
  const settings::Settings& st = settings::get();
  if (!st.widescreen || st.hud == settings::Hud2D::Stretched) return;
  const float base = g_camAspectBase.load(std::memory_order_relaxed);
  if (base <= 0.0f) return;
  const uint32_t cull = guest::rd32(kCurrentCamera) + 0x110;  // current camera's cull data
  const float p00 = guest::asF32(guest::rd32(cull + 4)), p11 = guest::asF32(guest::rd32(cull + 0xC));
  if (!(p00 > 0.0f) || !(p11 > 0.0f)) return;
  const float k = base / (p11 / p00);  // p00 / p00 at the game's own aspect: 0.75 at 16:9 when widened
  if (!(k < 0.9999f) || k < 0.2f) return;  // this camera was not widened by us
  const float p02 = guest::asF32(guest::rd32(cull + 8));
  const float cx = guest::asF32(guest::rd32(cull + 0x1C)), hw = guest::asF32(guest::rd32(cull + 0x24));
  if (hw == 0.0f) return;
  const uint32_t out = c.r[5];
  const float x = guest::asF32(guest::rd32(out));
  // x = cx + hw * (p00 * X - p02) with p00 the wide one; the 4:3 one is p00 / k.
  const float ndc = (x - cx) / hw + p02;
  guest::wr32(out, guest::f32Bits(cx + hw * (ndc / k - p02)));
}

}  // namespace widescreen

namespace widescreen {

// Field of view (setting fov, percent): pre-hook of CameraApply 0x800179F0, which builds the current camera's
// projection (MTXPerspective from +0x2C fovY in degrees, +0x38 aspect) for the camera at [0x802D7E64]. For
// the main camera 0x8026C7C0 in a match, fovY is written as 2*atan(f * tan(fovY/2)) just before the
// projection is built, so the image, the cull data derived from it (0x8001EA5C), the world-to-screen points
// (0x8001EBAC) and the screen-projected texgens that read +0x2C all see the same view: no pop-in at the
// edges. The game writes fovY only at camera cuts (45/50/60/35/39.9 degrees on hole 1, measured), so a
// value that is not ours is the game's new base; ours is given back when the setting returns to 100% or the
// match ends. Other cameras (the shadow camera) are left alone. MGTT_FOV_LOG=1 logs each change.
HLE(CameraFov) {
  (void)c;
  constexpr region::Addr kMainCam{0x8026C7C0, 0x802EB2A0};
  const uint32_t kFovY = kMainCam + 0x2C;
  static uint32_t s_written = 0;  // bits we last wrote (0 = nothing of ours in RAM)
  static float s_base = 0.0f;     // the game's own fovY
  static const bool log = getenv("MGTT_FOV_LOG") != nullptr;
  if (guest::rd32(kCurrentCamera) != kMainCam) return;
  const uint32_t pct = settings::get().fov;
  if (pct == 100 && !s_written) return;  // the default: nothing to do (no inMatch lookup)
  const uint32_t cur = guest::rd32(kFovY);
  if (cur != s_written) {  // the game wrote it (a camera cut): new base
    const float f = guest::asF32(cur);
    s_base = f > 1.0f && f < 170.0f ? f : 0.0f;
    s_written = 0;
  }
  if (pct == 100 || s_base == 0.0f || !inMatch()) {
    if (s_written) {
      guest::wr32(kFovY, guest::f32Bits(s_base));
      if (log) LOG_INFO("fov: main camera fovY back to %.3f", s_base);
    }
    s_written = 0;
    return;
  }
  constexpr float kDegToRad = 3.14159265f / 180.0f;
  float fov = 2.0f * atanf(pct / 100.0f * tanf(s_base * 0.5f * kDegToRad)) / kDegToRad;
  if (fov > 150.0f) fov = 150.0f;
  const uint32_t bits = guest::f32Bits(fov);
  if (bits != cur) {
    guest::wr32(kFovY, bits);
    if (log) LOG_INFO("fov: main camera fovY %.3f -> %.3f (%u%%) frame %u", s_base, fov, pct, hw::g_framesBuilt.load());
  }
  s_written = bits;
}

}  // namespace widescreen

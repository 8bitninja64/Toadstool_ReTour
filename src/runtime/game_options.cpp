// Mario Golf: Toadstool Tour options that write the game's own state.
// Unlock flags (main DOL .bss; the save keeps them, so the game's next autosave stores them on the card):
//   0x8022A3CE (16 bit) tours, modes and courses; 0x8022A3CC (16 bit) playable characters.
// Verified in play: with both at 0xFFFF every tour/mode and character is selectable, and Ring/Coin
// Attack, Side Games, Doubles etc. all start.
#include "game_options.h"

#include "ctx.h"
#include "guest_sched.h"
#include "hle.h"
#include "hw.h"
#include "log.h"
#include "pad_input.h"
#include "region.h"
#include "settings.h"
#include "widescreen.h"

#include <cstdlib>
#include <string>

#ifdef _WIN32
#include <windows.h>
#endif

using region::Addr;

namespace game {

// Skip intro: the Dolby, Nintendo and Camelot logos can't be skipped (~6 s), but Start skips the opening
// movie straight to the title screen, as on the console. Once the first movie of the session has decoded
// a few frames (the movie is up), skip intro presses Start. Only the boot movie: later THP
// movies (if any) are left alone. Off under MGTT_INPUT scripts; MGTT_SKIP_INTRO=0/1 overrides.
void movieFrame() {
  static int frames = 0, presses = 0;
  static bool off = false;
  if (off) return;
  frames++;
  if (frames == 1) {
    bool skip = settings::get().skipLogos && !getenv("MGTT_INPUT");  // test scripts are timed for the full intro
    if (const char* e = getenv("MGTT_SKIP_INTRO")) skip = *e == '1';
    off = !skip || hw::g_framesBuilt.load() > 1200;
    return;
  }
  // Every 15 decoded frames (0.5 s at 30 fps) from the 30th, up to 24 times: the movie ignores Start for
  // its first seconds (measured: presses ~3 s in were ignored, ~4 s in skipped), and once it is skipped no
  // more frames decode, so no stray press reaches the title screen.
  if (frames < 30 || (frames - 30) % 15) return;
  if (++presses > 24) {
    off = true;
    return;
  }
  padinput::pressStart(10);
  LOG_INFO("skip intro: Start pressed in the opening movie (movie frame %d)", frames);
}

// Wide camera: the main camera struct (DOL .bss 0x8026C7C0) keeps its aspect at +0x38 (1.218, set once at
// boot). CameraApply 0x800179F0 builds the projection from it (MTXPerspective), 0x8001EA5C derives the cull
// data (+0x110) from that projection, and the per-object sphere test 0x8001ECC0, the world-to-screen
// projection 0x8001EBAC and the screen-projected texgens (MTXLightPerspective) all follow. The bridge widens
// the image alone (Hor+), so without this the game still culls against its 4:3 view and objects pop in at
// the sides. In a match, with widescreen on and a window wider than 4:3, the aspect is written as
// 1.218 * aspect / (4/3) each retrace; the bridge recognises those projections (p11/p00) and does not
// narrow them again, so the image is unchanged. The game's own value is tracked (if the game writes it,
// that becomes the new base) and given back when the feature turns off or the match ends.
// MGTT_WIDE_CAMERA=0 forces it off (A/B tests).
static void wideCamera() {
  constexpr Addr kMainCamAspect{0x8026C7F8, 0x802EB2D8};  // main camera 0x8026C7C0 + 0x38
  static uint32_t s_written = 0;                  // bits we last wrote (0 = nothing of ours in RAM)
  static float s_base = 0.0f;                     // the game's own value
  static const char* env = getenv("MGTT_WIDE_CAMERA");
  const settings::Settings& st = settings::get();
  const float A = settings::g_displayAspect.load();
  bool want = st.widescreen && st.wideCamera && A > 4.0f / 3.0f + 0.01f && (!env || *env != '0');
  want = want && widescreen::inMatch();
  uint32_t cur = guest::rd32(kMainCamAspect);
  if (cur != s_written) {  // the game (re)initialised it: new base
    float f = guest::asF32(cur);
    s_base = f > 0.5f && f < 3.0f ? f : 0.0f;  // zero/garbage before the game sets it
    s_written = 0;
  }
  if (!want || s_base == 0.0f) {
    if (s_written) guest::wr32(kMainCamAspect, guest::f32Bits(s_base));  // give the game its value back
    s_written = 0;
    widescreen::g_camAspectBase = 0.0f;
    if (widescreen::g_camAspectWide.load() != 0.0f) {
      widescreen::g_camAspectPrev = widescreen::g_camAspectWide.load();
      widescreen::g_camAspectWide = 0.0f;
    }
    return;
  }
  const float wide = s_base * A / (4.0f / 3.0f);  // 1.218 -> 1.624 at 16:9
  const uint32_t bits = guest::f32Bits(wide);
  if (cur != bits) guest::wr32(kMainCamAspect, bits);
  s_written = bits;
  widescreen::g_camAspectBase = s_base;
  if (widescreen::g_camAspectWide.load() != wide) {
    widescreen::g_camAspectPrev = widescreen::g_camAspectWide.load();
    widescreen::g_camAspectWide = wide;
  }
}

// Perfect impact (cheat). The shot meter (gameplay module .bss 0x80523CA4; +0x34 = the golfer's struct) keeps
// the impact offset at +0x08. In Auto mode, after the power press, the meter update 0x8046E440 writes a random
// offset there every frame (about -2..2: the cursor wobbling around the sweet spot) and the shot takes it at
// impact; the game zeroes that offset when its debug switch 41 is set (0x80018B78 reads bit (id & 15) of
// halfword (id >> 4) of the table at 0x8023F9F8: bit 9 of 0x8023F9FC). With the switch the impact offset stays
// 0 and the game marks the perfect impact (meter +0x20 = 90), as a dead-centre manual hit does. Set only
// while a human golfer is up (golfer +0x184 is the computer-player flag: its presses are generated) and only
// in a match (the module's memory holds the front end outside one); the bit is cleared again otherwise.
// Infinite power shots (cheat): each golfer's struct (0x804ECE70, 0x5204 apart) holds the power shots left at
// +0x5200 (6 at the start of a round; the swing at 0x8041338C takes one per power shot). A drop by one is
// put back. Verified in play: a power shot took 0x804F2070 from 6 to 5; with Auto, the impact offset stayed 0.
static void cheats() {
  const settings::Settings& st = settings::get();
  const bool match = widescreen::inMatch();
  constexpr Addr kDebugFlags41{0x8023F9FC, 0x802B3AD4}, kMeterGolfer{0x80523CD8, 0x805373BC};
  constexpr uint32_t kBit41 = 1u << 9;
  static bool s_flagSet = false;
  bool perfect = false;
  if (st.perfectImpact && match) {
    const uint32_t golfer = guest::rd32(kMeterGolfer);
    perfect = golfer >= 0x80000000 && golfer < 0x81800000 - 0x200 && guest::rd8(golfer + 0x184) == 0;
  }
  if (perfect != s_flagSet) {
    const uint16_t v = guest::rd16(kDebugFlags41);
    guest::wr16(kDebugFlags41, perfect ? (uint16_t)(v | kBit41) : (uint16_t)(v & ~kBit41));
    s_flagSet = perfect;
  } else if (perfect && !(guest::rd16(kDebugFlags41) & kBit41)) {
    guest::wr16(kDebugFlags41, guest::rd16(kDebugFlags41) | kBit41);
  }
  // The golfers' records, and in a record the power shots and mulligans left (the European record is shorter).
  constexpr Addr kRecords{0x804ECE70, 0x80500F68}, kRecordSize{0x5204, 0x44E4}, kPowerShots{0x5200, 0x44E0},
      kMulligans{0x5201, 0x44E1}, kWindSpeed{0x804E6854, 0x804FA934}, kCup{0x804E6864, 0x804FA944},
      kPads{0x8026BB60, 0x802EA640};
  static uint8_t s_power[4];
  for (int n = 0; n < 4; n++) {
    const uint32_t a = kRecords + n * kRecordSize + kPowerShots;
    const uint8_t v = match ? guest::rd8(a) : 0;
    if (st.infinitePowerShots && match && s_power[n] && v + 1 == s_power[n]) guest::wr8(a, s_power[n]);
    else s_power[n] = v;
  }
  if (!match) return;
  // No wind: 0x804E6854 is the hole's wind speed (float, m/s; the HUD shows it in mph and the wind sound
  // 0x804B37B0 is skipped at 0). Verified: 30.0 written there showed 67 mph and moved a drive's landing
  // spot by ~80 units; with 0 the wind has no effect. 0x804E6850 is the direction (left as is).
  if (st.noWind) guest::wr32(kWindSpeed, 0);
  if (!st.zToHole && !st.oneStroke && !st.fairwayLie && !st.infiniteMulligans && !st.maxCoins) return;
  // The golfer who is up (meter +0x34) and, through his player record (+0x25C), the round info the swing
  // code uses (record +8; 0x806CB340 + n * 0x1C8): +0x1BC strokes on this hole (byte), +0xE2 lie of the ball
  // (halfword: 0 tee, 1 fairway, 2 green, 0x0B fringe; 3, 4 and 0x0A are rough/bunker lies seen in play),
  // +0xE8 the ball (+0x4C state: 1 at rest, 2 in flight, 3 rolling; +0x50 velocity; +0x9C position).
  // Human golfers only (golfer +0x184 = computer player).
  const uint32_t golfer = guest::rd32(kMeterGolfer);
  if (golfer < 0x80000000 || golfer >= 0x81800000 - 0x200 || guest::rd8(golfer + 0x184)) return;
  const uint32_t record = guest::rd32(golfer + 0x25C);
  if (record < kRecords || (record - kRecords) % kRecordSize || (record - kRecords) / kRecordSize > 3) return;
  const uint32_t info = guest::rd32(record + 8);
  if (info < 0x80000000 || info >= 0x81800000 - 0x200) return;
  // Infinite mulligans: player record +0x5201 holds the mulligans left (0 in stroke play; +0x5202 counts the ones
  // used). Held at 99: after every shot the game offers "Continue / Mulligans 99", and taking one replays the
  // stroke from where it was played (verified: 99 -> 98 and the stroke count went back, then 99 again).
  if (st.infiniteMulligans && guest::rd8(record + kMulligans) != 99) guest::wr8(record + kMulligans, 99);
  // 999 coins: round info +0x02 (halfword) counts the coins collected (Coin Attack: the HUD's coin counter went
  // 1 -> 4 as coins were picked up). Held at 999.
  if (st.maxCoins && guest::rd16(info + 2) != 999) guest::wr16(info + 2, 999);
  // Always 1st stroke: the stroke count of the hole stays at 1 (every hole is scored as a hole in one).
  if (st.oneStroke && guest::rd8(info + 0x1BC) > 1) guest::wr8(info + 0x1BC, 1);
  // Ball always on the fairway: a rough or bunker lie becomes fairway (water/out of bounds are not touched).
  if (st.fairwayLie) {
    const uint16_t lie = guest::rd16(info + 0xE2);
    if (lie == 3 || lie == 4 || lie == 0x0A) guest::wr16(info + 0xE2, 1);
  }
  // Z to the hole: holding Z while the ball flies or rolls puts it on the cup (0x804E6864, x y z) at rest;
  // the game's own cup check then holes it. Z from the game's pad copy (0x8026BB60, port 1, as the Dolphin
  // code used).
  if (st.zToHole && (guest::rd16(kPads) & 0x0010)) {
    const uint32_t ball = info + 0xE8;
    const uint32_t state = guest::rd32(ball + 0x4C);
    if (state == 2 || state == 3) {
      for (int k = 0; k < 3; k++) {
        guest::wr32(ball + 0x9C + 4 * k, guest::rd32(kCup + 4 * k));
        guest::wr32(ball + 0x50 + 4 * k, 0);
      }
    }
  }
}

void retrace() {
  wideCamera();
  cheats();
  if (!settings::get().unlockAll) return;
  constexpr Addr kTours{0x8022A3CE, 0x8029E4A6}, kCharacters{0x8022A3CC, 0x8029E4A4};
  guest::wr16(kTours, 0xFFFF);
  guest::wr16(kCharacters, 0xFFFF);
}

}  // namespace game

// The European disc's text language. The game reads the console's setting (OSGetLanguage) at boot and keeps the
// answer; ours comes from the `language` setting, or from the system for "auto".
static std::string systemLanguage() {
#ifdef _WIN32
  switch (PRIMARYLANGID(GetUserDefaultUILanguage())) {
  case LANG_GERMAN: return "german";
  case LANG_FRENCH: return "french";
  case LANG_SPANISH: return "spanish";
  case LANG_ITALIAN: return "italian";
  default: return "english";
  }
#else
  const char* l = nullptr;
  for (const char* name : {"LC_ALL", "LC_MESSAGES", "LANG"})
    if ((l = getenv(name)) && *l) break;
  const std::string s = l ? std::string(l).substr(0, 2) : std::string();
  return s == "de" ? "german" : s == "fr" ? "french" : s == "es" ? "spanish" : s == "it" ? "italian" : "english";
#endif
}

HLE(GameLanguage) {
  static const char* const kNames[] = {"english", "german", "french", "spanish", "italian"};  // the SDK's order
  std::string want = settings::get().language;
  if (want == "auto") want = systemLanguage();
  uint32_t id = 0;
  for (uint32_t i = 0; i < 5; i++)
    if (want == kNames[i]) id = i;
  static bool logged = false;
  if (!logged) LOG_INFO("language: %s", kNames[id]);
  logged = true;
  c.r[3] = id;
}

// queue_top (0x800203F0) of the game's 8-slot queues of 12-byte entries (free slots at +0x60, head index at
// +0x62): copies the head entry to r3. The frame flow: the PE token interrupt (0x8001F724) moves the next
// rendered frame from the render queue (0x80240E74) to the display queue (0x80240ED8), or defers that move
// to the post-retrace callback (0x8001FAEC, which runs it via 0x8001F670 at its end); the draw-done interrupt
// (0x8001F79C) counts the frame (count at r13-0x7BB0). The post-retrace callback reads the display queue's
// head whenever the count is above zero. On hardware the frame is in the display queue by then; with render
// stalls of seconds (first-time shader compiles) the count can be ahead of it, and the original OSPanics
// ("queue_top: queue empty", seen at boot and on the first hole). For that caller, an empty display queue
// now runs the game's own move (0x8001F670) at once when the render queue holds a frame; with no frame
// anywhere the count is wrong and is reset. Otherwise empty reads as "not due yet" (words 0 and 1 =
// 0x7FFFFFFF: the callback skips that retrace instead of popping, which would panic "queue underflow").
HLE(FrameQueueTop) {
  constexpr Addr kRender{0x80240E74, 0x802B4F5C}, kDisplay{0x80240ED8, 0x802B4FC0}, kRetraceCaller{0x8001FB1C, 0x80020BCC},
      kMoveFrame{0x8001F670, 0x80020714}, kFrameCount{0x802D7EB0, 0x803890F0};
  const uint32_t dst = c.r[3], q = c.r[4];
  if (guest::rd16(q + 0x60) == 8 && q == kDisplay && c.lr == kRetraceCaller) {
    static int logged = 0;
    const bool rendered = guest::rd16(kRender + 0x60) != 8;
    if (logged++ < 5)
      LOG_WARN("display queue empty with frames counted (%u); %s", guest::rd32(kFrameCount),
               rendered ? "moving the rendered frame now" : "no frame queued: count reset");
    if (rendered) sched::callGuest(c, kMoveFrame);
    else guest::wr32(kFrameCount, 0);
  }
  if (guest::rd16(q + 0x60) == 8) {
    guest::wr32(dst, 0x7FFFFFFF);
    guest::wr32(dst + 4, 0x7FFFFFFF);
    guest::wr32(dst + 8, 0);
    c.r[5] = 0x7FFFFFFF, c.r[6] = 0x7FFFFFFF, c.r[7] = 0;
    return;
  }
  const uint32_t src = q + guest::rd16(q + 0x62) * 12;
  for (int k = 0; k < 3; k++) {
    const uint32_t w = guest::rd32(src + 4 * k);
    guest::wr32(dst + 4 * k, w);
    c.r[5 + k] = w;  // the original leaves the entry in r5-r7
  }
}

// Native "Recomp Options": the recomp's settings as a page of the game's own menus, opened with X on the
// Options screen (main menu > Options) and on the pause menu in a match. The F1 menu stays as the full fallback
// (button mapping, update installer, every slider step).
//
// The game's front end (code module B/U/C, fixed at 0x80400000) runs one screen function per frame from a
// jump table (0x80403E18 -> 0x80404700: screen id at context + 0x150); screen 11 is Options (0x8043235C): a
// row of tiles (Records, Music, Sound, Rumble, Data) and Toad's help window. The tiles' labels are pictures,
// but every window text goes through the game's message system:
//   GetMessage(id) 0x80022CD0       id = bank << 24 | index; bank table 0x802CBEC0, 50 x {count, u32* strings}
//   CreateWindow(x, y, w, h, a, b)  0x80024E04  centre x/y, size -> window (59 slots of 0x2FC at 0x802CC050)
//   SetMessage(win, id, mx, my, f)  0x80024CFC  text with margins mx/my; f = 0: the window draws itself
//   CloseWindow(win)                0x80024CE8  (state 8: closing animation, then the slot is free)
//   UpdateWindows()                 0x80024698  all windows, once per frame (state 3 types the text, 4 shown)
//   PlaySound(id, volume)           0x800035EC  (Options: 0 back, 1 move, 2 confirm)
// This page keeps its text in its own message bank (kBank) in runtime-owned guest memory and shows it in game
// windows, so it has the game's font, window frame, colours, button glyphs and sounds. While it is open the
// game sees no pad input (padinput::setMenuCapture) and the Options screen idles behind it.
// The match pause menu (C/L/V 0x80475504, built of the same windows) hosts the page the same way. All window
// work runs in the game's frame function (0x80018ED0), not in the screens' own code, which may have another
// heap selected. Window text is laid out in pooled nodes with heap-3 buffers that a match nearly uses up; see
// TextPoolInit / TextBufferAlloc.
//
// The rows are a thin view over settings::Settings (the backend the F1 menu also edits): a step changes the
// setting, and takePending() hands what to apply/save to the window app's thread.
#include "native_menu.h"

#include "boot.h"
#include "guest_sched.h"
#include "hle.h"
#include "log.h"
#include "pad_input.h"
#include "region.h"
#include "settings.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace nativemenu {
namespace {

using S = settings::Settings;
using region::Addr;

// --- game addresses {USA, Europe} --------------------------------------------------------------------------

constexpr Addr kCreateWindow{0x80024E04, 0x8002719C}, kSetMessage{0x80024CFC, 0x80026FF8}, kCloseWindow{0x80024CE8, 0x80026FE4};
constexpr Addr kUpdateWindows{0x80024698, 0x80026988}, kPlaySound{0x800035EC, 0x800035EC};
constexpr Addr kWindows{0x802CC050, 0x8037C030}, kWindowSize{0x2FC, 0x340};
constexpr uint32_t kWindowCount = 59;
constexpr Addr kWindowState{618, 682}, kWindowLines{754, 818};  // fields of a window (bytes)
constexpr Addr kBankTable{0x802CBEC0, 0x8037BEA0};
// European disc only: the language, 0 English, 1-4 the others; every message index is offset by 1725 x this.
constexpr uint32_t kLanguage = 0x80389028, kLanguageMessages = 1725;
// Options screen state (B/U/C data).
constexpr Addr kOptHelpWindow{0x8044B020, 0x804F2E5C};  // Toad's help window
constexpr Addr kOptHelpIndex{0x804466C0, 0x804EE440};   // help shown: message kOptHelpText + this (0x80432BB4)
constexpr Addr kOptHelpText{0x6C, 0x63}, kOptHelpNoCard{0x7E, 0x75}, kOptCard{0x802D7DC4, 0x80389004};
constexpr Addr kOptAnim{0x8044CB20, 0x804F494C}, kOptCursor{0x8044CB28, 0x804F4954}, kOptMode{0x8044CB88, 0x804F49B4};

constexpr uint32_t kSoundBack = 0, kSoundMove = 1, kSoundConfirm = 2;

// Window text codes (typing pass 0x80024934): \x08 + c = colour (c - '0' into the RGB table at 0x8015F038:
// '0' white, '2' orange, '3' yellow, '6' cyan, 'A' grey ...), \x07 + digit = text scale (0x8015F078: '3' 1.0,
// '4' 1.1, '5' 1.33), \x01 = new line. Bytes 0x0A.. draw pad buttons: 0x0A A, 0x0B B, 0x0E X, 0x12 control pad.
#define C_TITLE "\x08" "2"
#define C_TEXT "\x08" "0"
#define C_SEL "\x08" "3"
#define C_VALUE "\x08" "6"
#define C_OFF "\x08" "A"
#define G_A "\x0A"
#define G_B "\x0B"
#define G_X "\x0E"
#define G_PAD "\x12"

// Our message bank: 0 the page, 1 the help line, 2 the X prompt, 3 empty (the backing window).
constexpr uint32_t kBank = 48;  // the game uses the low banks only
constexpr uint32_t kMsgPage = kBank << 24 | 0, kMsgHelp = kBank << 24 | 1, kMsgPrompt = kBank << 24 | 2, kMsgEmpty = kBank << 24 | 3;
constexpr uint32_t kStrings = 4, kStringBytes = 0x700;

constexpr uint16_t kLeft = 0x0001, kRight = 0x0002, kDown = 0x0004, kUp = 0x0008, kA = 0x0100, kB = 0x0200, kX = 0x0400;

std::atomic<uint32_t> g_pending{0};
std::atomic<bool> g_open{false};

// --- the settings model (no game addresses until "guest side") ----------------------------------------

struct Row {
  const char* label;
  const char* help;
  std::string (*value)(const S&);
  void (*step)(S&, int dir);          // -1 / +1 (A steps +1); null: an action row (A sends `apply`)
  void (*reset)(S&, const S&);        // back to the default (null for an action row)
  uint32_t apply;                     // Apply bits for the window app
  bool (*enabled)(const S&);          // null: always
};

const char* onOff(bool v) { return v ? "On" : "Off"; }
std::string pct(int v) { return std::to_string(v) + "%"; }
template <typename T>
T clampStep(T v, int dir, T step, T lo, T hi) {
  return std::min(hi, std::max(lo, (T)(v + dir * step)));
}
// Index of v in a list (nearest), for choice rows.
template <typename T, size_t N>
int indexOf(const T (&list)[N], T v) {
  int best = 0;
  for (int i = 1; i < (int)N; i++)
    if (std::fabs((double)list[i] - (double)v) < std::fabs((double)list[best] - (double)v)) best = i;
  return best;
}
template <typename T, size_t N>
T cycle(const T (&list)[N], T v, int dir) {
  return list[(indexOf(list, v) + (int)N + dir) % (int)N];
}

#define TOGGLE(label, help, field, apply, enabled)                                                  \
  Row {                                                                                             \
    label, help, [](const S& s) { return std::string(onOff(s.field)); },                           \
        [](S& s, int) { s.field = !s.field; }, [](S& s, const S& d) { s.field = d.field; }, apply, \
        enabled                                                                                     \
  }
#define PERCENT(label, help, field, lo, hi, step, apply)                                                       \
  Row {                                                                                                        \
    label, help, [](const S& s) { return pct((int)s.field); },                                                \
        [](S& s, int dir) { s.field = clampStep<decltype(s.field)>(s.field, dir, step, lo, hi); },            \
        [](S& s, const S& d) { s.field = d.field; }, apply, nullptr                                           \
  }

const float kResScales[] = {0.0f, 1.5f, 2.25f, 3.0f, 4.5f};
const char* const kResNames[] = {"Window size", "720p", "1080p", "1440p", "4K"};
const uint32_t kMsaa[] = {1, 2, 4, 8};
const uint32_t kAniso[] = {1, 4, 8, 16};
const uint32_t kInterp[] = {0, 1, 2, 3, 4};
const char* const kInterpNames[] = {"Off", "Match display", "2x", "3x", "4x"};
const char* const kHudNames[] = {"Centered (4:3)", "Stretched", "At the edges"};
const char* const kBackends[] = {"auto", "d3d12", "d3d11", "vulkan"};
const char* const kBackendNames[] = {"Automatic", "Direct3D 12", "Direct3D 11", "Vulkan"};

bool wideOn(const S& s) { return s.widescreen; }
bool hudSized(const S& s) { return s.hud != settings::Hud2D::Stretched; }
bool interpOn(const S& s) { return s.frameInterp != 0; }
bool msaaOn(const S& s) { return s.msaa > 1; }

const Row kDisplay[] = {
    TOGGLE("Fullscreen", "The whole screen. Alt+Enter or F11 also switch it.", fullscreen,
           kApplyFullscreen, nullptr),
    TOGGLE("Widescreen", "More of the course at the sides. Off: the GameCube's 4:3.", widescreen,
           kApplyDisplay, nullptr),
    {"HUD", "Where the scores and the power meter go on a wide screen.",
     [](const S& s) { return std::string(kHudNames[(int)s.hud]); },
     [](S& s, int dir) { s.hud = (settings::Hud2D)(((int)s.hud + 3 + dir) % 3); },
     [](S& s, const S& d) { s.hud = d.hud; }, 0, wideOn},
    PERCENT("HUD Size", "How big the HUD is drawn. 100% is the game's own size.", hudScale, 50u, 100u, 5u, 0),
    PERCENT("Field of View", "How wide the camera sees in a match (100% = original).", fov, 80u, 130u,
            5u, 0),
    TOGGLE("Wide Camera", "The camera looks wider too: nothing pops in at the sides.", wideCamera, 0,
           wideOn),
    TOGGLE("Fill Menus", "Menus fill a wide screen instead of having side bars.", stretchMenus, 0,
           wideOn),
    TOGGLE("Hide TV Edges", "Shows only what a TV showed: no black bands at the edges.",
           cropOverscan, 0, wideOn),
    TOGGLE("Hide HUD", "Photo mode: the HUD is not drawn in a match. F9 also switches it.", hideHud, 0, nullptr),
    TOGGLE("V-Sync", "Removes tearing. Applies the next time the game starts.", vsync, 0,
           nullptr),
    {"Frame Interpolation", "Experimental: smoother motion on 120 Hz and up displays.",
     [](const S& s) { return std::string(kInterpNames[indexOf(kInterp, s.frameInterp)]); },
     [](S& s, int dir) { s.frameInterp = cycle(kInterp, s.frameInterp, dir); },
     [](S& s, const S& d) { s.frameInterp = d.frameInterp; }, 0, nullptr},
    TOGGLE("Show FPS", "A frame counter in the corner of the screen.", showFps, 0, nullptr),
};

const Row kGraphics[] = {
    {"Resolution", "Higher is sharper and needs a faster graphics card.",
     [](const S& s) { return std::string(kResNames[indexOf(kResScales, s.ssaa > 1 ? 0.0f : s.resolutionScale)]); },
     [](S& s, int dir) {
       s.resolutionScale = cycle(kResScales, s.ssaa > 1 ? 0.0f : s.resolutionScale, dir);
       s.ssaa = 1;
     },
     [](S& s, const S& d) {
       s.resolutionScale = d.resolutionScale;
       s.ssaa = d.ssaa;
     },
     kApplyDisplay, nullptr},
    {"Anti-Aliasing", "Smooths jagged edges. Applies at the next start.",
     [](const S& s) { return s.msaa > 1 ? std::to_string(s.msaa) + "x" : std::string("Off"); },
     [](S& s, int dir) { s.msaa = cycle(kMsaa, s.msaa, dir); }, [](S& s, const S& d) { s.msaa = d.msaa; }, 0,
     nullptr},
    TOGGLE("Smooth Foliage", "Smooths the edges of leaves and grass (needs Anti-Aliasing).", foliageAa, 0, msaaOn),
    {"Texture Filtering", "Sharper ground far away. Applies at the next start.",
     [](const S& s) { return s.anisotropy > 1 ? std::to_string(s.anisotropy) + "x" : std::string("Off"); },
     [](S& s, int dir) { s.anisotropy = cycle(kAniso, s.anisotropy, dir); },
     [](S& s, const S& d) { s.anisotropy = d.anisotropy; }, 0, nullptr},
    TOGGLE("Screen Effects HD", "Screen-capture effects at full instead of half resolution.", hqEffects, 0,
           nullptr),
    TOGGLE("Texture Packs", "Packs in the mods folder. Applies at the next start.",
           texturePacks, 0, nullptr),
    {"Open Mods Folder", "Opens the mods folder (texture packs) on the desktop.", nullptr, nullptr, nullptr,
     kOpenMods, nullptr},
    TOGGLE("Smooth Shaders", "No stutter when an effect first shows (it may be late).",
           smoothShaders, 0, nullptr),
    {"Graphics API", "Change it only if the game draws wrongly. Next start.",
     [](const S& s) {
       for (int i = 0; i < 4; i++)
         if (s.backend == kBackends[i]) return std::string(kBackendNames[i]);
       return s.backend;
     },
     [](S& s, int dir) {
       int i = 0;
       while (i < 4 && s.backend != kBackends[i]) i++;
       s.backend = kBackends[((i < 4 ? i : 0) + 4 + dir) % 4];
     },
     [](S& s, const S& d) { s.backend = d.backend; }, 0, nullptr},
};

const Row kEffects[] = {
    {"Post Anti-Aliasing", "FXAA smooths the edges that MSAA misses.",
     [](const S& s) { return std::string(s.postAA == settings::PostAA::Fxaa ? "FXAA" : "Off"); },
     [](S& s, int) { s.postAA = s.postAA == settings::PostAA::Fxaa ? settings::PostAA::Off : settings::PostAA::Fxaa; },
     [](S& s, const S& d) { s.postAA = d.postAA; }, kApplyGraphics, nullptr},
    {"Sharpening", "Crisper detail on the game picture.", [](const S& s) { return s.sharpen ? pct(s.sharpen) : "Off"; },
     [](S& s, int dir) { s.sharpen = clampStep(s.sharpen, dir, 10, 0, 100); },
     [](S& s, const S& d) { s.sharpen = d.sharpen; }, kApplyGraphics, nullptr},
    {"Brightness", "Lighter or darker picture.",
     [](const S& s) { return (s.brightness > 0 ? "+" : "") + pct(s.brightness); },
     [](S& s, int dir) { s.brightness = clampStep(s.brightness, dir, 5, -25, 25); },
     [](S& s, const S& d) { s.brightness = d.brightness; }, kApplyGraphics, nullptr},
    PERCENT("Contrast", "The difference between light and dark.", contrast, 50, 150, 5, kApplyGraphics),
    PERCENT("Gamma", "Brightens or darkens the middle tones.", gamma, 50, 200, 5, kApplyGraphics),
    PERCENT("Saturation", "How strong the colours are.", saturation, 0, 200, 10, kApplyGraphics),
    {"Colour-Blind Filter", "Shifts colours for red, green or blue colour blindness.",
     [](const S& s) { return std::string(settings::colorblindName(s.colorblind)); },
     [](S& s, int dir) { s.colorblind = (settings::Colorblind)(((int)s.colorblind + 4 + dir) % 4); },
     [](S& s, const S& d) { s.colorblind = d.colorblind; }, kApplyGraphics, nullptr},
};

const Row kGame[] = {
    TOGGLE("Skip Intro", "Skips the logos and the opening movie when the game starts.", skipLogos, 0, nullptr),
    TOGGLE("Unlock Everything", "All tours, modes and characters. The game's autosave keeps them.", unlockAll, 0,
           nullptr),
    {"Fast-Forward Speed", "Hold Tab or click the right stick to speed the game up.",
     [](const S& s) { return std::to_string(s.fastForward) + "x"; },
     [](S& s, int dir) { s.fastForward = clampStep(s.fastForward, dir, 1u, 2u, 8u); },
     [](S& s, const S& d) { s.fastForward = d.fastForward; }, 0, nullptr},
    TOGGLE("Fast-Forward Toggle", "On: press once to start and once to stop, instead of holding.", fastForwardToggle,
           0, nullptr),
    TOGGLE("Check for Updates", "Looks for a newer release on GitHub when the game starts.", updateCheck, 0, nullptr),
};

const Row kCheats[] = {
    TOGGLE("Perfect Impact", "Auto shots always hit the perfect impact. You still set the power.", perfectImpact, 0,
           nullptr),
    TOGGLE("Infinite Power Shots", "Power shots are never used up.", infinitePowerShots, 0, nullptr),
    TOGGLE("Infinite Mulligans", "99 mulligans that never run out.", infiniteMulligans, 0, nullptr),
    TOGGLE("No Wind", "Every hole is calm.", noWind, 0, nullptr),
    TOGGLE("Fairway Lies", "Rough and bunker lies play like the fairway.", fairwayLie, 0, nullptr),
    TOGGLE("Hold Z to Sink It", "Hold Z while the ball flies or rolls and it drops into the hole.", zToHole, 0,
           nullptr),
    TOGGLE("One-Stroke Holes", "The stroke count stays at 1: every hole is a hole in one.", oneStroke, 0, nullptr),
    TOGGLE("999 Coins", "Coin Attack: your coin count is held at 999.", maxCoins, 0, nullptr),
};

const Row kAudio[] = {
    {"Volume", "The game's sound and music.", [](const S& s) { return pct(s.volume); },
     [](S& s, int dir) { s.volume = clampStep(s.volume, dir, 5, 0, 100); },
     [](S& s, const S& d) { s.volume = d.volume; }, kApplyVolume, nullptr},
    TOGGLE("Mute", "No sound at all.", mute, kApplyVolume, nullptr),
};

struct Page {
  const char* name;
  const char* help;
  const Row* rows;
  int count;
};
#define PAGE(name, help, rows) Page{name, help, rows, (int)(sizeof(rows) / sizeof(rows[0]))}
const Page kPages[] = {
    PAGE("Display", "Fullscreen, widescreen, HUD, field of view and frame rate.", kDisplay),
    PAGE("Graphics", "Resolution, smoothing, textures and texture packs.", kGraphics),
    PAGE("Picture", "Sharpening, brightness, colours and the colour-blind filter.", kEffects),
    PAGE("Game", "Intro, unlocks, fast-forward and updates.", kGame),
    PAGE("Cheats", "Shot, course and coin cheats for human golfers.", kCheats),
    PAGE("Audio", "Volume.", kAudio),
};
constexpr int kPageCount = (int)(sizeof(kPages) / sizeof(kPages[0]));
constexpr const char* kResetHelp = "Puts every setting on this page back to how the game came.";
constexpr const char* kMoreHelp =
    "Button mapping and updates: the F1 menu (or Z+Start).";

// --- navigation state -----------------------------------------------------------------------------------

int g_page = -1;      // -1: the page list
int g_cursor = 0;     // row (the page list: page index; a page: row, count = reset)
int g_listCursor = 0;  // the page list's cursor while a page is open
int g_scroll = 0;
constexpr int kVisibleRows = 8;  // 12 lines: the page stays above Toad's help box

int rowCount() { return g_page < 0 ? kPageCount + 1 : kPages[g_page].count + 1; }  // + Reset / More
bool isLastRow() { return g_cursor == rowCount() - 1; }
const Row* currentRow() { return g_page >= 0 && !isLastRow() ? &kPages[g_page].rows[g_cursor] : nullptr; }
bool rowEnabled(const Row& r) { return !r.enabled || r.enabled(settings::get()); }

std::string pageText() {
  const S& s = settings::get();
  std::string t = C_TITLE "Recomp Options";
  if (g_page >= 0) t += std::string(C_TEXT "  -  ") + C_TITLE + kPages[g_page].name;
  t += "\x01";
  const int n = rowCount();
  if (g_cursor < g_scroll) g_scroll = g_cursor;
  if (g_cursor >= g_scroll + kVisibleRows) g_scroll = g_cursor - kVisibleRows + 1;
  t += g_scroll > 0 ? C_OFF "   ...\x01" : "\x01";
  for (int i = g_scroll; i < n && i < g_scroll + kVisibleRows; i++) {
    const bool sel = i == g_cursor;
    if (g_page < 0) {
      t += sel ? C_SEL "> " : C_TEXT "   ";
      t += i < kPageCount ? kPages[i].name : "Controls & More";
    } else if (i == n - 1) {
      t += sel ? C_SEL "> Reset to Defaults" : C_TEXT "   Reset to Defaults";
    } else {
      const Row& r = kPages[g_page].rows[i];
      const bool on = rowEnabled(r);
      t += sel ? C_SEL "> " : on ? C_TEXT "   " : C_OFF "   ";
      t += r.label;
      if (r.value) {
        t += ":  ";
        t += sel ? C_SEL : on ? C_VALUE : C_OFF;
        t += r.value(s);
      }
    }
    t += "\x01";
  }
  t += g_scroll + kVisibleRows < n ? C_OFF "   ...\x01" : "\x01";
  t += g_page < 0 ? C_OFF G_PAD " Select   " G_A " Open   " G_B " Back"
       : g_cursor < kPages[g_page].count && !kPages[g_page].rows[g_cursor].step
           ? C_OFF G_PAD " Select   " G_A " Open   " G_B " Back"  // an action row
           : C_OFF G_PAD " Select   " G_PAD " " G_A " Change   " G_B " Back";
  return t;
}

const char* helpText() {
  if (g_page < 0) return g_cursor < kPageCount ? kPages[g_cursor].help : kMoreHelp;
  if (isLastRow()) return kResetHelp;
  return kPages[g_page].rows[g_cursor].help;
}

// Toad's window holds two lines of about 33 characters.
std::string wrap(const char* text, size_t width) {
  std::string out, line, word;
  auto flushWord = [&] {
    if (!line.empty() && line.size() + 1 + word.size() > width) {
      out += line + "\x01";
      line.clear();
    }
    line += (line.empty() ? "" : " ") + word;
    word.clear();
  };
  for (const char* p = text;; p++) {
    if (*p == ' ' || !*p) {
      if (!word.empty()) flushWord();
      if (!*p) break;
    } else {
      word += *p;
    }
  }
  return out + line;
}

// --- guest side -----------------------------------------------------------------------------------------

uint32_t g_mem = 0;  // pointer table, then the strings
uint32_t g_pageWin = 0, g_promptWin = 0, g_helpWin = 0, g_backWin = 0;  // back: behind the page (opacity)
uint16_t g_prevButtons = 0;
int g_heldFrames = 0;
// The game screen the page belongs to; it ran since the game's last frame call.
enum class Host { None, Options, Pause };
Host g_host = Host::None, g_ranHost = Host::None;
uint32_t g_hostFrame = 0, g_frame = 0;  // a host hook runs once per game frame (the pause hook per item)

uint32_t stringAddr(uint32_t k) { return g_mem + 0x20 + k * kStringBytes; }

void putString(uint32_t k, const std::string& s) {
  const uint32_t n = (uint32_t)std::min<size_t>(s.size(), kStringBytes - 1);
  const uint32_t a = stringAddr(k);
  for (uint32_t i = 0; i < n; i++) guest::wr8(a + i, (uint8_t)s[i]);
  guest::wr8(a + n, 0);
}

bool ensureBank() {
  if (!g_mem) {
    g_mem = guest::allocReserved(0x20 + kStrings * kStringBytes);
    if (!g_mem) return false;
    for (uint32_t k = 0; k < kStrings; k++) guest::wr32(g_mem + 4 * k, stringAddr(k));
  }
  const uint32_t e = kBankTable + kBank * 8;
  // The European GetMessage adds the language's offset to the index in every bank: count and table follow it.
  const uint32_t first = region::europe() ? guest::rd32(kLanguage) * kLanguageMessages : 0;
  const uint32_t table = g_mem - 4 * first;
  static uint32_t s_ours = 0;
  if (guest::rd32(e + 4) != table) {
    if (guest::rd32(e) != 0 && guest::rd32(e + 4) != s_ours)
      LOG_WARN("native menu: message bank %u was in use (%u messages)", kBank, guest::rd32(e));
    guest::wr32(e, first + kStrings);
    guest::wr32(e + 4, s_ours = table);
  }
  return true;
}

void sound(guest::Ctx& c, uint32_t id) { sched::callGuest(c, kPlaySound, {id, 255}); }

// A window types its text a few characters per frame (state 3, then 4 when done). Ours show it at once: the
// game's window update runs for that window alone (every other one is at state 0 for those calls) until the
constexpr Addr kPoolHead{0x802D7F14, 0x803891A8}, kPoolTail{0x802D7F10, 0x803891A4};
uint32_t textPoolFree() {  // window text node pool: 832 x 92 bytes at 0x8027DFF0, free list head r13 - 0x7B4C
  uint32_t n = 0;
  for (uint32_t p = guest::rd32(kPoolHead); p && n < 4000; p = guest::rd32(p)) n++;
  return n;
}

// text is complete.
void finishTyping(guest::Ctx& c, uint32_t win) {
  uint8_t saved[kWindowCount];
  for (uint32_t k = 0; k < kWindowCount; k++) {
    const uint32_t w = kWindows + k * kWindowSize;
    saved[k] = guest::rd8(w + kWindowState);
    if (w != win) guest::wr8(w + kWindowState, 0);
  }
  int n = 0;
  static const bool log = getenv("MGTT_NATIVE_MENU_LOG") != nullptr;
  for (; n < 2000 && guest::rd8(win + kWindowState) == 3; n++) sched::callGuest(c, kUpdateWindows);
  if (log) LOG_INFO("native menu: typed window %08X in %d steps, state %u lines %u", win, n, guest::rd8(win + kWindowState), guest::rd8(win + kWindowLines));
  for (uint32_t k = 0; k < kWindowCount; k++) {
    const uint32_t w = kWindows + k * kWindowSize;
    if (w != win) guest::wr8(w + kWindowState, saved[k]);
  }
}

void setText(guest::Ctx& c, uint32_t win, uint32_t msg, uint32_t mx, uint32_t my) {
  sched::callGuest(c, kSetMessage, {win, msg, mx, my, 0});
  finishTyping(c, win);
}

void closeWindow(guest::Ctx& c, uint32_t& win) {
  if (win) sched::callGuest(c, kCloseWindow, {win});
  win = 0;
}

const char* helpText();
std::string wrap(const char* text, size_t width);

void showPage(guest::Ctx& c) {
  putString(0, pageText());
  setText(c, g_pageWin, kMsgPage, 14, 12);
}

void showHelp(guest::Ctx& c) {
  // The pause screen has no Toad: our own help window under the page (a window holds at most ~13 lines; a
  // 17-line page text sent the game's text layout into an endless allocation).
  const uint32_t help = g_host == Host::Options ? guest::rd32(kOptHelpWindow) : g_helpWin;
  if (!help) return;
  putString(1, wrap(helpText(), g_host == Host::Options ? 33 : 44));
  if (g_host == Host::Options)
    sched::callGuest(c, kSetMessage, {help, kMsgHelp, 0, 20, 0});  // as the Options screen sets it (typed)
  else
    setText(c, help, kMsgHelp, 14, 10);
}

// The selected tile's help again, as 0x80432BB4 picks it.
void restoreHelp(guest::Ctx& c) {
  if (g_host != Host::Options) return;
  const uint32_t help = guest::rd32(kOptHelpWindow);
  if (!help) return;
  const bool special = guest::rd32(kOptCursor) == 4 && guest::rd32(kOptCard) == 2;
  sched::callGuest(c, kSetMessage, {help, special ? (uint32_t)kOptHelpNoCard : kOptHelpText + guest::rd32(kOptHelpIndex), 0, 20, 0});
}

void showPrompt(guest::Ctx& c) {
  if (g_promptWin || !ensureBank()) return;
  // The European Options screen has its tiles higher up: the prompt goes between them and Toad's window there.
  const uint32_t x = g_host == Host::Pause ? 470 : Addr{470, 510}, y = g_host == Host::Pause ? 438 : Addr{98, 326};
  g_promptWin = sched::callGuest(c, kCreateWindow, {x, y, 200, 20, 1, 3});
  if (!g_promptWin) return;
  putString(2, C_TEXT G_X " Recomp Options");
  setText(c, g_promptWin, kMsgPrompt, 6, 4);
}

// The game's heaps (0x8001A670 alloc: 20-byte entries at 0x8023FA18, a circular free list from +0 with the
// block size at +12; a thread allocates from the heap 0x8001A5C4 selected for it).
constexpr Addr kHeaps{0x8023FA18, 0x802B3AF0}, kSelectHeap{0x8001A5C4, 0x8001B5F0};
constexpr uint32_t kHeapSize = 20;
uint32_t heapLargestFree(uint32_t id) {
  const uint32_t head = kHeaps + id * kHeapSize;
  uint32_t best = 0, n = 0;
  for (uint32_t b = guest::rd32(head); b != head && b && n < 100000; b = guest::rd32(b), n++)
    best = std::max(best, guest::rd32(b + 12));
  return best;
}
void logHeaps(guest::Ctx& c) {
  std::string t;
  char w[32];
  for (uint32_t id = 0; id < 16; id++) {
    snprintf(w, sizeof(w), "%u:%X ", id, heapLargestFree(id));
    t += w;
  }
  const uint32_t cur = sched::callGuest(c, kSelectHeap, {0});
  sched::callGuest(c, kSelectHeap, {cur});
  LOG_INFO("native menu: current heap %u, largest free per heap: %s", cur, t.c_str());
}

void open(guest::Ctx& c) {
  if (getenv("MGTT_NATIVE_MENU_LOG")) logHeaps(c);
  if (!ensureBank()) return;
  // The game's window is translucent: an empty one behind the page makes it readable over busy screens.
  // The European windows shrink their text to fit, and Toad's window starts higher.
  const uint32_t y = g_host == Host::Pause ? 186u : Addr{212, 188}, h = g_host == Host::Pause ? 300u : Addr{300, 262};
  g_backWin = sched::callGuest(c, kCreateWindow, {320, y, 488, h, 1, 3});
  if (g_backWin) {
    putString(3, "");
    setText(c, g_backWin, kMsgEmpty, 0, 0);
  }
  g_pageWin = sched::callGuest(c, kCreateWindow, {320, y, 488, h, 1, 3});
  if (g_pageWin && g_host == Host::Pause) g_helpWin = sched::callGuest(c, kCreateWindow, {320, 380, 488, 64, 1, 3});
  if (!g_pageWin) {
    closeWindow(c, g_backWin);
    LOG_WARN("native menu: no free game window");
    return;
  }
  closeWindow(c, g_promptWin);
  g_page = -1;
  g_cursor = g_scroll = 0;
  g_open = true;
  padinput::setMenuCapture(true);
  sound(c, kSoundConfirm);
  showPage(c);
  showHelp(c);
  LOG_INFO("native menu: Recomp Options opened");
}

void close(guest::Ctx& c) {
  closeWindow(c, g_pageWin);
  closeWindow(c, g_backWin);
  closeWindow(c, g_helpWin);
  g_open = false;
  padinput::setMenuCapture(false);
  sound(c, kSoundBack);
  restoreHelp(c);
  LOG_INFO("native menu: closed");
}

void changed(guest::Ctx& c, uint32_t apply) {
  g_pending.fetch_or(apply | kSave);
  sound(c, kSoundMove);
  showPage(c);
}

void resetPage(guest::Ctx& c) {
  const S defaults;
  S& s = settings::get();
  uint32_t apply = 0;
  for (int i = 0; i < kPages[g_page].count; i++) {
    const Row& r = kPages[g_page].rows[i];
    if (!r.reset) continue;  // an action row
    r.reset(s, defaults);
    apply |= r.apply;
  }
  LOG_INFO("native menu: %s reset to defaults", kPages[g_page].name);
  sound(c, kSoundConfirm);
  g_pending.fetch_or(apply | kSave);
  showPage(c);
}

void input(guest::Ctx& c, uint16_t pressed, uint16_t buttons) {
  // Held directions repeat after 15 frames, every 4.
  uint16_t nav = pressed;
  if (buttons & (kUp | kDown | kLeft | kRight)) {
    if (++g_heldFrames > 15 && (g_heldFrames - 15) % 4 == 0) nav |= buttons & (kUp | kDown | kLeft | kRight);
  } else {
    g_heldFrames = 0;
  }
  if (nav & kB) {
    if (g_page < 0) {
      close(c);
    } else {
      g_page = -1;
      g_cursor = g_listCursor;
      g_scroll = 0;
      sound(c, kSoundBack);
      showPage(c);
      showHelp(c);
    }
    return;
  }
  if (nav & (kUp | kDown)) {
    const int n = rowCount();
    g_cursor = (g_cursor + (nav & kUp ? n - 1 : 1)) % n;
    sound(c, kSoundMove);
    showPage(c);
    showHelp(c);
    return;
  }
  if (g_page < 0) {
    if ((nav & kA) && g_cursor < kPageCount) {
      g_listCursor = g_cursor;
      g_page = g_cursor;
      g_cursor = g_scroll = 0;
      sound(c, kSoundConfirm);
      showPage(c);
      showHelp(c);
    }
    return;
  }
  if (isLastRow()) {
    if (nav & kA) resetPage(c);
    return;
  }
  const Row& r = *currentRow();
  if (!r.step) {  // an action row: A only
    if ((nav & kA) && rowEnabled(r)) {
      LOG_INFO("native menu: %s", r.label);
      g_pending.fetch_or(r.apply);
      sound(c, kSoundConfirm);
    }
    return;
  }
  if (!(nav & (kLeft | kRight | kA))) return;
  if (!rowEnabled(r)) return;
  r.step(settings::get(), nav & kLeft ? -1 : 1);
  changed(c, r.apply);
}

}  // namespace

uint32_t takePending() { return g_pending.exchange(0); }
bool isOpen() { return g_open.load(); }

}  // namespace nativemenu

using namespace nativemenu;

namespace nativemenu {
namespace {
bool g_hostIdle = false;

// A host screen ran this frame (its hook may run several times). Nothing is done here: the host's code may
// have its own heap selected (the pause screen calls 0x8001A5C4(4)), and window text allocates from the
// current heap, so all window work happens in the frame hook, where the game updates its windows itself.
void hostRan(Host host, bool idle) {
  g_hostFrame = g_frame + 1;
  g_ranHost = host;
  g_hostIdle = idle;
}

// Once per game frame on a host screen: input while open, else the X prompt (when the host is idle).

// The left stick works like the control pad: a direction counts as held past 48 of the stick's ~100 range and
// until it drops below 32 again (no flicker at the edge). Held directions repeat like held pad buttons.
uint16_t stickButtons(int port, const padinput::Pad& p) {
  static uint16_t held[padinput::kPorts] = {};
  uint16_t out = 0;
  auto axis = [&](int v, uint16_t neg, uint16_t pos) {
    const uint16_t was = held[port] & (neg | pos);
    if (v >= 48 || (v > 32 && (was & pos))) out |= pos;
    if (v <= -48 || (v < -32 && (was & neg))) out |= neg;
  };
  axis(p.stickX, kLeft, kRight);
  axis(p.stickY, kDown, kUp);  // GameCube stick: +y is up
  held[port] = out;
  return out;
}

void hostTick(guest::Ctx& c) {
  static const bool log = getenv("MGTT_NATIVE_MENU_LOG") != nullptr;
  if (log && g_frame % 10 == 0) LOG_INFO("native menu: frame %u text pool free %u", g_frame, textPoolFree());
  const Host host = g_ranHost;
  if (g_host != host && (g_pageWin || g_promptWin)) {  // the other screen's windows (not expected)
    closeWindow(c, g_promptWin);
    closeWindow(c, g_helpWin);
    closeWindow(c, g_backWin);
    closeWindow(c, g_pageWin);
  }
  g_host = host;
  padinput::Pad pads[padinput::kPorts];
  padinput::menuPads(pads);
  uint16_t buttons = 0;
  for (int k = 0; k < padinput::kPorts; k++) buttons |= pads[k].button | stickButtons(k, pads[k]);
  const uint16_t pressed = buttons & ~g_prevButtons;
  g_prevButtons = buttons;
  if (g_open) {
    input(c, pressed, buttons);
    return;
  }
  if (!g_hostIdle) {
    closeWindow(c, g_promptWin);
    return;
  }
  showPrompt(c);
  if (pressed & kX) open(c);
}
}  // namespace
}  // namespace nativemenu

// Pre-hook of the Options screen (BUC 0x8043235C), once per frame while it is the current screen. The page
// is offered while the tile row is idle (no tile opened, no animation).
HLE(NativeOptions) {
  hostRan(Host::Options, guest::rd32(kOptMode) == 0 && guest::rd32(kOptAnim) == 0);
}

// Pre-hook of the match pause screen's frame function (C/L/V 0x80475504, r3 = its object; called by 0x80474F14).
// It builds the item list as game windows (0x804759E0: one window per item, message 0x10D + item id from
// 0x80523F48, count at object + 0x116, Toad-less help window at object + 4, item windows at object + 0x20).
HLE(NativePause) {
  const uint32_t help = guest::rd32(c.r[3] + 4), item0 = guest::rd32(c.r[3] + 0x20);
  // The item list is up (not a sub-screen opening or closing): both windows fully shown.
  hostRan(Host::Pause, help && item0 && guest::rd8(help + kWindowState) == 4 && guest::rd8(item0 + kWindowState) == 4);
}

// Window text is laid out in nodes (92 bytes, about one per character) from a fixed pool of 832 at 0x8027DFF0
// (0x800237B0 links it at boot; alloc 0x8002370C takes the head at r13 - 0x7B4C and returns 0 when it is
// empty, free 0x80023740 appends at the tail r13 - 0x7B50, but only nodes inside the pool). A match's HUD
// and pause screen leave ~320 free, less than a page of ours, and an empty pool stalls the game's frame.
// The pool gets kExtraNodes more from runtime-owned memory; their frees are handled here.
namespace nativemenu {
namespace {
constexpr uint32_t kNodeSize = 92, kExtraNodes = 256;
uint32_t g_extraNodes = 0;
bool isExtraNode(uint32_t n) { return g_extraNodes && n >= g_extraNodes && n < g_extraNodes + kExtraNodes * kNodeSize; }
void pushNode(uint32_t n) {
  guest::wr32(n, 0);
  guest::wr32(guest::rd32(kPoolTail), n);
  guest::wr32(kPoolTail, n);
}
}  // namespace
}  // namespace nativemenu

// Post-hook of the pool's init (0x800237B0, once at boot).
HLE(TextPoolInit) {
  if (!g_extraNodes) g_extraNodes = guest::allocReserved(kExtraNodes * kNodeSize);
  if (!g_extraNodes) return;
  for (uint32_t k = 0; k < kExtraNodes; k++) pushNode(g_extraNodes + k * kNodeSize);
}

// Pre-hook of the node free (0x80023740, r3 = node): the game's body for our nodes.
HLE(TextNodeFree) {
  const uint32_t n = c.r[3];
  if (!isExtraNode(n)) return;
  if (const uint32_t sub = guest::rd32(n + 44)) sched::callGuest(c, Addr{0x800227D0, 0x80024C18}, {sub});
  pushNode(n);
  c.r[0] = 1;
}

// Pre-hook of 0x8001A628 (alloc from heap r3, r4 bytes). The window text layout gives every node a 288-byte
// buffer from heap 3 (0x80023FD4) and waits forever when none fits. In a match heap 3 has room for only about
// 270, less than a page of ours: those buffers come from heap 0 then (MemFree finds a block's heap itself).
HLE(TextBufferAlloc) {
  if (c.r[3] == 3 && c.r[4] == Addr{288, 384} && c.lr == Addr{0x80023FD8, 0x800262C0} && heapLargestFree(3) < 0x200) c.r[3] = 0;
}

// Pre-hook of the game's frame function (0x80018ED0: pads, windows, retrace; every loop calls it once per
// frame, after the screen's own code): the page runs here, and leaves with the screen that showed it.
HLE(NativeMenuFrame) {
  if (g_hostFrame == g_frame + 1) {
    hostTick(c);
  } else if (g_pageWin || g_promptWin) {
    closeWindow(c, g_promptWin);
    closeWindow(c, g_helpWin);
    closeWindow(c, g_backWin);
    closeWindow(c, g_backWin);
    if (g_pageWin) {
      closeWindow(c, g_pageWin);
      g_open = false;
      padinput::setMenuCapture(false);
    }
  }
  if (g_hostFrame != g_frame + 1) g_host = Host::None;
  g_frame++;
}

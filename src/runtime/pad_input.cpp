#include "pad_input.h"

#include "log.h"
#include "widescreen.h"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace padinput {

namespace {

std::mutex g_mutex;
Pad g_pads[kPorts];
uint32_t g_motor[kPorts];
bool g_motorDirty[kPorts];
std::atomic<uint32_t> g_frame{0};
std::atomic<bool> g_playersMatchSetup{false};
uint32_t g_matchStart = 0;  // frame the players' match started (0: not yet)

// MGTT_INPUT="<frame>:<BUTTON[+BUTTON]>[*<frames held>][@<port 1-4>],..." (port 1 by default; a port named
// anywhere counts as connected from the start), frames = VI retraces.
// <frame> may also be m+<n> (n frames after the players' match started: gameplay input that must not
// land in the menus when loading is slow) or <first>-m/<period> (every <period> frames from <first>
// until the players' match starts: menu presses for however long the menus take).
// Buttons: A B X Y Z L R START UP DOWN LEFT RIGHT, plus STICKUP/STICKDOWN/STICKLEFT/STICKRIGHT.
struct Step {
  uint32_t frame, hold;
  uint16_t buttons;
  int8_t sx, sy;
  uint8_t port = 0;
  bool afterMatch = false;   // frame counts from the players' match start
  uint32_t untilMatch = 0;   // repeat period until the players' match starts (0: once)
};
std::atomic<uint32_t> g_pressStartUntil{0};  // port 1 Start is held until this frame (pressStart)
std::vector<Step> g_script;
bool g_scriptLoaded = false;
uint32_t g_scriptPorts = 0;  // bit per port the script drives

void loadScript() {
  g_scriptLoaded = true;
  const char* env = getenv("MGTT_INPUT");
  if (!env) return;
  std::string s = env;
  size_t pos = 0;
  while (pos < s.size()) {
    size_t end = s.find(',', pos);
    if (end == std::string::npos) end = s.size();
    std::string item = s.substr(pos, end - pos);
    pos = end + 1;
    size_t colon = item.find(':');
    if (colon == std::string::npos) continue;
    Step st{(uint32_t)atoi(item.c_str()), 6, 0, 0, 0};
    if (item[0] == 'm') {
      st.afterMatch = true;
      st.frame = (uint32_t)atoi(item.c_str() + 2);
    } else if (size_t dash = item.find("-m/"); dash < colon) {
      st.untilMatch = (uint32_t)atoi(item.c_str() + dash + 3);
    }
    std::string rest = item.substr(colon + 1);
    if (size_t at = rest.find('@'); at != std::string::npos) {
      int port = atoi(rest.c_str() + at + 1);
      if (port >= 1 && port <= kPorts) st.port = (uint8_t)(port - 1);
      rest = rest.substr(0, at);
    }
    size_t star = rest.find('*');
    if (star != std::string::npos) {
      st.hold = (uint32_t)atoi(rest.c_str() + star + 1);
      rest = rest.substr(0, star);
    }
    size_t p = 0;
    while (p <= rest.size()) {
      size_t plus = rest.find('+', p);
      if (plus == std::string::npos) plus = rest.size();
      std::string b = rest.substr(p, plus - p);
      p = plus + 1;
      static const struct {
        const char* name;
        uint16_t bit;
      } kNames[] = {{"LEFT", 0x0001}, {"RIGHT", 0x0002}, {"DOWN", 0x0004}, {"UP", 0x0008},  {"Z", 0x0010},
                    {"R", 0x0020},    {"L", 0x0040},     {"A", 0x0100},    {"B", 0x0200},   {"X", 0x0400},
                    {"Y", 0x0800},    {"START", 0x1000}};
      bool found = false;
      for (auto& n : kNames)
        if (b == n.name) st.buttons |= n.bit, found = true;
      if (b == "STICKUP") st.sy = 100, found = true;
      if (b == "STICKDOWN") st.sy = -100, found = true;
      if (b == "STICKLEFT") st.sx = -100, found = true;
      if (b == "STICKRIGHT") st.sx = 100, found = true;
      if (!found && !b.empty()) LOG_WARN("MGTT_INPUT: unknown button '%s'", b.c_str());
    }
    g_scriptPorts |= 1u << st.port;
    g_script.push_back(st);
  }
  LOG_INFO("scripted input: %zu steps", g_script.size());
}

}  // namespace

void publish(const Pad pads[kPorts]) {
  std::lock_guard lk(g_mutex);
  memcpy(g_pads, pads, sizeof(g_pads));
}

// MGTT_INPUT_CLOCK=reads: script frames count the game's pad reads (one per game frame) instead of VI
// retraces, so a slow frame does not shift the later input against the game (reproducible test runs).
static const bool g_readClock = getenv("MGTT_INPUT_CLOCK") && !strcmp(getenv("MGTT_INPUT_CLOCK"), "reads");

static void readRaw(Pad pads[kPorts]) {
  {
    std::lock_guard lk(g_mutex);
    if (!g_scriptLoaded) loadScript();
    memcpy(pads, g_pads, sizeof(g_pads));
  }
  if (g_readClock) g_frame.fetch_add(1);
  uint32_t f = g_frame.load();
  if (f < g_pressStartUntil.load()) pads[0].button |= 0x1000;  // PAD_BUTTON_START (skip intro)
  if (g_script.empty()) return;
  if (!g_matchStart && g_playersMatchSetup.load() && widescreen::inMatch()) {
    g_matchStart = f;
    LOG_INFO("scripted input: players' match from frame %u", f);
  }
  for (int p = 0; p < kPorts; p++)
    if (g_scriptPorts >> p & 1) pads[p].err = 0;
  for (const Step& st : g_script) {
    uint32_t at = st.frame;
    if (st.afterMatch) {
      if (!g_matchStart) continue;
      at += g_matchStart;
    } else if (st.untilMatch) {
      if (g_matchStart || f < st.frame) continue;
      at = f - (f - st.frame) % st.untilMatch;
    }
    if (f >= at && f < at + st.hold) {
      Pad& pad = pads[st.port];
      pad.button |= st.buttons;
      if (st.sx) pad.stickX = st.sx;
      if (st.sy) pad.stickY = st.sy;
      if (st.buttons & 0x0100) pad.analogA = 0xFF;
      if (st.buttons & 0x0200) pad.analogB = 0xFF;
      if (st.buttons & 0x0040) pad.triggerL = 0xFF;
      if (st.buttons & 0x0020) pad.triggerR = 0xFF;
    }
  }
}

// The native Recomp Options page (native_menu.cpp) reads the pads itself while it is open; the game then sees
// none, and none until every button that was down when it closed is let go (B that closed the page must not
// also leave the game's Options screen).
static std::atomic<bool> g_menuCapture{false};
static bool g_menuHold = false;
static Pad g_menuPads[kPorts];

void read(Pad pads[kPorts]) {
  readRaw(pads);
  memcpy(g_menuPads, pads, sizeof(g_menuPads));
  bool anyDown = false;
  for (int p = 0; p < kPorts; p++) anyDown |= (pads[p].button & 0x1F7F) != 0;
  if (g_menuCapture.load()) g_menuHold = true;
  else if (g_menuHold && !anyDown) g_menuHold = false;
  if (g_menuHold)
    for (int p = 0; p < kPorts; p++) {
      pads[p].button &= 0x0080;  // keep the "origin" bit only
      pads[p].stickX = pads[p].stickY = pads[p].substickX = pads[p].substickY = 0;
      pads[p].triggerL = pads[p].triggerR = pads[p].analogA = pads[p].analogB = 0;
    }
}

void setMenuCapture(bool on) { g_menuCapture.store(on); }
bool menuCapture() { return g_menuCapture.load(); }
void menuPads(Pad pads[kPorts]) { memcpy(pads, g_menuPads, sizeof(g_menuPads)); }

void setMotor(int port, uint32_t cmd) {
  if (port < 0 || port >= kPorts) return;
  std::lock_guard lk(g_mutex);
  if (g_motor[port] != cmd) {
    g_motor[port] = cmd;
    g_motorDirty[port] = true;
  }
}

bool takeMotor(int port, uint32_t* cmd) {
  std::lock_guard lk(g_mutex);
  if (!g_motorDirty[port]) return false;
  g_motorDirty[port] = false;
  *cmd = g_motor[port];
  return true;
}

void tick() {
  if (!g_readClock) g_frame.fetch_add(1);
}

void pressStart(uint32_t frames) { g_pressStartUntil.store(g_frame.load() + frames); }

void playersMatchSetup() { g_playersMatchSetup.store(true); }

}  // namespace padinput

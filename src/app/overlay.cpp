#include "overlay.h"

#include "discord_presence.h"
#include "pad_glyphs.h"

#include "hw.h"
#include "settings.h"
#include "update_check.h"

#include <SDL3/SDL_gamepad.h>
#include <SDL3/SDL_keyboard.h>
#include <SDL3/SDL_scancode.h>
#include <SDL3/SDL_video.h>
#include <dolphin/pad.h>
#include <imgui.h>
#include <aurora/aurora.h>
#include <aurora/gfx.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace overlay {

namespace {

Actions g_actions{};
bool g_open = false;
// A short notice in the corner (screenshot saved ...).
std::string g_notice;
double g_noticeUntil = 0;

struct ResolutionChoice {
  const char* label;
  float scale;
};
// scale > 0: N x 480 lines; 0: the window's size; -N: N x the window's size (supersampling, ssaa = N).
constexpr ResolutionChoice kResolutions[] = {
    {"Match window", 0.0f},     {"Window x2 (supersampling)", -2.0f}, {"Window x3 (supersampling)", -3.0f},
    {"Window x4 (supersampling)", -4.0f}, {"960p (2x)", 2.0f},         {"1440p (3x)", 3.0f},
    {"1920p (4x)", 4.0f},       {"2160p (4.5x)", 4.5f},               {"2880p (6x)", 6.0f},
    {"3840p (8x)", 8.0f},       {"4320p (9x)", 9.0f},
};
constexpr int kResolutionCount = (int)(sizeof(kResolutions) / sizeof(kResolutions[0]));

int resolutionIndex(const settings::Settings& st) {
  const float scale = st.resolutionScale > 0.0f ? st.resolutionScale : st.ssaa > 1 ? -(float)st.ssaa : 0.0f;
  for (int i = 0; i < kResolutionCount; i++)
    if (std::fabs(kResolutions[i].scale - scale) < 0.01f) return i;
  return -1;  // a custom resolution_scale from settings.ini
}

void drawFps(float fps, unsigned long long frame) {
  ImGui::SetNextWindowPos(ImVec2(8, 8), ImGuiCond_Always);
  ImGui::SetNextWindowBgAlpha(0.45f);
  ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                           ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing |
                           ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoInputs;
  static const bool frameNo = getenv("MGTT_FRAMENO") != nullptr;  // debugging: match screenshots to dumps
  if (ImGui::Begin("##fps", nullptr, flags)) {
    if (frameNo) ImGui::Text("%.0f fps  frame %llu", fps, frame);
    else ImGui::Text("%.0f fps", fps);
  }
  ImGui::End();
}

// --- controls ---------------------------------------------------------------------
const char* buttonLabel(PADButton b) {
  switch (b) {
  case PAD_BUTTON_LEFT: return "D-pad left";
  case PAD_BUTTON_RIGHT: return "D-pad right";
  case PAD_BUTTON_DOWN: return "D-pad down";
  case PAD_BUTTON_UP: return "D-pad up";
  case PAD_TRIGGER_Z: return "Z";
  case PAD_TRIGGER_R: return "R (digital)";
  case PAD_TRIGGER_L: return "L (digital)";
  case PAD_BUTTON_A: return "A";
  case PAD_BUTTON_B: return "B";
  case PAD_BUTTON_X: return "X";
  case PAD_BUTTON_Y: return "Y";
  case PAD_BUTTON_START: return "Start";
  default: return "?";
  }
}

const char* axisLabel(PADAxis a) {
  static const char* names[PAD_AXIS_COUNT] = {"Stick right", "Stick left", "Stick up", "Stick down",
                                              "C-stick right", "C-stick left", "C-stick up", "C-stick down",
                                              "L (analog)", "R (analog)"};
  return a < PAD_AXIS_COUNT ? names[a] : "?";
}

// Key capture: which binding waits for a key (-1 none; buttons 0..11, axes 100..109).
int g_capture = -1;
bool g_captureArmed = false;  // all keys released since the capture started

void pollCapture() {
  if (g_capture < 0) return;
  int count = 0;
  const bool* keys = SDL_GetKeyboardState(&count);
  bool any = false;
  int pressed = -1;
  for (int sc = 1; sc < count; sc++) {
    if (!keys[sc]) continue;
    any = true;
    if (pressed < 0) pressed = sc;
  }
  if (!g_captureArmed) {
    g_captureArmed = !any;  // wait until the click/Enter that started it is released
    return;
  }
  if (pressed < 0) return;
  if (pressed != SDL_SCANCODE_ESCAPE) {
    u32 n = 0;
    if (g_capture < 100) {
      PADKeyButtonBinding* bindings = PADGetKeyButtonBindings(0, &n);
      if (bindings && (u32)g_capture < n) PADSetKeyButtonBinding(0, {pressed, bindings[g_capture].padButton});
    } else {
      PADKeyAxisBinding* axes = PADGetKeyAxisBindings(0, &n);
      if (axes && (u32)(g_capture - 100) < n) {
        PADKeyAxisBinding b = axes[g_capture - 100];
        b.scancode = pressed;
        PADSetKeyAxisBinding(0, b);
      }
    }
    PADSerializeMappings();
  }
  g_capture = -1;
}

void bindingRow(int id, const char* label, s32 scancode) {
  ImGui::TableNextRow();
  ImGui::TableSetColumnIndex(0);
  ImGui::TextUnformatted(label);
  ImGui::TableSetColumnIndex(1);
  if (g_capture == id) ImGui::TextColored(ImVec4(1, 0.8f, 0.2f, 1), "press a key (Esc cancels)");
  else ImGui::TextUnformatted(scancode > 0 ? SDL_GetScancodeName((SDL_Scancode)scancode) : "-");
  ImGui::TableSetColumnIndex(2);
  ImGui::PushID(id);
  if (ImGui::SmallButton("Change")) {
    g_capture = id;
    g_captureArmed = false;
  }
  ImGui::PopID();
}

// Gamepad button capture (remapping): 0 none, 1 waiting until the pad is released, 2 waiting for a
// press, 3 the press was mapped (wait until it is released, so it does not also act in the menu).
int g_padCapture = 0;
PADButton g_padCaptureButton = PAD_BUTTON_A;
double g_padCaptureStart = 0;

void pollPadCapture() {
  if (!g_padCapture) return;
  const u32 port = (u32)glyphs::activePort();
  const s32 native = PADGetNativeButtonPressed(port);
  if (g_padCapture == 3) {
    if (native < 0) g_padCapture = 0;
    return;
  }
  // Esc or 5 s without a press cancels; Back opens the menu and is never mapped.
  if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::GetTime() - g_padCaptureStart > 5.0 ||
      native == SDL_GAMEPAD_BUTTON_BACK) {
    g_padCapture = native >= 0 ? 3 : 0;
    return;
  }
  if (g_padCapture == 1) {
    if (native < 0) g_padCapture = 2;
    return;
  }
  if (native < 0) return;
  u32 n = 0;
  PADButtonMapping* m = PADGetButtonMappings(port, &n);
  if (!m) {
    g_padCapture = 0;
    return;
  }
  u32 old = PAD_NATIVE_BUTTON_INVALID;
  for (u32 i = 0; i < n; i++)
    if (m[i].padButton == g_padCaptureButton) old = m[i].nativeButton;
  // The button another GC button used gets this one's old button (a swap, so nothing is lost).
  for (u32 i = 0; i < n; i++)
    if (m[i].nativeButton == (u32)native && m[i].padButton != g_padCaptureButton)
      PADSetButtonMapping(port, PADButtonMapping{old, m[i].padButton});
  PADSetButtonMapping(port, PADButtonMapping{(u32)native, g_padCaptureButton});
  PADSerializeMappings();
  g_padCapture = 3;
}

// The gamepad table: each GameCube button and what to press for it on the pad (in its own style);
// remappable rows get a Change button.
void padRow(const char* gc, PADButton b, int native = -1, bool remap = false) {
  ImGui::TableNextRow();
  ImGui::TableSetColumnIndex(0);
  ImGui::TextUnformatted(gc);
  ImGui::TableSetColumnIndex(1);
  if (g_padCapture && g_padCapture < 3 && remap && g_padCaptureButton == b)
    ImGui::TextColored(ImVec4(1, 0.8f, 0.2f, 1), "press a button (Esc cancels)");
  else if (native >= 0) glyphs::drawNative(native);
  else glyphs::drawPad(b);
  ImGui::TableSetColumnIndex(2);
  if (remap && glyphs::hasPad() && glyphs::padStyle() != glyphs::Style::GameCube) {
    ImGui::PushID(1000 + (int)b);
    if (ImGui::SmallButton("Change")) {
      g_padCapture = 1;
      g_padCaptureButton = b;
      g_padCaptureStart = ImGui::GetTime();
    }
    ImGui::PopID();
  }
}

bool drawControls(settings::Settings& st) {
  bool changed = false;
  pollCapture();
  pollPadCapture();
  u32 pads = PADCount();
  if (pads == 0) ImGui::TextDisabled("No gamepad connected (GameCube adapters and SDL gamepads are supported).");
  for (u32 i = 0; i < pads; i++) ImGui::Text("Gamepad %u: %s", i + 1, PADGetNameForControllerIndex(i));
  int g = (int)st.buttonGlyphs;
  if (ImGui::Combo("Button prompts", &g, "Automatic\0Xbox\0PlayStation\0Nintendo\0GameCube\0Keyboard\0")) {
    st.buttonGlyphs = (settings::ButtonGlyphs)g;
    changed = true;
  }
  if (ImGui::IsItemHovered())
    ImGui::SetTooltip("Which buttons this menu shows. Automatic follows what you used last: the keyboard, or the "
                      "type of your gamepad.");
  if (st.buttonGlyphs == settings::ButtonGlyphs::Auto) {
    ImGui::SameLine();
    ImGui::TextDisabled("(now: %s)", glyphs::styleName(glyphs::active()));
  }
  ImGui::Spacing();
  ImGui::TextUnformatted("Gamepad (player 1):");
  if (ImGui::BeginTable("padbuttons", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit)) {
    ImGui::TableSetupColumn("GameCube button", ImGuiTableColumnFlags_WidthFixed, ImGui::GetFontSize() * 8);
    ImGui::TableSetupColumn("Press", ImGuiTableColumnFlags_WidthFixed, ImGui::GetFontSize() * 11);
    ImGui::TableSetupColumn("");
    ImGui::TableHeadersRow();
    padRow("A", PAD_BUTTON_A, -1, true);
    padRow("B", PAD_BUTTON_B, -1, true);
    padRow("X", PAD_BUTTON_X, -1, true);
    padRow("Y", PAD_BUTTON_Y, -1, true);
    padRow("Z", PAD_TRIGGER_Z, -1, true);
    padRow("L", PAD_TRIGGER_L);
    padRow("R", PAD_TRIGGER_R);
    padRow("Start", PAD_BUTTON_START, -1, true);
    if (glyphs::padStyle() != glyphs::Style::GameCube) padRow("Open this menu", PAD_BUTTON_START, SDL_GAMEPAD_BUTTON_BACK);
    padRow("Fast-forward", PAD_BUTTON_START, SDL_GAMEPAD_BUTTON_RIGHT_STICK);
    ImGui::EndTable();
  }
  if (glyphs::xboxPositions()) {
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    ImGui::TextWrapped("Buttons keep the GameCube pad's positions: B is the X button, X is the B button.");
    ImGui::PopStyleColor();
  }
  ImGui::TextDisabled("Z + Start also opens this menu. L and R are the analog triggers.");
  if (glyphs::hasPad() && ImGui::Button("Reset gamepad to defaults")) {
    PADRestoreDefaultMapping((u32)glyphs::activePort());
    PADSerializeMappings();
  }
  ImGui::Separator();
  ImGui::TextUnformatted("Keyboard (player 1):");
  u32 nb = 0, na = 0;
  PADKeyButtonBinding* buttons = PADGetKeyButtonBindings(0, &nb);
  PADKeyAxisBinding* axes = PADGetKeyAxisBindings(0, &na);
  float h = ImGui::GetTextLineHeightWithSpacing() * 12;
  if (ImGui::BeginTable("keys", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY, ImVec2(0, h))) {
    for (u32 i = 0; axes && i < na; i++) bindingRow(100 + (int)i, axisLabel(axes[i].padAxis), axes[i].scancode);
    for (u32 i = 0; buttons && i < nb; i++) bindingRow((int)i, buttonLabel(buttons[i].padButton), buttons[i].scancode);
    ImGui::EndTable();
  }
  if (ImGui::Button("Reset keyboard to defaults")) {
    PADRestoreDefaultKeyBindings(0);
    PADSerializeMappings();
  }
  ImGui::TextDisabled("F1 / Esc: this menu   Tab: fast-forward   Alt+Enter / F11: fullscreen");
  return changed;
}

// --- look ---------------------------------------------------------------------------
// Blitz colours: dark navy panels, red accent, steel blue highlights.
const ImVec4 kRed(0.86f, 0.12f, 0.16f, 1.0f);
const ImVec4 kBlue(0.16f, 0.42f, 0.86f, 1.0f);
const ImVec4 kGold(1.0f, 0.80f, 0.25f, 1.0f);
ImFont* g_fontBody = nullptr;
ImFont* g_fontTitle = nullptr;
constexpr float kFontPx = 40.0f;  // rasterized large, scaled down to the window (stays sharp)

void applyStyle() {
  ImGuiStyle& s = ImGui::GetStyle();
  s.WindowRounding = 10;
  s.ChildRounding = 8;
  s.FrameRounding = 6;
  s.GrabRounding = 6;
  s.PopupRounding = 6;
  s.WindowBorderSize = 0;
  s.FrameBorderSize = 0;
  s.WindowPadding = ImVec2(18, 16);
  s.FramePadding = ImVec2(10, 6);
  s.ItemSpacing = ImVec2(10, 9);
  s.ScrollbarSize = 14;
  ImVec4* c = s.Colors;
  c[ImGuiCol_WindowBg] = ImVec4(0.04f, 0.06f, 0.12f, 0.96f);
  c[ImGuiCol_ChildBg] = ImVec4(0.07f, 0.10f, 0.19f, 1.0f);
  c[ImGuiCol_PopupBg] = ImVec4(0.06f, 0.09f, 0.17f, 0.98f);
  c[ImGuiCol_Text] = ImVec4(0.94f, 0.95f, 0.98f, 1.0f);
  c[ImGuiCol_TextDisabled] = ImVec4(0.55f, 0.60f, 0.72f, 1.0f);
  c[ImGuiCol_FrameBg] = ImVec4(0.12f, 0.17f, 0.30f, 1.0f);
  c[ImGuiCol_FrameBgHovered] = ImVec4(0.17f, 0.25f, 0.44f, 1.0f);
  c[ImGuiCol_FrameBgActive] = ImVec4(0.20f, 0.30f, 0.52f, 1.0f);
  c[ImGuiCol_CheckMark] = kGold;
  c[ImGuiCol_SliderGrab] = kRed;
  c[ImGuiCol_SliderGrabActive] = ImVec4(1.0f, 0.3f, 0.3f, 1.0f);
  c[ImGuiCol_Button] = ImVec4(0.14f, 0.20f, 0.36f, 1.0f);
  c[ImGuiCol_ButtonHovered] = kBlue;
  c[ImGuiCol_ButtonActive] = kRed;
  c[ImGuiCol_Header] = ImVec4(0.16f, 0.24f, 0.44f, 1.0f);
  c[ImGuiCol_HeaderHovered] = kBlue;
  c[ImGuiCol_HeaderActive] = kRed;
  c[ImGuiCol_Separator] = ImVec4(0.25f, 0.32f, 0.50f, 1.0f);
  c[ImGuiCol_NavHighlight] = kGold;
  c[ImGuiCol_TableRowBg] = ImVec4(0, 0, 0, 0);
  c[ImGuiCol_TableRowBgAlt] = ImVec4(1, 1, 1, 0.03f);
}

// A system UI font when there is one (nothing to ship): Segoe UI on Windows, DejaVu/Noto on Linux.
void loadFonts() {
  ImGuiIO& io = ImGui::GetIO();
  const char* body[] = {"C:/Windows/Fonts/segoeui.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
                        "/usr/share/fonts/TTF/DejaVuSans.ttf", "/usr/share/fonts/noto/NotoSans-Regular.ttf",
                        "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf"};
  const char* title[] = {"C:/Windows/Fonts/seguibl.ttf", "C:/Windows/Fonts/segoeuib.ttf",
                         "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf", "/usr/share/fonts/TTF/DejaVuSans-Bold.ttf",
                         "/usr/share/fonts/noto/NotoSans-Bold.ttf", "/usr/share/fonts/truetype/noto/NotoSans-Bold.ttf"};
  auto load = [&](const char* const* paths, size_t n, float px) -> ImFont* {
    for (size_t i = 0; i < n; i++) {
      if (FILE* f = fopen(paths[i], "rb")) {
        fclose(f);
        if (ImFont* font = io.Fonts->AddFontFromFileTTF(paths[i], px)) return font;
      }
    }
    return nullptr;
  };
  g_fontBody = load(body, sizeof(body) / sizeof(body[0]), kFontPx);
  if (!g_fontBody) {
    ImFontConfig cfg;
    cfg.SizePixels = 13;
    g_fontBody = io.Fonts->AddFontDefault(&cfg);
  }
  g_fontTitle = load(title, sizeof(title) / sizeof(title[0]), kFontPx * 1.4f);
  if (!g_fontTitle) g_fontTitle = g_fontBody;
  io.FontDefault = g_fontBody;
}

// --- controller ----------------------------------------------------------------------
// Pad buttons arrive as GameCube PAD bits; the menu is driven as ImGui keyboard navigation so GC
// adapters and any SDL gamepad behave the same.
unsigned short g_padHeld = 0, g_padPrev = 0;
bool g_holdInput = false;  // after the menu toggled: pads stay away from the game until released
int g_section = 0;  // the selected menu section
enum Section { kDisplay, kGame, kCheats, kAudio, kControls, kDisc, kUpdate, kAbout, kSectionCount };
const char* kSectionNames[kSectionCount] = {"Display", "Game", "Cheats", "Audio", "Controls", "Disc", "Update", "About"};
// Two panes: the section list and the section's options. Choosing a section moves the highlight
// into its options; B (Backspace) moves it back to the list. Only the menu key closes the menu.
enum class Focus { None, Sections, Content };
Focus g_focusTo = Focus::Sections;  // a focus move requested for this frame
bool g_popupWasOpen = false;        // last frame: B then belongs to the popup (ImGui closes it)

void feedNav() {
  ImGuiIO& io = ImGui::GetIO();
  unsigned short now = g_padHeld, changed = now ^ g_padPrev;
  auto key = [&](unsigned short bit, ImGuiKey k) {
    if (changed & bit) io.AddKeyEvent(k, (now & bit) != 0);
  };
  key(PAD_BUTTON_UP, ImGuiKey_UpArrow);
  key(PAD_BUTTON_DOWN, ImGuiKey_DownArrow);
  key(PAD_BUTTON_LEFT, ImGuiKey_LeftArrow);
  key(PAD_BUTTON_RIGHT, ImGuiKey_RightArrow);
  key(PAD_BUTTON_A, ImGuiKey_Space);   // activate / toggle
  key(PAD_BUTTON_B, ImGuiKey_Escape);  // cancel
  g_padPrev = now;
}

// Edge-triggered pad buttons for this frame (menu-level actions: sections, closing).
unsigned short g_padPressed = 0;

// --- sections ------------------------------------------------------------------------
// A sub-header inside a section (Display: Widescreen / Image quality / Post-processing / Frame rate).
void subHeader(const char* label) {
  ImGui::Spacing();
  ImGui::PushStyleColor(ImGuiCol_Text, kGold);
  ImGui::SeparatorText(label);
  ImGui::PopStyleColor();
}

// Marks the item before it as one that only changes when the game starts again.
void nextStartNote() {
  ImGui::SameLine();
  ImGui::TextDisabled("(next start)");
}

void applyGraphics() {
  if (g_actions.applyGraphics) g_actions.applyGraphics();
}

// A folder in the user data folder (next to settings.ini: %APPDATA%\Toadstool ReTour, or RecompLauncher's
// folder for the game when it started the game).
std::string userSubDir(const char* name) {
  std::string dir = settings::path();
  size_t slash = dir.find_last_of("/\\");
  dir = slash == std::string::npos ? std::string(".") : dir.substr(0, slash);
  dir += "/";
  dir += name;
#ifdef _WIN32
  for (char& c : dir)
    if (c == '/') c = '\\';  // one separator style in the path shown to the player
#endif
  return dir;
}

std::string screenshotDir() { return userSubDir("Screenshots"); }

bool drawDisplay(settings::Settings& st) {
  bool changed = false;
  bool fs = st.fullscreen;
  if (ImGui::Checkbox("Fullscreen (Alt+Enter / F11)", &fs)) {
    st.fullscreen = fs;
    if (g_actions.setFullscreen) g_actions.setFullscreen(fs);
    changed = true;
  }

  subHeader("Widescreen");
  if (ImGui::Checkbox("Widescreen (Hor+)", &st.widescreen)) {
    if (g_actions.applyDisplay) g_actions.applyDisplay();
    changed = true;
  }
  ImGui::BeginDisabled(!st.widescreen);
  if (ImGui::Checkbox("Stretch menus to fill the screen", &st.stretchMenus)) changed = true;
  if (ImGui::Checkbox("Hide TV overscan edges", &st.cropOverscan)) changed = true;
  if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
    ImGui::SetTooltip("The game draws only the part of its picture a TV showed: menus leave a black band\n"
                      "at the bottom and transitions leave the old picture there. On: the window shows\n"
                      "just the TV's part. Off: the whole frame.");
  {
    // Ultrawide: how far the 4:3 menus may be stretched; wider screens get black bars at the sides.
    static const float kCaps[] = {16.0f / 9.0f, 64.0f / 27.0f, 0.0f};  // 21:9 monitors are 2560x1080
    int cap = st.menuMaxAspect <= 0.0f ? 2 : st.menuMaxAspect > 2.0f ? 1 : 0;
    ImGui::BeginDisabled(!st.stretchMenus);
    if (ImGui::Combo("Menu stretch limit", &cap, "16:9 (bars on wider screens)\0" "21:9\0" "None (fill any screen)\0")) {
      st.menuMaxAspect = kCaps[cap];
      changed = true;
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
      ImGui::SetTooltip("On ultrawide screens the stretched 4:3 menus stop at this shape and get black\n"
                        "bars at the sides (3D menu scenes show more instead). No effect at 16:9.");
    ImGui::EndDisabled();
  }
  int hud = st.hud == settings::Hud2D::Stretched ? 1 : st.hud == settings::Hud2D::Edges ? 2 : 0;
  if (ImGui::Combo("In-game HUD", &hud, "4:3 centered\0Stretched to fill\0At the screen edges\0")) {
    st.hud = hud == 1 ? settings::Hud2D::Stretched : hud == 2 ? settings::Hud2D::Edges : settings::Hud2D::Centered;
    changed = true;
  }
  if (ImGui::IsItemHovered())
    ImGui::SetTooltip("At the screen edges: the panels on the left and right of the 4:3 picture move to the\n"
                      "corners of the wide screen; centre items, labels on the course and full-screen\n"
                      "pictures stay where the game puts them.");
  ImGui::EndDisabled();
  ImGui::BeginDisabled(st.hud == settings::Hud2D::Stretched);
  {
    int pct = (int)st.hudScale;
    if (ImGui::SliderInt("HUD size", &pct, 50, 100, pct == 100 ? "100%% (original)" : "%d%%")) {
      st.hudScale = (uint32_t)pct;
      changed = true;
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
      ImGui::SetTooltip("Shrinks the in-match HUD panels toward their corners. Not with the stretched HUD.");
  }
  ImGui::EndDisabled();
  if (ImGui::Checkbox("Hide the HUD (photo mode, F9)", &st.hideHud)) changed = true;
  if (ImGui::IsItemHovered())
    ImGui::SetTooltip("No in-match HUD, for screenshots (F12). F9 toggles it during play.");
  ImGui::BeginDisabled(!st.widescreen);
  if (ImGui::Checkbox("Widen the game's view (no pop-in at the sides)", &st.wideCamera)) changed = true;
  if (ImGui::IsItemHovered())
    ImGui::SetTooltip("The game's own camera covers the whole wide screen, so trees and objects at the\n"
                      "sides are drawn instead of appearing late. Off = the original 4:3 culling.");
  ImGui::EndDisabled();
  {
    int fov = (int)st.fov;
    if (ImGui::SliderInt("Field of view (in a match)", &fov, 80, 130, fov == 100 ? "100%% (original)" : "%d%%")) {
      st.fov = (uint32_t)fov;
      changed = true;
    }
    if (ImGui::IsItemHovered())
      ImGui::SetTooltip("Wider or narrower view of the course. The game's own camera changes, so nothing\n"
                        "pops in at the edges. Menus are unaffected, and the shot itself does not change.");
  }

  subHeader("Image quality");
  const uint32_t maxDim = aurora_get_max_texture_dimension();
  int res = resolutionIndex(st);
  char custom[48];
  snprintf(custom, sizeof(custom), "%.0fp (%.2gx)", st.resolutionScale * 480.0f, st.resolutionScale);
  if (ImGui::BeginCombo("Internal resolution", res >= 0 ? kResolutions[res].label : custom)) {
    for (int i = 0; i < kResolutionCount; i++) {
      // Fixed resolutions taller than the GPU's largest texture are not offered.
      const float scale = kResolutions[i].scale;
      if (scale > 0.0f && maxDim && scale * 480.0f > (float)maxDim) continue;
      if (ImGui::Selectable(kResolutions[i].label, i == res)) {
        st.resolutionScale = scale > 0.0f ? scale : 0.0f;
        st.ssaa = scale < 0.0f ? (uint32_t)-scale : 1;
        if (g_actions.applyDisplay) g_actions.applyDisplay();
        changed = true;
      }
    }
    ImGui::EndCombo();
  }
  {
    AuroraWindowSize ws = aurora_get_window_size();
    ImGui::TextDisabled("Renders at %ux%u for a %ux%u window (GPU limit %u px)", ws.fb_width, ws.fb_height,
                        ws.native_fb_width, ws.native_fb_height, maxDim);
  }
  int down = (int)st.downscale;
  if (ImGui::Combo("Scaling filter", &down, "Auto\0Bilinear\0Area (best for supersampling)\0Bicubic\0")) {
    st.downscale = (settings::Downscale)down;
    changed = true;  // the resampler follows the setting every frame (main_window updateResampler)
  }
  int msaa = st.msaa == 8 ? 3 : st.msaa == 4 ? 2 : st.msaa == 2 ? 1 : 0;
  if (ImGui::Combo("Anti-aliasing (MSAA)", &msaa, "Off\0" "2x\0" "4x\0" "8x\0")) {
    st.msaa = 1u << msaa;
    changed = true;
  }
  nextStartNote();
  changed |= ImGui::Checkbox("Smooth foliage edges", &st.foliageAa);
  if (ImGui::IsItemHovered())
    ImGui::SetTooltip("Tree leaves and other cut-out textures get anti-aliased edges through MSAA\n"
                      "(needs anti-aliasing on). Off = the original hard edges. Applies immediately.");
  int aniso = (int)st.anisotropy;
  if (ImGui::SliderInt("Anisotropic filtering", &aniso, 1, 16)) {
    st.anisotropy = (uint32_t)aniso;
    changed = true;
  }
  nextStartNote();
  ImGui::BeginDisabled(st.anisotropy <= 1);
  changed |= ImGui::Checkbox("Anisotropic filtering on all 3D textures", &st.forceAnisotropy);
  ImGui::EndDisabled();
  if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
    ImGui::SetTooltip("Sharper fairways and greens in the distance. Off = only the textures the game\n"
                      "itself marks for anisotropic filtering get it. HUD and text are never affected.");
  {
    // Quarter steps; the hardware field has 1/32 steps, so ini values in between still work.
    int q = (int)lroundf(st.lodBias * 4.0f);
    char fmt[48];
    snprintf(fmt, sizeof(fmt), q == 0 ? "0 (original)" : "%+.2f", st.lodBias);
    if (ImGui::SliderInt("Texture mip bias", &q, -6, 4, fmt)) {
      st.lodBias = q / 4.0f;
      changed = true;
    }
    if (ImGui::IsItemHovered())
      ImGui::SetTooltip("Negative = sharper distant textures (can shimmer), positive = softer.\n"
                        "Mipmapped 3D textures only; applies immediately.");
  }
  changed |= ImGui::Checkbox("Smooth shader compilation", &st.smoothShaders);
  if (ImGui::IsItemHovered())
    ImGui::SetTooltip("The first time a new effect or object needs a shader (after an update, or the first visit\n"
                      "of a course), it is built in the background and appears a few frames late, instead of\n"
                      "the game pausing until it is ready. Shaders are kept between sessions. Applies immediately.");
  changed |= ImGui::Checkbox("Full-resolution screen effects", &st.hqEffects);
  if (ImGui::IsItemHovered())
    ImGui::SetTooltip("The game's screen-capture effects (such as the glass-shatter camera change) use the\n"
                      "full picture instead of the original half-resolution copy. Applies immediately.");
  changed |= ImGui::Checkbox("Load texture packs (mods folder)", &st.texturePacks);
  nextStartNote();
  if (ImGui::Button("Open mods folder")) update::openFolder(update::modsFolder());
  if (ImGui::IsItemHovered())
    ImGui::SetTooltip("Put texture packs here (Dolphin layouts such as GFTE01/... or GFT/... work as they are):\n%s",
                      update::modsFolder().c_str());
  changed |= ImGui::Checkbox("Dump textures (for pack makers)", &st.dumpTextures);
  nextStartNote();

  subHeader("Post-processing");
  int aa = st.postAA == settings::PostAA::Fxaa ? 1 : 0;
  if (ImGui::Combo("Post anti-aliasing", &aa, "Off\0FXAA\0")) {
    st.postAA = aa ? settings::PostAA::Fxaa : settings::PostAA::Off;
    applyGraphics();
    changed = true;
  }
  if (ImGui::SliderInt("Sharpening", &st.sharpen, 0, 100, st.sharpen ? "%d%%" : "Off")) {
    applyGraphics();
    changed = true;
  }
  if (ImGui::SliderInt("Brightness", &st.brightness, -25, 25, "%+d%%")) {
    applyGraphics();
    changed = true;
  }
  if (ImGui::SliderInt("Contrast", &st.contrast, 50, 150, "%d%%")) {
    applyGraphics();
    changed = true;
  }
  if (ImGui::SliderInt("Gamma", &st.gamma, 50, 200, "%d%%")) {
    applyGraphics();
    changed = true;
  }
  if (ImGui::SliderInt("Saturation", &st.saturation, 0, 200, "%d%%")) {
    applyGraphics();
    changed = true;
  }
  if (ImGui::Button("Reset colour")) {
    st.brightness = 0;
    st.contrast = st.gamma = st.saturation = 100;
    applyGraphics();
    changed = true;
  }
  int cvd = (int)st.colorblind;
  if (ImGui::Combo("Colour-blind filter", &cvd, "Off\0Protanopia (red)\0Deuteranopia (green)\0Tritanopia (blue)\0")) {
    st.colorblind = (settings::Colorblind)cvd;
    applyGraphics();
    changed = true;
  }
  ImGui::BeginDisabled(st.colorblind == settings::Colorblind::Off);
  if (ImGui::SliderInt("Filter strength", &st.colorblindStrength, 0, 100, "%d%%")) {
    applyGraphics();
    changed = true;
  }
  ImGui::EndDisabled();

  subHeader("Frame rate");
  changed |= ImGui::Checkbox("VSync", &st.vsync);
  nextStartNote();
  {
    // Experimental frame interpolation (gx_interp.h): applies at once; the game itself stays at 60.
    int fi = (int)st.frameInterp;  // 0 off, 1 auto, 2..4 = the combo entries
    if (ImGui::Combo("Frame interpolation (experimental)", &fi,
                     "Off\0Auto (match the display)\0" "2x (120 fps)\0" "3x (180 fps)\0" "4x (240 fps)\0")) {
      st.frameInterp = (uint32_t)fi;
      changed = true;
    }
    if (ImGui::IsItemHovered())
      ImGui::SetTooltip("In a round, each game frame is shown 2-4 times, with the camera (and moving objects)\n"
                        "placed between the previous frame and this one: smoother on a 120/180/240 Hz or VRR\n"
                        "display. The game still runs at 60. The 3D is shown up to one frame later; the HUD is not.\n"
                        "Known limits: course labels, the ball trail and swaying leaves move at 60.");
    ImGui::BeginDisabled(st.frameInterp == 0);
    if (ImGui::Checkbox("Interpolate moving objects", &st.interpObjects)) changed = true;
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
      ImGui::SetTooltip("Off: only the camera is interpolated (moving objects such as the ball then step at 60).");
    if (st.frameInterp != 0) {
      int hz = 0;
      if (SDL_Window* win = aurora_get_window())
        if (const SDL_DisplayMode* mode = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(win))) hz = (int)lroundf(mode->refresh_rate);
      int k = st.frameInterp == 1 ? (int)std::floor(hz / 59.94f + 0.05f) : (int)st.frameInterp;
      k = k < 1 ? 1 : k > 4 ? 4 : k;
      if (k > 1)
        ImGui::TextDisabled("Display %d Hz: %d pictures per game frame, 3D +%.1f ms.%s", hz, k, (k - 1) * 16.683f / k,
                            st.vsync ? " Best with VSync off on a VRR display." : "");
      else
        ImGui::TextDisabled("Display %d Hz: Auto stays off below 120 Hz.", hz);
    }
    ImGui::EndDisabled();
  }
  changed |= ImGui::Checkbox("Show FPS counter", &st.showFps);
  subHeader("Screenshots");
  ImGui::TextDisabled("F12 saves the game image at its rendered resolution (without this menu) to:");
  ImGui::TextWrapped("%s", screenshotDir().c_str());
  if (ImGui::Button("Open Screenshots folder")) update::openFolder(screenshotDir());
  return changed;
}

bool drawAudio(settings::Settings& st) {
  bool changed = false;
  if (ImGui::SliderInt("Volume", &st.volume, 0, 100, "%d%%")) {
    if (g_actions.setVolume) g_actions.setVolume(st.mute ? 0.0f : st.volume / 100.0f);
    changed = true;
  }
  if (ImGui::Checkbox("Mute", &st.mute)) {
    if (g_actions.setVolume) g_actions.setVolume(st.mute ? 0.0f : st.volume / 100.0f);
    changed = true;
  }
  return changed;
}

// Cheats (game_options.cpp cheats(); docs/CHEATS_RE.md). All apply at once and only to human golfers.
void cheatNote(const char* text) {
  ImGui::Indent();
  ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
  ImGui::TextWrapped("%s", text);
  ImGui::PopStyleColor();
  ImGui::Unindent();
}

bool drawCheats(settings::Settings& st) {
  bool changed = false;
  ImGui::PushStyleColor(ImGuiCol_Text, kGold);
  changed |= ImGui::Checkbox("Unlock all tours, modes and characters", &st.unlockAll);
  ImGui::PopStyleColor();
  cheatNote("Opens everything you would otherwise earn in Tournaments and Character Matches. The game saves it to "
            "your memory card at its next autosave, so switching this off later does not lock things again.");
  subHeader("Shots");
  changed |= ImGui::Checkbox("Perfect impact on Auto shots", &st.perfectImpact);
  cheatNote("The Auto impact cursor no longer wobbles: every shot gets the dead-centre impact. You still set the power.");
  changed |= ImGui::Checkbox("Infinite power shots", &st.infinitePowerShots);
  cheatNote("Power shots are never used up.");
  changed |= ImGui::Checkbox("Infinite mulligans", &st.infiniteMulligans);
  cheatNote("99 mulligans that never run out. The game then asks Continue / Mulligans after every shot, in every mode.");
  changed |= ImGui::Checkbox("No wind", &st.noWind);
  cheatNote("Every hole is calm.");
  subHeader("Course");
  changed |= ImGui::Checkbox("Ball always lies on the fairway", &st.fairwayLie);
  cheatNote("When your ball stops in the rough or a bunker, you play it as if from the fairway.");
  changed |= ImGui::Checkbox("Hold Z to sink the ball", &st.zToHole);
  cheatNote("Hold Z (controller 1) while your ball is in the air or rolling: it drops into the hole.");
  changed |= ImGui::Checkbox("Every hole in one stroke", &st.oneStroke);
  cheatNote("Your stroke count stays at 1, so every hole you finish scores as a hole in one (the 12-stroke give-up "
            "no longer happens).");
  changed |= ImGui::Checkbox("999 coins (Coin Attack)", &st.maxCoins);
  cheatNote("Your collected coin count is held at 999.");
  return changed;
}

bool drawGame(settings::Settings& st) {
  bool changed = false;
  changed |= ImGui::Checkbox("Skip intro movies at start", &st.skipLogos);
  ImGui::Spacing();
  ImGui::TextUnformatted("Fast-forward");
  ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
  ImGui::TextWrapped("Hold Tab (or click the right stick, %s, on a PC gamepad): the whole game runs faster.",
                     glyphs::nativeLabel(SDL_GAMEPAD_BUTTON_RIGHT_STICK).c_str());
  ImGui::PopStyleColor();
  int ff = (int)st.fastForward;
  if (ImGui::SliderInt("Speed", &ff, 2, 8, "%dx")) {
    st.fastForward = (uint32_t)ff;
    changed = true;
  }
  changed |= ImGui::Checkbox("Press once to toggle (instead of holding)", &st.fastForwardToggle);
  subHeader("Discord");
  changed |= ImGui::Checkbox("Show what you are playing in Discord", &st.discordPresence);
  if (ImGui::IsItemHovered())
    ImGui::SetTooltip("Rich Presence: 'In the menus' or 'On the course' with the time played. Talks only to the "
                      "Discord app on this computer.");
  static char idBuf[24];
  static bool idEditing = false;
  if (!idEditing) snprintf(idBuf, sizeof(idBuf), "%s", st.discordClientId.c_str());
  ImGui::InputText("Application ID", idBuf, sizeof(idBuf), ImGuiInputTextFlags_CharsDecimal);
  idEditing = ImGui::IsItemActive();
  if (ImGui::IsItemDeactivatedAfterEdit()) {
    st.discordClientId = idBuf;
    changed = true;
  }
  ImGui::TextDisabled("Status: %s", discord::status().c_str());
  ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
  ImGui::TextWrapped("Discord shows the name of the application whose ID you enter. Create your own at "
                     "discord.com/developers (for example named \"Toadstool ReTour\") and paste its "
                     "Application ID here. No ID ships with the game.");
  ImGui::PopStyleColor();
  return changed;
}

void drawAbout(settings::Settings& st) {
  ImGui::TextWrapped("Toadstool ReTour PC port: the GameCube executable from your own disc, statically "
                     "recompiled to native code, rendered with Aurora.");
  ImGui::Spacing();
  ImGui::TextWrapped("Disc: %s", st.disc.c_str());
  ImGui::TextWrapped("Settings: %s", settings::path().c_str());
}

// Disc: the disc image the game starts from, and choosing another one (used from the next start).
std::string g_discMessage;
bool g_discChanged = false;

void drawDisc(settings::Settings& st) {
  ImGui::TextDisabled("The game reads your Mario Golf: Toadstool Tour (USA) disc image every time it starts:");
  ImGui::TextWrapped("%s", st.disc.empty() ? "(none chosen yet)" : st.disc.c_str());
  ImGui::Spacing();
  if (ImGui::Button("Choose a different disc image...") && g_actions.chooseDisc) {
    std::string message;
    if (g_actions.chooseDisc(&message)) {
      g_discChanged = true;
      g_discMessage.clear();
    } else if (!message.empty()) {
      g_discMessage = message;
    }
  }
  if (!g_discMessage.empty()) ImGui::TextColored(kRed, "%s", g_discMessage.c_str());
  if (g_discChanged) {
    ImGui::Spacing();
    ImGui::TextColored(ImVec4(0.4f, 0.9f, 0.5f, 1), "Saved. The game starts from this disc after a restart.");
    if (ImGui::Button("Restart now") && g_actions.restart) g_actions.restart();
  }
}

// Update: this version, the latest GitHub release, and installing it (update_check.h).
void drawUpdate(settings::Settings& st, bool* changed) {
  update::Release r = update::checkStatus();
  update::Install in = update::installStatus();
  ImGui::Text("This version: %s", update::version());
  ImGui::Spacing();
  if (update::managedByLauncher()) {
    ImGui::TextWrapped("RecompLauncher keeps this game up to date.");
    return;
  }
  switch (r.state) {
  case update::Release::Idle: ImGui::TextDisabled("Not checked yet."); break;
  case update::Release::Checking: ImGui::Text("Checking GitHub for a new release..."); break;
  case update::Release::UpToDate:
    ImGui::TextColored(ImVec4(0.4f, 0.9f, 0.5f, 1), "Up to date (latest release: %s).", r.latest.c_str());
    break;
  case update::Release::NoReleases: ImGui::TextDisabled("No release has been published yet."); break;
  case update::Release::Failed: ImGui::TextColored(kRed, "Could not check: %s", r.error.c_str()); break;
  case update::Release::Available: ImGui::TextColored(kGold, "%s is available.", r.latest.c_str()); break;
  }
  ImGui::Spacing();
  const bool busy = in.state == update::Install::Downloading || in.state == update::Install::Verifying ||
                    in.state == update::Install::Extracting || in.state == update::Install::Installing;
  if (r.state == update::Release::Available && in.state != update::Install::Done) {
    std::string why;
    if (update::canInstall(r, why)) {
      ImGui::BeginDisabled(busy);
      if (ImGui::Button(("Download and install " + r.latest).c_str())) update::installStart(r);
      ImGui::EndDisabled();
    } else {
      ImGui::TextWrapped("It cannot be installed here (%s).", why.c_str());
      if (ImGui::Button("Open the release page")) update::openPage(r.page);
    }
  }
  if (busy) {
    const char* step = in.state == update::Install::Downloading  ? "Downloading"
                       : in.state == update::Install::Verifying  ? "Checking the download"
                       : in.state == update::Install::Extracting ? "Unpacking"
                                                                 : "Installing";
    ImGui::Text("%s...", step);
    ImGui::ProgressBar(in.state == update::Install::Downloading ? in.fraction : 1.0f, ImVec2(-1, 0));
  }
  if (in.state == update::Install::Failed) ImGui::TextColored(kRed, "The update failed: %s", in.error.c_str());
  if (in.state == update::Install::Done) {
    ImGui::TextColored(ImVec4(0.4f, 0.9f, 0.5f, 1), "%s is installed. Restart to play it.", r.latest.c_str());
    if (ImGui::Button("Restart now") && g_actions.restart) g_actions.restart();
  }
  if (!busy && r.state != update::Release::Checking && in.state != update::Install::Done) {
    if (ImGui::Button("Check now")) update::checkStart();
  }
  ImGui::Spacing();
  ImGui::Separator();
  *changed |= ImGui::Checkbox("Check for updates when the game starts", &st.updateCheck);
  if (!r.notes.empty() && r.state == update::Release::Available) {
    ImGui::Spacing();
    ImGui::TextDisabled("Release notes");
    ImGui::TextWrapped("%s", r.notes.c_str());
  }
}

// Footer hints in the style of the device used last (pad_glyphs): keyboard keys, or the pad's own buttons.
void hintAction(const char* action) {
  ImGui::SameLine(0, 4);
  ImGui::TextDisabled("%s", action);
  ImGui::SameLine(0, 14);
}
void hintJoin(const char* sep) {
  ImGui::SameLine(0, 3);
  ImGui::TextDisabled("%s", sep);
  ImGui::SameLine(0, 3);
}

void footerHints() {
  if (glyphs::active() == glyphs::Style::Keyboard) {
    glyphs::drawKey("Enter");
    hintAction("select");
    glyphs::drawKey("Backspace");
    hintAction("back");
    glyphs::draw(PAD_TRIGGER_L);
    hintJoin("/");
    glyphs::draw(PAD_TRIGGER_R);
    hintAction("section");
    glyphs::drawKey("Esc");
    hintAction("close");
    return;
  }
  glyphs::draw(PAD_BUTTON_A);
  hintAction("select");
  glyphs::draw(PAD_BUTTON_B);
  hintAction("back");
  glyphs::draw(PAD_TRIGGER_L);
  hintJoin("/");
  glyphs::draw(PAD_TRIGGER_R);
  hintAction("section");
  if (glyphs::active() == glyphs::Style::GameCube) {
    glyphs::draw(PAD_TRIGGER_Z);
    hintJoin("+");
    glyphs::draw(PAD_BUTTON_START);
  } else {
    glyphs::drawNative(SDL_GAMEPAD_BUTTON_BACK);
  }
  hintAction("close");
}

void drawSettings() {
  settings::Settings& st = settings::get();
  ImGuiIO& io = ImGui::GetIO();
  // Menu-level actions: L/R switch sections; B (Backspace) goes back to the section list (a popup
  // or an active widget takes it first). The menu itself closes only with the menu key.
  if (g_padPressed & PAD_TRIGGER_L) g_section = (g_section + kSectionCount - 1) % kSectionCount;
  if (g_padPressed & PAD_TRIGGER_R) g_section = (g_section + 1) % kSectionCount;
  const bool back = (g_padPressed & PAD_BUTTON_B) || ImGui::IsKeyPressed(ImGuiKey_Backspace, false);
  if (back && !g_popupWasOpen && !ImGui::IsAnyItemActive() && g_capture < 0) g_focusTo = Focus::Sections;
  // MGTT_MENU_TAB=<section> selects that section once (screenshots).
  if (static const char* startTab = getenv("MGTT_MENU_TAB"); startTab) {
    for (int i = 0; i < kSectionCount; i++)
      if (!strcmp(startTab, kSectionNames[i])) g_section = i;
    startTab = nullptr;
  }
  ImVec2 size(io.DisplaySize.x * 0.72f, io.DisplaySize.y * 0.80f);
  ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
  ImGui::SetNextWindowSize(size, ImGuiCond_Always);
  if (!ImGui::Begin("##settings", nullptr,
                    ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings)) {
    ImGui::End();
    return;
  }
  // Header: title with a red/blue stripe.
  ImDrawList* dl = ImGui::GetWindowDrawList();
  ImVec2 wp = ImGui::GetWindowPos();
  float stripe = ImGui::GetFontSize() / 3.0f;
  dl->AddRectFilled(wp, ImVec2(wp.x + size.x, wp.y + stripe), ImGui::GetColorU32(kRed), 10, ImDrawFlags_RoundCornersTop);
  dl->AddRectFilled(ImVec2(wp.x, wp.y + stripe), ImVec2(wp.x + size.x, wp.y + stripe * 1.6f), ImGui::GetColorU32(kBlue));
  ImGui::Dummy(ImVec2(0, stripe));
  ImGui::PushFont(g_fontTitle);
  ImGui::TextColored(ImVec4(1, 1, 1, 1), "TOADSTOOL RETOUR");
  ImGui::PopFont();
  ImGui::SameLine();
  ImGui::SetCursorPosY(ImGui::GetCursorPosY() + ImGui::GetTextLineHeight() * 0.35f);
  ImGui::TextDisabled("SETTINGS  -  game paused");
  ImGui::Spacing();

  float footer = ImGui::GetFrameHeightWithSpacing() * 1.6f;
  float sideW = size.x * 0.22f;
  bool changed = false;
  // Sections.
  ImGui::BeginChild("##sections", ImVec2(sideW, -footer), ImGuiChildFlags_None);
  ImGui::PushStyleVar(ImGuiStyleVar_SelectableTextAlign, ImVec2(0.1f, 0.5f));
  for (int i = 0; i < kSectionCount; i++) {
    bool sel = g_section == i;
    if (sel) ImGui::PushStyleColor(ImGuiCol_Header, kRed);
    if (sel && g_focusTo == Focus::Sections) {
      ImGui::SetKeyboardFocusHere();
      g_focusTo = Focus::None;
    }
    if (ImGui::Selectable(kSectionNames[i], sel, 0, ImVec2(0, ImGui::GetTextLineHeight() * 1.8f))) {
      g_section = i;
      g_focusTo = Focus::Content;  // into the section's options
    }
    if (sel) ImGui::PopStyleColor();
  }
  ImGui::PopStyleVar();
  ImGui::EndChild();
  ImGui::SameLine();
  // Content.
  ImGui::BeginChild("##content", ImVec2(0, -footer), ImGuiChildFlags_AlwaysUseWindowPadding);
  // MGTT_MENU_SCROLL=<fraction 0..1>: scrolls the section's options (screenshots of long sections).
  if (static const char* scroll = getenv("MGTT_MENU_SCROLL"); scroll) ImGui::SetScrollY(ImGui::GetScrollMaxY() * (float)atof(scroll));
  ImGui::PushFont(g_fontTitle);
  ImGui::TextColored(kGold, "%s", kSectionNames[g_section]);
  ImGui::PopFont();
  ImGui::Separator();
  ImGui::PushItemWidth(ImGui::GetContentRegionAvail().x * 0.45f);
  if (g_focusTo == Focus::Content) {
    ImGui::SetKeyboardFocusHere();  // the section's first option
    g_focusTo = Focus::None;
  }
  switch (g_section) {
  case kDisplay: changed |= drawDisplay(st); break;
  case kGame: changed |= drawGame(st); break;
  case kCheats: changed |= drawCheats(st); break;
  case kAudio: changed |= drawAudio(st); break;
  case kControls: changed |= drawControls(st); break;
  case kDisc: drawDisc(st); break;
  case kUpdate: drawUpdate(st, &changed); break;
  case kAbout: drawAbout(st); break;
  }
  ImGui::PopItemWidth();
  ImGui::EndChild();
  // Footer: controller hints and the resume/quit buttons.
  ImGui::Spacing();
  footerHints();
  // Update (highlighted when a newer release is out), Resume, Quit game (asks first).
  const bool updateReady = update::checkStatus().state == update::Release::Available;
  const char* updateLabel = updateReady ? "Update available" : "Update";
  const ImGuiStyle& style = ImGui::GetStyle();
  auto width = [&](const char* s) { return ImGui::CalcTextSize(s).x + style.FramePadding.x * 2; };
  ImGui::SetCursorPosX(ImGui::GetWindowContentRegionMax().x - width(updateLabel) - width("Resume") - width("Quit game") -
                       style.ItemSpacing.x * 2);
  if (updateReady) ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.55f, 0.42f, 0.08f, 1.0f));
  if (ImGui::Button(updateLabel)) {
    g_section = kUpdate;
    g_focusTo = Focus::Content;
  }
  if (updateReady) ImGui::PopStyleColor();
  ImGui::SameLine();
  if (ImGui::Button("Resume")) g_open = false;
  ImGui::SameLine();
  if (ImGui::Button("Quit game")) ImGui::OpenPopup("Quit?");
  if (ImGui::BeginPopupModal("Quit?", nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove)) {
    ImGui::Text("Quit Toadstool ReTour?");
    ImGui::Spacing();
    if (ImGui::Button("Quit", ImVec2(120, 0)) && g_actions.quit) g_actions.quit();
    ImGui::SameLine();
    ImGui::SetItemDefaultFocus();
    if (ImGui::Button("Cancel", ImVec2(120, 0)) || ImGui::IsKeyPressed(ImGuiKey_Escape)) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
  }
  g_popupWasOpen = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
  ImGui::End();
  if (changed) settings::save();
}

}  // namespace

void notify(const std::string& text, double seconds) {
  g_notice = text;
  g_noticeUntil = ImGui::GetTime() + seconds;
}

std::string screenshotFolder() { return screenshotDir(); }

void init(const Actions& actions) {
  g_actions = actions;
  loadFonts();
  applyStyle();
  ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
}

void padInput(const unsigned short buttons[4], const signed char stickX[4], const signed char stickY[4]) {
  unsigned short held = 0;
  for (int i = 0; i < 4; i++) {
    unsigned short b = buttons[i];
    // The main stick navigates like the D-pad.
    if (stickY[i] > 50) b |= PAD_BUTTON_UP;
    if (stickY[i] < -50) b |= PAD_BUTTON_DOWN;
    if (stickX[i] < -50) b |= PAD_BUTTON_LEFT;
    if (stickX[i] > 50) b |= PAD_BUTTON_RIGHT;
    held |= b;
  }
  static unsigned short last = 0;
  unsigned short pressed = held & ~last;
  last = held;
  const unsigned short combo = PAD_TRIGGER_Z | PAD_BUTTON_START;
  if (g_holdInput && !held) g_holdInput = false;
  if (g_open && g_padCapture) {  // the Controls tab is mapping a gamepad button: the menu ignores the pads
    g_padHeld = 0;
    return;
  }
  if ((held & combo) == combo && (pressed & combo)) {
    g_open = !g_open;
    g_focusTo = Focus::Sections;
    g_capture = -1;
    g_padHeld = g_padPrev = 0;
    g_holdInput = true;  // the game gets the pads back once everything is released
    return;
  }
  g_padPressed |= pressed;
  if (g_open) g_padHeld = held;
}

bool isOpen() { return g_open; }
bool ownsPads() { return g_open || g_holdInput; }
bool isCapturingKey() { return g_open && (g_capture >= 0 || g_padCapture); }
bool wantsEscape() { return g_open && (g_capture >= 0 || g_popupWasOpen); }
void toggle() {
  g_open = !g_open;
  g_focusTo = Focus::Sections;  // a menu opens on its section list
  g_holdInput = true;
}
void close() {
  g_open = false;
  g_capture = -1;
}

// Scale the UI with the window (the default font is tiny on large or high-DPI windows).
static void scaleFonts() {
  ImGuiIO& io = ImGui::GetIO();
  // The fonts are rasterized at kFontPx: scale them to ~18 px per 540 lines of window.
  float px = 18.0f * io.DisplaySize.y / 540.0f;
  px = px < 15.0f ? 15.0f : px > 72.0f ? 72.0f : px;
  io.FontGlobalScale = px / (g_fontBody && g_fontBody->FontSize > 20 ? kFontPx : 13.0f);
}

void drawProgress(const char* title, const char* detail, float fraction) {
  scaleFonts();
  ImGuiIO& io = ImGui::GetIO();
  ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
  ImGui::SetNextWindowSize(ImVec2(io.DisplaySize.x * 0.5f, 0), ImGuiCond_Always);
  if (ImGui::Begin("##progress", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings |
                                              ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoInputs)) {
    ImGui::TextColored(kGold, "%s", title);
    ImGui::TextUnformatted(detail);
    ImGui::ProgressBar(fraction < 0 ? 0 : fraction > 1 ? 1 : fraction, ImVec2(-1, 0));
  }
  ImGui::End();
}

void draw(float presentedFps, unsigned long long frame) {
  scaleFonts();
  ImGuiIO& io = ImGui::GetIO();
  if (settings::get().showFps || getenv("MGTT_FRAMENO")) drawFps(presentedFps, frame);
  if (uint32_t ff = hw::g_fastForward.load(); ff > 1 && !g_open) {
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x - 8, 8), ImGuiCond_Always, ImVec2(1, 0));
    ImGui::SetNextWindowBgAlpha(0.45f);
    if (ImGui::Begin("##ff", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                          ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing |
                                          ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoInputs))
      ImGui::TextColored(kGold, ">> %ux", ff);
    ImGui::End();
  }
  if (!g_notice.empty() && ImGui::GetTime() < g_noticeUntil) {
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x - 8, io.DisplaySize.y - 8), ImGuiCond_Always, ImVec2(1, 1));
    ImGui::SetNextWindowBgAlpha(0.6f);
    if (ImGui::Begin("##notice", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                              ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing |
                                              ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoInputs))
      ImGui::TextUnformatted(g_notice.c_str());
    ImGui::End();
  }
  if (g_open) {
    feedNav();
    drawSettings();
  }
  g_padPressed = 0;
}

}  // namespace overlay

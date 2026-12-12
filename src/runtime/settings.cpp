#include "settings.h"

#include "log.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>

namespace settings {

std::atomic<float> g_displayAspect{4.0f / 3.0f};

static Settings g_settings;
static std::string g_path;

Settings& get() { return g_settings; }

Crop presentCrop() {
  if (!g_settings.widescreen || !g_settings.cropOverscan) return {0.0f, 0.0f, 1.0f, 1.0f};
  return {6.0f / 640.0f, 6.0f / 480.0f, 634.0f / 640.0f, 442.0f / 480.0f};
}

float cropAspectFactor() {
  const Crop c = presentCrop();
  return (c.y1 - c.y0) / (c.x1 - c.x0);
}
const std::string& path() { return g_path; }

static bool parseBool(const std::string& v) { return v == "1" || v == "true" || v == "on" || v == "yes"; }

static Downscale parseDownscale(const std::string& v) {
  if (v == "bilinear") return Downscale::Bilinear;
  if (v == "area") return Downscale::Area;
  if (v == "bicubic") return Downscale::Bicubic;
  return Downscale::Auto;
}
static Colorblind parseColorblind(const std::string& v) {
  if (v == "protan" || v == "protanopia") return Colorblind::Protan;
  if (v == "deutan" || v == "deuteranopia") return Colorblind::Deutan;
  if (v == "tritan" || v == "tritanopia") return Colorblind::Tritan;
  return Colorblind::Off;
}
static ButtonGlyphs parseButtonGlyphs(const std::string& v) {
  if (v == "xbox") return ButtonGlyphs::Xbox;
  if (v == "playstation") return ButtonGlyphs::PlayStation;
  if (v == "nintendo") return ButtonGlyphs::Nintendo;
  if (v == "gamecube") return ButtonGlyphs::GameCube;
  if (v == "keyboard") return ButtonGlyphs::Keyboard;
  return ButtonGlyphs::Auto;
}
const char* buttonGlyphsName(ButtonGlyphs g) {
  switch (g) {
  case ButtonGlyphs::Xbox: return "xbox";
  case ButtonGlyphs::PlayStation: return "playstation";
  case ButtonGlyphs::Nintendo: return "nintendo";
  case ButtonGlyphs::GameCube: return "gamecube";
  case ButtonGlyphs::Keyboard: return "keyboard";
  default: return "auto";
  }
}
const char* downscaleName(Downscale d) {
  switch (d) {
  case Downscale::Bilinear: return "bilinear";
  case Downscale::Area: return "area";
  case Downscale::Bicubic: return "bicubic";
  default: return "auto";
  }
}
const char* colorblindName(Colorblind c) {
  switch (c) {
  case Colorblind::Protan: return "protan";
  case Colorblind::Deutan: return "deutan";
  case Colorblind::Tritan: return "tritan";
  default: return "off";
  }
}

static void applySetting(const std::string& key, const std::string& v) {
  Settings& s = g_settings;
  if (key == "disc") s.disc = v;
  else if (key == "disc_for") s.discFor = v;
  else if (key == "widescreen") s.widescreen = parseBool(v);
  else if (key == "hud") s.hud = v == "stretched" ? Hud2D::Stretched : v == "edges" ? Hud2D::Edges : Hud2D::Centered;
  else if (key == "hud_scale") {
    const int pct = atoi(v.c_str());
    s.hudScale = (uint32_t)(pct < 50 ? 50 : pct > 100 ? 100 : pct);
  }
  else if (key == "hide_hud") s.hideHud = parseBool(v);
  else if (key == "stretch_menus") s.stretchMenus = parseBool(v);
  else if (key == "crop_overscan") s.cropOverscan = parseBool(v);
  else if (key == "wide_camera") s.wideCamera = parseBool(v);
  else if (key == "fov") s.fov = (uint32_t)atoi(v.c_str());
  else if (key == "menu_max_aspect") s.menuMaxAspect = (float)atof(v.c_str());
  else if (key == "hq_effects") s.hqEffects = parseBool(v);
  else if (key == "shader_compile") s.smoothShaders = v != "exact";
  else if (key == "fullscreen") s.fullscreen = parseBool(v);
  else if (key == "vsync") s.vsync = parseBool(v);
  else if (key == "frame_interpolation") s.frameInterp = v == "auto" ? 1u : (uint32_t)atoi(v.c_str());
  else if (key == "interp_objects") s.interpObjects = parseBool(v);
  else if (key == "msaa") s.msaa = (uint32_t)atoi(v.c_str());
  else if (key == "foliage_aa") s.foliageAa = parseBool(v);
  else if (key == "anisotropy") s.anisotropy = (uint32_t)atoi(v.c_str());
  else if (key == "force_anisotropy") s.forceAnisotropy = parseBool(v);
  else if (key == "lod_bias") s.lodBias = (float)atof(v.c_str());
  else if (key == "backend") s.backend = v;
  else if (key == "resolution_scale") s.resolutionScale = (float)atof(v.c_str());
  else if (key == "ssaa") s.ssaa = (uint32_t)atoi(v.c_str());
  else if (key == "downscale_filter") s.downscale = parseDownscale(v);
  else if (key == "post_aa") s.postAA = v == "fxaa" ? PostAA::Fxaa : PostAA::Off;
  else if (key == "sharpen") s.sharpen = atoi(v.c_str());
  else if (key == "brightness") s.brightness = atoi(v.c_str());
  else if (key == "contrast") s.contrast = atoi(v.c_str());
  else if (key == "gamma") s.gamma = atoi(v.c_str());
  else if (key == "saturation") s.saturation = atoi(v.c_str());
  else if (key == "colorblind") s.colorblind = parseColorblind(v);
  else if (key == "colorblind_strength") s.colorblindStrength = atoi(v.c_str());
  else if (key == "show_fps") s.showFps = parseBool(v);
  else if (key == "skip_logos") s.skipLogos = parseBool(v);
  else if (key == "cheats") {}  // older builds (Blitz cheat menu)
  else if (key == "language") s.language = v;
  else if (key == "unlock_all") s.unlockAll = parseBool(v);
  else if (key == "perfect_impact") s.perfectImpact = parseBool(v);
  else if (key == "infinite_power_shots") s.infinitePowerShots = parseBool(v);
  else if (key == "no_wind") s.noWind = parseBool(v);
  else if (key == "z_to_hole") s.zToHole = parseBool(v);
  else if (key == "one_stroke") s.oneStroke = parseBool(v);
  else if (key == "fairway_lie") s.fairwayLie = parseBool(v);
  else if (key == "infinite_mulligans") s.infiniteMulligans = parseBool(v);
  else if (key == "max_coins") s.maxCoins = parseBool(v);
  else if (key == "fast_forward") s.fastForward = (uint32_t)atoi(v.c_str());
  else if (key == "fast_forward_toggle") s.fastForwardToggle = parseBool(v);
  else if (key == "update_check") s.updateCheck = parseBool(v);
  else if (key == "texture_packs") s.texturePacks = parseBool(v);
  else if (key == "dump_textures") s.dumpTextures = parseBool(v);
  else if (key == "window_width") s.windowWidth = atoi(v.c_str());
  else if (key == "window_height") s.windowHeight = atoi(v.c_str());
  else if (key == "button_glyphs") s.buttonGlyphs = parseButtonGlyphs(v);
  else if (key == "discord_presence") s.discordPresence = parseBool(v);
  else if (key == "discord_client_id") s.discordClientId = v;
  else if (key == "volume") s.volume = atoi(v.c_str());
  else if (key == "mute") s.mute = parseBool(v);
  else LOG_WARN("settings: unknown key '%s'", key.c_str());
}

static void sanitize() {
  Settings& s = g_settings;
  if (s.msaa != 1 && s.msaa != 2 && s.msaa != 4 && s.msaa != 8) s.msaa = 4;
  if (s.anisotropy < 1) s.anisotropy = 1;
  if (s.frameInterp > 4) s.frameInterp = 4;
  if (s.fov < 80) s.fov = 80;
  if (s.fov > 130) s.fov = 130;
  // 0 = no limit; anything else at least 4:3 (NaN -> 16:9)
  if (!(s.menuMaxAspect >= 0.0f)) s.menuMaxAspect = 16.0f / 9.0f;
  if (s.menuMaxAspect > 0.0f && s.menuMaxAspect < 4.0f / 3.0f) s.menuMaxAspect = 4.0f / 3.0f;
  if (s.menuMaxAspect > 8.0f) s.menuMaxAspect = 0.0f;
  if (s.anisotropy > 16) s.anisotropy = 16;
  if (!(s.lodBias >= -1.5f)) s.lodBias = s.lodBias < 0.0f ? -1.5f : 0.0f;  // NaN -> 0
  if (s.lodBias > 1.0f) s.lodBias = 1.0f;
  if (s.resolutionScale < 0.0f) s.resolutionScale = 0.0f;
  // Up to 16x (7680 lines); the renderer also clamps to the GPU's largest texture.
  if (s.resolutionScale > 16.0f) s.resolutionScale = 16.0f;
  if (s.ssaa < 1) s.ssaa = 1;
  if (s.ssaa > 4) s.ssaa = 4;
  auto clampi = [](int& v, int lo, int hi) { v = v < lo ? lo : v > hi ? hi : v; };
  clampi(s.sharpen, 0, 100);
  clampi(s.brightness, -25, 25);
  clampi(s.contrast, 50, 150);
  clampi(s.gamma, 50, 200);
  clampi(s.saturation, 0, 200);
  clampi(s.colorblindStrength, 0, 100);
  if (s.fastForward < 2) s.fastForward = 2;
  if (s.fastForward > 8) s.fastForward = 8;
  if (s.volume < 0) s.volume = 0;
  if (s.volume > 100) s.volume = 100;
}

void load(const std::string& p) {
  g_path = p;
  std::ifstream in(p);
  if (!in) {
    save();
  } else {
    std::string line;
    while (std::getline(in, line)) {
      size_t hash = line.find_first_of("#;");
      if (hash != std::string::npos) line.resize(hash);
      size_t eq = line.find('=');
      if (eq == std::string::npos) continue;
      auto trim = [](std::string t) {
        size_t a = t.find_first_not_of(" \t\r"), b = t.find_last_not_of(" \t\r");
        return a == std::string::npos ? std::string() : t.substr(a, b - a + 1);
      };
      std::string key = trim(line.substr(0, eq)), value = trim(line.substr(eq + 1));
      if (!key.empty()) applySetting(key, value);
    }
  }
  // Environment overrides (testing): MGTT_SET="key=value;key=value"
  if (const char* env = getenv("MGTT_SET")) {
    std::stringstream ss(env);
    std::string item;
    while (std::getline(ss, item, ';')) {
      size_t eq = item.find('=');
      if (eq != std::string::npos) applySetting(item.substr(0, eq), item.substr(eq + 1));
    }
  }
  sanitize();
  // Rewrite so options added by newer versions show up in the file (MGTT_SET values too,
  // which is why tests use it sparingly).
  if (!getenv("MGTT_SET")) save();
}

void save() {
  if (g_path.empty()) return;
  const Settings& s = g_settings;
  std::ofstream out(g_path, std::ios::trunc);
  if (!out) {
    LOG_WARN("settings: cannot write %s", g_path.c_str());
    return;
  }
  out << "# Toadstool ReTour PC settings\n"
      << "\n[game]\n"
      << "disc = " << s.disc << "   # your Mario Golf: Toadstool Tour (USA or Europe) disc image\n"
      << "disc_for = " << s.discFor << "   # the game folder it was chosen for (another folder asks again)\n"
      << "skip_logos = " << (s.skipLogos ? "on" : "off") << "   # fast-forward the logos and intro movie at boot\n"
      << "language = " << s.language << "   # European disc: auto | english | french | german | spanish | italian (next start)\n"
      << "unlock_all = " << (s.unlockAll ? "on" : "off") << "   # all tours, modes and characters (kept by the game's autosave)\n"
      << "perfect_impact = " << (s.perfectImpact ? "on" : "off") << "   # cheat: Auto shots always hit the perfect impact\n"
      << "infinite_power_shots = " << (s.infinitePowerShots ? "on" : "off") << "   # cheat: power shots are never used up\n"
      << "no_wind = " << (s.noWind ? "on" : "off") << "   # cheat: no wind on any hole\n"
      << "z_to_hole = " << (s.zToHole ? "on" : "off") << "   # cheat: hold Z while the ball flies or rolls: it goes in\n"
      << "one_stroke = " << (s.oneStroke ? "on" : "off") << "   # cheat: stroke count stays at 1 (every hole a hole in one)\n"
      << "fairway_lie = " << (s.fairwayLie ? "on" : "off") << "   # cheat: rough and bunker lies become fairway\n"
      << "infinite_mulligans = " << (s.infiniteMulligans ? "on" : "off") << "   # cheat: 99 mulligans (offered after every shot)\n"
      << "max_coins = " << (s.maxCoins ? "on" : "off") << "   # cheat: 999 coins collected (Coin Attack)\n"
      << "fast_forward = " << s.fastForward << "   # speed while Tab / right stick click is held: 2..8\n"
      << "fast_forward_toggle = " << (s.fastForwardToggle ? "on" : "off") << "   # the key toggles instead of holding\n"
      << "update_check = " << (s.updateCheck ? "on" : "off") << "   # look for a new release at startup (F1 > Update)\n"
      << "\n[display]\n"
      << "widescreen = " << (s.widescreen ? "on" : "off") << "   # Hor+ 3D at the window's aspect ratio\n"
      << "hud = " << (s.hud == Hud2D::Stretched ? "stretched" : s.hud == Hud2D::Edges ? "edges" : "centered")
      << "   # in-match HUD/2D: centered (4:3) | stretched | edges (at the corners of the wide screen)\n"
      << "hud_scale = " << s.hudScale << "   # in-match HUD size in percent, 50..100 (centered and edges)\n"
      << "hide_hud = " << (s.hideHud ? "on" : "off") << "   # photo mode: no in-match HUD (F9 toggles)\n"
      << "stretch_menus = " << (s.stretchMenus ? "on" : "off") << "   # menus fill the 16:9 screen\n"
      << "crop_overscan = " << (s.cropOverscan ? "on" : "off") << "   # widescreen: hide the TV overscan edges (black band under menus, leftovers in transitions)\n"
      << "wide_camera = " << (s.wideCamera ? "on" : "off") << "   # widescreen: the game's camera sees the whole wide view (no objects popping in at the sides)\n"
      << "fov = " << s.fov << "   # in-match field of view, 80..130 (% of the game's own; the game's camera and culling follow it)\n"
      << "menu_max_aspect = " << s.menuMaxAspect << "   # stretched menus are pillarboxed beyond this aspect (1.78 = 16:9, 2.37 = 21:9; 0 = fill any screen)\n"
      << "shader_compile = " << (s.smoothShaders ? "smooth" : "exact") << "   # first-time shaders: smooth (a new effect may appear a few frames late, no hitch) | exact (the frame waits for it)\n"
      << "hq_effects = " << (s.hqEffects ? "on" : "off") << "   # the game's screen-capture effects at full resolution (on) or the original half resolution (off)\n"
      << "fullscreen = " << (s.fullscreen ? "on" : "off") << "   # Alt+Enter / F11 toggles\n"
      << "vsync = " << (s.vsync ? "on" : "off") << "\n"
      << "frame_interpolation = "
      << (s.frameInterp == 0 ? std::string("off") : s.frameInterp == 1 ? std::string("auto") : std::to_string(s.frameInterp))
      << "   # experimental: off | auto (match the display: 120 Hz -> 2, 240 Hz -> 4) | 2 | 3 | 4 presents per game frame (3D shown up to a frame later)\n"
      << "interp_objects = " << (s.interpObjects ? "on" : "off") << "   # frame interpolation also moves objects along their own path (off: camera only)\n"
      << "msaa = " << s.msaa << "   # 1 2 4 8\n"
      << "foliage_aa = " << (s.foliageAa ? "on" : "off") << "   # smooth the cut-out edges of leaves (uses MSAA; off = the original hard edges)\n"
      << "anisotropy = " << s.anisotropy << "   # 1..16 (anisotropic filtering level; next start)\n"
      << "force_anisotropy = " << (s.forceAnisotropy ? "on" : "off") << "   # on: every mipmapped texture (sharper distant ground); off: only where the game asks\n"
      << "lod_bias = " << s.lodBias << "   # -1.5..1.0 mip bias for mipmapped textures (negative = sharper, may shimmer; 0 = original)\n"
      << "resolution_scale = " << s.resolutionScale << "   # 0 = window size; N = N x 480 lines (3 = 1440p, 4.5 = 2160p, 8 = 3840p)\n"
      << "ssaa = " << s.ssaa << "   # with resolution_scale 0: render at N x the window size (supersampling), 1..4\n"
      << "downscale_filter = " << downscaleName(s.downscale) << "   # auto | bilinear | area | bicubic\n"
      << "post_aa = " << (s.postAA == PostAA::Fxaa ? "fxaa" : "off") << "   # off | fxaa (edge smoothing after rendering)\n"
      << "sharpen = " << s.sharpen << "   # 0..100 (contrast-adaptive sharpening, %)\n"
      << "brightness = " << s.brightness << "   # -25..25 (%)\n"
      << "contrast = " << s.contrast << "   # 50..150 (%, 100 = original)\n"
      << "gamma = " << s.gamma << "   # 50..200 (%, 100 = original)\n"
      << "saturation = " << s.saturation << "   # 0..200 (%, 100 = original)\n"
      << "colorblind = " << colorblindName(s.colorblind) << "   # off | protan | deutan | tritan (colour-blind correction)\n"
      << "colorblind_strength = " << s.colorblindStrength << "   # 0..100 (%)\n"
      << "backend = " << s.backend << "   # auto | d3d11 | d3d12 | vulkan\n"
      << "show_fps = " << (s.showFps ? "on" : "off") << "\n"
      << "texture_packs = " << (s.texturePacks ? "on" : "off") << "   # Dolphin-format packs anywhere under Textures (GFTE01, GFT, ...)\n"
      << "dump_textures = " << (s.dumpTextures ? "on" : "off") << "   # write the game's textures (pack making)\n"
      << "window_width = " << s.windowWidth << "   # 0 = fit to the display\n"
      << "window_height = " << s.windowHeight << "\n"
      << "\n[controls]\n"
      << "button_glyphs = " << buttonGlyphsName(s.buttonGlyphs)
      << "   # menu button prompts: auto (the device used last) | xbox | playstation | nintendo | gamecube | keyboard\n"
      << "\n[discord]\n"
      << "discord_presence = " << (s.discordPresence ? "on" : "off")
      << "   # show 'In the menus' / 'On the course' in Discord (talks only to the Discord app on this computer)\n"
      << "discord_client_id = " << s.discordClientId
      << "   # your own Discord application's id (discord.com/developers); none by default\n"
      << "\n[audio]\n"
      << "volume = " << s.volume << "   # percent\n"
      << "mute = " << (s.mute ? "on" : "off") << "\n";
}

}  // namespace settings

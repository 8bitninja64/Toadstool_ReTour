// User settings (settings.ini in the user data directory), shared by the runtime and
// the window app. Environment variables override for testing.
#pragma once

#include <atomic>
#include <cstdint>
#include <string>

namespace settings {

enum class Hud2D { Centered, Stretched, Edges };
// How the rendered frame is scaled to the window. Auto: area (box) when it is larger than the window,
// bicubic when smaller, a plain copy when equal.
enum class Downscale { Auto, Bilinear, Area, Bicubic };
enum class PostAA { Off, Fxaa };
enum class Colorblind { Off, Protan, Deutan, Tritan };
// Button prompts in the F1 menu: Auto follows the device used last (keyboard or the gamepad's type).
enum class ButtonGlyphs { Auto, Xbox, PlayStation, Nintendo, GameCube, Keyboard };

struct Settings {
  std::string disc;  // path of the user's disc image (remembered after the first pick)
  std::string discFor;  // the game folder `disc` was chosen for: another copy of the game asks again
  bool skipLogos = true;  // fast-forward the logo screens and the intro movie at boot
  std::string language = "auto";  // European disc: auto (the system's) | english | french | german | spanish | italian
  bool unlockAll = false;  // all tours, modes and characters (written each frame; saved by the game's autosave)
  bool perfectImpact = false;      // cheat: Auto shots always get the perfect impact (game debug flag 41)
  bool infinitePowerShots = false; // cheat: power shots are never used up
  bool noWind = false;             // cheat: no wind on any hole
  bool zToHole = false;            // cheat: hold Z while the ball flies or rolls to put it in the hole
  bool oneStroke = false;          // cheat: the stroke count stays at 1 (every hole a hole in one)
  bool fairwayLie = false;         // cheat: rough and bunker lies become fairway
  bool infiniteMulligans = false;  // cheat: 99 mulligans, always
  bool maxCoins = false;           // cheat: 999 coins collected (Coin Attack)
  uint32_t fastForward = 3;  // speed while the fast-forward key is held (Tab / gamepad right stick click): 2..8
  bool fastForwardToggle = false;  // the key toggles fast-forward instead of holding it
  bool updateCheck = true;  // look for a newer release on GitHub at startup (one request; F1 > Update)
  // Display
  bool widescreen = true;      // Hor+ 3D at the window's aspect ratio
  Hud2D hud = Hud2D::Edges;     // in-match 2D (HUD, play select): 4:3 centered, stretched, or at the screen edges
  uint32_t hudScale = 100;      // in-match HUD size in percent, 50..100 (centered and edge HUDs)
  bool hideHud = false;         // photo mode: the in-match HUD is not drawn (F9 toggles)
  bool stretchMenus = true;     // front-end menus fill the screen (whole 4:3 frame stretched)
  bool cropOverscan = true;     // widescreen: show only the part of the frame a TV showed (no black bands; see presentCrop)
  bool wideCamera = true;       // widescreen: the game's own camera is widened, so it culls against the wide view
  uint32_t fov = 100;           // in-match field of view in percent of the game's own, 80..130 (game camera: culls too)
  float menuMaxAspect = 16.0f / 9.0f;  // stretched menus are pillarboxed beyond this aspect (ultrawide); 0 = no limit
  bool smoothShaders = true;     // first-time shader compiles: skip a draw until ready (no hitch) vs wait
  bool hqEffects = false;       // the game's per-frame screen capture at full instead of half resolution
  bool fullscreen = false;
  bool vsync = false;
  uint32_t frameInterp = 0;     // experimental: 0 off, 1 auto (display refresh), 2..4 presents per game frame
  bool interpObjects = true;    // frame interpolation also moves objects along their own path (off: camera only)
  uint32_t msaa = 4;            // 1, 2, 4, 8
  bool foliageAa = true;        // alpha-tested edges (tree leaves) smoothed through MSAA samples (needs msaa > 1)
  uint32_t anisotropy = 16;     // 1..16 (Aurora's level for textures that ask for anisotropic filtering)
  bool forceAnisotropy = true;  // apply it to every mipmapped texture, not only those the game marks (live)
  float lodBias = 0.0f;         // -1.5..1.0, added to the mip LOD of mipmapped textures (negative = sharper; live)
  float resolutionScale = 0.0f;  // 0: render at the window size; N: N x 480 lines (3 = 1440p)
  uint32_t ssaa = 1;            // with resolutionScale 0: render at N x the window size (supersampling), 1..4
  Downscale downscale = Downscale::Auto;
  // Post-processing of the game image (the menu and FPS counter are never filtered)
  PostAA postAA = PostAA::Off;
  int sharpen = 0;               // 0..100 %
  int brightness = 0;            // -25..25 %
  int contrast = 100;            // 50..150 %
  int gamma = 100;               // 50..200 %
  int saturation = 100;          // 0..200 %
  Colorblind colorblind = Colorblind::Off;  // colour-blind correction (daltonize)
  int colorblindStrength = 100;  // 0..100 %
  std::string backend = "auto";  // auto | d3d11 | d3d12 | vulkan
  int windowWidth = 0, windowHeight = 0;  // 0: fit to the display
  bool showFps = false;
  bool texturePacks = true;   // load Dolphin-format packs from <user data>/Textures (any subfolder)
  bool dumpTextures = false;  // write the game's textures out (for pack makers)
  // Controls
  ButtonGlyphs buttonGlyphs = ButtonGlyphs::Auto;
  // Discord Rich Presence (local Discord app only; off by default, no application id shipped)
  bool discordPresence = false;
  std::string discordClientId;  // the player's own Discord application id (17..20 digits)
  // Audio
  int volume = 100;  // percent
  bool mute = false;
};

Settings& get();
void load(const std::string& path);  // creates the file with defaults when missing
void save();
const char* downscaleName(Downscale d);
// The part of the game's 640x480 frame shown in the window, as fractions (x0, y0, x1, y1). The game sends only
// lines 0..447 to the TV (display copy 640x448, no y scale) and keeps a black border of 2-4 pixels at the top
// and left; menus leave the rest black and screen-capture transitions leave the old picture there, all in the
// TV's overscan. With widescreen + crop_overscan the window shows lines 6..441 and columns 6..633 (centered).
struct Crop { float x0, y0, x1, y1; };
Crop presentCrop();
// Height / width of the shown part relative to the whole frame: the game's 640x480 frame must be built at
// (window aspect) x this so that the cropped part fills the window undistorted (1 without a crop).
float cropAspectFactor();
const char* colorblindName(Colorblind c);
const char* buttonGlyphsName(ButtonGlyphs g);
const std::string& path();

// Aspect ratio (width / height) of the presented image, updated by the window app.
extern std::atomic<float> g_displayAspect;

}  // namespace settings

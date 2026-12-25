#include "menu.h"

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
#include "touch_controls.h"

#include "paths.h"
#include "render_scale.h"

#include <imgui.h>
#include <rex/cvar.h>
#include <rex/logging.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

namespace gtav::native::menu {

namespace {

struct Input {
  enum Type { kMove, kButton, kWheel, kKey } type;
  float x = 0, y = 0;
  int code = 0;
  bool down = false;
};

std::mutex g_input_mutex;
std::vector<Input> g_input;
std::atomic<bool> g_open{false};

ImGuiContext* g_context = nullptr;
bool g_font_uploaded = false;
float g_scale = 1.0f;

// Every setting the menu shows, by cvar name. Saved to gtav_settings.ini as name=value.
constexpr const char* kSettings[] = {
    "gtav_fps_limit",
    "gtav_native_render_scale",
    "gtav_native_vsync",
    "gtav_native_fps",
    "gtav_native_tile_penumbra_all",
    "gtav_native_async_pipelines",
    "gpu_skip_rendering_lag_ms",
    "gtav_native_exact_cache",
    "gtav_native_texture_recheck_frames",
    "gtav_touch_controls",
};

std::filesystem::path SettingsPath() { return ExeDir() / "gtav_settings.ini"; }

// Resolution (--gtav_native_render_scale). Desktops switch at once; phones keep the new value for
// the next start: every scaled pipeline is built again for a new scale (minutes of Metal compiles
// on an iPhone), which the warm-up at start does while the game loads.
#if defined(__ANDROID__) || (defined(__APPLE__) && TARGET_OS_IPHONE)
constexpr bool kLiveResolution = false;
#else
constexpr bool kLiveResolution = true;
#endif
std::string g_pending_scale;  // phones: the value saved for the next start ("": none)

void SaveSettings() {
  std::ofstream out(SettingsPath());
  out << "# GTA V native renderer settings (Esc menu). name=value, applied over the command line.\n";
  for (const char* name : kSettings) {
    const bool pending = !g_pending_scale.empty() && std::strcmp(name, "gtav_native_render_scale") == 0;
    out << name << '=' << (pending ? g_pending_scale : rex::cvar::GetFlagByName(name)) << '\n';
  }
}

bool GetBool(const char* name) { return rex::cvar::GetFlagByName(name) == "true"; }
void SetBool(const char* name, bool value) { rex::cvar::SetFlagByName(name, value ? "true" : "false"); }

// The render scale in effect (as the backend clamps it), and the one the menu shows: on phones a
// value saved for the next start.
float RenderScale() {
  const std::string value = rex::cvar::GetFlagByName("gtav_native_render_scale");
  return value.empty() ? 1.0f : ClampRenderScale(std::strtod(value.c_str(), nullptr));
}
float ShownRenderScale() {
  return g_pending_scale.empty() ? RenderScale() : ClampRenderScale(std::strtod(g_pending_scale.c_str(), nullptr));
}

std::string ResolutionLabel(float scale) {
  char text[64];
  std::snprintf(text, sizeof(text), "%u x %u (%d%%)", ScaledSize(kFullWidth, scale), ScaledSize(kFullHeight, scale),
                int(std::lround(scale * 100.0f)));
  return text;
}

// Multiples of the console's 1280x720 the menu offers (up to kMaxRenderScale).
constexpr double kResolutionScales[] = {0.5, 0.75, 1.0, 1.25, 1.5, 2.0, 2.5, 3.0};

// Returns true when the setting changed.
bool ResolutionControl(uint32_t w, uint32_t h) {
  const float current = RenderScale(), shown = ShownRenderScale();
  bool changed = false;
  auto set = [&](float scale) {
    char value[32];
    std::snprintf(value, sizeof(value), "%.3f", double(scale));
    if (kLiveResolution)
      rex::cvar::SetFlagByName("gtav_native_render_scale", value);
    else
      g_pending_scale = scale == current ? std::string() : std::string(value);
    changed = true;
  };
  ImGui::SetNextItemWidth(260.0f * g_scale);
  if (ImGui::BeginCombo("Resolution", ResolutionLabel(shown).c_str())) {
    if (kLiveResolution && w && h) {
      // The window's own size: at least one rendered pixel per window pixel in both directions
      // (the picture is stretched to the window).
      const float fit = ClampRenderScale(std::max(double(w) / kFullWidth, double(h) / kFullHeight));
      if (ImGui::Selectable(("Match window: " + ResolutionLabel(fit)).c_str(), false) && fit != shown) set(fit);
      ImGui::Separator();
    }
    for (double option : kResolutionScales) {
      if (option > kMaxRenderScale) continue;
      const float scale = ClampRenderScale(option);
      const bool selected = scale == shown;
      std::string label = ResolutionLabel(scale);
      if (option == 1.0) label += ", the console's";
      if (ImGui::Selectable(label.c_str(), selected) && !selected) set(scale);
      if (selected) ImGui::SetItemDefaultFocus();
    }
    ImGui::EndCombo();
  }
  if (ImGui::IsItemHovered())
    ImGui::SetTooltip("%s", kLiveResolution
                                ? "The resolution the game renders at; 100% is the console's 1280 x 720.\n"
                                  "Above the window's size the picture is supersampled (sharper, less shimmer).\n"
                                  "Higher costs GPU time and memory. The first switch to a resolution builds its\n"
                                  "GPU pipelines: the picture pauses for a few seconds."
                                : "The resolution the game renders at; 100% is the console's 1280 x 720, lower is "
                                  "faster.\nTakes effect the next time the game starts.");
  if (!kLiveResolution && !g_pending_scale.empty())
    ImGui::TextDisabled("Resolution: takes effect the next time the game starts.");
  return changed;
}

// Frame-rate limit (--gtav_fps_limit): 30 is the game's own limiter, 0 none.
constexpr int kFpsPresets[] = {30, 60, 75, 90, 120, 144, 165, 240, 0};
constexpr int kMinCustomFps = 20, kMaxCustomFps = 360;
bool g_custom_fps = false;  // "Custom" picked: its slider stays up while the value is a preset one

std::string FpsLabel(int fps) {
  if (fps == 30) return "30 (the game's own limiter)";
  if (fps <= 0) return "Uncapped";
  return std::to_string(fps);
}

// Returns true when the setting changed.
bool FrameRateControl() {
  const int limit = std::max(0, std::atoi(rex::cvar::GetFlagByName("gtav_fps_limit").c_str()));
  if (std::find(std::begin(kFpsPresets), std::end(kFpsPresets), limit) == std::end(kFpsPresets)) g_custom_fps = true;
  bool changed = false;
  auto set = [&](int fps) {
    if (fps == limit) return;
    rex::cvar::SetFlagByName("gtav_fps_limit", std::to_string(fps));
    changed = true;
  };
  const std::string preview =
      !g_custom_fps ? FpsLabel(limit) : limit > 0 ? "Custom: " + std::to_string(limit) + " fps" : "Custom: uncapped";
  ImGui::SetNextItemWidth(260.0f * g_scale);
  if (ImGui::BeginCombo("Frame rate limit", preview.c_str())) {
    for (int fps : kFpsPresets) {
      const bool selected = !g_custom_fps && fps == limit;
      if (ImGui::Selectable(FpsLabel(fps).c_str(), selected)) {
        g_custom_fps = false;
        set(fps);
      }
      if (selected) ImGui::SetItemDefaultFocus();
    }
    if (ImGui::Selectable("Custom", g_custom_fps)) {
      g_custom_fps = true;
      set(limit <= 0 ? 60 : std::clamp(limit, kMinCustomFps, kMaxCustomFps));
    }
    if (g_custom_fps) ImGui::SetItemDefaultFocus();
    ImGui::EndCombo();
  }
  if (ImGui::IsItemHovered())
    ImGui::SetTooltip("30: the game's own limiter, as on the console. Other rates are paced here instead;\n"
                      "with VSync on, the display's refresh rate caps them too.\n"
                      "Custom: any rate from %d to %d, e.g. a few fps under a variable-refresh display's maximum.",
                      kMinCustomFps, kMaxCustomFps);
  if (g_custom_fps) {
    // A pad or arrow keys move a slider by 1% of its range: - and + step by one (D-pad + A).
    int fps = std::clamp(limit, kMinCustomFps, kMaxCustomFps);
    ImGui::SetNextItemWidth(180.0f * g_scale);
    if (ImGui::SliderInt("##custom_fps", &fps, kMinCustomFps, kMaxCustomFps, "%d fps")) set(fps);
    ImGui::SameLine();
    if (ImGui::Button(" - ##custom_fps") && fps > kMinCustomFps) set(fps - 1);
    ImGui::SameLine();
    if (ImGui::Button(" + ##custom_fps") && fps < kMaxCustomFps) set(fps + 1);
    ImGui::SameLine();
    ImGui::TextUnformatted("Custom limit");
  }
  return changed;
}

// Presets: the two ends of the trade-off. "Best image" draws everything exactly as soon as it
// appears (new pipelines are built on the spot, a short hitch the first time an effect shows up)
// with the per-pixel sun shadows; "Max performance" keeps the frame moving (new effects are
// skipped for a frame or two while they compile), lets the game skip shadow work per tile and
// lets the emulated GPU trail the game less.
// How far the emulated GPU trails the game's kicks (ms): 6 is the tested value (foliage stopped
// flickering while driving); 2 flickered. 4 is ~10% faster on Windows (88 -> 98 fps running
// around, 10-29) and no worse than 6 in a headless flicker-catch A/B; not yet checked driving.
constexpr const char* kSafeGpuLag = "6";
constexpr const char* kFastGpuLag = "4";

void ApplyPreset(bool best) {
#ifdef __ANDROID__
  // Phones: the per-pixel sun tiles cost no measurable fps (same-run A/B on an Adreno 730), and
  // without them the game's per-tile shortcut shows gray 16x16 blocks at object edges.
  SetBool("gtav_native_tile_penumbra_all", true);
#else
  SetBool("gtav_native_tile_penumbra_all", best);
#endif
  SetBool("gtav_native_async_pipelines", !best);
  rex::cvar::SetFlagByName("gpu_skip_rendering_lag_ms", best ? kSafeGpuLag : kFastGpuLag);
#ifdef __ANDROID__
  // Phones: "Best image" is also the steady one, locked at 30 fps with vsync (sustained play heats
  // the phone less and throttles later); "Max performance" runs uncapped.
  rex::cvar::SetFlagByName("gtav_fps_limit", best ? "30" : "0");
  SetBool("gtav_native_vsync", best);
  g_custom_fps = false;
#else
  if (!best) {
    rex::cvar::SetFlagByName("gtav_fps_limit", "0");
    SetBool("gtav_native_vsync", false);
    g_custom_fps = false;
  }
#endif
  SaveSettings();
}

void EnsureContext(uint32_t h) {
  if (g_context) return;
  IMGUI_CHECKVERSION();
  ImGuiContext* previous = ImGui::GetCurrentContext();
  g_context = ImGui::CreateContext();
  ImGui::SetCurrentContext(g_context);
  ImGuiIO& io = ImGui::GetIO();
  io.IniFilename = nullptr;
  io.LogFilename = nullptr;
  io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
  g_scale = std::max(1.0f, float(h) / 720.0f);
#if defined(__APPLE__) && TARGET_OS_IPHONE
  g_scale *= 1.6f;  // a 5.4-inch screen driven by fingers: larger text and controls
#endif
  ImFontConfig font;
  font.SizePixels = 15.0f * g_scale;
  io.Fonts->AddFontDefault(&font);
  ImGui::StyleColorsDark();
  ImGuiStyle& style = ImGui::GetStyle();
  style.WindowRounding = 6.0f;
  style.FrameRounding = 4.0f;
  style.ScaleAllSizes(g_scale);
  if (previous) ImGui::SetCurrentContext(previous);
}

void Push(const Input& in) {
  if (!g_open) return;
  std::lock_guard lock(g_input_mutex);
  if (g_input.size() < 1024) g_input.push_back(in);
}

ImGuiKey ToImGui(Key key) {
  switch (key) {
    case Key::kUp: return ImGuiKey_UpArrow;
    case Key::kDown: return ImGuiKey_DownArrow;
    case Key::kLeft: return ImGuiKey_LeftArrow;
    case Key::kRight: return ImGuiKey_RightArrow;
    case Key::kEnter: return ImGuiKey_Enter;
    case Key::kSpace: return ImGuiKey_Space;
    case Key::kTab: return ImGuiKey_Tab;
  }
  return ImGuiKey_None;
}

void Build(uint32_t w, uint32_t h, uint32_t fps, double frame_ms) {
#if defined(__APPLE__) && TARGET_OS_IPHONE
  // Centred: the screen's sides are under the rounded corners and the notch.
  const ImVec2 display = ImGui::GetIO().DisplaySize;
  ImGui::SetNextWindowPos(ImVec2(display.x * 0.5f, display.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
#else
  ImGui::SetNextWindowPos(ImVec2(40.0f * g_scale, 40.0f * g_scale), ImGuiCond_FirstUseEver);
#endif
  ImGui::SetNextWindowSize(ImVec2(520.0f * g_scale, 0.0f), ImGuiCond_FirstUseEver);
  bool open = true;
  if (!ImGui::Begin("Settings (Esc / B to close)", &open, ImGuiWindowFlags_NoCollapse)) {
    ImGui::End();
    return;
  }
  {
    const float scale = RenderScale();
    ImGui::Text("%u fps  (%.1f ms per frame)   rendering at %u x %u", fps, frame_ms, ScaledSize(kFullWidth, scale),
                ScaledSize(kFullHeight, scale));
  }
  ImGui::Separator();

  ImGui::TextUnformatted("Preset");
  if (ImGui::Button("Best image")) ApplyPreset(true);
  ImGui::SameLine();
  if (ImGui::Button("Max performance")) ApplyPreset(false);
  ImGui::TextDisabled("Compare the fps above after switching.");
  ImGui::Separator();

  bool changed = false;
  auto check = [&](const char* label, const char* name, const char* help) {
    bool v = GetBool(name);
    if (ImGui::Checkbox(label, &v)) {
      SetBool(name, v);
      changed = true;
    }
    if (help && ImGui::IsItemHovered()) ImGui::SetTooltip("%s", help);
  };
  ImGui::TextUnformatted("Graphics");
  changed |= ResolutionControl(w, h);
  changed |= FrameRateControl();
  check("VSync", "gtav_native_vsync", "Wait for the display refresh: no tearing, fps capped at the refresh rate.");
  check("FPS counter", "gtav_native_fps", "Frames per second in the top-left corner.");
  ImGui::Separator();
  ImGui::TextUnformatted("Accuracy");
  check("Per-pixel sun shadows", "gtav_native_tile_penumbra_all",
        "On: every screen tile computes sun shadows per pixel (no blocky shadows or car reflections).\n"
        "Off: the game's own per-tile shortcut, which goes blocky on this renderer (gray 16x16 blocks).");
  check("Compile new effects in the background", "gtav_native_async_pipelines",
        "On: no hitch when a new effect first appears; it is skipped for a frame or two instead.\n"
        "Off: it is drawn from its first frame, with a short hitch while it is built.");
  {
    bool fast = std::atoi(rex::cvar::GetFlagByName("gpu_skip_rendering_lag_ms").c_str()) < std::atoi(kSafeGpuLag);
    if (ImGui::Checkbox("Low GPU latency", &fast)) {
      rex::cvar::SetFlagByName("gpu_skip_rendering_lag_ms", fast ? kFastGpuLag : kSafeGpuLag);
      changed = true;
    }
    if (ImGui::IsItemHovered())
      ImGui::SetTooltip("On: the emulated GPU trails the game by 2 ms instead of 6 (about 20%% more fps).\n"
                        "Off: the tested setting; with On, watch foliage and distant meshes while driving.");
  }
  ImGui::Separator();
  ImGui::TextUnformatted("Textures");
  check("Exact texture checks", "gtav_native_exact_cache",
        "On: every texture is fully re-checked each frame: no stale gray blocks, but more CPU time.\n"
        "Off: large textures are spot-checked between full checks (faster).");
  {
    int frames = std::atoi(rex::cvar::GetFlagByName("gtav_native_texture_recheck_frames").c_str());
    ImGui::SetNextItemWidth(200.0f * g_scale);
    if (ImGui::SliderInt("Full re-check every N frames", &frames, 1, 30)) {
      rex::cvar::SetFlagByName("gtav_native_texture_recheck_frames", std::to_string(frames));
      changed = true;
    }
    if (ImGui::IsItemHovered())
      ImGui::SetTooltip("Lower: textures the game streams in show up sooner (fewer gray blocks), more CPU.");
  }
  ImGui::Separator();
  check("Touch controls", "gtav_touch_controls", "The on-screen gamepad (hidden while a controller is connected).");
  ImGui::TextDisabled("Controller: RB + Back opens/closes this menu; D-pad + A to change, B to close.");
  if (changed) SaveSettings();
  ImGui::End();
  if (!open) g_open = false;
}

}  // namespace

void OnEscape() {
  bool was_open = g_open.exchange(!g_open.load());
  if (!was_open) {
    std::lock_guard lock(g_input_mutex);
    g_input.clear();
  }
}
bool IsOpen() { return g_open.load(); }
void OnMouseMove(float x, float y) { Push({Input::kMove, x, y}); }
void OnMouseButton(int button, bool down) { Push({Input::kButton, 0, 0, button, down}); }
void OnMouseWheel(float dy) { Push({Input::kWheel, 0, dy}); }
void OnKey(Key key, bool down) { Push({Input::kKey, 0, 0, int(key), down}); }

void TestSet(const std::string& name, const std::string& value) {
  REXLOG_INFO("[native] menu test: {} = {}", name, value);
  rex::cvar::SetFlagByName(name, value);
  if (std::getenv("GTAV_IGNORE_SETTINGS")) return;  // benchmark runs leave gtav_settings.ini alone
  SaveSettings();
  REXLOG_INFO("[native] menu test: saved");
}

void LoadSettings() {
  // GTAV_IGNORE_SETTINGS=1: command-line settings only (benchmark runs).
  if (std::getenv("GTAV_IGNORE_SETTINGS")) return;
  std::ifstream in(SettingsPath());
  if (!in) return;
  std::string line;
  while (std::getline(in, line)) {
    if (line.empty() || line[0] == '#') continue;
    auto eq = line.find('=');
    if (eq == std::string::npos) continue;
    std::string name = line.substr(0, eq), value = line.substr(eq + 1);
    if (std::find_if(std::begin(kSettings), std::end(kSettings), [&](const char* s) { return name == s; }) ==
        std::end(kSettings))
      continue;
    if (rex::cvar::SetFlagByName(name, value)) REXLOG_INFO("[native] setting {} = {} (gtav_settings.ini)", name, value);
  }
}

ImDrawData* Frame(uint32_t w, uint32_t h, uint32_t fps, double frame_ms) {
  const bool touch_overlay = touch::Visible();
  if (!g_open && !touch_overlay) return nullptr;
  EnsureContext(h);
  ImGuiContext* previous = ImGui::GetCurrentContext();
  ImGui::SetCurrentContext(g_context);
  ImGuiIO& io = ImGui::GetIO();
  io.DisplaySize = ImVec2(float(w), float(h));
  io.DeltaTime = 1.0f / 60.0f;
  {
    std::lock_guard lock(g_input_mutex);
    for (const auto& in : g_input) {
      switch (in.type) {
        case Input::kMove: io.AddMousePosEvent(in.x, in.y); break;
        case Input::kButton: io.AddMouseButtonEvent(in.code, in.down); break;
        case Input::kWheel: io.AddMouseWheelEvent(0.0f, in.y); break;
        case Input::kKey: io.AddKeyEvent(ToImGui(Key(in.code)), in.down); break;
      }
    }
    g_input.clear();
  }
  if (!g_font_uploaded) {  // legacy atlas: the backend uploads it before the first draw
    unsigned char* pixels;
    int fw, fh;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &fw, &fh);
  }
  ImGui::NewFrame();
  if (g_open) Build(w, h, fps, frame_ms);
  if (touch_overlay) touch::Draw(ImGui::GetForegroundDrawList(), float(w), float(h));
  ImGui::Render();
  ImDrawData* data = ImGui::GetDrawData();
  if (previous && previous != g_context) ImGui::SetCurrentContext(previous);
  return data;
}

bool TakeFontAtlas(const uint8_t** pixels, int* width, int* height) {
  if (g_font_uploaded || !g_context) return false;
  ImGuiContext* previous = ImGui::GetCurrentContext();
  ImGui::SetCurrentContext(g_context);
  unsigned char* p;
  ImGui::GetIO().Fonts->GetTexDataAsRGBA32(&p, width, height);
  *pixels = p;
  if (previous && previous != g_context) ImGui::SetCurrentContext(previous);
  return true;
}

void SetFontTexture(uint32_t descriptor) {
  ImGuiContext* previous = ImGui::GetCurrentContext();
  ImGui::SetCurrentContext(g_context);
  ImGui::GetIO().Fonts->SetTexID(ImTextureID(descriptor));
  g_font_uploaded = true;
  if (previous && previous != g_context) ImGui::SetCurrentContext(previous);
}

}  // namespace gtav::native::menu

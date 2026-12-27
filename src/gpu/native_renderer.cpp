// eternalsonata - ReXGlue Recompiled Project
//
// See native_renderer.h for what this is and why there is no ring buffer.

#include "native_renderer.h"

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ui/window.h>
#include <rex/ui/window_listener.h>

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <string>

#if defined(PLUME_SDL3_VULKAN_ENABLED) || defined(__ANDROID__) || defined(__APPLE__)
#include <SDL3/SDL.h>
#endif

#include "guest_shaders.h"
#include "native_renderer_plume.h"
#if defined(__ANDROID__)
#include "android_gpu_driver.h"
#endif

namespace eternalsonata {

namespace {

// Storage behind the `vsync` cvar registered below. Deliberately a mirror of
// what REXCVAR_DEFINE_BOOL would have produced, down to the setter accepting
// anything and treating everything but true/1/yes as false, so the cvar reads
// and writes exactly like the Xenos plugin's own.
bool g_vsync = true;

// Storage behind `render_scale`, as a fraction of the window. Zero means "no
// opinion" and renders at the window's own resolution.
float g_render_scale = 0.0f;

// Storage behind `render_pixelated_scaling`.
bool g_render_pixelated_scaling = false;

// Storage behind `render_msaa`.
#if defined(__ANDROID__)
constexpr uint32_t kDefaultMsaaSamples = 1;
#else
constexpr uint32_t kDefaultMsaaSamples = 2;
#endif
uint32_t g_render_msaa = kDefaultMsaaSamples;

// Storage behind `render_fxaa`.
#if defined(__ANDROID__)
constexpr bool kDefaultFxaa = false;
#else
constexpr bool kDefaultFxaa = true;
#endif
bool g_render_fxaa = kDefaultFxaa;

// Storage behind `render_outlines`.
bool g_render_outlines = true;

// Storage behind `render_generated_mips`.
bool g_render_generated_mips = true;

// Storage behind `render_anisotropy`, as a maximum ratio.
uint32_t g_render_anisotropy = 1;

constexpr float kMinRenderScaleF = 0.25f;
constexpr float kMaxRenderScaleF = 2.0f;

}  // namespace

float NativeRenderScale() {
  // A live read. The extent it feeds is already republished every present and
  // torn down through the debounced resize path, so a mid-run change lands the
  // same way dragging the window's corner does.
  if (g_render_scale <= 0.0f)
    return 1.0f;
  return std::clamp(g_render_scale, kMinRenderScaleF, kMaxRenderScaleF);
}

float NativeRenderScaleAtBoot() {
  // The fallback for the window extent never having been published, where the
  // size a target was built at *is* part of its identity and nothing retires it.
  static const float scale = [] {
    const float value = NativeRenderScale();
    if (value != 1.0f)
      REXLOG_DEBUG("native_renderer: rendering at {}x until the window publishes a size", value);
    return value;
  }();
  return scale;
}

bool NativeRenderPixelatedScaling() { return g_render_pixelated_scaling; }

bool NativeRenderFxaa() { return g_render_fxaa; }

bool NativeRenderOutlines() { return g_render_outlines; }

bool NativeRenderGeneratedMips() { return g_render_generated_mips; }

uint32_t NativeRenderAnisotropyCode() {
  uint32_t code = 1;
  while (code < 5 && (1u << code) <= g_render_anisotropy)
    ++code;
  return code;
}

uint32_t NativeRenderMsaaSamples() {
  if (g_render_msaa >= 8)
    return 8;
  if (g_render_msaa >= 4)
    return 4;
  return g_render_msaa >= 2 ? 2 : 1;
}

void RegisterNativeRendererCvars() {
  // Same name, type, category, description and default as
  // REXCVAR_DEFINE_BOOL(vsync, true, "GPU", ...) in the SDK's
  // command_processor.cpp, which lives in rexgpu-xenos, a plugin this
  // project never loads.
  //
  // Values from the config file, command line, environment and kGameDefaults
  // (settings.cpp) are still pending here and are applied by RegisterFlag, so
  // the default is the same under either renderer.
  rex::cvar::FlagEntry entry;
  entry.name = "vsync";
  entry.type = rex::cvar::FlagType::Boolean;
  entry.category = "GPU";
  entry.description = "Enable vertical sync";
  entry.setter = [](std::string_view value) {
    g_vsync = value == "true" || value == "1" || value == "yes";
    return true;
  };
  entry.getter = []() { return std::string(g_vsync ? "true" : "false"); };
  entry.command_callback = [](std::string_view) {};
  entry.lifecycle = rex::cvar::Lifecycle::kHotReload;
  entry.default_value = "true";
  rex::cvar::RegisterFlag(std::move(entry));

  // Fractional, so it can say "1.5x" or "half res". Zero means the window's own
  // size.
  rex::cvar::FlagEntry fine;
  fine.name = "render_scale";
  fine.type = rex::cvar::FlagType::Double;
  fine.category = "GPU";
  fine.description = "Draw resolution as a fraction of the window; 0 means the window's own size";
  fine.setter = [](std::string_view value) {
    try {
      g_render_scale = std::stof(std::string(value));
    } catch (...) {
      return false;
    }
    return true;
  };
  fine.getter = []() { return std::to_string(g_render_scale); };
  fine.command_callback = [](std::string_view) {};
  // Hot: FrameNoteWindowExtent recomputes the extent from this every present and
  // retires the old targets through the same debounced path a resize uses.
  fine.lifecycle = rex::cvar::Lifecycle::kHotReload;
  fine.constraints.min = 0.0;
  fine.constraints.max = kMaxRenderScaleF;
  fine.default_value = "0";
  rex::cvar::RegisterFlag(std::move(fine));

  // Which sampler magnifies the world image: the present blit, the layer
  // composite and, the one that is actually visible, the guest's own composite
  // quad reading a scaled render target. Nearest keeps the low resolution pixels
  // crisp instead of smearing them.
  rex::cvar::FlagEntry filter;
  filter.name = "render_pixelated_scaling";
  filter.type = rex::cvar::FlagType::Boolean;
  filter.category = "GPU";
  filter.description = "Upscale the rendered image with nearest neighbour instead of bilinear";
  filter.setter = [](std::string_view value) {
    g_render_pixelated_scaling = value == "true" || value == "1" || value == "yes";
    return true;
  };
  filter.getter = []() { return std::string(g_render_pixelated_scaling ? "true" : "false"); };
  filter.command_callback = [](std::string_view) {};
  filter.lifecycle = rex::cvar::Lifecycle::kHotReload;
  filter.default_value = "false";
  rex::cvar::RegisterFlag(std::move(filter));

  // The guest asks for 2x on its scene surfaces; this picks how many samples
  // the host gives them. Hot: the frame retires its targets on a change, the
  // same way a resize does.
  rex::cvar::FlagEntry msaa;
  msaa.name = "render_msaa";
  msaa.type = rex::cvar::FlagType::Uint32;
  msaa.category = "GPU";
  msaa.description = "Multisample anti-aliasing samples for the 3D scene: 1, 2, 4 or 8";
  msaa.setter = [](std::string_view value) {
    uint32_t parsed = 0;
    const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), parsed);
    if (error != std::errc())
      return false;
    g_render_msaa = parsed;
    return true;
  };
  msaa.getter = []() { return std::to_string(g_render_msaa); };
  msaa.command_callback = [](std::string_view) {};
  msaa.lifecycle = rex::cvar::Lifecycle::kHotReload;
  msaa.constraints.min = 1.0;
  msaa.constraints.max = 8.0;
  msaa.default_value = std::to_string(kDefaultMsaaSamples);
  rex::cvar::RegisterFlag(std::move(msaa));

  rex::cvar::FlagEntry fxaa;
  fxaa.name = "render_fxaa";
  fxaa.type = rex::cvar::FlagType::Boolean;
  fxaa.category = "GPU";
  fxaa.description = "Smooth the 3D scene's edges and outlines with FXAA";
  fxaa.setter = [](std::string_view value) {
    g_render_fxaa = value == "true" || value == "1" || value == "yes";
    return true;
  };
  fxaa.getter = []() { return std::string(g_render_fxaa ? "true" : "false"); };
  fxaa.command_callback = [](std::string_view) {};
  fxaa.lifecycle = rex::cvar::Lifecycle::kHotReload;
  fxaa.default_value = kDefaultFxaa ? "true" : "false";
  rex::cvar::RegisterFlag(std::move(fxaa));

  rex::cvar::FlagEntry outlines;
  outlines.name = "render_outlines";
  outlines.type = rex::cvar::FlagType::Boolean;
  outlines.category = "GPU";
  outlines.description = "Draws outlines around 3D models";
  outlines.setter = [](std::string_view value) {
    g_render_outlines = value == "true" || value == "1" || value == "yes";
    return true;
  };
  outlines.getter = []() { return std::string(g_render_outlines ? "true" : "false"); };
  outlines.command_callback = [](std::string_view) {};
  outlines.lifecycle = rex::cvar::Lifecycle::kHotReload;
  outlines.default_value = "true";
  rex::cvar::RegisterFlag(std::move(outlines));

  rex::cvar::FlagEntry mips;
  mips.name = "render_generated_mips";
  mips.type = rex::cvar::FlagType::Boolean;
  mips.category = "GPU";
  mips.description = "Build mip chains for compressed textures the game ships without one";
  mips.setter = [](std::string_view value) {
    g_render_generated_mips = value == "true" || value == "1" || value == "yes";
    return true;
  };
  mips.getter = []() { return std::string(g_render_generated_mips ? "true" : "false"); };
  mips.command_callback = [](std::string_view) {};
  mips.lifecycle = rex::cvar::Lifecycle::kHotReload;
  mips.default_value = "true";
  rex::cvar::RegisterFlag(std::move(mips));

  rex::cvar::FlagEntry aniso;
  aniso.name = "render_anisotropy";
  aniso.type = rex::cvar::FlagType::Uint32;
  aniso.category = "GPU";
  aniso.description = "Anisotropic filtering for textures: 1 (off), 2, 4, 8 or 16";
  aniso.setter = [](std::string_view value) {
    uint32_t parsed = 0;
    const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), parsed);
    if (error != std::errc())
      return false;
    g_render_anisotropy = parsed;
    return true;
  };
  aniso.getter = []() { return std::to_string(g_render_anisotropy); };
  aniso.command_callback = [](std::string_view) {};
  aniso.lifecycle = rex::cvar::Lifecycle::kHotReload;
  aniso.constraints.min = 1.0;
  aniso.constraints.max = 16.0;
  aniso.default_value = "1";
  rex::cvar::RegisterFlag(std::move(aniso));

  // SDK cvars that mean nothing here. The video mode only reaches the guest's
  // display scaler, which this renderer never runs, and the window size is
  // saved on every resize rather than chosen.
  constexpr const char* kUnusedSdkCvars[] = {
      "gpu_plugin", "resolution", "video_mode_width", "video_mode_height",
      "video_mode_refresh_rate", "window_width", "window_height",
      "host_present_from_non_ui_thread", "present_render_pass_clear", "present_safe_area_x",
      "present_safe_area_y", "present_effect", "present_cas_additional_sharpness",
      "present_fsr_max_upsampling_passes", "present_fsr_sharpness_reduction", "present_dither",
      "present_allow_overscan_cutoff", "d3d12_allow_variable_refresh_rate_and_tearing",
      "d3d12_debug", "d3d12_break_on_error", "d3d12_break_on_warning", "d3d12_adapter",
      "d3d12_queue_priority", "vulkan_require_fragment_stores_and_atomics",
      "vulkan_require_vertex_pipeline_stores_and_atomics", "vulkan_require_geometry_shader",
      "vulkan_require_fill_mode_non_solid", "vulkan_log_debug_messages",
      "vulkan_allow_present_mode_immediate", "vulkan_allow_present_mode_mailbox",
      "vulkan_allow_present_mode_fifo_relaxed", "vulkan_validation_enabled",
      "vulkan_prefer_geometry_shader", "vulkan_prefer_vertex_pipeline_stores_and_atomics",
      "vulkan_prefer_fill_mode_non_solid"};
  for (const char* name : kUnusedSdkCvars)
    rex::cvar::SetFlagHidden(name);
}

#if defined(__ANDROID__)
namespace {

// Reads the current ANativeWindow back out of SDL. Only valid to call once SDL
// has published a new one, which is what OnSurfaceRestored signals.
void* CurrentAndroidWindowHandle() {
  int window_count = 0;
  SDL_Window** windows = SDL_GetWindows(&window_count);
  void* handle = nullptr;
  if (windows && window_count > 0) {
    handle = SDL_GetPointerProperty(SDL_GetWindowProperties(windows[0]),
                                    SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER, nullptr);
  }
  SDL_free(windows);
  return handle;
}

// The swap chain is built on the ANativeWindow captured at init, and Android
// throws that away whenever the app stops being the focused foreground
// activity. Without rebuilding it the game keeps running, and presenting, into
// a surface that no longer exists: audio continues and the window is black.
class SurfaceListener final : public rex::ui::WindowListener {
 public:
  void OnSurfaceLost(rex::ui::UIEvent&) override { PlumeSurfaceLost(); }
  void OnSurfaceRestored(rex::ui::UIEvent&) override {
    PlumeSurfaceRestored(CurrentAndroidWindowHandle());
  }
};

// Outlives the window on purpose: it is removed only at process exit, which is
// also when the window goes away.
SurfaceListener g_surface_listener;

}  // namespace
#endif  // __ANDROID__

void InitNativeRenderer(rex::ui::Window* window) {
  static bool initialized = false;
  if (initialized)
    return;
  initialized = true;

  // The window exists and is ours to render into. The SDK presents nothing in
  // this mode and draws no overlays until it is handed a drawer.
  //
  // Plume's SDL/Vulkan backend takes an SDL_Window* and creates its own
  // VkSurfaceKHR. GetNativeWindowHandle() only returns an HWND on Windows and
  // null elsewhere, and the SDK has no accessor for the SDL_Window behind
  // rex::ui::WindowSDL, so ask SDL: the app opens one window, the first entry.
#if defined(PLUME_SDL3_VULKAN_ENABLED)
  void* handle = nullptr;
  if (window) {
    int window_count = 0;
    SDL_Window** windows = SDL_GetWindows(&window_count);
    if (windows && window_count > 0) {
      handle = windows[0];
    }
    // SDL hands back a fresh array; only the SDL_Window pointers inside it are
    // owned by SDL and outlive it.
    SDL_free(windows);
  }
#elif defined(__ANDROID__)
  PromptGpuDriverAfterFailedStart();

  // Plume's Android backend expects an ANativeWindow*. SDL exposes this as a
  // window property; GetNativeWindowHandle() returns null on non-Win32.
  void* handle = nullptr;
  if (window) {
    int window_count = 0;
    SDL_Window** windows = SDL_GetWindows(&window_count);
    if (windows && window_count > 0) {
      handle = SDL_GetPointerProperty(
          SDL_GetWindowProperties(windows[0]),
          SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER, nullptr);
    }
    SDL_free(windows);
  }
#elif defined(__APPLE__)
  // Plume's RenderWindow is a {NSWindow*, CAMetalLayer*} pair here, and the
  // layer is what vkCreateMetalSurfaceEXT needs. SDL's window has no layer of
  // its own, so attach one. Both SDL calls are main-thread only, which
  // OnPostSetup is.
  //
  // Not routed through PLUME_SDL3_VULKAN_ENABLED even though this is still
  // Vulkan: Plume checks that macro before __APPLE__ in the same #elif chain,
  // so defining it would pick the Linux shape. See CMakeLists.txt.
  void* handle = nullptr;
  void* view = nullptr;
  if (window) {
    int window_count = 0;
    SDL_Window** windows = SDL_GetWindows(&window_count);
    if (windows && window_count > 0) {
      handle = SDL_GetPointerProperty(SDL_GetWindowProperties(windows[0]),
                                      SDL_PROP_WINDOW_COCOA_WINDOW_POINTER, nullptr);
      // Leaked at exit on purpose: the swap chain reads the layer until the
      // last present, and SDL wants the view destroyed before its window,
      // which only SDL's own teardown can order.
      static SDL_MetalView metal_view = nullptr;
      metal_view = SDL_Metal_CreateView(windows[0]);
      if (metal_view != nullptr) {
        view = SDL_Metal_GetLayer(metal_view);
      } else {
        REXLOG_ERROR("native_renderer: SDL_Metal_CreateView failed: {}", SDL_GetError());
      }
    }
    SDL_free(windows);
  }
#else
  void* handle = window ? window->GetNativeWindowHandle() : nullptr;
#endif
#if defined(__APPLE__)
  REXLOG_DEBUG(
      "native_renderer: native window handle {}, Metal layer {}.",
      handle, view);
#else
  REXLOG_DEBUG(
      "native_renderer: native window handle {}.",
      handle);
#endif

  // Loaded before the backend so a missing or stale pack is reported once, at
  // startup, rather than as a pile of failed pipelines at the first draw. It is
  // not fatal: without it the frame is still clears, resolves and the overlay,
  // which is what the renderer produced before geometry existed.
  if (!LoadGuestShaders()) {
    REXLOG_WARN(
        "native_renderer: no guest shader pack, so nothing the game draws can be translated into "
        "a host pipeline. Rebuild to regenerate the embedded pack.");
  }

#if defined(__APPLE__)
  if (!InitPlumeBackend(handle, view)) {
#else
  if (!InitPlumeBackend(handle)) {
#endif
    REXLOG_WARN(
        "native_renderer: no host backend, so the game will run headless to a black window. "
        "Everything except presentation still works.");
  }

#if defined(__ANDROID__)
  if (window) {
    window->AddListener(&g_surface_listener);
  }
#endif
}

}  // namespace eternalsonata

// eternalsonata - ReXGlue Recompiled Project
//
// Native renderer: draws the guest through Plume by intercepting it at the
// Direct3D 9 API boundary, with its shaders compiled ahead of time (the
// inventory is a static blob in the xex; see scripts/extract_shaders.py).
// Nothing emulates Xenos, so there is no ring buffer, PM4 parsing or EDRAM.
//
// The only renderer: OnPostSetup clears RuntimeConfig::gpu_plugin, so the SDK
// loads no plugin and runs headless. This renderer then drives the guest's
// vblank interrupt from its own timer thread. Guest paths that write packets
// into a ring buffer are dead code and are intercepted or stubbed.

#pragma once

#include <cstdint>
#include <functional>
#include <vector>

namespace rex::ui {
class Window;
}

namespace eternalsonata {

// Fraction of the window the 3D world is rendered at: 1.0 is the window's own
// resolution. Live, since the extent it feeds is republished every present.
float NativeRenderScale();

// The same number as it was at boot, for the one caller that runs before the
// window has ever published a size and so cannot retire anything.
float NativeRenderScaleAtBoot();

// True to scale the world image up to the window with nearest neighbour, for a
// sharp pixelated look at a low render scale, rather than the bilinear filter
// everything uses otherwise. Live, read per frame.
bool NativeRenderPixelatedScaling();

// Samples per pixel for the surfaces the guest itself multisamples, which in
// this title is the 3D scene. 1 turns it off; 2 is what the console ran. Live.
uint32_t NativeRenderMsaaSamples();

// Whether FXAA runs over the finished 3D scene, before the UI is drawn on it.
// The game outlines everything from depth per pixel, which only this smooths.
// Live.
bool NativeRenderFxaa();

// Whether the outline pass draws outlines around 3D models (ps_101). Live.
bool NativeRenderOutlines();

// Whether DXT textures the game ships without mips get a chain built at
// upload. Live; textures cached under the other setting age out.
bool NativeRenderGeneratedMips();

// Anisotropic filtering forced onto mipmapped, linearly filtered textures, as
// the guest's AnisoFilter code: 0 or 1 off, n meaning 1 << (n - 1) to 1. The
// game never asks for any itself. Live.
uint32_t NativeRenderAnisotropyCode();

// Registers the cvars a GPU plugin would have registered, so selecting this
// renderer does not silently lose them: `vsync`, which lives inside
// rexgpu-xenos and therefore never registers when no plugin is loaded. Call from OnPreSetup, after the config file has been read, so a
// saved value is still waiting to be applied to it.
void RegisterNativeRendererCvars();

// Called once per guest frame, from the swap hook, on the guest thread that
// issued the swap. The SDK fires its own per frame callback from the emulated
// GPU's swap packet, which this renderer does not have, so anything that would
// have ridden on it (the mod registry's tick above all) has to come from here.
//
// The interval is a guest frame, not a fixed period: it moves with the frame
// rate, and the framerate work makes that vary, so a callback must derive
// elapsed time from a clock rather than counting calls.
void SetGuestFrameCallback(std::function<void()> callback);

// One-off capture of the guest image as the present blit sees it, so host
// overlays are not in it. Request on a guest frame; poll Take on later frames
// until it returns true (the GPU copy has retired). rgba is top-down.
void RequestPresentCapture();
bool TakePresentCapture(std::vector<uint8_t>& rgba, int& width, int& height);
// The same capture split in two: rgba is the game image without the UI, and
// ui_rgba the UI alone, same size, straight alpha. ui_rgba is left empty when
// the frame had no UI over a world (a full screen menu, or no UI at all), and
// rgba is then the presented image.
bool TakePresentCaptureLayers(std::vector<uint8_t>& rgba, int& width, int& height,
                              std::vector<uint8_t>& ui_rgba);

// Brings up the rendering backend. Call once the window exists and before the
// guest starts executing, so no guest D3D call can arrive ahead of it. Later
// calls do nothing.
void InitNativeRenderer(rex::ui::Window* window);

}  // namespace eternalsonata

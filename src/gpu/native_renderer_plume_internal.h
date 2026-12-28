// eternalsonata - ReXGlue Recompiled Project
//
// Shared between the two translation units that speak Plume: the backend that
// owns the device and the swap chain (native_renderer_plume.cpp) and the
// overlay drawer that records into its command list
// (native_renderer_overlay.cpp).
//
// Not included anywhere else. Plume pulls in d3d12.h and windows.h, and the
// point of the public headers is to keep that out of the guest-facing code.

#pragma once

#include <plume_render_interface.h>
#include <rex/ui/presenter.h>

#include <memory>

namespace eternalsonata {

// The per-frame handoff the SDK's detached overlay mode is built around: the
// app derives from AppUIDrawContext, adds its own payload, hands it to
// ImGuiDrawer::Draw, and its ImmediateDrawer casts it back in Begin.
//
// The payload here is the live command list. There is no presenter and no
// separate UI submission: the overlay records straight into the frame the
// backend has already begun and is about to present.
class PlumeUIDrawContext final : public rex::ui::AppUIDrawContext {
 public:
  PlumeUIDrawContext(uint32_t width, uint32_t height, plume::RenderCommandList* commands,
                     plume::RenderFormat render_target_format)
      : rex::ui::AppUIDrawContext(width, height),
        commands_(commands),
        render_target_format_(render_target_format) {}

  plume::RenderCommandList* commands() const { return commands_; }
  plume::RenderFormat render_target_format() const { return render_target_format_; }

 private:
  plume::RenderCommandList* commands_;
  plume::RenderFormat render_target_format_;
};

// The backend's device and queue, or null before it is up. The overlay drawer
// creates its own pipelines and buffers from these, and uses the queue only for
// one-shot texture uploads; frame recording goes through the command list the
// draw context carries.
plume::RenderDevice* PlumeDevice();
plume::RenderPool* PlumeTexturePool();
plume::RenderPool* PlumeTextureUploadPool();
plume::RenderCommandQueue* PlumeQueue();

// Which blob format the backend's shaders have to be in. This is a property of
// the render interface, not of the device, because it is decided by the API
// that was selected rather than by the adapter behind it.
plume::RenderShaderFormat PlumeShaderFormat();

// The format the swap chain was created with. Anything that draws into the
// presented image has to build its pipeline for this and not for
// FrameColorFormat(): the two differ on Android, where the surface does not
// support the guest targets' B8G8R8A8. See kSwapChainFormat.
plume::RenderFormat PlumeSwapChainFormat();

// The command list the guest's rendering records into, begun on demand.
//
// The guest does not produce a frame between two calls we control: it clears,
// draws and resolves from wherever it likes and only tells us the frame is over
// at Swap. So the frame's recording starts at the first guest render call after
// the previous present, not at a "begin frame" that has nowhere to live, and the
// present is simply the tail of that same list.
//
// Null before the backend is up. Guest thread only, which is also the thread
// that presents.
//
// On Vulkan this is usually a DeferredCommandList replaying on a worker, so
// push constants need an explicit size, and nothing recorded may be freed or
// rewritten before its frame retires.
plume::RenderCommandList* PlumeGuestCommands();

// Get the guest's finished image ready to be presented: transitions it for
// sampling and points the blit's descriptor set at it. False when there is
// nothing to show yet, which is the case until the guest's first resolve; the
// caller then falls back to a clear so that "no image" stays distinguishable
// from "black image" on sight.
//
// Called before the framebuffer is bound, because the barrier it records would
// otherwise end the render pass Plume's Vulkan backend has open.
bool FramePreparePresent(plume::RenderCommandList* commands);

// Draw that image into the bound framebuffer, scaled to the window. Stretched to
// fill it, or fitted inside it preserving the guest's aspect ratio when the SDK's
// `present_letterbox` cvar is on; the bars are whatever the caller cleared to.
// Viewport and scissor are left covering the whole target for the overlay.
//
// Only meaningful after FramePreparePresent returned true; a no-op otherwise.
void FramePresentGuestImage(plume::RenderCommandList* commands, uint32_t width, uint32_t height);

// Bind the targets the guest currently has bound as the command list's
// framebuffer, transitioning them if they are not already writable, and hand
// back its size so a draw can clamp the guest's viewport to it. Null when the
// guest has nothing bound, which is a draw that cannot be issued.
//
// `scale_x`/`scale_y` are the supersampling factors the attachments were created
// at, which is what the guest's own viewport (in guest pixels) has to be
// multiplied by. Not always NativeRenderScale: a target that is not the screen
// is never grown.
//
// `offset_x`/`offset_y` are where the guest's own 16:9 image starts inside the
// attachment, which is zero everywhere except the UI layer: its image is the
// whole window and the UI is placed in the largest 16:9 rectangle that fits,
// centred. `width`/`height` are that rectangle, not the attachment.
//
// The bind is deduplicated inside, because Plume's Vulkan backend ends the
// active render pass on every setFramebuffer.
// `clip_scale_x`/`clip_scale_y` are what a world draw's clip space is compressed
// by so the wider image is extra field of view rather than a stretch. See
// LayerClipScale.
plume::RenderFramebuffer* FrameBindDrawTargets(plume::RenderCommandList* commands,
                                               uint32_t* width, uint32_t* height,
                                               float* scale_x, float* scale_y,
                                               int32_t* offset_x, int32_t* offset_y,
                                               float* clip_scale_x, float* clip_scale_y,
                                               bool screen_composite, bool scene_sprite,
                                               bool self_composite, bool screen_image);

// On a companion capture frame, binds the UI layer's image when the draw just
// bound is a UI draw, for the caller to repeat it there; FrameUiLayerEnd puts
// the guest's attachment back.
bool FrameUiLayerBegin(plume::RenderCommandList* commands);
void FrameUiLayerEnd(plume::RenderCommandList* commands);

// Publish the window's size as the extent every "resolution" target is built at.
// Call once per frame, on the guest thread, at the frame boundary: the extent is
// part of a target's identity, so a change mid frame would have a resolve read
// out of an image of a different size than the draws wrote into.
void FrameNoteWindowExtent(uint32_t width, uint32_t height);

// Bracket the whole of the present. What the extent change tears down can only
// be retired from a command list opened by the guest's own work, never from one
// opened inside the present, which is already recorded and about to be
// submitted.
void FrameNotePresentPhase(bool active);

// A fresh command list has no framebuffer bound, so the deduplication above has
// to be told. Called from wherever the frame's list is begun.
void FrameNotifyCommandListBegun();

// Hand a descriptor set to the frame path's retirement, which frees it once the
// command list that may still name it has completed. Nothing may be destroyed on
// the spot mid frame, and the draw path holds sets of its own.
void FrameRetireDescriptorSet(std::unique_ptr<plume::RenderDescriptorSet> set);

// The same, for a host texture the mirror has evicted. A draw recorded earlier
// this frame still names it, so it cannot be freed on the spot either.
void FrameRetireTexture(std::unique_ptr<plume::RenderTexture> texture);

// Drop every cached texture descriptor set, because something they name is
// about to be freed. The cache is keyed on raw texture pointers, so an
// allocation that lands on a freed one's address would otherwise compare equal
// and hand a draw a view onto a dead resource. Defined in the draw path and
// called from wherever a target or resolve destination image is replaced.
void DrawForgetTextureBindings();

// The same, narrowed to the sets naming one texture, for the mirror evicting a
// single cached entry rather than the frame path replacing a target.
void DrawForgetTextureBindingsFor(const void* texture);

// The formats the guest's host render targets are created in. A pipeline has to
// be built against the formats of the targets it will draw into, so these are
// shared rather than repeated: colour is the swap chain's format so the present
// blit is a copy rather than a conversion, and every colour surface this title
// creates is an 8888 variant.
plume::RenderFormat FrameColorFormat();
plume::RenderFormat FrameDepthFormat();

// Drop every host render target. The device is going away, so this has to run
// before it does.
void ShutdownFrameTargets();

}  // namespace eternalsonata

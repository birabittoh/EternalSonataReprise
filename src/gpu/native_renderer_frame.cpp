// eternalsonata - ReXGlue Recompiled Project
//
// See native_renderer_frame.h.

#include "native_renderer_frame.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <future>
#include <memory>
#include <string>
#include <atomic>
#include <cstring>
#include <vector>

#include <rex/cvar.h>
#include <rex/logging.h>

#include "native_renderer.h"
#include "native_renderer_plume.h"
#include "native_renderer_plume_internal.h"
#include "native_renderer_readback.h"
#include "settings.h"

#ifdef _WIN32
#include "shaders/blitVert.hlsl.dxil.h"
#include "shaders/blitFrag.hlsl.dxil.h"
#include "shaders/blitPresentFrag.hlsl.dxil.h"
#include "shaders/depthResolveVert.hlsl.dxil.h"
#include "shaders/depthResolveFrag.hlsl.dxil.h"
#include "shaders/depthResolveMsFrag.hlsl.dxil.h"
#include "shaders/fxaaFrag.hlsl.dxil.h"
#endif
#include "shaders/blitVert.hlsl.spirv.h"
#include "shaders/blitFrag.hlsl.spirv.h"
#include "shaders/blitPresentFrag.hlsl.spirv.h"
#include "shaders/depthResolveVert.hlsl.spirv.h"
#include "shaders/depthResolveFrag.hlsl.spirv.h"
#include "shaders/depthResolveMsFrag.hlsl.spirv.h"
#include "shaders/fxaaFrag.hlsl.spirv.h"

#ifdef _WIN32
#include <windows.h>

#include <renderdoc_app.h>
#endif

REXCVAR_DEFINE_BOOL(native_target_reserve, false, "Eternal Sonata",
                    "Prepare common single-sample D3D12 scene targets while the title is up.");

namespace eternalsonata {
namespace {

using namespace plume;

// Colour targets are created in the swap chain's format so the present blit is
// a straight copy rather than a conversion pass. The guest's own formats are
// recorded in the key but not honoured; every colour surface this title creates
// is an 8888 variant, and one that is not shows up as a mismatch in the log.
constexpr RenderFormat kColorFormat = RenderFormat::B8G8R8A8_UNORM;
// Depth carries a stencil plane because the guest masks whole passes with
// stencil: see the stencil block in native_renderer_pipeline.cpp. The depth
// half stays float32, which the outline pass depends on -- its second
// difference of view depth resolves steps of 1e-5.
constexpr RenderFormat kDepthFormat = RenderFormat::D32_FLOAT_S8_UINT;

// Guest pixel coordinate to host pixel coordinate. Always applied to an *edge*,
// never to a width: two adjacent EDRAM bands share a guest edge, and rounding
// each band's size on its own is what puts a one-pixel seam or overlap between
// them once the scale stops being an integer.
int32_t ScaleEdge(int32_t guest_edge, float scale) {
  return int32_t(std::lround(double(guest_edge) * double(scale)));
}

uint32_t ScaleExtent(uint32_t guest_extent, float scale) {
  return uint32_t(std::max<int32_t>(1, ScaleEdge(int32_t(guest_extent), scale)));
}

// Two host images agree when they are the same size; the float that produced
// them is only the means. Comparing sizes rather than scales is also what keeps
// the monotonic destination rebuild below from cycling on rounding noise.
bool SameExtent(uint32_t a_w, uint32_t a_h, uint32_t b_w, uint32_t b_h) {
  return a_w == b_w && a_h == b_h;
}

// Which half of the frame a target belongs to.
//
// The guest draws the world and then the UI into the same EDRAM surface, so one
// surface needs two host images once the two are to be rendered at different
// resolutions. Scene completion marks the boundary after all world effects.
//
// kWorld is sized from the render scale, kComposite from the window, so the UI
// is never resampled by the performance setting. Consecutive menu frames start
// directly in the composite layer.
enum class GuestLayer : uint32_t { kWorld = 0, kComposite = 1 };

// A host image standing in for a region of EDRAM.
//
// Keyed by (base tile, size, multisampling, colour or depth, layer) rather than
// by the surface object's address, because the guest creates and destroys
// surface objects freely over the same tiles and the image behind them is the
// same one.
// The set an FXAA pass samples its image through, kept by whatever owns that
// image and rebuilt only when the image changes, like the depth resolve's.
struct FxaaSet {
  std::unique_ptr<RenderDescriptorSet> set;
  const RenderTexture* source = nullptr;
};

struct GuestTarget {
  uint32_t base_tile = 0;
  uint32_t tiles = 0;  // EDRAM footprint, so two targets can be asked to overlap
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t msaa = 0;
  uint32_t guest_format = 0;
  bool depth = false;

  // What the host image is sized to, which is not the guest surface.
  //
  // The guest renders 720p through an EDRAM surface of 1280x384 and has the GPU
  // replay the command buffer once per band, shifting each band's geometry with
  // PA_SC_WINDOW_OFFSET. Each draw is executed once here, so the host renders
  // the whole screen in one pass and each band's resolve takes its own rows out
  // of it. The image is therefore the size of the screen, BeginTiling's extent
  // at device+13044/13048, rather than of the band.
  //
  // Part of the target's identity, so a grown extent produces a new target
  // rather than a resize of one the previous frame may still be reading.
  uint32_t host_width = 0;
  uint32_t host_height = 0;

  // Supersampling factors baked into host_width/host_height, so 1 for a target
  // that is not the screen. Kept rather than recomputed because everything
  // downstream (the viewport, the resolve rectangle) has to agree with the size
  // the image was actually created at, and NativeRenderScale alone does not say
  // whether this particular target was grown. See AcquireTarget.
  //
  // Two of them, and fractional: once the extent comes from the window rather
  // than from the guest's 16:9 they stop being the same number.
  float scale_x = 1.0f;
  float scale_y = 1.0f;

  // Where the guest's own image sits inside the host image, and how big it is
  // there. Zero and host_width/host_height for the world layer, whose image is
  // exactly the guest surface scaled. The UI layer's image is the whole window
  // while the UI itself is the largest centred 16:9 rectangle inside it, so
  // everything that maps a guest coordinate onto this image (the viewport, the
  // resolve rectangle) has to add the offset and clamp to the content.
  int32_t offset_x = 0;
  int32_t offset_y = 0;
  uint32_t content_width = 0;
  uint32_t content_height = 0;

  // The guest size the content rectangle was scaled from: the surface, grown to
  // the tiling extent when it is a band of it. Kept rather than recovered by
  // dividing the content size by the scale, because that round trip only lands
  // back on the guest size for some window sizes. Missing it by one pixel makes
  // a resolve destination look like some other buffer and lose its margins.
  uint32_t guest_width = 0;
  uint32_t guest_height = 0;

  GuestLayer layer = GuestLayer::kWorld;

  bool window_sized = false;

  // Whether this surface is a *resolution* rather than a fixed size buffer, the
  // test AcquireTarget makes to decide whether to scale it. Kept because the
  // clip scale wants the same answer: a fixed size buffer is an offscreen pass
  // whose geometry has nothing to do with the window's shape.
  bool resolution = false;

  std::unique_ptr<RenderTexture> texture;
  RenderTextureLayout layout = RenderTextureLayout::UNKNOWN;

  // Host samples per pixel, 1 unless the guest multisamples this surface. A
  // multisampled image cannot be copied, blitted or sampled as a plain 2D
  // texture, so anything that reads it whole goes through `single`, a one
  // sample resolve of it made on demand. See SingleSampled.
  uint32_t samples = 1;
  std::unique_ptr<RenderTexture> single;
  RenderTextureLayout single_layout = RenderTextureLayout::UNKNOWN;
  FxaaSet fxaa;

  // Composite targets only: the set that samples the world image this one is
  // composited from, and the pointer it names. Written once and rebuilt only
  // when that pointer changes, for the reason the depth resolve set is; a set is
  // read by the command list at execute time, so rewriting one mid frame
  // corrupts a draw already recorded.
  std::unique_ptr<RenderDescriptorSet> composite_set;
  const RenderTexture* composite_source = nullptr;
  bool composite_linear = true;
  // The frame this target was last composited into, so the blit happens once per
  // frame however many draws follow the marker.
  uint64_t composited_frame = ~0ull;
  // The frame a draw last landed in this target, and where in the frame's order
  // it was. The order is what matters and the frame alone is not enough: the
  // scene surface and the banded screen are both drawn every frame, and it is
  // the last one before the marker that holds the image. See
  // CompositeWorldIntoLayer.
  uint64_t drawn_frame = 0;
  uint64_t drawn_serial = 0;
  // Dropped from g_targets by an extent change but still held by a caller that
  // acquired it before asking for the command list. See AcquireFramebuffer.
  bool retired = false;
  uint64_t retired_frame = 0;
};

// Framebuffers are per (colour, depth) pair, which is the granularity Plume
// binds at. There are only a handful of pairs in a frame, so a linear scan is
// cheaper than anything with a hash in it.
struct FramebufferEntry {
  const RenderTexture* color = nullptr;
  const RenderTexture* depth = nullptr;
  std::unique_ptr<RenderFramebuffer> framebuffer;
};

// A host image standing in for a *resolved* surface, i.e. the main memory
// texture a resolve wrote into. Keyed by guest base address, because that is
// what the game's own texture fetch constants carry and therefore how a later
// bind recognises this as something the frame produced rather than an asset.
struct ResolvedTexture {
  uint32_t address = 0;
  // Which layer's targets resolve into this one. Part of its identity, not a
  // note: the two layers render the same guest surface at different sizes and
  // both resolve into the same guest address, so a single destination per
  // address is sized by whichever layer is larger and then drops every resolve
  // out of the other one. Measured before this existed: 29617 dropped resolves
  // in a two minute run, which is every world resolve in the game.
  GuestLayer layer = GuestLayer::kWorld;
  // The guest's extent, always. The image behind it is scale times bigger in
  // each axis, but this is what a texture bind is matched against
  // (FrameResolveTextureByAddress) and what the guest expects to read back, so
  // keeping it in guest units is what stops supersampling leaking into either.
  uint32_t width = 0;
  uint32_t height = 0;
  // What `texture` is really sized to, and the factors that produced it. The
  // size is the authority: the scales only exist so a resolve can map its guest
  // rectangle onto the image the same way the target it reads from did.
  uint32_t image_width = 0;
  uint32_t image_height = 0;
  float scale_x = 1.0f;
  float scale_y = 1.0f;
  // The margin the guest's rectangle sits inside, carried over from the target
  // that resolves into this one. Non zero only for a UI layer destination of the
  // screen, where the image is the window and the guest's 16:9 is centred in it;
  // the margin holds the world, so the present shows it and the readback crops
  // it away again.
  int32_t offset_x = 0;
  int32_t offset_y = 0;
  // Which window size `texture` was sized for. A destination is found by address
  // alone and grows monotonically within one of these, which is what stops two
  // targets sharing an address from rebuilding it against each other every
  // frame; a resize is the one event allowed to shrink it again.
  uint64_t extent_generation = 0;
  bool extent_pending = true;
  // The frame a resolve last wrote into this copy. Which of the two layers'
  // copies of one guest address is the live one cannot be answered by the layer
  // being drawn into: the guest's own end of frame quad composites the banded
  // screen, and it draws after the marker while the screen it samples was
  // resolved before it. See FrameResolveTextureByAddress.
  uint64_t resolved_frame = 0;
  // Which resolve wrote it last, across every destination. The frame cannot
  // order two copies written in the same frame, and the later one is the one
  // guest memory holds.
  uint64_t resolved_serial = 0;
  // The guest format the last resolve wrote. A bind asking for another one is
  // likely an ordinary texture loaded over a freed render target.
  uint32_t guest_format = 0;
  uint32_t reuse_reports = 0;
  std::unique_ptr<RenderTexture> texture;
  RenderTextureLayout layout = RenderTextureLayout::UNKNOWN;

  // Guest-sized copy of `texture`, and the machinery to produce it, for the
  // readback path only. A supersampled destination cannot be copied straight
  // into the guest's buffer -- the guest wants its own 1280x720 -- and
  // copyTextureRegion cannot rescale, so it goes through a downscaling draw
  // first. Only allocated when scale > 1 and something is actually reading.
  std::unique_ptr<RenderTexture> readback_source;
  std::unique_ptr<RenderFramebuffer> readback_framebuffer;
  std::unique_ptr<RenderDescriptorSet> readback_set;
  RenderTextureLayout readback_source_layout = RenderTextureLayout::UNKNOWN;

  // The same machinery for the depth resolve, which is a draw rather than a
  // copy: depth carries a stencil plane and its copy group no longer matches
  // this destination's R32_FLOAT. The set names one source image and is never
  // rewritten, for the reason the readback set is not; if the depth target is
  // ever rebuilt, the set is rebuilt with it and the old one retired.
  std::unique_ptr<RenderFramebuffer> depth_framebuffer;
  std::unique_ptr<RenderDescriptorSet> depth_set;
  std::unique_ptr<RenderTextureView> depth_source_view;
  const RenderTexture* depth_set_source = nullptr;
  // On Vulkan the depth resolve goes through a buffer instead of the draw
  // above, one texel row per row of the resolved box. See DepthResolveCopy.
  std::unique_ptr<RenderBuffer> depth_staging;
  uint64_t depth_staging_bytes = 0;
  FxaaSet fxaa;
  // Resolved from the finished world this frame and not yet smoothed.
  bool fxaa_pending = false;

  // The guest's own copy of this image, for the guest's CPU to read. See
  // native_renderer_readback.h: the copy into this buffer is recorded into the
  // frame's command list, so it is a frame behind by the time anything can read
  // it, the same delay as the SDK's `readback_resolve=fast`. Persistently
  // mapped, because its contents are read from a fault handler.
  //
  // One buffer, not one per frame slot. The readiness test in the readback
  // layer (see DataReady) asks the ring whether that frame has retired and
  // stalls if not, and a second buffer would not make an unfinished copy
  // readable. Per-slot buffers make the published pointer alternate every
  // frame, so the arming cache never recognises it and re-protects the
  // destination's pages every frame (1.7 ms/frame).
  std::unique_ptr<RenderBuffer> readback;
  uint8_t* readback_mapped = nullptr;
  uint32_t readback_row_bytes = 0;

  uint64_t published_frame = ~0ull;
};

// Binds of an address that is a known resolve destination but at an extent that
// is not the one resolved there, i.e. memory that has stopped being a render
// target. Counted because it is the discriminator between the two, and a large
// number would mean the rule is too strict rather than that the game is
// recycling buffers.
uint64_t g_resolve_extent_mismatch = 0;

// Destinations rebuilt because they existed at a different supersampling factor
// than the target being resolved out of. A handful during the first frames is
// expected and is the tiling extent arriving late; see the rebuild in
// FrameResolve. One that keeps climbing means two targets at different scales
// are resolving into the same address and fighting over it.
uint64_t g_resolve_scale_mismatch = 0;

// Resolves dropped because the source target was smaller than the destination
// already is. Should stay at zero; see the guard in FrameResolve.
uint64_t g_resolve_scale_undersized = 0;

// Readbacks skipped because the guest-sized downscale of a supersampled
// destination could not be set up. Non-zero means the guest is reading stale
// pixels, so it is a defect rather than a note.
uint64_t g_readback_downscale_failed = 0;

// Bumped once per frame, at the point the frame's command list is opened. Only
// ever compared for equality; the readback path uses it to offer a destination
// to the guest once a frame rather than once a resolve, since this title
// resolves the screen a band at a time.
uint64_t g_frame = 0;

// Targets and destinations rebuilt because the window changed size. Climbs once
// per settled resize and then stops; one that climbs while the window is still
// says the debounce below is not holding.
uint64_t g_extent_rebuilds = 0;

// The host extent every "resolution" target is built at, and the counter that
// says which resize it belongs to. Published once per frame from the window by
// FrameNoteWindowExtent and read from nowhere else, so a target and the resolve
// that reads it out cannot disagree about the size mid frame. Zero until the
// first publication, which is what keeps a title that renders before the swap
// chain exists on the cvar's own scale.
uint32_t g_render_extent_width = 0;
uint32_t g_render_extent_height = 0;

// A few render targets are first requested in a single burst on entering
// the field or a fight. Keep their normal committed allocations and create
// only unused objects here. After a target is handed out, its lifetime and
// fence-based retirement are exactly the same as for a synchronous creation.
struct SpareTarget {
  uint32_t width, height;
  RenderFormat format;
  std::unique_ptr<RenderTexture> texture;
};
using TargetList = std::vector<SpareTarget>;
std::future<TargetList> g_preparing_targets;
TargetList g_spare_targets;

void StartTargetReserve() {
  if (!REXCVAR_GET(native_target_reserve) || !PlumeTexturePool() ||
      NativeRenderMsaaSamples() != 1 || !g_render_extent_width || !g_render_extent_height)
    return;
  RenderDevice* device = PlumeDevice();
  if (!device || device->getDescription().dedicatedVideoMemory < (6ull << 30))
    return;
  // D3D12 creates resources concurrently. No guest objects, descriptors
  // from the frame cache, command lists or mutable settings cross threads.
  auto prepare = [device, w = g_render_extent_width, h = g_render_extent_height] {
    TargetList result;
    // Bound the estimate including 64 KiB rounding. A larger mode may
    // only get a subset. The common transition images take priority.
    uint64_t remaining = device->getDescription().dedicatedVideoMemory >= (8ull << 30)
                             ? 128ull << 20
                             : 64ull << 20;
    auto add = [&](uint32_t width, uint32_t height, bool depth, unsigned count) {
      const uint64_t bytes = uint64_t(width) * height * (depth ? 8 : 4);
      const uint64_t estimate = (bytes + 65535) & ~65535ull;
      const auto desc = depth ? RenderTextureDesc::DepthTarget(width, height, kDepthFormat)
                              : RenderTextureDesc::ColorTarget(width, height, kColorFormat);
      while (count-- && estimate <= remaining) {
        auto texture = device->createTexture(desc);
        if (!texture)
          break;
        result.push_back({width, height, desc.format, std::move(texture)});
        remaining -= estimate;
      }
    };
    // The transition uses several half-size 720p surfaces and the field
    // uses a square colour/depth pass scaled with the world resolution.
    add(320, 160, false, 4);
    add(640, 360, false, 11);
    add(1280, 720, false, 4);
    add(w, h, false, 2);
    add(h, h, false, 2);
    add(h, h, true, 1);
    add(w, h, false, 3);
    return result;
  };
  try {
    g_preparing_targets = std::async(std::launch::async, prepare);
  } catch (const std::system_error&) {
    // The ordinary allocation path needs no worker.
  }
}

std::unique_ptr<RenderTexture> CreateFrameTarget(RenderDevice* device, uint32_t width,
                                                  uint32_t height, RenderFormat format,
                                                  uint32_t samples = 1) {
  if (samples == 1) {
    if (g_preparing_targets.valid() &&
        g_preparing_targets.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
      try {
        g_spare_targets = g_preparing_targets.get();
      } catch (const std::exception&) {
        g_spare_targets.clear();
      }
    }
    for (auto& target : g_spare_targets) {
      if (target.texture && target.width == width && target.height == height &&
          target.format == format)
        return std::move(target.texture);
    }
  }
  const RenderMultisampling ms(samples);
  return device->createTexture(format == kDepthFormat
                                   ? RenderTextureDesc::DepthTarget(width, height, format, ms)
                                   : RenderTextureDesc::ColorTarget(width, height, format, ms));
}
uint64_t g_extent_generation = 0;

// The same, for the composite layer: the window's own size, with no render scale
// applied. Published and retired in lockstep with the pair above, because a
// composite target and the world target it is blitted from have to belong to the
// same generation or the blit reads an image that is about to be freed.
uint32_t g_composite_extent_width = 0;
uint32_t g_composite_extent_height = 0;

// Which half of the guest's frame is being recorded. Reset once per guest swap
// rather than per command list, because a mid frame readback flush opens a list
// without ending the guest's frame.
GuestLayer g_layer = GuestLayer::kWorld;

// Whether the marker has been seen this frame, which is not the same question as
// which layer is current. A menu frame has no 3D and so no marker, and starts in
// the composite layer directly (see FrameResetLayer) so that a screen which is
// entirely UI is rendered at the window's size rather than at the render scale.
// The blit must not run in that case: there is no world image to bring across,
// and blitting the previous frame's one would paint garbage over the menu.
bool g_marker_seen = false;
// What the previous frame did, which is how a frame knows before its first draw
// whether it is a menu. A transition between the two is one frame late, and the
// cost of being wrong is that frame rendered at the other layer's size.
bool g_previous_frame_had_marker = false;

// Frames in which the marker was seen, and composites actually issued. The first
// should track the frame count in game and sit at zero in menus; a second that
// lags it means the blit is failing.
uint64_t g_layer_boundaries = 0;
uint64_t g_layer_composites = 0;
uint64_t g_layer_composites_failed = 0;

// Draws and resolves per layer, indexed by GuestLayer. What separates "the world
// half is not being recorded at all" from "it is recorded and does not reach the
// screen", which nothing else in the summary distinguishes.
// Ticks once per draw, so targets drawn in the same frame still have an order.
uint64_t g_draw_serial = 0;

uint64_t g_layer_draws[2] = {0, 0};
uint64_t g_layer_resolves[2] = {0, 0};

// Enabled by default now that arbitrary render resolution works with it.
// Set ES_UI_LAYER=0 to fall back to the single layer path.
bool UiLayerDisabled() {
  static const bool disabled = [] {
    const char* value = std::getenv("ES_UI_LAYER");
    return value != nullptr && std::atoi(value) == 0;
  }();
  return disabled;
}

// A window dragged by its corner emits a new size every frame, and each one
// would otherwise rebuild every target and every resolve destination. Hold a
// candidate until it stops moving.
uint32_t g_pending_extent_width = 0;
uint32_t g_pending_extent_height = 0;
uint64_t g_pending_extent_frame = 0;
// Half a second of stillness at 60fps. Eight frames was not a debounce at all:
// a corner drag paused for a tenth of a second between movements, so a single
// drag published dozens of extents and rebuilt every target for each one.
constexpr uint64_t kExtentSettleFrames = 30;

// A settled extent waiting to be applied, and the frame it was settled on.
// Deciding and applying are deliberately separate: the decision is made at
// present time, when the window size is known, but the teardown it implies can
// only run at the top of the next frame's command list, which is the one moment
// the previous frame's work is known to be retired.
bool g_extent_apply_pending = false;
uint32_t g_apply_composite_width = 0;
uint32_t g_apply_composite_height = 0;
uint32_t g_apply_extent_width = 0;
uint32_t g_apply_extent_height = 0;

// Samples given to the guest's multisampled world surfaces, already clamped to
// what the device supports. Zero until the first target is built. A change of
// the cvar goes through the extent's apply path, which retires every target.
uint32_t g_target_samples = 0;
uint32_t g_apply_samples = 0;
// The cvar value g_target_samples was derived from, so the device is asked
// again only when the setting moves.
uint32_t g_requested_samples = 0;

// True for the whole of PlumePresentFrame. The frame counter alone cannot stand
// in for this: it is bumped by FramePreparePresent, part way through the
// present, so a list reopened after that point (the present blit's own, or a
// readback flush) looks like the next frame while the current one is still
// recording.
bool g_in_present = false;

std::vector<std::unique_ptr<GuestTarget>> g_targets;
std::vector<std::unique_ptr<ResolvedTexture>> g_resolved;
std::vector<FramebufferEntry> g_framebuffers;

// What the guest currently has bound, kept as the *surfaces* rather than as
// resolved host targets.
//
// They are resolved lazily because a host target's size depends on the tiling
// extent, which BeginTiling does not establish until some way into the first
// frame. Binding colour and depth at different moments would pair a full screen
// colour attachment with a band-tall depth one. Plume takes a framebuffer's size
// from the colour attachment alone and never checks the depth attachment, so
// the first draw would run off the end of the depth buffer. Acquiring both at
// the point of use resolves them against the same extent.
Surface g_bound_color_surface[d3d::kColorSurfaceCount];
bool g_bound_color_valid[d3d::kColorSurfaceCount] = {};
Surface g_bound_depth_surface;
bool g_bound_depth_valid = false;

GuestTarget* AcquireTarget(const Surface& surface, bool depth, GuestLayer layer);

// See "The ripple probe" at the end of this namespace. Declared here because
// the first thing it watches is a target being created.
void RippleNoteTargetCreated(const GuestTarget* target);

// One frame in 300, the order of everything that touches a composite image of
// the screen: clear, alias clear, the world blit, the first draw, the resolve.
// Which of those lands last in the margin is the whole question when the margin
// comes out black, and no counter can answer it.
void LayerTrace(const char* what, const GuestTarget* target, uint32_t detail = 0) {
  if (target == nullptr || target->layer != GuestLayer::kComposite || target->base_tile != 0)
    return;
  if (g_frame % 300 != 0)
    return;
  REXLOG_DEBUG("native_renderer: layer trace {} on composite {}x{} (guest {}x{} msaa {}) detail {}",
              what, target->host_width, target->host_height, target->width, target->height,
              target->msaa, detail);
}

GuestTarget* BoundColorTarget(uint32_t index, GuestLayer layer) {
  if (index >= d3d::kColorSurfaceCount || !g_bound_color_valid[index])
    return nullptr;
  return AcquireTarget(g_bound_color_surface[index], false, layer);
}

GuestTarget* BoundColorTarget(uint32_t index) { return BoundColorTarget(index, g_layer); }

GuestTarget* BoundDepthTarget(GuestLayer layer) {
  return g_bound_depth_valid ? AcquireTarget(g_bound_depth_surface, true, layer) : nullptr;
}

GuestTarget* BoundDepthTarget() { return BoundDepthTarget(g_layer); }

// The framebuffer the command list currently has bound, so a run of draws into
// the same target does not re-set it. This is not just a saving: Plume's Vulkan
// backend ends the active render pass on every setFramebuffer, so setting the
// same one per draw would start and end a pass per draw.
//
// Command list state does not survive a begin(), which is why this is reset
// from there rather than at the present: the frame can also be flushed without
// presenting.
const RenderFramebuffer* g_bound_framebuffer = nullptr;

// Resources replaced part way through a frame, held until the frame that may
// still reference them has run on the GPU. A command list keeps raw pointers to
// everything recorded into it and does not execute until the present, so
// destroying a texture the moment it is replaced leaves the submission reading
// freed memory.
//
// Stamped with the frame that retired them, and freed once that frame is known
// to have retired. Draining at the next command list open is a frame too
// early: the present submits frame N and waits on the slot kFramesInFlight
// back (N-1), so frame N is still executing when frame N+1 opens its first
// list. The symptom is a device hang (DXGI_ERROR_DEVICE_HUNG behind a failed
// Present), not anything the renderer's counters can see.
struct RetiredBatch {
  uint64_t frame = 0;
  // Whole targets, kept intact rather than stripped of their textures. Callers
  // acquire a GuestTarget* and only then ask for the command list, which is
  // where an extent change is applied, so a target dropped from g_targets has to
  // stay readable for the rest of that frame.
  //
  // Declared first so they are freed last: members die in reverse order, and
  // the framebuffers below hold views onto these targets' depth textures that
  // Plume's Vulkan backend dereferences on destruction.
  std::vector<std::unique_ptr<GuestTarget>> targets;
  std::vector<std::unique_ptr<RenderTexture>> textures;
  std::vector<std::unique_ptr<RenderFramebuffer>> framebuffers;
  std::vector<std::unique_ptr<RenderDescriptorSet>> sets;
  std::vector<std::unique_ptr<RenderBuffer>> buffers;
  // Views outlive the set that names them by exactly as long, so they retire
  // together; a view whose texture is gone is as dangerous as the texture.
  std::vector<std::unique_ptr<RenderTextureView>> views;
};
std::deque<RetiredBatch> g_retired;

// The batch this frame's retirements go into. Stamping with g_frame is safe
// either side of FramePreparePresent's bump: a retirement recorded after it is
// stamped one frame late and so held one frame longer, which errs the only way
// that cannot hurt.
RetiredBatch& RetireBatch() {
  if (g_retired.empty() || g_retired.back().frame != g_frame)
    g_retired.push_back(RetiredBatch{g_frame});
  return g_retired.back();
}

// How many batches are still waiting on the GPU, for the frame summary. A number
// that keeps climbing means nothing is ever reported retired.
size_t g_retired_batches_held = 0;

void BindFramebuffer(RenderCommandList* commands, RenderFramebuffer* framebuffer) {
  if (g_bound_framebuffer == framebuffer)
    return;
  commands->setFramebuffer(framebuffer);
  g_bound_framebuffer = framebuffer;
}

// Where the frame's image ends up: the destination of the most recent colour
// resolve. Sticky across frames, because a frame that resolves nothing is still
// showing whatever the last one produced.
ResolvedTexture* g_present_texture = nullptr;

uint64_t g_clears_applied = 0;
uint64_t g_clears_dropped = 0;

// Clears repeated onto a second host image over the same EDRAM. Zero would mean
// the title never aliases its render targets, and that the aliasing path in
// FrameClear is dead code; it is not zero here.
uint64_t g_clears_aliased = 0;
uint64_t g_resolves_copied = 0;
uint64_t g_resolve_serial = 0;
uint64_t g_resolves_dropped = 0;

// Resolves taken through the old band-relative reading, i.e. against a host
// target that does not cover the screen. Non-zero means BeginTiling's extent was
// not known when the target was created, and the vertical duplication that
// motivated all this would be back for those.
uint64_t g_resolves_banded = 0;
uint64_t g_composites = 0;
uint64_t g_composites_skipped = 0;
uint64_t g_attachment_mismatch = 0;
uint32_t g_attachment_mismatch_reported = 0;
uint32_t g_resolve_rect_reported = 0;
uint32_t g_resolve_examples = 0;
uint32_t g_clear_examples = 0;

// Transition an image into `layout`, remembering what it is in now. The current
// layout is passed by reference rather than looked up because both kinds of
// image here carry their own, and Plume wants the barrier only when the layout
// actually changes.
void Transition(RenderCommandList* commands, RenderTexture* texture,
                RenderTextureLayout& current, RenderBarrierStages stages,
                RenderTextureLayout layout) {
  if (current == layout)
    return;
  commands->barriers(stages, RenderTextureBarrier(texture, layout));
  current = layout;
}

uint32_t AlignUp(uint32_t value, uint32_t alignment) {
  return (value + alignment - 1) / alignment * alignment;
}

// The highest count up to `want` that colour and depth both support, since the
// two are attached together.
uint32_t SupportedSamples(uint32_t want) {
  RenderDevice* device = PlumeDevice();
  if (device == nullptr)
    return 1;
  const RenderSampleCounts counts = device->getSampleCountsSupported(kColorFormat) &
                                    device->getSampleCountsSupported(kDepthFormat);
  for (uint32_t samples = want; samples > 1; samples /= 2) {
    if ((counts & samples) != 0)
      return samples;
  }
  return 1;
}

uint32_t TargetSamples() {
  if (g_target_samples == 0) {
    g_requested_samples = NativeRenderMsaaSamples();
    g_target_samples = SupportedSamples(g_requested_samples);
    REXLOG_INFO("native_renderer: {}x multisampling on the guest's multisampled surfaces",
                g_target_samples);
  }
  return g_target_samples;
}

struct TargetImage {
  RenderTexture* texture = nullptr;
  RenderTextureLayout* layout = nullptr;
};

// A colour target's image at one sample per pixel, for readers that cannot take
// a multisampled one: copies, blits and plain 2D sampling. The target itself
// when it is not multisampled, otherwise a resolve of the whole of it.
TargetImage SingleSampled(RenderCommandList* commands, GuestTarget* target) {
  if (target->samples <= 1)
    return {target->texture.get(), &target->layout};
  if (!target->single) {
    RenderDevice* device = PlumeDevice();
    if (device == nullptr)
      return {};
    target->single = device->createTexture(
        RenderTextureDesc::ColorTarget(target->host_width, target->host_height, kColorFormat));
    target->single_layout = RenderTextureLayout::UNKNOWN;
    if (!target->single)
      return {};
  }
  Transition(commands, target->texture.get(), target->layout, RenderBarrierStage::COPY,
             RenderTextureLayout::RESOLVE_SOURCE);
  Transition(commands, target->single.get(), target->single_layout, RenderBarrierStage::COPY,
             RenderTextureLayout::RESOLVE_DEST);
  commands->resolveTexture(target->single.get(), target->texture.get());
  return {target->single.get(), &target->single_layout};
}

// D3D12 wants a placed footprint's rows 256 byte aligned, and Plume takes the
// row width in texels rather than bytes.
constexpr uint32_t kReadbackRowAlignment = 256;

// --- The readback downscale ---
//
// The same full-screen triangle as the present blit, rendered into a guest
// sized image in the guest targets' own format. The guest's CPU occasionally
// reads the pixels it resolved (the save screenshot, the cross-fade sources; see
// native_renderer_readback.h) and expects them at 1280x720 whatever the
// renderer drew at.
//
// The linear sampler makes this a 2x2 (or 4x4) box filter, so the guest gets a
// downsample of a higher-resolution frame.
struct DownscaleResources {
  std::unique_ptr<RenderShader> vertex_shader;
  std::unique_ptr<RenderShader> pixel_shader;
  std::unique_ptr<RenderPipelineLayout> pipeline_layout;
  std::unique_ptr<RenderPipeline> pipeline;
  std::unique_ptr<RenderSampler> sampler;
  // For the layer composite, which magnifies the world image; the readback
  // downscale always minifies and stays linear.
  std::unique_ptr<RenderSampler> sampler_nearest;
  bool initialized = false;
  bool failed = false;
};

DownscaleResources g_downscale;

// The layout every downscale descriptor set is built from. One texture at 0, one
// sampler at 1, matching blitFrag.hlsl.
RenderDescriptorSetDesc DownscaleSetDesc(RenderDescriptorRange (&ranges)[2]) {
  ranges[0] = RenderDescriptorRange(RenderDescriptorRangeType::TEXTURE, 0, 1);
  ranges[1] = RenderDescriptorRange(RenderDescriptorRangeType::SAMPLER, 1, 1);
  return RenderDescriptorSetDesc(ranges, 2);
}

// The source rectangle, as depth_resolve.vert.hlsl reads it. Shared with the
// readback downscale, which needs it to crop the margin the UI layer's image
// carries around the guest's own 16:9 rectangle.
struct BlitRectConstants {
  float uv_scale[2] = {1.0f, 1.0f};
  float uv_offset[2] = {0.0f, 0.0f};
};

bool EnsureDownscaleResources(RenderDevice* device) {
  if (g_downscale.initialized)
    return true;
  if (g_downscale.failed || device == nullptr)
    return false;

  RenderDescriptorRange ranges[2];
  RenderDescriptorSetDesc set_desc = DownscaleSetDesc(ranges);

  RenderPipelineLayoutDesc layout_desc;
  layout_desc.descriptorSetDescs = &set_desc;
  layout_desc.descriptorSetDescsCount = 1;
  layout_desc.allowInputLayout = false;
  g_downscale.pipeline_layout = device->createPipelineLayout(layout_desc);

  const RenderShaderFormat shader_format = PlumeShaderFormat();
#ifdef _WIN32
  if (shader_format == RenderShaderFormat::DXIL) {
    g_downscale.vertex_shader =
        device->createShader(blitVertBlobDXIL, sizeof(blitVertBlobDXIL), "VSMain", shader_format);
    g_downscale.pixel_shader =
        device->createShader(blitFragBlobDXIL, sizeof(blitFragBlobDXIL), "PSMain", shader_format);
  } else
#endif
      if (shader_format == RenderShaderFormat::SPIRV) {
    g_downscale.vertex_shader = device->createShader(blitVertBlobSPIRV, sizeof(blitVertBlobSPIRV),
                                                     "VSMain", shader_format);
    g_downscale.pixel_shader = device->createShader(blitFragBlobSPIRV, sizeof(blitFragBlobSPIRV),
                                                    "PSMain", shader_format);
  }

  RenderSamplerDesc sampler_desc;
  sampler_desc.minFilter = RenderFilter::LINEAR;
  sampler_desc.magFilter = RenderFilter::LINEAR;
  sampler_desc.mipmapMode = RenderMipmapMode::NEAREST;
  sampler_desc.addressU = RenderTextureAddressMode::CLAMP;
  sampler_desc.addressV = RenderTextureAddressMode::CLAMP;
  sampler_desc.addressW = RenderTextureAddressMode::CLAMP;
  g_downscale.sampler = device->createSampler(sampler_desc);
  sampler_desc.minFilter = RenderFilter::NEAREST;
  sampler_desc.magFilter = RenderFilter::NEAREST;
  g_downscale.sampler_nearest = device->createSampler(sampler_desc);

  if (g_downscale.vertex_shader && g_downscale.pixel_shader && g_downscale.pipeline_layout) {
    RenderGraphicsPipelineDesc pipeline_desc;
    pipeline_desc.pipelineLayout = g_downscale.pipeline_layout.get();
    pipeline_desc.vertexShader = g_downscale.vertex_shader.get();
    pipeline_desc.pixelShader = g_downscale.pixel_shader.get();
    // The guest targets' format, not the swap chain's: this renders into an
    // image the readback copy then reads as kColorFormat.
    pipeline_desc.renderTargetFormat[0] = kColorFormat;
    pipeline_desc.renderTargetCount = 1;
    pipeline_desc.renderTargetBlend[0] = RenderBlendDesc::Copy();
    pipeline_desc.cullMode = RenderCullMode::NONE;
    pipeline_desc.depthEnabled = false;
    pipeline_desc.depthWriteEnabled = false;
    pipeline_desc.primitiveTopology = RenderPrimitiveTopology::TRIANGLE_LIST;
    g_downscale.pipeline = device->createGraphicsPipeline(pipeline_desc);
  }

  if (!g_downscale.pipeline || !g_downscale.sampler || !g_downscale.sampler_nearest) {
    REXLOG_ERROR(
        "native_renderer: could not create the readback downscale pipeline, so the guest cannot "
        "read back its own resolved pixels while supersampling");
    g_downscale.failed = true;
    return false;
  }

  g_downscale.initialized = true;
  return true;
}

// --- FXAA ---
//
// Run in place over the finished world image, once the outline pass has drawn
// into it and before the UI goes on top. Through a scratch image and a copy
// back, so everything that already names the image keeps naming it.
struct FxaaScratch {
  std::unique_ptr<RenderTexture> texture;
  RenderTextureLayout layout = RenderTextureLayout::UNKNOWN;
  std::unique_ptr<RenderFramebuffer> framebuffer;
  uint32_t width = 0;
  uint32_t height = 0;
  uint64_t last_used = 0;
};

// Battle frames run FXAA on a world resolve and on the composite, which differ
// in size; one shared scratch was rebuilt twice a frame.
constexpr size_t kFxaaScratchSlots = 4;

struct FxaaResources {
  std::unique_ptr<RenderShader> pixel_shader;
  std::unique_ptr<RenderPipelineLayout> pipeline_layout;
  std::unique_ptr<RenderPipeline> pipeline;
  FxaaScratch scratch[kFxaaScratchSlots];
  uint64_t uses = 0;
  bool initialized = false;
  bool failed = false;
};

FxaaResources g_fxaa;
uint64_t g_fxaa_passes = 0;
uint64_t g_fxaa_failed = 0;
// Whether some destination is waiting for FXAA; see FxaaPendingResolves.
bool g_fxaa_pending = false;

struct FxaaConstants {
  float texel[2] = {0.0f, 0.0f};
  float pad[2] = {0.0f, 0.0f};
};

bool EnsureFxaaResources(RenderDevice* device) {
  if (g_fxaa.initialized)
    return true;
  if (g_fxaa.failed || device == nullptr || !EnsureDownscaleResources(device))
    return false;

  RenderDescriptorRange ranges[2];
  RenderDescriptorSetDesc set_desc = DownscaleSetDesc(ranges);
  const RenderPushConstantRange push_constants(0, 0, 0, sizeof(FxaaConstants),
                                               RenderShaderStageFlag::PIXEL);
  RenderPipelineLayoutDesc layout_desc;
  layout_desc.pushConstantRanges = &push_constants;
  layout_desc.pushConstantRangesCount = 1;
  layout_desc.descriptorSetDescs = &set_desc;
  layout_desc.descriptorSetDescsCount = 1;
  layout_desc.allowInputLayout = false;
  g_fxaa.pipeline_layout = device->createPipelineLayout(layout_desc);

  const RenderShaderFormat shader_format = PlumeShaderFormat();
#ifdef _WIN32
  if (shader_format == RenderShaderFormat::DXIL) {
    g_fxaa.pixel_shader =
        device->createShader(fxaaFragBlobDXIL, sizeof(fxaaFragBlobDXIL), "PSMain", shader_format);
  } else
#endif
      if (shader_format == RenderShaderFormat::SPIRV) {
    g_fxaa.pixel_shader =
        device->createShader(fxaaFragBlobSPIRV, sizeof(fxaaFragBlobSPIRV), "PSMain", shader_format);
  }

  if (g_fxaa.pixel_shader && g_fxaa.pipeline_layout) {
    RenderGraphicsPipelineDesc pipeline_desc;
    pipeline_desc.pipelineLayout = g_fxaa.pipeline_layout.get();
    pipeline_desc.vertexShader = g_downscale.vertex_shader.get();
    pipeline_desc.pixelShader = g_fxaa.pixel_shader.get();
    pipeline_desc.renderTargetFormat[0] = kColorFormat;
    pipeline_desc.renderTargetCount = 1;
    pipeline_desc.renderTargetBlend[0] = RenderBlendDesc::Copy();
    pipeline_desc.cullMode = RenderCullMode::NONE;
    pipeline_desc.depthEnabled = false;
    pipeline_desc.depthWriteEnabled = false;
    pipeline_desc.primitiveTopology = RenderPrimitiveTopology::TRIANGLE_LIST;
    g_fxaa.pipeline = device->createGraphicsPipeline(pipeline_desc);
  }

  if (!g_fxaa.pipeline) {
    REXLOG_ERROR("native_renderer: could not create the FXAA pipeline");
    g_fxaa.failed = true;
    return false;
  }
  g_fxaa.initialized = true;
  return true;
}

// FXAA over the whole of `image`, which is left in SHADER_READ with no
// framebuffer bound.
bool FxaaInPlace(RenderCommandList* commands, RenderTexture* image, RenderTextureLayout& layout,
                 FxaaSet& binding, uint32_t width, uint32_t height) {
  RenderDevice* device = PlumeDevice();
  if (device == nullptr || image == nullptr || width == 0 || height == 0 ||
      !EnsureFxaaResources(device)) {
    ++g_fxaa_failed;
    return false;
  }

  FxaaScratch* scratch = nullptr;
  for (FxaaScratch& slot : g_fxaa.scratch) {
    if (slot.texture && slot.width == width && slot.height == height) {
      scratch = &slot;
      break;
    }
  }
  if (scratch == nullptr) {
    scratch = &g_fxaa.scratch[0];
    for (FxaaScratch& slot : g_fxaa.scratch) {
      if (slot.last_used < scratch->last_used)
        scratch = &slot;
    }
    if (scratch->framebuffer)
      RetireBatch().framebuffers.push_back(std::move(scratch->framebuffer));
    if (scratch->texture)
      RetireBatch().textures.push_back(std::move(scratch->texture));
    scratch->width = scratch->height = 0;
    scratch->texture =
        CreateFrameTarget(device, width, height, kColorFormat);
    scratch->layout = RenderTextureLayout::UNKNOWN;
    if (!scratch->texture) {
      ++g_fxaa_failed;
      return false;
    }
    const RenderTexture* attachment = scratch->texture.get();
    RenderFramebufferDesc fb_desc;
    fb_desc.colorAttachments = &attachment;
    fb_desc.colorAttachmentsCount = 1;
    scratch->framebuffer = device->createFramebuffer(fb_desc);
    if (!scratch->framebuffer) {
      RetireBatch().textures.push_back(std::move(scratch->texture));
      ++g_fxaa_failed;
      return false;
    }
    scratch->width = width;
    scratch->height = height;
  }
  scratch->last_used = ++g_fxaa.uses;

  if (!binding.set || binding.source != image) {
    if (binding.set)
      RetireBatch().sets.push_back(std::move(binding.set));
    RenderDescriptorRange ranges[2];
    binding.set = device->createDescriptorSet(DownscaleSetDesc(ranges));
    if (!binding.set) {
      binding.source = nullptr;
      ++g_fxaa_failed;
      return false;
    }
    binding.set->setTexture(0, image, RenderTextureLayout::SHADER_READ);
    binding.set->setSampler(1, g_downscale.sampler.get());
    binding.source = image;
  }

  Transition(commands, image, layout, RenderBarrierStage::GRAPHICS,
             RenderTextureLayout::SHADER_READ);
  Transition(commands, scratch->texture.get(), scratch->layout, RenderBarrierStage::GRAPHICS,
             RenderTextureLayout::COLOR_WRITE);
  commands->setFramebuffer(nullptr);
  g_bound_framebuffer = nullptr;
  BindFramebuffer(commands, scratch->framebuffer.get());
  commands->setViewports(RenderViewport(0.0f, 0.0f, float(width), float(height)));
  commands->setScissors(RenderRect(0, 0, int32_t(width), int32_t(height)));
  FxaaConstants push;
  push.texel[0] = 1.0f / float(width);
  push.texel[1] = 1.0f / float(height);
  commands->setPipeline(g_fxaa.pipeline.get());
  commands->setGraphicsPipelineLayout(g_fxaa.pipeline_layout.get());
  commands->setGraphicsPushConstants(0, &push, 0, sizeof(push));
  commands->setGraphicsDescriptorSet(binding.set.get(), 0);
  commands->drawInstanced(3, 1, 0, 0);
  commands->setFramebuffer(nullptr);
  g_bound_framebuffer = nullptr;

  Transition(commands, scratch->texture.get(), scratch->layout, RenderBarrierStage::COPY,
             RenderTextureLayout::COPY_SOURCE);
  Transition(commands, image, layout, RenderBarrierStage::COPY, RenderTextureLayout::COPY_DEST);
  commands->copyTexture(image, scratch->texture.get());
  Transition(commands, image, layout, RenderBarrierStage::GRAPHICS,
             RenderTextureLayout::SHADER_READ);
  ++g_fxaa_passes;
  return true;
}

// The depth resolve's own pipeline. Point sampled and built for R32_FLOAT,
// which is what makes it a resolve rather than a filter; see
// depth_resolve.frag.hlsl.
struct DepthResolveResources {
  std::unique_ptr<RenderShader> vertex_shader;
  std::unique_ptr<RenderShader> pixel_shader;
  std::unique_ptr<RenderPipelineLayout> pipeline_layout;
  std::unique_ptr<RenderPipeline> pipeline;
  // The same resolve out of a multisampled depth image, which takes sample 0
  // because depth averaged across an edge is a depth no surface has.
  std::unique_ptr<RenderShader> pixel_shader_ms;
  std::unique_ptr<RenderPipeline> pipeline_ms;
  std::unique_ptr<RenderSampler> sampler;
  bool initialized = false;
  bool failed = false;
};

DepthResolveResources g_depth_resolve;
uint64_t g_depth_resolve_failed = 0;

using DepthResolveConstants = BlitRectConstants;

// The readback crop: the downscale again, but taking a source rectangle, for a
// destination whose image is the window and so carries the world in a margin
// around the guest's own 16:9 frame. Kept apart from the downscale rather than
// folded into it, because the world composite blit shares that pipeline and
// nothing that runs every frame should change to serve a path that only the
// save screenshot reaches.
DepthResolveResources g_crop;
uint64_t g_crop_failed = 0;

bool EnsureCropResources(RenderDevice* device) {
  if (g_crop.initialized)
    return true;
  if (g_crop.failed || device == nullptr)
    return false;

  RenderDescriptorRange ranges[2];
  RenderDescriptorSetDesc set_desc = DownscaleSetDesc(ranges);

  const RenderPushConstantRange push_constants(0, 0, 0, sizeof(BlitRectConstants),
                                               RenderShaderStageFlag::VERTEX);

  RenderPipelineLayoutDesc layout_desc;
  layout_desc.pushConstantRanges = &push_constants;
  layout_desc.pushConstantRangesCount = 1;
  layout_desc.descriptorSetDescs = &set_desc;
  layout_desc.descriptorSetDescsCount = 1;
  layout_desc.allowInputLayout = false;
  g_crop.pipeline_layout = device->createPipelineLayout(layout_desc);

  // The depth resolve's vertex shader, which is the one that takes a source
  // rectangle, with the blit's own pixel shader.
  const RenderShaderFormat shader_format = PlumeShaderFormat();
#ifdef _WIN32
  if (shader_format == RenderShaderFormat::DXIL) {
    g_crop.vertex_shader = device->createShader(
        depthResolveVertBlobDXIL, sizeof(depthResolveVertBlobDXIL), "VSMain", shader_format);
    g_crop.pixel_shader =
        device->createShader(blitFragBlobDXIL, sizeof(blitFragBlobDXIL), "PSMain", shader_format);
  } else
#endif
      if (shader_format == RenderShaderFormat::SPIRV) {
    g_crop.vertex_shader = device->createShader(
        depthResolveVertBlobSPIRV, sizeof(depthResolveVertBlobSPIRV), "VSMain", shader_format);
    g_crop.pixel_shader = device->createShader(blitFragBlobSPIRV, sizeof(blitFragBlobSPIRV),
                                               "PSMain", shader_format);
  }

  if (g_crop.vertex_shader && g_crop.pixel_shader && g_crop.pipeline_layout) {
    RenderGraphicsPipelineDesc pipeline_desc;
    pipeline_desc.pipelineLayout = g_crop.pipeline_layout.get();
    pipeline_desc.vertexShader = g_crop.vertex_shader.get();
    pipeline_desc.pixelShader = g_crop.pixel_shader.get();
    pipeline_desc.renderTargetFormat[0] = kColorFormat;
    pipeline_desc.renderTargetCount = 1;
    pipeline_desc.renderTargetBlend[0] = RenderBlendDesc::Copy();
    pipeline_desc.cullMode = RenderCullMode::NONE;
    pipeline_desc.depthEnabled = false;
    pipeline_desc.depthWriteEnabled = false;
    pipeline_desc.primitiveTopology = RenderPrimitiveTopology::TRIANGLE_LIST;
    g_crop.pipeline = device->createGraphicsPipeline(pipeline_desc);
  }

  if (!g_crop.pipeline) {
    REXLOG_ERROR(
        "native_renderer: could not create the readback crop pipeline, so a CPU readback of the "
        "screen will carry the margin the UI layer draws the world into");
    g_crop.failed = true;
    return false;
  }

  g_crop.initialized = true;
  return true;
}

bool EnsureDepthResolveResources(RenderDevice* device) {
  if (g_depth_resolve.initialized)
    return true;
  if (g_depth_resolve.failed || device == nullptr)
    return false;

  RenderDescriptorRange ranges[2];
  RenderDescriptorSetDesc set_desc = DownscaleSetDesc(ranges);

  const RenderPushConstantRange push_constants(0, 0, 0, sizeof(DepthResolveConstants),
                                               RenderShaderStageFlag::VERTEX);

  RenderPipelineLayoutDesc layout_desc;
  layout_desc.pushConstantRanges = &push_constants;
  layout_desc.pushConstantRangesCount = 1;
  layout_desc.descriptorSetDescs = &set_desc;
  layout_desc.descriptorSetDescsCount = 1;
  layout_desc.allowInputLayout = false;
  g_depth_resolve.pipeline_layout = device->createPipelineLayout(layout_desc);

  const RenderShaderFormat shader_format = PlumeShaderFormat();
#ifdef _WIN32
  if (shader_format == RenderShaderFormat::DXIL) {
    g_depth_resolve.vertex_shader = device->createShader(
        depthResolveVertBlobDXIL, sizeof(depthResolveVertBlobDXIL), "VSMain", shader_format);
    g_depth_resolve.pixel_shader = device->createShader(
        depthResolveFragBlobDXIL, sizeof(depthResolveFragBlobDXIL), "PSMain", shader_format);
    g_depth_resolve.pixel_shader_ms = device->createShader(
        depthResolveMsFragBlobDXIL, sizeof(depthResolveMsFragBlobDXIL), "PSMain", shader_format);
  } else
#endif
      if (shader_format == RenderShaderFormat::SPIRV) {
    g_depth_resolve.vertex_shader = device->createShader(
        depthResolveVertBlobSPIRV, sizeof(depthResolveVertBlobSPIRV), "VSMain", shader_format);
    g_depth_resolve.pixel_shader = device->createShader(
        depthResolveFragBlobSPIRV, sizeof(depthResolveFragBlobSPIRV), "PSMain", shader_format);
    g_depth_resolve.pixel_shader_ms = device->createShader(
        depthResolveMsFragBlobSPIRV, sizeof(depthResolveMsFragBlobSPIRV), "PSMain", shader_format);
  }

  RenderSamplerDesc sampler_desc;
  sampler_desc.minFilter = RenderFilter::NEAREST;
  sampler_desc.magFilter = RenderFilter::NEAREST;
  sampler_desc.mipmapMode = RenderMipmapMode::NEAREST;
  sampler_desc.addressU = RenderTextureAddressMode::CLAMP;
  sampler_desc.addressV = RenderTextureAddressMode::CLAMP;
  sampler_desc.addressW = RenderTextureAddressMode::CLAMP;
  g_depth_resolve.sampler = device->createSampler(sampler_desc);

  if (g_depth_resolve.vertex_shader && g_depth_resolve.pixel_shader &&
      g_depth_resolve.pipeline_layout) {
    RenderGraphicsPipelineDesc pipeline_desc;
    pipeline_desc.pipelineLayout = g_depth_resolve.pipeline_layout.get();
    pipeline_desc.vertexShader = g_depth_resolve.vertex_shader.get();
    pipeline_desc.pixelShader = g_depth_resolve.pixel_shader.get();
    pipeline_desc.renderTargetFormat[0] = RenderFormat::R32_FLOAT;
    pipeline_desc.renderTargetCount = 1;
    pipeline_desc.renderTargetBlend[0] = RenderBlendDesc::Copy();
    pipeline_desc.cullMode = RenderCullMode::NONE;
    pipeline_desc.depthEnabled = false;
    pipeline_desc.depthWriteEnabled = false;
    pipeline_desc.primitiveTopology = RenderPrimitiveTopology::TRIANGLE_LIST;
    g_depth_resolve.pipeline = device->createGraphicsPipeline(pipeline_desc);
    if (g_depth_resolve.pixel_shader_ms) {
      pipeline_desc.pixelShader = g_depth_resolve.pixel_shader_ms.get();
      g_depth_resolve.pipeline_ms = device->createGraphicsPipeline(pipeline_desc);
    }
  }

  if (!g_depth_resolve.pipeline || !g_depth_resolve.sampler) {
    REXLOG_ERROR(
        "native_renderer: could not create the depth resolve pipeline, so nothing that reads the "
        "resolved depth (the outline pass, for one) will see anything");
    g_depth_resolve.failed = true;
    return false;
  }

  g_depth_resolve.initialized = true;
  return true;
}

// Resolve `target`'s depth into `destination`, `box` of the source landing at
// (place_x, place_y). All in host pixels, both images at the same scale, which
// is what the caller has already established.
bool DepthResolveDraw(RenderCommandList* commands, GuestTarget* target,
                      ResolvedTexture* destination, const RenderBox& box, int32_t place_x,
                      int32_t place_y) {
  RenderDevice* device = PlumeDevice();
  if (device == nullptr || !EnsureDepthResolveResources(device) ||
      (target->samples > 1 && !g_depth_resolve.pipeline_ms)) {
    ++g_depth_resolve_failed;
    return false;
  }

  if (!destination->depth_framebuffer) {
    const RenderTexture* attachment = destination->texture.get();
    RenderFramebufferDesc fb_desc;
    fb_desc.colorAttachments = &attachment;
    fb_desc.colorAttachmentsCount = 1;
    destination->depth_framebuffer = device->createFramebuffer(fb_desc);
    if (!destination->depth_framebuffer) {
      ++g_depth_resolve_failed;
      return false;
    }
  }
  if (!destination->depth_set || destination->depth_set_source != target->texture.get()) {
    if (destination->depth_set)
      RetireBatch().sets.push_back(std::move(destination->depth_set));
    RenderDescriptorRange ranges[2];
    RenderDescriptorSetDesc set_desc = DownscaleSetDesc(ranges);
    destination->depth_set = device->createDescriptorSet(set_desc);
    if (!destination->depth_set) {
      ++g_depth_resolve_failed;
      return false;
    }
    // An explicit view, not the default one. The depth image's own format is
    // typeless underneath (R32G8X24 for D32_FLOAT_S8_UINT), and a null SRV
    // description asks the driver to infer a view from a typeless resource,
    // which is what removed the device here. Naming the format sends it through
    // Plume's toDXGITextureView, which specialises it to the depth plane.
    destination->depth_source_view =
        target->texture->createTextureView(RenderTextureViewDesc::Texture2D(kDepthFormat));
    if (!destination->depth_source_view) {
      destination->depth_set.reset();
      ++g_depth_resolve_failed;
      return false;
    }
    destination->depth_set->setTexture(0, target->texture.get(), RenderTextureLayout::SHADER_READ,
                                       destination->depth_source_view.get());
    destination->depth_set->setSampler(1, g_depth_resolve.sampler.get());
    destination->depth_set_source = target->texture.get();
  }

  // Before the framebuffer is bound, as in DownscaleToReadbackSource: a barrier
  // inside a render pass ends it on Plume's Vulkan backend.
  Transition(commands, target->texture.get(), target->layout, RenderBarrierStage::GRAPHICS,
             RenderTextureLayout::SHADER_READ);
  Transition(commands, destination->texture.get(), destination->layout,
             RenderBarrierStage::GRAPHICS, RenderTextureLayout::COLOR_WRITE);

  BindFramebuffer(commands, destination->depth_framebuffer.get());

  // The viewport is the destination rectangle, so the covering triangle is
  // clipped to exactly the region the copy would have written, and the push
  // constants map that region back onto the source rectangle.
  const float dest_w = float(box.right - box.left);
  const float dest_h = float(box.bottom - box.top);
  commands->setViewports(RenderViewport(float(place_x), float(place_y), dest_w, dest_h));
  commands->setScissors(RenderRect(place_x, place_y, place_x + int32_t(dest_w),
                                   place_y + int32_t(dest_h)));

  const float source_w = float(target->host_width);
  const float source_h = float(target->host_height);
  if (source_w <= 0.0f || source_h <= 0.0f) {
    ++g_depth_resolve_failed;
    return false;
  }
  DepthResolveConstants push;
  push.uv_scale[0] = dest_w / source_w;
  push.uv_scale[1] = dest_h / source_h;
  push.uv_offset[0] = float(box.left) / source_w;
  push.uv_offset[1] = float(box.top) / source_h;

  commands->setPipeline(target->samples > 1 ? g_depth_resolve.pipeline_ms.get()
                                             : g_depth_resolve.pipeline.get());
  commands->setGraphicsPipelineLayout(g_depth_resolve.pipeline_layout.get());
  commands->setGraphicsPushConstants(0, &push, 0, sizeof(push));
  commands->setGraphicsDescriptorSet(destination->depth_set.get(), 0);
  commands->drawInstanced(3, 1, 0, 0);
  return true;
}

// The same resolve as two buffer copies. D32_FLOAT_S8_UINT and R32_FLOAT are
// not image copy compatible, but the depth plane alone is buffer copy
// compatible with R32_FLOAT, so the box goes out to a buffer and back in.
// Preferred on Vulkan: on Adreno, a fullscreen draw of ours right before a
// guest draw that reads its output has produced fragments the guest draw never
// asked for (the world composite was one, and the death sequence's depth edge
// pass looked the same), and a copy has never done so.
bool DepthResolveCopy(RenderCommandList* commands, GuestTarget* target,
                      ResolvedTexture* destination, const RenderBox& box, int32_t place_x,
                      int32_t place_y) {
  RenderDevice* device = PlumeDevice();
  if (device == nullptr) {
    ++g_depth_resolve_failed;
    return false;
  }
  const uint32_t width = uint32_t(box.right - box.left);
  const uint32_t height = uint32_t(box.bottom - box.top);
  const uint64_t bytes = uint64_t(width) * height * 4;
  if (!destination->depth_staging || destination->depth_staging_bytes < bytes) {
    if (destination->depth_staging)
      RetireBatch().buffers.push_back(std::move(destination->depth_staging));
    destination->depth_staging = device->createBuffer(RenderBufferDesc::DefaultBuffer(bytes));
    if (!destination->depth_staging) {
      ++g_depth_resolve_failed;
      return false;
    }
    destination->depth_staging_bytes = bytes;
  }

  Transition(commands, target->texture.get(), target->layout, RenderBarrierStage::COPY,
             RenderTextureLayout::COPY_SOURCE);
  Transition(commands, destination->texture.get(), destination->layout, RenderBarrierStage::COPY,
             RenderTextureLayout::COPY_DEST);

  // Plume takes a buffer barrier's source stage from the stage the buffer was
  // last barriered for, so the write has to be announced as a copy stage use
  // before it happens for the barrier after it to wait on it.
  const RenderTextureCopyLocation staging = RenderTextureCopyLocation::PlacedFootprint(
      destination->depth_staging.get(), RenderFormat::R32_FLOAT, width, height, 1, width);
  commands->barriers(RenderBarrierStage::COPY,
                     RenderBufferBarrier(destination->depth_staging.get(),
                                         RenderBufferAccess::WRITE));
  commands->copyTextureRegion(staging, RenderTextureCopyLocation::Subresource(target->texture.get()),
                              0, 0, 0, &box);
  commands->barriers(RenderBarrierStage::COPY,
                     RenderBufferBarrier(destination->depth_staging.get(),
                                         RenderBufferAccess::READ));
  commands->copyTextureRegion(RenderTextureCopyLocation::Subresource(destination->texture.get()),
                              staging, uint32_t(place_x), uint32_t(place_y), 0, nullptr);
  return true;
}

bool DownscaleToReadbackSource(RenderCommandList* commands, ResolvedTexture* destination) {
  RenderDevice* device = PlumeDevice();
  if (device == nullptr || !EnsureDownscaleResources(device)) {
    ++g_readback_downscale_failed;
    return false;
  }

  if (!destination->readback_source) {
    destination->readback_source = device->createTexture(
        RenderTextureDesc::ColorTarget(destination->width, destination->height, kColorFormat));
    if (!destination->readback_source) {
      ++g_readback_downscale_failed;
      return false;
    }

    const RenderTexture* attachment = destination->readback_source.get();
    RenderFramebufferDesc fb_desc;
    fb_desc.colorAttachments = &attachment;
    fb_desc.colorAttachmentsCount = 1;
    destination->readback_framebuffer = device->createFramebuffer(fb_desc);

    // One set per destination, written once and never rewritten, because a set
    // is a pointer into a heap that the command list reads at execute time
    // during GPU execution). It only ever points at this destination's own
    // image, so there is nothing to rebind.
    RenderDescriptorRange ranges[2];
    RenderDescriptorSetDesc set_desc = DownscaleSetDesc(ranges);
    destination->readback_set = device->createDescriptorSet(set_desc);
    if (!destination->readback_framebuffer || !destination->readback_set) {
      destination->readback_source.reset();
      destination->readback_framebuffer.reset();
      destination->readback_set.reset();
      ++g_readback_downscale_failed;
      return false;
    }
    destination->readback_set->setTexture(0, destination->texture.get(),
                                          RenderTextureLayout::SHADER_READ);
    destination->readback_set->setSampler(1, g_downscale.sampler.get());
  }

  // Both barriers before the framebuffer is bound: Plume's Vulkan backend ends
  // the active render pass around a barrier issued inside one.
  Transition(commands, destination->texture.get(), destination->layout,
             RenderBarrierStage::GRAPHICS, RenderTextureLayout::SHADER_READ);
  Transition(commands, destination->readback_source.get(), destination->readback_source_layout,
             RenderBarrierStage::GRAPHICS, RenderTextureLayout::COLOR_WRITE);

  BindFramebuffer(commands, destination->readback_framebuffer.get());
  const float width = float(destination->width);
  const float height = float(destination->height);
  commands->setViewports(RenderViewport(0.0f, 0.0f, width, height));
  commands->setScissors(RenderRect(0, 0, int32_t(destination->width), int32_t(destination->height)));
  // Only the guest's own rectangle, so what the CPU reads back is framed the way
  // the guest expects however much of the window the world has spread into
  // around it. Without a margin there is nothing to crop and this is the plain
  // downscale, which is the path every title and every window size takes.
  const bool crop = destination->offset_x != 0 || destination->offset_y != 0;
  if (crop && EnsureCropResources(device)) {
    const float image_w = float(destination->image_width);
    const float image_h = float(destination->image_height);
    BlitRectConstants push;
    push.uv_scale[0] = (image_w - 2.0f * float(destination->offset_x)) / image_w;
    push.uv_scale[1] = (image_h - 2.0f * float(destination->offset_y)) / image_h;
    push.uv_offset[0] = float(destination->offset_x) / image_w;
    push.uv_offset[1] = float(destination->offset_y) / image_h;
    commands->setPipeline(g_crop.pipeline.get());
    commands->setGraphicsPipelineLayout(g_crop.pipeline_layout.get());
    commands->setGraphicsPushConstants(0, &push, 0, sizeof(push));
  } else {
    if (crop)
      ++g_crop_failed;
    commands->setPipeline(g_downscale.pipeline.get());
    commands->setGraphicsPipelineLayout(g_downscale.pipeline_layout.get());
  }
  commands->setGraphicsDescriptorSet(destination->readback_set.get(), 0);
  commands->drawInstanced(3, 1, 0, 0);
  return true;
}


// Keep the guest's own copy of a resolve destination up to date.
//
// In order: the buffer's current contents, which the GPU filled during a
// previous frame since the present waits on its fence, are offered to the
// readback layer, which decides whether the guest ever reads them and writes
// guest memory if so. Then this frame's copy is recorded over them.
//
// `box` is the region of the destination image the resolve just wrote, in the
// guest's own coordinates rather than the supersampled image's, so a title that
// resolves the screen in bands accumulates the bands into one buffer exactly as
// it accumulates them into one texture.
void ReadbackRecordCopy(RenderCommandList* commands, ResolvedTexture* destination,
                        const TextureFetch& dest_fetch, uint8_t* memory_base,
                        const RenderBox& box) {
  if (!ReadbackEnabled() || destination->width == 0 || destination->height == 0)
    return;

  // Most of what a readback costs per resolve is spent here, on destinations
  // nothing ever reads. See ReadbackPlanCopy.
  const ReadbackCopyPlan plan = ReadbackPlanCopy(dest_fetch);
  if (plan == ReadbackCopyPlan::kSkip)
    return;

  // One publisher per guest address. Both layers resolve into the same address,
  // and ReadbackPublish is keyed on that address, so two of them would hand the
  // readback layer a different pointer every frame; the arming cache would stop
  // recognising it and re-protect the pages every frame, which is a measured
  // 1.7 ms (see ResolvedTexture::readback). The composite wins because it is the
  // image with the UI in it, which is what the save screenshot is of.
  if (destination->layer != GuestLayer::kComposite) {
    for (auto& other : g_resolved) {
      if (other->address == destination->address && other->layer == GuestLayer::kComposite)
        return;
    }
  }

  if (!destination->readback) {
    RenderDevice* device = PlumeDevice();
    if (device == nullptr)
      return;
    destination->readback_row_bytes = AlignUp(destination->width * 4, kReadbackRowAlignment);
    const uint64_t bytes = uint64_t(destination->readback_row_bytes) * destination->height;
    destination->readback = device->createBuffer(RenderBufferDesc::ReadbackBuffer(bytes));
    if (!destination->readback)
      return;
    destination->readback_mapped = static_cast<uint8_t*>(destination->readback->map());
    if (destination->readback_mapped == nullptr) {
      destination->readback.reset();
      return;
    }
  }

  // Published even on the very first resolve into this destination, when the
  // buffer holds nothing yet. That case is the save screenshot: a destination
  // resolved once and read by the guest in the same frame. Registering it here
  // is what arms its pages, and the copy being this frame's is what tells the
  // readback layer that answering a read means making the GPU catch up first.
  if (destination->published_frame != g_frame) {
    destination->published_frame = g_frame;
    ReadbackPublish(memory_base, dest_fetch, destination->readback_mapped,
                    destination->readback_row_bytes, destination->height,
                    plan == ReadbackCopyPlan::kCopy, g_frame);
  }
  if (plan != ReadbackCopyPlan::kCopy)
    return;

  // What the guest's buffer is filled from. At scale 1 that is the destination
  // image itself; above it, a guest-sized downscale of it, because the buffer's
  // pitch and extent are the guest's and a copy cannot rescale.
  RenderTexture* source = destination->texture.get();
  RenderTextureLayout* source_layout = &destination->layout;
  if (!SameExtent(destination->image_width, destination->image_height, destination->width,
                  destination->height)) {
    if (!DownscaleToReadbackSource(commands, destination))
      return;
    source = destination->readback_source.get();
    source_layout = &destination->readback_source_layout;
  }

  // Never past the buffer: an out of bounds copy is a device hang, not a clamp.
  const RenderBox clamped(box.left, box.top, std::min(box.right, int32_t(destination->width)),
                          std::min(box.bottom, int32_t(destination->height)));
  if (clamped.right <= clamped.left || clamped.bottom <= clamped.top)
    return;
  Transition(commands, source, *source_layout, RenderBarrierStage::COPY,
             RenderTextureLayout::COPY_SOURCE);
  commands->copyTextureRegion(
      RenderTextureCopyLocation::PlacedFootprint(destination->readback.get(), kColorFormat,
                                                 destination->width, destination->height, 1,
                                                 destination->readback_row_bytes / 4),
      RenderTextureCopyLocation::Subresource(source), uint32_t(clamped.left),
      uint32_t(clamped.top), 0, &clamped);
}

GuestTarget* AcquireTarget(const Surface& surface, bool depth, GuestLayer layer) {
  // The host image covers the whole screen, not the band the EDRAM surface
  // holds; see GuestTarget::host_height. Before BeginTiling has ever run the
  // extent is zero and the surface is all there is to go on, which is correct
  // for a title that is not tiling.
  // Only a surface that is plausibly a *band of this tiling setup* is grown: the
  // widths have to agree and the surface has to be the shorter one. A target
  // that is neither, a small off screen one say, keeps its own size, which
  // matters because otherwise every render target in the title would be
  // inflated to the size of the screen.
  uint32_t extent_width = 0;
  uint32_t extent_height = 0;
  D3DTilingExtent(&extent_width, &extent_height);

  uint32_t host_width = surface.width;
  uint32_t host_height = surface.height;
  if (extent_width == surface.width && extent_height > surface.height)
    host_height = extent_height;

  // Supersampling applies only to surfaces that are a *resolution* rather than
  // a fixed-size buffer. The water simulation's 64x64 ping-pong pair is
  // addressed in texels by shaders with the extent baked in (see the ripple
  // probe below), so growing it reads its own neighbourhood at the wrong
  // stride.
  //
  // The test is area against the tiling extent, the only thing that separates
  // the two groups in this title. Matching the extent width exactly (what the
  // banding logic above wants) misses the 720x720 surface the game renders
  // scenes into at tile 0, which resolves into the same 1280x720 destination as
  // the 2x screen target.
  //
  // At a 1280x720 extent (area 921600):
  //   scaled:     1280x720 (screen), 1280x384 (the 2x MSAA band), 720x720
  //   left alone: 640x360, 320x160, 256x256, 64x64
  // The gap between 720x720 (518400) and 640x360 (230400) is wide, so a third of
  // the extent's area sits comfortably in it.
  //
  // Colour and depth stay in step because a depth surface carries the same
  // dimensions as its colour surface; a rule keyed on the EDRAM tile would trip
  // the attachment mismatch check.
  const uint64_t extent_area = uint64_t(extent_width) * extent_height;
  const uint64_t surface_area = uint64_t(surface.width) * surface.height;
  const bool is_resolution = extent_area != 0 && surface_area * 3 >= extent_area;
  const bool window_sized = is_resolution && g_render_extent_width != 0;
  float scale_x = 1.0f;
  float scale_y = 1.0f;
  if (is_resolution) {
    // Against the *tiling extent* rather than against this surface's own size,
    // so every resolution surface in the frame shares one pair of factors. The
    // 720x720 scene surface and the 1280x384 screen band resolve into the same
    // 1280x720 destinations, and factors derived per surface would have them ask
    // that destination for two different sizes and rebuild it against each
    // other forever.
    // The composite layer is the window's own size: the render scale is a 3D
    // performance setting, so resampling the UI by it is exactly what this
    // split exists to stop.
    const bool composite = layer == GuestLayer::kComposite;
    const uint32_t want_width = composite ? g_composite_extent_width : g_render_extent_width;
    const uint32_t want_height = composite ? g_composite_extent_height : g_render_extent_height;
    if (want_width != 0 && want_height != 0) {
      if (composite) {
        // Uniform, so the UI never distorts: it is drawn into the largest 16:9
        // rectangle that fits in the window rather than stretched across it.
        // The image stays the window's own size, and the margins are where the
        // world shows through.
        const double fit = std::min(double(want_width) / double(extent_width),
                                    double(want_height) / double(extent_height));
        scale_x = scale_y = float(fit);
      } else {
        scale_x = float(double(want_width) / double(extent_width));
        scale_y = float(double(want_height) / double(extent_height));
      }
    } else {
      scale_x = scale_y = NativeRenderScaleAtBoot();
    }
  }
  // The surface's own size at this layer's scale: what the guest's pixels
  // occupy, before any margin around them.
  const uint32_t guest_width = host_width;
  const uint32_t guest_height = host_height;
  const uint32_t content_width = ScaleExtent(host_width, scale_x);
  const uint32_t content_height = ScaleExtent(host_height, scale_y);
  int32_t offset_x = 0;
  int32_t offset_y = 0;
  host_width = content_width;
  host_height = content_height;
  // A composite surface that spans the tiling extent is the screen, so its host
  // image is the window and the guest's content is centred in it. One that does
  // not span it is some smaller buffer and keeps its own size.
  if (layer == GuestLayer::kComposite && g_composite_extent_width != 0 &&
      surface.width == extent_width) {
    if (g_composite_extent_width > content_width) {
      offset_x = int32_t(g_composite_extent_width - content_width) / 2;
      host_width = g_composite_extent_width;
    }
    if (g_composite_extent_height > content_height) {
      offset_y = int32_t(g_composite_extent_height - content_height) / 2;
      host_height = g_composite_extent_height;
    }
  }

  // Only the world layer: the UI layer is drawn at the window's own size, and a
  // single sampled image there is what lets the world be copied into it.
  const uint32_t samples =
      surface.msaa != 0 && layer == GuestLayer::kWorld ? TargetSamples() : 1;

  for (auto& candidate : g_targets) {
    if (candidate->base_tile == surface.base_tile && candidate->width == surface.width &&
        candidate->height == surface.height && candidate->msaa == surface.msaa &&
        candidate->samples == samples &&
        candidate->depth == depth && candidate->layer == layer &&
        candidate->window_sized == window_sized &&
        candidate->host_width == host_width && candidate->host_height == host_height) {
      return candidate.get();
    }
  }

  RenderDevice* device = PlumeDevice();
  if (device == nullptr)
    return nullptr;

  auto target = std::make_unique<GuestTarget>();
  target->base_tile = surface.base_tile;
  target->tiles = surface.edram_tiles;
  target->width = surface.width;
  target->height = surface.height;
  target->msaa = surface.msaa;
  target->samples = samples;
  target->guest_format = surface.format;
  target->depth = depth;
  target->host_width = host_width;
  target->host_height = host_height;
  target->scale_x = scale_x;
  target->scale_y = scale_y;
  target->offset_x = offset_x;
  target->offset_y = offset_y;
  target->content_width = content_width;
  target->content_height = content_height;
  target->guest_width = guest_width;
  target->guest_height = guest_height;
  target->layer = layer;
  target->window_sized = window_sized;
  target->resolution = is_resolution;

  target->texture = CreateFrameTarget(device, host_width, host_height,
                                      depth ? kDepthFormat : kColorFormat, samples);
  if (!target->texture)
    return nullptr;

  REXLOG_DEBUG(
      "native_renderer: host {} {} target for EDRAM tile {}: {}x{} for a {}x{} guest surface, msaa "
      "{} ({} host samples, guest format 0x{:X})",
      layer == GuestLayer::kComposite ? "composite" : "world", depth ? "depth" : "colour",
      surface.base_tile, host_width, host_height, surface.width, surface.height, surface.msaa,
      samples, surface.format);

  g_targets.push_back(std::move(target));
  RippleNoteTargetCreated(g_targets.back().get());
  return g_targets.back().get();
}

RenderFramebuffer* AcquireFramebuffer(GuestTarget* color, GuestTarget* depth) {
  // Plume sizes a framebuffer from its colour attachment and never checks that
  // the depth attachment matches, so a mismatched pair builds happily and then
  // draws off the end of the smaller one. Refusing here turns that into a
  // dropped draw with a reason, which is the difference between a bug that is
  // findable and one that removes the device.
  if (color != nullptr && depth != nullptr &&
      (color->host_width != depth->host_width || color->host_height != depth->host_height ||
       color->samples != depth->samples)) {
    if (g_attachment_mismatch_reported < 8) {
      ++g_attachment_mismatch_reported;
      REXLOG_WARN(
          "native_renderer: colour target is {}x{} at {} samples but depth is {}x{} at {}; "
          "dropping the depth attachment",
          color->host_width, color->host_height, color->samples, depth->host_width,
          depth->host_height, depth->samples);
    }
    ++g_attachment_mismatch;
    depth = nullptr;
  }

  const RenderTexture* color_texture = color ? color->texture.get() : nullptr;
  const RenderTexture* depth_texture = depth ? depth->texture.get() : nullptr;
  if (color_texture == nullptr && depth_texture == nullptr)
    return nullptr;

  for (const auto& entry : g_framebuffers) {
    if (entry.color == color_texture && entry.depth == depth_texture)
      return entry.framebuffer.get();
  }

  RenderDevice* device = PlumeDevice();
  if (device == nullptr)
    return nullptr;

  RenderFramebufferDesc desc;
  desc.colorAttachments = color_texture ? &color_texture : nullptr;
  desc.colorAttachmentsCount = color_texture ? 1 : 0;
  desc.depthAttachment = depth_texture;

  FramebufferEntry entry;
  entry.color = color_texture;
  entry.depth = depth_texture;
  entry.framebuffer = device->createFramebuffer(desc);
  if (!entry.framebuffer)
    return nullptr;

  // A framebuffer over a retired target must die with that target, not in a
  // later batch: caching it here would keep it past the batch that frees the
  // textures, and Plume's Vulkan framebuffer dereferences its depth attachment
  // on destruction.
  const GuestTarget* retired = color && color->retired ? color : depth && depth->retired ? depth : nullptr;
  if (retired != nullptr) {
    RetiredBatch* batch = nullptr;
    for (RetiredBatch& candidate : g_retired) {
      if (candidate.frame == retired->retired_frame)
        batch = &candidate;
    }
    if (batch == nullptr)
      batch = &RetireBatch();
    batch->framebuffers.push_back(std::move(entry.framebuffer));
    return batch->framebuffers.back().get();
  }

  g_framebuffers.push_back(std::move(entry));
  return g_framebuffers.back().framebuffer.get();
}

// Do two targets stand for overlapping EDRAM?
//
// The console has one EDRAM, and the title uses the same tiles under two
// different surface descriptions in a single frame: a 1280x720 single sampled
// colour surface at tile 0 with its depth at tile 720, and a 1280x384 2x
// multisampled one, also at tile 0, whose depth is at tile 768. Both are the
// same bytes on hardware; here they are separate host images, because the size
// and sample count have to be part of a target's identity for anything else to
// work.
bool TargetsOverlap(const GuestTarget& a, const GuestTarget& b) {
  // A footprint of zero means the surface decode did not give one, in which case
  // the only honest answer is the exact same base.
  if (a.tiles == 0 || b.tiles == 0)
    return a.base_tile == b.base_tile;
  return a.base_tile < b.base_tile + b.tiles && b.base_tile < a.base_tile + a.tiles;
}

// Clear one (colour, depth) pair. Split out of FrameClear because the same
// clear has to be applied to more than one host image; see FrameClear.
bool ClearTargets(RenderCommandList* commands, GuestTarget* color, GuestTarget* depth,
                  uint32_t argb, bool clear_depth, bool clear_stencil, float z, uint32_t stencil,
                  uint32_t* out_width, uint32_t* out_height) {
  if (color) {
    Transition(commands, color->texture.get(), color->layout, RenderBarrierStage::GRAPHICS,
               RenderTextureLayout::COLOR_WRITE);
  }
  if (depth) {
    Transition(commands, depth->texture.get(), depth->layout, RenderBarrierStage::GRAPHICS,
               RenderTextureLayout::DEPTH_WRITE);
  }

  RenderFramebuffer* framebuffer = AcquireFramebuffer(color, depth);
  if (framebuffer == nullptr)
    return false;
  BindFramebuffer(commands, framebuffer);

  const uint32_t width = framebuffer->getWidth();
  const uint32_t height = framebuffer->getHeight();
  commands->setViewports(RenderViewport(0.0f, 0.0f, float(width), float(height)));
  commands->setScissors(RenderRect(0, 0, int32_t(width), int32_t(height)));

  if (color) {
    // D3DCOLOR is packed ARGB, most significant byte first.
    const float a = float((argb >> 24) & 0xFFu) / 255.0f;
    const float r = float((argb >> 16) & 0xFFu) / 255.0f;
    const float g = float((argb >> 8) & 0xFFu) / 255.0f;
    const float b = float(argb & 0xFFu) / 255.0f;
    commands->clearColor(0, RenderColor(r, g, b, a));
  }
  // Both aspects, as the guest asked. Naming an aspect the image does not have
  // is what made this pass `false` while depth was D32_FLOAT: desktop drivers
  // dropped the extra bit, Adreno dropped the whole clear, and depth stayed at
  // zero so every 3D fragment failed the depth test.
  static_assert(kDepthFormat == RenderFormat::D32_FLOAT_S8_UINT,
                "the clear below names both aspects");
  if (depth && (clear_depth || clear_stencil))
    commands->clearDepthStencil(clear_depth, clear_stencil, z, stencil);

  if (out_width != nullptr)
    *out_width = width;
  if (out_height != nullptr)
    *out_height = height;
  return true;
}

// --- The ripple probe ---
//
// The water's height field is a 64x64 ping-pong pair that the guest clears,
// renders into and resolves every frame. The probe records whether one guest
// address keeps one host image: whether the clear, the draw target, the
// resolve destination and the later bind are the same image, and whether it is
// the same one from frame to frame.
//
// Every event on a surface of exactly ES_RIPPLE_SIZE (default 64) square is
// recorded in order, and one line per frame is logged. Host textures get small
// ids on first sight, since what matters is whether an id alternates; the
// pointer is logged once, when the id is handed out.
//
// Off unless ES_RIPPLE_PROBE is set; its value is how many frames to log
// (default 120), following the ES_DUMP_PS convention.
uint32_t RippleProbeFrames() {
  static const uint32_t frames = [] {
    const char* value = std::getenv("ES_RIPPLE_PROBE");
    if (value == nullptr)
      return 0u;
    const int parsed = std::atoi(value);
    return parsed > 0 ? uint32_t(parsed) : 120u;
  }();
  return frames;
}

uint32_t RippleProbeExtent() {
  static const uint32_t extent = [] {
    const char* value = std::getenv("ES_RIPPLE_SIZE");
    const int parsed = value != nullptr ? std::atoi(value) : 0;
    return parsed > 0 ? uint32_t(parsed) : 64u;
  }();
  return extent;
}

uint32_t g_ripple_frames_logged = 0;
std::string g_ripple_line;
uint32_t g_ripple_events = 0;
const GuestTarget* g_ripple_last_target = nullptr;
std::vector<const void*> g_ripple_texture_ids;

// A frame's worth of events. High enough that the ripple traffic never reaches
// it, low enough that a mistake in the filter cannot fill the log.
constexpr uint32_t kMaxRippleEvents = 64;

bool RippleProbeActive() { return g_ripple_frames_logged < RippleProbeFrames(); }

bool RippleProbeWatches(uint32_t width, uint32_t height) {
  const uint32_t extent = RippleProbeExtent();
  return width == extent && height == extent;
}

int RippleTextureId(const void* texture) {
  if (texture == nullptr)
    return -1;
  for (size_t i = 0; i < g_ripple_texture_ids.size(); ++i) {
    if (g_ripple_texture_ids[i] == texture)
      return int(i);
  }
  g_ripple_texture_ids.push_back(texture);
  const int id = int(g_ripple_texture_ids.size()) - 1;
  REXLOG_WARN("native_renderer: ripple probe host texture T{} is {:016X}", id, uintptr_t(texture));
  return id;
}

void RippleAppend(const char* text) {
  if (g_ripple_events >= kMaxRippleEvents)
    return;
  ++g_ripple_events;
  g_ripple_line += " | ";
  g_ripple_line += text;
}

void RippleNoteTargetCreated(const GuestTarget* target) {
  if (!RippleProbeActive() || target == nullptr)
    return;
  if (!RippleProbeWatches(target->host_width, target->host_height))
    return;
  char text[192];
  std::snprintf(text, sizeof(text), "new-%s-target tile=%u T%d %ux%u msaa=%u fmt=0x%X",
                target->depth ? "depth" : "colour", target->base_tile,
                RippleTextureId(target->texture.get()), target->width, target->height,
                target->msaa, target->guest_format);
  RippleAppend(text);
}

void RippleNoteClear(const GuestTarget* target, bool aliased, uint32_t argb) {
  if (!RippleProbeActive() || target == nullptr)
    return;
  if (!RippleProbeWatches(target->host_width, target->host_height))
    return;
  char text[192];
  std::snprintf(text, sizeof(text), "%s tile=%u T%d argb=%08X", aliased ? "alias-clear" : "clear",
                target->base_tile, RippleTextureId(target->texture.get()), argb);
  RippleAppend(text);
}

// Noted only when it changes, because this runs per draw.
void RippleNoteDrawTarget(const GuestTarget* target) {
  if (!RippleProbeActive() || target == nullptr || target == g_ripple_last_target)
    return;
  g_ripple_last_target = target;
  if (!RippleProbeWatches(target->host_width, target->host_height))
    return;
  char text[192];
  std::snprintf(text, sizeof(text), "draw-into tile=%u T%d", target->base_tile,
                RippleTextureId(target->texture.get()));
  RippleAppend(text);
}

void RippleNoteResolve(const GuestTarget* source, const ResolvedTexture* destination,
                       bool created) {
  if (!RippleProbeActive() || source == nullptr || destination == nullptr)
    return;
  if (!RippleProbeWatches(destination->width, destination->height))
    return;
  char text[192];
  std::snprintf(text, sizeof(text), "resolve tile=%u T%d -> 0x%08X T%d%s", source->base_tile,
                RippleTextureId(source->texture.get()), destination->address,
                RippleTextureId(destination->texture.get()), created ? " (new)" : "");
  RippleAppend(text);
}

// `destination` is null for a bind that found nothing, which is the interesting
// case: the address falls through to the texture mirror and is decoded out of
// guest memory as if it were an asset.
void RippleNoteBind(uint32_t address, uint32_t width, uint32_t height,
                    const ResolvedTexture* destination, bool extent_mismatch) {
  if (!RippleProbeActive())
    return;
  if (!RippleProbeWatches(width, height))
    return;
  char text[192];
  if (destination != nullptr) {
    std::snprintf(text, sizeof(text), "bind 0x%08X -> T%d", address,
                  RippleTextureId(destination->texture.get()));
  } else {
    std::snprintf(text, sizeof(text), "bind 0x%08X -> %s", address,
                  extent_mismatch ? "EXTENT MISMATCH" : "MISS");
  }
  RippleAppend(text);
}

// F11: capture two consecutive frames.
//
// RenderDoc's own F12 takes one frame per press, which cannot show a frame to
// frame alternation. TriggerMultiFrameCapture needs API 1.1.0 and the SDK's
// renderdoc_app.h stops at 1.0.1, so this brackets two frames with
// StartFrameCapture/EndFrameCapture (both in 1.0.0), producing one .rdc that
// holds two frames.
//
// It runs at the present, so the capture opens on the frame after the one the
// key was pressed during and closes two presents later.
//
// RenderDoc injects renderdoc.dll before the process starts, so
// GetModuleHandle is enough and nothing is loaded: outside RenderDoc the handle
// is null and the key does nothing.
void PollCaptureKey() {
#ifdef _WIN32
  static RENDERDOC_API_1_0_0* api = [] () -> RENDERDOC_API_1_0_0* {
    HMODULE module = GetModuleHandleA("renderdoc.dll");
    if (module == nullptr)
      return nullptr;
    auto get_api = reinterpret_cast<pRENDERDOC_GetAPI>(GetProcAddress(module, "RENDERDOC_GetAPI"));
    if (get_api == nullptr)
      return nullptr;
    RENDERDOC_API_1_0_0* found = nullptr;
    if (get_api(eRENDERDOC_API_Version_1_0_0, reinterpret_cast<void**>(&found)) != 1)
      return nullptr;
    REXLOG_DEBUG("native_renderer: RenderDoc in-application API ready, F11 captures two frames");
    return found;
  }();
  if (api == nullptr)
    return;

  // Counts presents left in an open capture; 0 means no capture is running.
  static int frames_remaining = 0;
  if (frames_remaining > 0) {
    if (--frames_remaining == 0) {
      const uint32_t ok = api->EndFrameCapture(nullptr, nullptr);
      REXLOG_WARN("native_renderer: F11 capture closed ({})", ok ? "written" : "FAILED");
    }
    return;
  }

  // Edge triggered. GetAsyncKeyState's low bit is unreliable when something
  // else polls the same key, so the previous state is tracked here instead;
  // without this a single press would retrigger on every frame it is held.
  const bool down = (GetAsyncKeyState(VK_F11) & 0x8000) != 0;
  static bool was_down = false;
  const bool pressed = down && !was_down;
  was_down = down;
  if (!pressed)
    return;

  api->StartFrameCapture(nullptr, nullptr);
  frames_remaining = 2;
  REXLOG_WARN("native_renderer: F11 pressed, capturing the next 2 frames");
#endif
}

void RippleProbeFlush() {
  if (!RippleProbeActive())
    return;
  ++g_ripple_frames_logged;
  REXLOG_WARN("native_renderer: ripple probe frame {}{}", g_ripple_frames_logged,
              g_ripple_line.empty() ? std::string(" | no 64x64 traffic") : g_ripple_line);
  g_ripple_line.clear();
  g_ripple_events = 0;
  g_ripple_last_target = nullptr;
}

}  // namespace

void FrameRetireDescriptorSet(std::unique_ptr<RenderDescriptorSet> set) {
  if (set)
    RetireBatch().sets.push_back(std::move(set));
}

void FrameRetireTexture(std::unique_ptr<RenderTexture> texture) {
  if (texture)
    RetireBatch().textures.push_back(std::move(texture));
}

void FrameSetColorSurface(uint32_t index, const Surface* surface) {
  if (index >= d3d::kColorSurfaceCount)
    return;
  g_bound_color_valid[index] = surface != nullptr;
  if (surface != nullptr)
    g_bound_color_surface[index] = *surface;
}

void FrameSetDepthSurface(const Surface* surface) {
  g_bound_depth_valid = surface != nullptr;
  if (surface != nullptr)
    g_bound_depth_surface = *surface;
}

void FrameClear(uint32_t flags, uint32_t argb, float z, uint32_t stencil) {
  // D3DCLEAR_TARGET / _ZBUFFER / _STENCIL.
  const bool clear_color = (flags & 0x1u) != 0;
  const bool clear_depth = (flags & 0x2u) != 0;
  const bool clear_stencil = (flags & 0x4u) != 0;

  GuestTarget* color = clear_color ? BoundColorTarget(0) : nullptr;
  GuestTarget* depth = (clear_depth || clear_stencil) ? BoundDepthTarget() : nullptr;
  if (color == nullptr && depth == nullptr) {
    ++g_clears_dropped;
    return;
  }

  RenderCommandList* commands = PlumeGuestCommands();
  if (commands == nullptr) {
    ++g_clears_dropped;
    return;
  }

  uint32_t width = 0;
  uint32_t height = 0;
  if (!ClearTargets(commands, color, depth, argb, clear_depth, clear_stencil, z, stencil, &width,
                    &height)) {
    ++g_clears_dropped;
    return;
  }
  RippleNoteClear(color, false, argb);
  LayerTrace("clear", color, argb);

  // And again for every other host image standing over the same EDRAM.
  //
  // A clear writes bytes, and on the console those bytes are visible through
  // whichever surface description is bound next. This title relies on that: the
  // 720p single sampled pair at tiles 0 and 720 is what BeginTiling's clear
  // reaches, while the scene is drawn through the 2x multisampled 1280x384 pair
  // at tiles 0 and 768. Without this the scene's depth buffer is never cleared,
  // holds zero, and every draw after the first fails LESS_EQUAL against it.
  //
  // The whole aliasing image is cleared rather than the intersection. That is
  // coarser than the hardware (the two footprints overlap by 87%), and a partial
  // clear would need a real EDRAM model.
  // Within one layer only. The two layers are the same EDRAM by construction (a
  // composite target stands over exactly the tiles its world twin does) but are
  // two renderings of one surface at different resolutions, not two surface
  // descriptions sharing bytes. Unrestricted, a world layer clear wipes the
  // composite image the blit just put there.
  for (auto& candidate : g_targets) {
    GuestTarget* other = candidate.get();
    const bool alias_color = color != nullptr && other != color && !other->depth &&
                             other->layer == color->layer && TargetsOverlap(*other, *color);
    const bool alias_depth = depth != nullptr && other != depth && other->depth &&
                             other->layer == depth->layer && TargetsOverlap(*other, *depth);
    if (!alias_color && !alias_depth)
      continue;
    if (ClearTargets(commands, alias_color ? other : nullptr, alias_depth ? other : nullptr, argb,
                     clear_depth, clear_stencil, z, stencil, nullptr, nullptr)) {
      ++g_clears_aliased;
      RippleNoteClear(alias_color ? other : nullptr, true, argb);
      LayerTrace("alias clear", alias_color ? other : nullptr, argb);
    }
  }

  // The colours themselves, so a black clear the guest asked for can be told
  // apart from a copy that is not working.
  if (g_clear_examples < 12) {
    ++g_clear_examples;
    REXLOG_DEBUG(
        "native_renderer: clear flags 0x{:X} colour 0x{:08X} z {} on EDRAM tile {} ({}x{})",
        flags, argb, z, color ? color->base_tile : (depth ? depth->base_tile : 0),
        width, height);
  }

  ++g_clears_applied;
}

// Defined with the present blit below. Drops its cached "what the descriptor set
// already points at" pointer, so a replaced image is rebound rather than
// mistaken for the one still in the set.
void PresentBlitForgetTexture();

bool CompositeWorldIntoLayer(RenderCommandList* commands, GuestTarget* composite);

void FrameResolve(uint32_t source, uint8_t* memory_base, const TextureFetch& dest_fetch,
                  int32_t src_x1, int32_t src_y1, int32_t src_x2, int32_t src_y2, int32_t dest_x,
                  int32_t dest_y) {
  const uint32_t dest_address = dest_fetch.base_address;
  const uint32_t dest_width = dest_fetch.width;
  const uint32_t dest_height = dest_fetch.height;

  // 4 is the depth stencil.
  const bool is_depth = source == d3d::kColorSurfaceCount;
  if (source > d3d::kColorSurfaceCount)
    return;
  GuestTarget* target = is_depth ? BoundDepthTarget() : BoundColorTarget(source);
  if (target == nullptr || dest_address == 0 || dest_width == 0 || dest_height == 0) {
    ++g_resolves_dropped;
    return;
  }

  // The rectangle is in screen space, not in the guest surface's own space,
  // because this title renders 720p through EDRAM in horizontal bands: the
  // colour surface holds 1280x384 and the second band's resolve asks for rows
  // 352..720.
  //
  // On the console those rows are inside the surface because the GPU replayed
  // the draws with PA_SC_WINDOW_OFFSET shifting the band's geometry down into
  // it, so the band's origin in the surface is the rectangle minus the
  // destination point.
  //
  // The host does not replay or apply the window offset: it renders the whole
  // screen once into a target sized to the tiling extent (see
  // GuestTarget::host_height). The rectangle is already in the target's space,
  // and subtracting the destination point would put both bands at the top of
  // the image.
  //
  // The subtraction is kept as the fallback for a target that is not full
  // screen, such as a title that never calls BeginTiling. The two agree there
  // since such a resolve has a zero destination point.
  //
  // A resolve with no rectangle passes 0x7FFFFFFF and means "the whole
  // surface", so it is not evidence that the target is too small.
  // The rectangle arithmetic stays in guest pixels, including the comparisons
  // against the target, and only the final box and destination point are
  // scaled, so every clamp and log line is in one unit.
  const float scale_x = target->scale_x;
  const float scale_y = target->scale_y;
  // The guest's own rectangle, not the whole image: a UI layer target is window
  // sized with the guest's 16:9 centred inside it, and every comparison below is
  // in guest pixels.
  const uint32_t content_width_host =
      target->content_width != 0 ? target->content_width : target->host_width;
  const uint32_t content_height_host =
      target->content_height != 0 ? target->content_height : target->host_height;
  // The guest size the content was scaled from, taken from the target rather
  // than divided back out of it: round(round(g * s) / s) is not g for every
  // window size, and a miss of one pixel makes the margin test below fail and
  // strips the destination of the margins the present needs.
  const int32_t target_width = target->guest_width != 0
      ? int32_t(target->guest_width)
      : int32_t(std::lround(double(content_width_host) / scale_x));
  const int32_t target_height = target->guest_height != 0
      ? int32_t(target->guest_height)
      : int32_t(std::lround(double(content_height_host) / scale_y));
  // The margins around it, which the destination has to carry too so that the
  // world showing through them survives the resolve and reaches the present.
  const int32_t margin_x = int32_t(target->host_width - content_width_host);
  const int32_t margin_y = int32_t(target->host_height - content_height_host);

  const bool unbounded_rect = src_x2 == 0x7FFFFFFF;
  const bool host_covers_screen =
      unbounded_rect || (target_height >= src_y2 && target_width >= src_x2);
  const int32_t local_x = host_covers_screen ? src_x1 : src_x1 - dest_x;
  const int32_t local_y = host_covers_screen ? src_y1 : src_y1 - dest_y;
  if (!host_covers_screen)
    ++g_resolves_banded;
  int32_t x1 = local_x < 0 ? 0 : local_x;
  int32_t y1 = local_y < 0 ? 0 : local_y;
  int32_t x2 = x1 + (src_x2 - src_x1);
  int32_t y2 = y1 + (src_y2 - src_y1);

  // Clamp against the source surface and against what is left of the
  // destination from the point the copy starts at.
  const int32_t source_right = target_width;
  const int32_t source_bottom = target_height;
  const int32_t dest_right = int32_t(dest_width) - (dest_x < 0 ? 0 : dest_x) + x1;
  const int32_t dest_bottom = int32_t(dest_height) - (dest_y < 0 ? 0 : dest_y) + y1;
  const int32_t limit_right = source_right < dest_right ? source_right : dest_right;
  const int32_t limit_bottom = source_bottom < dest_bottom ? source_bottom : dest_bottom;
  const bool clamped = x2 > limit_right || y2 > limit_bottom;
  if (x2 > limit_right)
    x2 = limit_right;
  if (y2 > limit_bottom)
    y2 = limit_bottom;

  if (x2 <= x1 || y2 <= y1) {
    ++g_resolves_dropped;
    if (g_resolve_rect_reported < 8) {
      ++g_resolve_rect_reported;
      REXLOG_WARN(
          "native_renderer: resolve rectangle ({},{})..({},{}) to ({},{}) is empty against a "
          "{}x{} source. Either the rect is not the third argument or D3DRECT is not four "
          "int32s.",
          src_x1, src_y1, src_x2, src_y2, dest_x, dest_y, target->host_width,
          target->host_height);
    }
    return;
  }
  // A resolve with no rectangle means the whole surface, so being cut down to
  // the surface is the point rather than a surprise; only a rectangle the guest
  // actually asked for is worth a warning.
  if (clamped && !unbounded_rect && g_resolve_rect_reported < 8) {
    ++g_resolve_rect_reported;
    REXLOG_WARN(
        "native_renderer: resolve rectangle ({},{})..({},{}) to ({},{}) does not fit its {}x{} "
        "source or its {}x{} destination and was clamped",
        src_x1, src_y1, src_x2, src_y2, dest_x, dest_y, target->host_width, target->host_height,
        dest_width, dest_height);
  }

  // Only a destination that is the whole guest surface carries its margins; a
  // smaller one is some other buffer that happens to be resolved out of the same
  // target and wants no room around it.
  const int32_t dest_margin_x = int32_t(dest_width) == target_width ? margin_x : 0;
  const int32_t dest_margin_y = int32_t(dest_height) == target_height ? margin_y : 0;

  ResolvedTexture* destination = nullptr;
  bool destination_created = false;
  for (auto& candidate : g_resolved) {
    if (candidate->address == dest_address && candidate->layer == target->layer) {
      destination = candidate.get();
      break;
    }
  }
  // The guest reuses addresses: a save thumbnail one camp visit, the 1280x720
  // screen grab the next. A copy sized by the old extent ran past the readback
  // buffer and hung the device, so the destination grows and its buffer goes.
  if (destination != nullptr &&
      (dest_width > destination->width || dest_height > destination->height)) {
    destination->width = std::max(destination->width, dest_width);
    destination->height = std::max(destination->height, dest_height);
    if (destination->readback) {
      ReadbackForget(destination->address);
      if (destination->readback_mapped != nullptr) {
        destination->readback->unmap();
        destination->readback_mapped = nullptr;
      }
      RetireBatch().buffers.push_back(std::move(destination->readback));
      destination->published_frame = ~0ull;
    }
  }

  RenderDevice* device = PlumeDevice();
  if (destination == nullptr && device != nullptr) {
    auto created = std::make_unique<ResolvedTexture>();
    created->address = dest_address;
    created->layer = target->layer;
    created->width = dest_width;
    created->height = dest_height;
    // Sized to match the target it is resolved out of, so the supersampled
    // pixels survive being resolved instead of being thrown away at the first
    // copy. Almost everything the frame draws is sampled back out of a resolve
    // destination at some point, so a guest-sized destination here would undo
    // the whole thing.
    created->scale_x = scale_x;
    created->scale_y = scale_y;
    created->offset_x = dest_margin_x / 2;
    created->offset_y = dest_margin_y / 2;
    const uint32_t image_width = ScaleExtent(dest_width, scale_x) + uint32_t(dest_margin_x);
    const uint32_t image_height = ScaleExtent(dest_height, scale_y) + uint32_t(dest_margin_y);
    created->image_width = image_width;
    created->image_height = image_height;
    created->extent_generation = g_extent_generation;
    created->extent_pending = !target->window_sized;
    // A colour target either way: the copy needs it as a copy destination and a
    // later draw needs to sample it, and depth is now resolved by a draw that
    // renders into it (see DepthResolveDraw). Depth keeps its R32_FLOAT view of
    // the depth plane's bits, which is what the guest reads back.
    created->texture = CreateFrameTarget(device, image_width, image_height,
                                         is_depth ? RenderFormat::R32_FLOAT : kColorFormat);
    if (created->texture) {
      REXLOG_DEBUG("native_renderer: resolve destination 0x{:08X} is {}x{} (host {}x{})",
                  dest_address, dest_width, dest_height, image_width, image_height);
      g_resolved.push_back(std::move(created));
      destination = g_resolved.back().get();
      destination_created = true;
    }
  }
  if (destination == nullptr) {
    ++g_resolves_dropped;
    return;
  }

  // Startup sizes become authoritative once a source uses the window extent.
  // Within that generation, growth stays monotonic to preserve shared resolves.
  const uint32_t want_width = ScaleExtent(destination->width, scale_x) + uint32_t(dest_margin_x);
  const uint32_t want_height = ScaleExtent(destination->height, scale_y) + uint32_t(dest_margin_y);
  // A resize is the one thing allowed to take the size back down, because the
  // monotonic rule would otherwise pin every destination at the largest window
  // the run has ever seen.
  const bool resized =
      target->window_sized &&
      (destination->extent_pending || destination->extent_generation != g_extent_generation) &&
      !SameExtent(want_width, want_height, destination->image_width, destination->image_height);
  if (resized || want_width > destination->image_width ||
      want_height > destination->image_height) {
    RenderDevice* rebuild_device = PlumeDevice();
    if (rebuild_device == nullptr) {
      ++g_resolves_dropped;
      return;
    }
    // Per axis maxima rather than this target's own pair, so a target that is
    // larger in one axis and smaller in the other cannot shrink the destination
    // back on the next resolve and rebuild it forever.
    const uint32_t image_width =
        resized ? want_width : std::max(want_width, destination->image_width);
    const uint32_t image_height =
        resized ? want_height : std::max(want_height, destination->image_height);
    auto rebuilt = CreateFrameTarget(rebuild_device, image_width, image_height,
                                     is_depth ? RenderFormat::R32_FLOAT : kColorFormat);
    if (!rebuilt) {
      ++g_resolves_dropped;
      return;
    }

    REXLOG_DEBUG(
        "native_renderer: resolve destination 0x{:08X} rebuilt at {}x{} for a {}x{} guest extent "
        "(host {}x{}) in the {} layer",
        dest_address, scale_x, scale_y, destination->width, destination->height, image_width,
        image_height, destination->layer == GuestLayer::kComposite ? "composite" : "world");

    // Everything that pointed at the old image goes with it: the downscale's
    // descriptor set names it, and the present blit caches it by pointer, which
    // a recycled allocation would otherwise alias.
    RetireBatch().textures.push_back(std::move(destination->texture));
    if (destination->readback_source)
      RetireBatch().textures.push_back(std::move(destination->readback_source));
    if (destination->readback_framebuffer)
      RetireBatch().framebuffers.push_back(std::move(destination->readback_framebuffer));
    if (destination->readback_set)
      RetireBatch().sets.push_back(std::move(destination->readback_set));
    if (destination->depth_framebuffer)
      RetireBatch().framebuffers.push_back(std::move(destination->depth_framebuffer));
    if (destination->depth_set)
      RetireBatch().sets.push_back(std::move(destination->depth_set));
    if (destination->fxaa.set)
      RetireBatch().sets.push_back(std::move(destination->fxaa.set));
    destination->fxaa.source = nullptr;
    destination->depth_set_source = nullptr;
    destination->readback_source_layout = RenderTextureLayout::UNKNOWN;
    PresentBlitForgetTexture();
    // The draw path caches its texture descriptor sets on raw texture pointers
    // too, and a destination is exactly what a draw samples.
    DrawForgetTextureBindings();

    destination->texture = std::move(rebuilt);
    destination->layout = RenderTextureLayout::UNKNOWN;
    destination->image_width = image_width;
    destination->image_height = image_height;
    // The margin is not part of the guest's rectangle, so the scale is derived
    // from what is left once it is taken off.
    destination->offset_x = dest_margin_x / 2;
    destination->offset_y = dest_margin_y / 2;
    destination->scale_x =
        float(double(image_width - uint32_t(dest_margin_x)) / double(destination->width));
    destination->scale_y =
        float(double(image_height - uint32_t(dest_margin_y)) / double(destination->height));
    // The readback buffer is sized from the guest extent, which has not changed,
    // so it survives. Only what feeds it had to go.
    if (resized)
      ++g_extent_rebuilds;
    else
      ++g_resolve_scale_mismatch;
  }

  // Commit sizing only after allocation succeeds so failures can be retried.
  if (target->window_sized) {
    destination->extent_generation = g_extent_generation;
    destination->extent_pending = false;
  }

  // The other direction: a target smaller than the destination it feeds. The
  // copy cannot rescale, so this would put the target's pixels in a corner of a
  // destination the rest of the frame reads whole. With the area rule above
  // nothing should reach here; it is counted rather than assumed away.
  if (!SameExtent(want_width, want_height, destination->image_width, destination->image_height)) {
    if (g_resolve_scale_undersized < 16) {
      REXLOG_WARN(
          "native_renderer: dropped an undersized resolve into 0x{:08X}: {} target tile {} "
          "({}x{} guest, host {}x{}) wants {}x{}, {} destination is {}x{} (generation {} of {})",
          dest_address, target->layer == GuestLayer::kComposite ? "composite" : "world",
          target->base_tile, target->width, target->height, target->host_width,
          target->host_height, want_width, want_height,
          destination->layer == GuestLayer::kComposite ? "composite" : "world",
          destination->image_width, destination->image_height, destination->extent_generation,
          g_extent_generation);
    }
    ++g_resolve_scale_undersized;
    ++g_resolves_dropped;
    return;
  }

  RenderCommandList* commands = PlumeGuestCommands();
  if (commands == nullptr) {
    ++g_resolves_dropped;
    return;
  }

  // A frame can cross the marker and resolve the screen without drawing into
  // the UI half. On the console that resolve reads the world just drawn into
  // the same EDRAM; here the composite image would still hold the last frame
  // the UI was drawn in, so bring the world across as the first UI draw would.
  if (!is_depth && target->layer == GuestLayer::kComposite &&
      target->composited_frame != g_frame) {
    CompositeWorldIntoLayer(commands, target);
  }

  // Where the copy lands, carrying over however far the source origin had to be
  // clamped so the two stay in step.
  const int32_t place_x = (dest_x < 0 ? 0 : dest_x) + (x1 - local_x);
  const int32_t place_y = (dest_y < 0 ? 0 : dest_y) + (y1 - local_y);

  // Into host pixels at last: both images are scaled by the same factors, so the
  // rectangle and the point it lands at scale together. Every value here is an
  // edge, rounded through ScaleEdge, so the two EDRAM bands of a 720p frame
  // derive their shared edge from the same guest number and meet exactly.
  // Both images place the guest's rectangle at the same margin, so the offsets
  // add to the source and the destination alike.
  int32_t host_place_x = ScaleEdge(place_x, scale_x) + destination->offset_x;
  int32_t host_place_y = ScaleEdge(place_y, scale_y) + destination->offset_y;
  int32_t host_x1 = ScaleEdge(x1, scale_x) + target->offset_x;
  int32_t host_y1 = ScaleEdge(y1, scale_y) + target->offset_y;
  int32_t host_x2 = ScaleEdge(x2, scale_x) + target->offset_x;
  int32_t host_y2 = ScaleEdge(y2, scale_y) + target->offset_y;
  // An edge that is flush with the guest surface takes the margin beyond it with
  // it, because what sits out there is the world showing around the UI and
  // nothing else would ever copy it across. A banded resolve reaches only its own
  // end of the image, which is exactly right: the other band reaches the other.
  if (x1 == 0 && place_x == 0) {
    host_x1 -= target->offset_x;
    host_place_x -= destination->offset_x;
  }
  if (y1 == 0 && place_y == 0) {
    host_y1 -= target->offset_y;
    host_place_y -= destination->offset_y;
  }
  if (x2 == target_width)
    host_x2 = int32_t(target->host_width);
  if (y2 == target_height)
    host_y2 = int32_t(target->host_height);
  // Rounding the edges independently can leave the box a pixel wider than what
  // is left of the destination from the point it lands at, which a copy treats
  // as a fatal argument rather than a clamp.
  host_x2 = std::min(host_x2, host_x1 + int32_t(destination->image_width) - host_place_x);
  host_y2 = std::min(host_y2, host_y1 + int32_t(destination->image_height) - host_place_y);
  host_x2 = std::min(host_x2, int32_t(target->host_width));
  host_y2 = std::min(host_y2, int32_t(target->host_height));
  if (host_x2 <= host_x1 || host_y2 <= host_y1) {
    ++g_resolves_dropped;
    return;
  }
  const RenderBox box(host_x1, host_y1, host_x2, host_y2);

  if (is_depth) {
    // Not an image copy: the depth image is D32_FLOAT_S8_UINT and the
    // destination is R32_FLOAT, which are not copy compatible on either API now
    // that there is a stencil plane. Vulkan copies the depth plane through a
    // buffer; D3D12 samples it with a draw. A multisampled image has no buffer
    // copy on either, so it always takes the draw.
    const bool copied = PlumeShaderFormat() == RenderShaderFormat::SPIRV && target->samples <= 1
                            ? DepthResolveCopy(commands, target, destination, box, host_place_x,
                                               host_place_y)
                            : DepthResolveDraw(commands, target, destination, box, host_place_x,
                                               host_place_y);
    if (!copied) {
      ++g_resolves_dropped;
      return;
    }
  } else if (target->samples > 1) {
    // Resolve the full MSAA source to its single-sample scratch, then copy the
    // requested region. Avoid ResolveSubresourceRegion/partial resolve here:
    // some old D3D12 drivers hit DXGI_ERROR_INVALID_CALL (0x887A0001 / device
    // removed) on partial MSAA resolves.
    TargetImage single = SingleSampled(commands, target);
    if (!single.texture) {
      ++g_resolves_dropped;
      return;
    }
    Transition(commands, single.texture, *single.layout, RenderBarrierStage::COPY,
               RenderTextureLayout::COPY_SOURCE);
    Transition(commands, destination->texture.get(), destination->layout, RenderBarrierStage::COPY,
               RenderTextureLayout::COPY_DEST);
    commands->copyTextureRegion(
        RenderTextureCopyLocation::Subresource(destination->texture.get()),
        RenderTextureCopyLocation::Subresource(single.texture),
        uint32_t(host_place_x), uint32_t(host_place_y), 0, &box);
  } else {
    Transition(commands, target->texture.get(), target->layout, RenderBarrierStage::COPY,
               RenderTextureLayout::COPY_SOURCE);
    Transition(commands, destination->texture.get(), destination->layout, RenderBarrierStage::COPY,
               RenderTextureLayout::COPY_DEST);
    commands->copyTextureRegion(RenderTextureCopyLocation::Subresource(destination->texture.get()),
                                RenderTextureCopyLocation::Subresource(target->texture.get()),
                                uint32_t(host_place_x), uint32_t(host_place_y), 0, &box);
  }

  // And the same region again, out to a buffer the guest's own CPU can be given
  // if it ever asks. The region is the one just written, in the destination
  // image's coordinates rather than the source surface's, and unscaled: the
  // guest reads its own 1280x720. Not for depth: see the comment above on why a
  // depth resolve never sets this up.
  if (!is_depth) {
    const RenderBox readback_box(place_x, place_y, place_x + (x2 - x1), place_y + (y2 - y1));
    ReadbackRecordCopy(commands, destination, dest_fetch, memory_base, readback_box);
  }

  // Leave the destination in the layout a draw will sample it in.
  //
  // A resolve destination exists to be sampled: that is what
  // FrameResolveTextureByAddress hands it out for. The resolve needs it as
  // COPY_DEST and the readback copy as COPY_SOURCE, so without this it is still
  // in a copy layout when the next draw reads it. A descriptor set declares what
  // a shader expects; only a barrier changes the resource state.
  //
  // The present blit transitions its own source explicitly, so the image on
  // screen is correct either way; only textures sampled back out of a resolve
  // in the same frame depend on this.
  Transition(commands, destination->texture.get(), destination->layout,
             RenderBarrierStage::GRAPHICS, RenderTextureLayout::SHADER_READ);

  // Small destinations are logged well past the general cap: those are the
  // thumbnails and the off screen effect buffers, and they are what the readback
  // path has to lay back out in guest memory byte for byte.
  if (g_resolve_examples < 12 || (dest_width <= 512 && g_resolve_examples < 64)) {
    ++g_resolve_examples;
    REXLOG_DEBUG(
        "native_renderer: resolved EDRAM tile {} ({},{})..({},{}) into 0x{:08X} at ({},{}) | "
        "requested ({},{})..({},{}) to ({},{}) | destination {}x{} pitch {} {} endian {} | source "
        "host {}x{}",
        target->base_tile, x1, y1, x2, y2, dest_address, place_x, place_y, src_x1, src_y1, src_x2,
        src_y2, dest_x, dest_y, dest_width, dest_height, dest_fetch.pitch,
        dest_fetch.tiled ? "tiled" : "linear", dest_fetch.endianness, target->host_width,
        target->host_height);
  }

  RippleNoteResolve(target, destination, destination_created);

  ++g_resolves_copied;
  ++g_layer_resolves[size_t(target->layer)];
  destination->resolved_frame = g_frame;
  destination->resolved_serial = ++g_resolve_serial;
  destination->guest_format = dest_fetch.format;
  // The box's right edge, so a copy that stops at the content rather than at the
  // margin is visible as a number rather than as a black bar.
  LayerTrace("resolve", target, uint32_t(host_x2));
  // The present blit always wants the last colour resolve; a depth resolve
  // must not steal that slot from it.
  if (!is_depth)
    g_present_texture = destination;
  // After the marker the world band holds the finished scene, outlines and all,
  // and this is the copy the guest's composite quad puts under the UI. Smoothed
  // at the next draw, so a banded resolve has both its halves in first.
  if (!is_depth && g_marker_seen && target->layer == GuestLayer::kWorld &&
      target->resolution && target->width >= 1280) {
    destination->fxaa_pending = true;
    g_fxaa_pending = true;
  }
}

void* FrameResolveTextureByAddress(uint32_t address, uint32_t width, uint32_t height,
                                   uint32_t format) {
  if (address == 0)
    return nullptr;
  // The freshest copy, not the drawing layer's. The guest ends a field frame
  // with a fullscreen quad that composites its banded screen. That quad is after
  // the marker, so it draws in the UI layer while the screen it samples was
  // resolved by the world layer. Preferring the drawing layer would return a
  // stale UI layer copy of that address once a menu frame has created one, and
  // the world would stop updating on screen.
  //
  // Freshest by resolve order, not by frame: the main menu resolves the screen
  // into one address from the world layer and then, faded, from the UI layer in
  // the same frame, and the Options screen that follows has to see the second.
  ResolvedTexture* best = nullptr;
  bool mismatched = false;
  for (auto& candidate : g_resolved) {
    if (candidate->address != address)
      continue;
    if (candidate->width != width || candidate->height != height) {
      mismatched = true;
      continue;
    }
    if (best == nullptr || candidate->resolved_serial > best->resolved_serial) {
      best = candidate.get();
    }
  }
  if (best != nullptr) {
    if (format != kAnyFormat && format != best->guest_format && best->reuse_reports < 4) {
      ++best->reuse_reports;
      REXLOG_WARN(
          "native_renderer: bind of 0x{:08X} {}x{} fmt {} served by a render target resolved "
          "as fmt {}, {} frame(s) ago",
          address, width, height, format, best->guest_format, g_frame - best->resolved_frame);
    }
    RippleNoteBind(address, width, height, best, false);
    return best->texture.get();
  }
  if (mismatched) {
    ++g_resolve_extent_mismatch;
    RippleNoteBind(address, width, height, nullptr, true);
    return nullptr;
  }
  RippleNoteBind(address, width, height, nullptr, false);
  return nullptr;
}

bool FrameResolveTextureScale(uint32_t address, uint32_t width, uint32_t height, float* scale_x,
                              float* scale_y) {
  *scale_x = *scale_y = 1.0f;
  if (address == 0 || width == 0 || height == 0)
    return false;
  // Same freshest-copy selection as above, without the ripple bookkeeping: this
  // is a question about a bind the caller is about to make, not the bind itself.
  const ResolvedTexture* best = nullptr;
  for (auto& candidate : g_resolved) {
    if (candidate->address != address)
      continue;
    if (candidate->width != width || candidate->height != height)
      continue;
    if (best == nullptr || candidate->resolved_serial > best->resolved_serial) {
      best = candidate.get();
    }
  }
  if (best == nullptr)
    return false;
  const uint32_t image_width = best->image_width != 0 ? best->image_width : best->width;
  const uint32_t image_height = best->image_height != 0 ? best->image_height : best->height;
  *scale_x = float(image_width) / float(best->width);
  *scale_y = float(image_height) / float(best->height);
  return image_width != best->width || image_height != best->height;
}

bool FrameResolveTextureIsScaled(uint32_t address, uint32_t width, uint32_t height) {
  float scale_x, scale_y;
  return FrameResolveTextureScale(address, width, height, &scale_x, &scale_y);
}

uint64_t FrameIndex() { return g_frame; }

void LogFrameSummary() {
  REXLOG_DEBUG(
      "native_renderer: frame targets={} framebuffers={} resolve destinations={} | clears "
      "applied={} dropped={} aliased={} | resolves copied={} dropped={} banded={} extent mismatch={} "
      "scale rebuilds={} undersized={} extent rebuilds={} | "
      "attachment mismatch={} | scale={}x extent={}x{} downscale failed={} | "
      "composites={} skipped={} | layer boundaries={} composited={} failed={} | "
      "layer draws world={} ui={} resolves world={} ui={} presented layer={} | "
      "retired batches held={} | fxaa passes={} failed={} | msaa {}x | presenting 0x{:08X} "
      "({}x{})",
      g_targets.size(), g_framebuffers.size(), g_resolved.size(), g_clears_applied,
      g_clears_dropped, g_clears_aliased, g_resolves_copied, g_resolves_dropped, g_resolves_banded,
      g_resolve_extent_mismatch, g_resolve_scale_mismatch, g_resolve_scale_undersized,
      g_extent_rebuilds, g_attachment_mismatch, NativeRenderScale(), g_render_extent_width,
      g_render_extent_height, g_readback_downscale_failed, g_composites, g_composites_skipped,
      g_layer_boundaries, g_layer_composites, g_layer_composites_failed, g_layer_draws[0],
      g_layer_draws[1], g_layer_resolves[0], g_layer_resolves[1],
      g_present_texture == nullptr
          ? "none"
          : (g_present_texture->layer == GuestLayer::kComposite ? "ui" : "world"),
      g_retired_batches_held, g_fxaa_passes, g_fxaa_failed, g_target_samples,
      g_present_texture ? g_present_texture->address : 0,
      g_present_texture ? g_present_texture->width : 0,
      g_present_texture ? g_present_texture->height : 0);
}

// Upscale the world image into the composite image, once per frame, at the
// moment the guest crosses from the world half of its frame into the UI half.
//
// The blit is the readback downscale's pipeline: the same full screen triangle
// into a kColorFormat attachment, with the viewport doing all the scaling, a
// whole source to whole target stretch. The linear sampler filters a world
// rendered below the window's resolution.
//
// The depth attachment is not carried across. The UI is strictly 2D, so the
// composite's depth buffer starts clear and a UI draw that tests depth tests
// against an empty buffer.
void FxaaPendingResolves(RenderCommandList* commands) {
  if (!g_fxaa_pending)
    return;
  g_fxaa_pending = false;
  const bool enabled = NativeRenderFxaa();
  for (auto& destination : g_resolved) {
    if (!destination->fxaa_pending)
      continue;
    destination->fxaa_pending = false;
    if (enabled && destination->texture) {
      FxaaInPlace(commands, destination->texture.get(), destination->layout, destination->fxaa,
                  destination->image_width, destination->image_height);
    }
  }
}

// The same FXAA for frames that bring the world across by copying it into the
// UI layer, before the first UI draw lands on it.
void FxaaComposite(RenderCommandList* commands, GuestTarget* composite) {
  if (NativeRenderFxaa()) {
    FxaaInPlace(commands, composite->texture.get(), composite->layout, composite->fxaa,
                composite->host_width, composite->host_height);
  }
}

bool CompositeWorldIntoLayer(RenderCommandList* commands, GuestTarget* composite) {
  if (composite == nullptr || composite->layer != GuestLayer::kComposite || !composite->texture)
    return false;
  if (composite->composited_frame == g_frame)
    return true;
  // A menu frame reaches the composite layer without ever crossing a marker, so
  // there is no world half to bring across. Marking it done keeps this off the
  // per draw path for the rest of the frame.
  if (!g_marker_seen) {
    composite->composited_frame = g_frame;
    return true;
  }

  RenderDevice* device = PlumeDevice();
  if (device == nullptr || !EnsureDownscaleResources(device)) {
    ++g_layer_composites_failed;
    return false;
  }

  // The world image over the same EDRAM tiles that something drew into most
  // recently. Not the world twin of the bound surface: the guest renders the
  // scene through a banded 1280x384 surface and composites it into a 1280x720
  // one at the end of the frame, so the twin of the surface bound at the marker
  // is the one the guest's own composite quad writes and the world layer never
  // touches. Blitting that puts an empty image in the margins.
  //
  // By draw order rather than by frame: the scene surface and the banded screen
  // are both drawn every frame, so a frame granular test picks whichever comes
  // first in the target list, which is the 720x720 scene surface.
  GuestTarget* world = BoundColorTarget(0, GuestLayer::kWorld);
  for (auto& candidate : g_targets) {
    if (candidate->depth || candidate->layer != GuestLayer::kWorld ||
        candidate->base_tile != composite->base_tile || !candidate->texture)
      continue;
    if (world == nullptr || candidate->drawn_serial > world->drawn_serial)
      world = candidate.get();
  }
  if (world == nullptr || !world->texture) {
    ++g_layer_composites_failed;
    return false;
  }

  GuestTarget* depth = BoundDepthTarget(GuestLayer::kComposite);
  RenderFramebuffer* framebuffer = AcquireFramebuffer(composite, depth);
  if (framebuffer == nullptr) {
    ++g_layer_composites_failed;
    return false;
  }

  const bool same_size =
      world->host_width == composite->host_width && world->host_height == composite->host_height;

  // A multisampled world resolves straight into a composite of its own size.
  if (world->samples > 1 && same_size) {
    Transition(commands, world->texture.get(), world->layout, RenderBarrierStage::COPY,
               RenderTextureLayout::RESOLVE_SOURCE);
    Transition(commands, composite->texture.get(), composite->layout, RenderBarrierStage::COPY,
               RenderTextureLayout::RESOLVE_DEST);
    commands->resolveTexture(composite->texture.get(), world->texture.get());
    Transition(commands, composite->texture.get(), composite->layout, RenderBarrierStage::GRAPHICS,
               RenderTextureLayout::COLOR_WRITE);
    if (depth && depth->texture) {
      Transition(commands, depth->texture.get(), depth->layout, RenderBarrierStage::GRAPHICS,
                 RenderTextureLayout::DEPTH_WRITE);
      BindFramebuffer(commands, framebuffer);
      commands->clearDepthStencil(true, true, 1.0f, 0);
    }
    FxaaComposite(commands, composite);
    composite->composited_frame = g_frame;
    ++g_layer_composites;
    return true;
  }
  const TargetImage source = SingleSampled(commands, world);
  if (source.texture == nullptr) {
    ++g_layer_composites_failed;
    return false;
  }

  const bool composite_linear = !NativeRenderPixelatedScaling();
  if (composite->composite_source != source.texture ||
      composite->composite_linear != composite_linear) {
    // Retire rather than rewrite: a set the previous frame's list still reads
    // cannot be written in place. See RetiredBatch.
    if (composite->composite_set)
      RetireBatch().sets.push_back(std::move(composite->composite_set));
    RenderDescriptorRange ranges[2];
    RenderDescriptorSetDesc set_desc = DownscaleSetDesc(ranges);
    composite->composite_set = device->createDescriptorSet(set_desc);
    if (!composite->composite_set) {
      composite->composite_source = nullptr;
      ++g_layer_composites_failed;
      return false;
    }
    composite->composite_set->setTexture(0, source.texture, RenderTextureLayout::SHADER_READ);
    composite->composite_set->setSampler(
        1, composite_linear ? g_downscale.sampler.get() : g_downscale.sampler_nearest.get());
    composite->composite_source = source.texture;
    composite->composite_linear = composite_linear;
    REXLOG_DEBUG(
        "native_renderer: composite for EDRAM tile {} ({}x{}) now reads the world target at tile "
        "{}, {}x{} host for a {}x{} guest surface",
        composite->base_tile, composite->host_width, composite->host_height, world->base_tile,
        world->host_width, world->host_height, world->width, world->height);
  }

  // Through the copy engine wherever possible: a copy when the sizes match, a
  // blit where the backend has one (Vulkan). Not only because it is cheaper:
  // on Adreno a sampling draw of the world image right before the guest's own
  // pass on the layer corrupts what follows (UI draws bleeding a stretched
  // additive copy of themselves, the world image blown out to white), and a
  // copy of the same pixels never has. The draw below is the fallback for
  // backends without a blit.
  Transition(commands, source.texture, *source.layout, RenderBarrierStage::COPY,
             RenderTextureLayout::COPY_SOURCE);
  Transition(commands, composite->texture.get(), composite->layout, RenderBarrierStage::COPY,
             RenderTextureLayout::COPY_DEST);
  bool copied = same_size;
  if (same_size)
    commands->copyTexture(composite->texture.get(), source.texture);
  else
    copied = commands->blitTexture(composite->texture.get(), source.texture, composite_linear);
  if (copied) {
    Transition(commands, composite->texture.get(), composite->layout, RenderBarrierStage::GRAPHICS,
               RenderTextureLayout::COLOR_WRITE);
    if (depth && depth->texture) {
      Transition(commands, depth->texture.get(), depth->layout, RenderBarrierStage::GRAPHICS,
                 RenderTextureLayout::DEPTH_WRITE);
      BindFramebuffer(commands, framebuffer);
      commands->clearDepthStencil(true, true, 1.0f, 0);
    }
    FxaaComposite(commands, composite);
    composite->composited_frame = g_frame;
    ++g_layer_composites;
    return true;
  }

  // The scaled case draws, in a pass of its own over the colour plane alone.
  // The pipeline is built without a depth attachment, so the layer's own
  // framebuffer is not a compatible pass for it; and on Adreno a draw of ours
  // sharing a pass with the guest's has now twice corrupted what followed it
  // (the banner spill, and a fade quad blending against an image many times
  // brighter than the one this draw wrote).
  RenderFramebuffer* color_only = AcquireFramebuffer(composite, nullptr);
  if (color_only == nullptr) {
    ++g_layer_composites_failed;
    return false;
  }

  // Both transitions before the framebuffer is bound: a barrier issued inside a
  // render pass ends it on Plume's Vulkan backend.
  Transition(commands, source.texture, *source.layout, RenderBarrierStage::GRAPHICS,
             RenderTextureLayout::SHADER_READ);
  Transition(commands, composite->texture.get(), composite->layout, RenderBarrierStage::GRAPHICS,
             RenderTextureLayout::COLOR_WRITE);
  // The depth plane is cleared first, in a pass of its own: the UI draws that
  // test depth have to see an empty buffer rather than whatever this image
  // held last frame, and a vkCmdClearAttachments left inside the guest's own
  // pass is what Adreno blends the fade quads that follow against garbage.
  if (depth && depth->texture) {
    Transition(commands, depth->texture.get(), depth->layout, RenderBarrierStage::GRAPHICS,
               RenderTextureLayout::DEPTH_WRITE);
    BindFramebuffer(commands, framebuffer);
    commands->clearDepthStencil(true, true, 1.0f, 0);
  }

  commands->setFramebuffer(nullptr);
  g_bound_framebuffer = nullptr;
  BindFramebuffer(commands, color_only);

  const float w = float(composite->host_width);
  const float h = float(composite->host_height);
  commands->setViewports(RenderViewport(0.0f, 0.0f, w, h));
  commands->setScissors(RenderRect(0, 0, int32_t(composite->host_width),
                                   int32_t(composite->host_height)));
  commands->setPipeline(g_downscale.pipeline.get());
  commands->setGraphicsPipelineLayout(g_downscale.pipeline_layout.get());
  commands->setGraphicsDescriptorSet(composite->composite_set.get(), 0);
  commands->drawInstanced(3, 1, 0, 0);

  // The blit covers every pixel, so the colour plane needs no clear. Unbinding
  // ends its pass even when the layer's framebuffer is this same colour only
  // one, so the guest's draws open a pass of their own.
  commands->setFramebuffer(nullptr);
  g_bound_framebuffer = nullptr;

  FxaaComposite(commands, composite);
  composite->composited_frame = g_frame;
  ++g_layer_composites;
  LayerTrace("world blit from", composite, world->host_width);
  return true;
}

// How much of the window the guest's own 16:9 frame occupies, per axis. The world
// image covers the whole window, so compressing world clip space by this puts the
// guest's frustum in exactly the rectangle the UI is framed into: the margins
// become field of view rather than a stretched copy of the middle, and the seam
// at the content edge goes with them.
//
// The composite layer retains its UI frame. Camera masks share the world view
// even when their textures stay at the guest resolution.
void FrameWorldClipScale(float* x, float* y) {
  *x = 1.0f;
  *y = 1.0f;
  if (UiLayerDisabled())
    return;
  const uint32_t window_width = g_composite_extent_width;
  const uint32_t window_height = g_composite_extent_height;
  uint32_t extent_width = 0;
  uint32_t extent_height = 0;
  D3DTilingExtent(&extent_width, &extent_height);
  if (window_width == 0 || window_height == 0 || extent_width == 0 || extent_height == 0)
    return;
  const double fit = std::min(double(window_width) / double(extent_width),
                              double(window_height) / double(extent_height));
  *x = float(fit * double(extent_width) / double(window_width));
  *y = float(fit * double(extent_height) / double(window_height));
}

void LayerClipScale(const GuestTarget* target, float* x, float* y,
                    bool scene_sprite = false) {
  *x = 1.0f;
  *y = 1.0f;
  if (target == nullptr || (target->layer != GuestLayer::kWorld && !scene_sprite))
    return;
  uint32_t extent_width = 0;
  uint32_t extent_height = 0;
  D3DTilingExtent(&extent_width, &extent_height);
  // The bloom mask projects models through the scene camera at half resolution.
  // Its projection must match the screen bands that the bloom is added to.
  const bool camera_mask = uint64_t(target->width) * 2 == extent_width &&
      uint64_t(target->height) * 2 == extent_height;
  const bool screen = target->resolution && target->width == extent_width;
  if (!screen && !camera_mask)
    return;
  // The same `fit` the composite layer frames the UI with, so the two agree to
  // the pixel rather than to the aspect ratio.
  FrameWorldClipScale(x, y);
}

// --- The companion capture's two layers ---
//
// On a capture frame the world is copied out at the first UI draw after the
// marker, and every UI draw into that screen target is drawn a second time
// into a transparent image. A frame with no marker (a full screen menu) or no
// UI draw keeps only the presented image.
struct LayerCapture {
  bool armed = false;
  bool snapped = false;
  bool draw = false;
  bool draw_depth = false;
  GuestTarget* screen = nullptr;
  RenderFramebuffer* guest_framebuffer = nullptr;
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t samples = 0;
  std::unique_ptr<RenderTexture> game;
  RenderTextureLayout game_layout = RenderTextureLayout::UNKNOWN;
  std::unique_ptr<RenderTexture> ui;
  RenderTextureLayout ui_layout = RenderTextureLayout::UNKNOWN;
  std::unique_ptr<RenderTexture> ui_depth;
  RenderTextureLayout ui_depth_layout = RenderTextureLayout::UNKNOWN;
  std::unique_ptr<RenderTexture> ui_single;
  RenderTextureLayout ui_single_layout = RenderTextureLayout::UNKNOWN;
  std::unique_ptr<RenderFramebuffer> framebuffer;
  std::unique_ptr<RenderFramebuffer> framebuffer_depth;
};
LayerCapture g_layers;

void LayerCaptureRelease(bool retire) {
  auto drop_texture = [retire](std::unique_ptr<RenderTexture>& texture) {
    if (texture && retire)
      RetireBatch().textures.push_back(std::move(texture));
    texture.reset();
  };
  auto drop_framebuffer = [retire](std::unique_ptr<RenderFramebuffer>& framebuffer) {
    if (framebuffer && retire)
      RetireBatch().framebuffers.push_back(std::move(framebuffer));
    framebuffer.reset();
  };
  drop_framebuffer(g_layers.framebuffer);
  drop_framebuffer(g_layers.framebuffer_depth);
  drop_texture(g_layers.game);
  drop_texture(g_layers.ui);
  drop_texture(g_layers.ui_depth);
  drop_texture(g_layers.ui_single);
  g_layers.width = g_layers.height = g_layers.samples = 0;
}

bool LayerCaptureEnsure(GuestTarget* screen) {
  if (g_layers.ui && g_layers.width == screen->host_width &&
      g_layers.height == screen->host_height && g_layers.samples == screen->samples)
    return true;
  RenderDevice* device = PlumeDevice();
  if (device == nullptr)
    return false;
  LayerCaptureRelease(true);
  const uint32_t w = screen->host_width;
  const uint32_t h = screen->host_height;
  const RenderMultisampling multisampling(screen->samples);
  g_layers.game = device->createTexture(RenderTextureDesc::ColorTarget(w, h, kColorFormat));
  g_layers.ui =
      device->createTexture(RenderTextureDesc::ColorTarget(w, h, kColorFormat, multisampling));
  g_layers.ui_depth =
      device->createTexture(RenderTextureDesc::DepthTarget(w, h, kDepthFormat, multisampling));
  if (screen->samples > 1)
    g_layers.ui_single = device->createTexture(RenderTextureDesc::ColorTarget(w, h, kColorFormat));
  g_layers.game_layout = g_layers.ui_layout = g_layers.ui_depth_layout =
      g_layers.ui_single_layout = RenderTextureLayout::UNKNOWN;
  if (!g_layers.game || !g_layers.ui || !g_layers.ui_depth ||
      (screen->samples > 1 && !g_layers.ui_single)) {
    LayerCaptureRelease(false);
    return false;
  }
  const RenderTexture* color = g_layers.ui.get();
  RenderFramebufferDesc desc;
  desc.colorAttachments = &color;
  desc.colorAttachmentsCount = 1;
  g_layers.framebuffer = device->createFramebuffer(desc);
  desc.depthAttachment = g_layers.ui_depth.get();
  g_layers.framebuffer_depth = device->createFramebuffer(desc);
  if (!g_layers.framebuffer || !g_layers.framebuffer_depth) {
    LayerCaptureRelease(false);
    return false;
  }
  g_layers.width = w;
  g_layers.height = h;
  g_layers.samples = screen->samples;
  return true;
}

// The world as it is before the first UI draw lands on it, and an empty layer
// for the UI draws to repeat into.
void LayerCaptureSnap(RenderCommandList* commands, GuestTarget* screen) {
  g_layers.snapped = true;
  if (!LayerCaptureEnsure(screen))
    return;
  const TargetImage source = SingleSampled(commands, screen);
  if (source.texture == nullptr)
    return;
  Transition(commands, source.texture, *source.layout, RenderBarrierStage::COPY,
             RenderTextureLayout::COPY_SOURCE);
  Transition(commands, g_layers.game.get(), g_layers.game_layout, RenderBarrierStage::COPY,
             RenderTextureLayout::COPY_DEST);
  commands->copyTexture(g_layers.game.get(), source.texture);
  Transition(commands, g_layers.ui.get(), g_layers.ui_layout, RenderBarrierStage::GRAPHICS,
             RenderTextureLayout::COLOR_WRITE);
  Transition(commands, g_layers.ui_depth.get(), g_layers.ui_depth_layout,
             RenderBarrierStage::GRAPHICS, RenderTextureLayout::DEPTH_WRITE);
  BindFramebuffer(commands, g_layers.framebuffer_depth.get());
  commands->clearColor(0, RenderColor(0.0f, 0.0f, 0.0f, 0.0f));
  commands->clearDepthStencil(true, true, 1.0f, 0);
  g_layers.screen = screen;
}

RenderFramebuffer* FrameBindDrawTargets(RenderCommandList* commands, uint32_t* width,
                                        uint32_t* height, float* scale_x, float* scale_y,
                                        int32_t* offset_x, int32_t* offset_y,
                                        float* clip_scale_x, float* clip_scale_y,
                                        bool screen_composite, bool scene_sprite,
                                        bool self_composite, bool screen_image) {
  // Resolves between the marker and this draw still read the world surface.
  if (g_marker_seen)
    g_layer = GuestLayer::kComposite;
  FxaaPendingResolves(commands);
  // Colour target 0 and the depth stencil. The guest binds targets 1..3 in this
  // title only for the resolve source selector to name, and the pixel shaders
  // export a single colour (e0, all 128 of them), so one attachment is the whole
  // story rather than a simplification.
  GuestTarget* color = BoundColorTarget(0);
  GuestTarget* depth = BoundDepthTarget();
  if (color == nullptr && depth == nullptr)
    return nullptr;

  // The first draw of the UI half brings the world across with it. Doing it here
  // rather than at the marker itself means it happens only if something actually
  // draws into the composite, so a frame that ends at the marker costs nothing.
  if (color != nullptr && color->layer == GuestLayer::kComposite) {
    if (self_composite && color->composited_frame != g_frame) {
      Transition(commands, color->texture.get(), color->layout, RenderBarrierStage::GRAPHICS,
                 RenderTextureLayout::COLOR_WRITE);
      if (depth && depth->texture) {
        Transition(commands, depth->texture.get(), depth->layout, RenderBarrierStage::GRAPHICS,
                   RenderTextureLayout::DEPTH_WRITE);
      }
      RenderFramebuffer* clear_framebuffer = AcquireFramebuffer(color, depth);
      if (clear_framebuffer != nullptr) {
        BindFramebuffer(commands, clear_framebuffer);
        commands->clearColor(0, RenderColor(0.0f, 0.0f, 0.0f, 0.0f));
        if (depth && depth->texture)
          commands->clearDepthStencil(true, true, 1.0f, 0);
        color->composited_frame = g_frame;
      }
    } else {
      CompositeWorldIntoLayer(commands, color);
    }
  }

  g_layers.draw = false;
  if (g_layers.armed && color != nullptr && color->layer == GuestLayer::kComposite) {
    const bool world_draw = screen_image || self_composite ||
        ((screen_composite || scene_sprite) && g_marker_seen);
    if (!g_layers.snapped && g_marker_seen && !world_draw && color->resolution &&
        color->width == 1280)
      LayerCaptureSnap(commands, color);
    g_layers.draw = g_layers.screen == color && g_layers.ui != nullptr;
    g_layers.draw_depth = depth != nullptr && depth->texture &&
        depth->host_width == color->host_width && depth->host_height == color->host_height &&
        depth->samples == color->samples;
  }

  if (color) {
    Transition(commands, color->texture.get(), color->layout, RenderBarrierStage::GRAPHICS,
               RenderTextureLayout::COLOR_WRITE);
  }
  if (depth) {
    Transition(commands, depth->texture.get(), depth->layout, RenderBarrierStage::GRAPHICS,
               RenderTextureLayout::DEPTH_WRITE);
  }

  RenderFramebuffer* framebuffer = AcquireFramebuffer(color, depth);
  if (framebuffer == nullptr)
    return nullptr;

  BindFramebuffer(commands, framebuffer);
  g_layers.guest_framebuffer = framebuffer;
  RippleNoteDrawTarget(color);
  GuestTarget* drawn = color != nullptr ? color : depth;
  ++g_layer_draws[size_t(drawn->layer)];
  if (drawn->drawn_frame != g_frame)
    LayerTrace("first draw", color);
  drawn->drawn_frame = g_frame;
  drawn->drawn_serial = ++g_draw_serial;
  // Taken from the attachment rather than from NativeRenderScale, so a draw into
  // a target AcquireTarget declined to grow gets 1 and its viewport is left
  // alone. Colour and depth are already known to agree on size here.
  const GuestTarget* sized = color != nullptr ? color : depth;
  // Screen effects and the final copy sample the expanded world, including
  // when the guest binds a band of the screen as their destination.
  // Camera sprites can follow the marker and still belong to the world view.
  // Paused frames display a scene snapshot before any world completion marker.
  const bool full_screen = (screen_image || self_composite ||
      ((screen_composite || scene_sprite) && g_marker_seen)) &&
      sized->layer == GuestLayer::kComposite && sized->resolution &&
      sized->width == 1280 && (sized->height == 384 || sized->height == 720);
  const uint32_t content_width = sized->content_width != 0
      ? sized->content_width : framebuffer->getWidth();
  const uint32_t content_height = sized->content_height != 0
      ? sized->content_height : framebuffer->getHeight();
  // The guest's own rectangle inside the attachment, which is the whole of it
  // everywhere except the UI layer.
  if (width)
    *width = full_screen ? framebuffer->getWidth() : content_width;
  if (height)
    *height = full_screen ? framebuffer->getHeight() : content_height;
  if (scale_x)
    *scale_x = full_screen ? float(framebuffer->getWidth()) / 1280.0f : sized->scale_x;
  if (scale_y)
    *scale_y = full_screen ? float(framebuffer->getHeight()) / 720.0f : sized->scale_y;
  if (offset_x)
    *offset_x = full_screen ? 0 : sized->offset_x;
  if (offset_y)
    *offset_y = full_screen ? 0 : sized->offset_y;
  if (clip_scale_x != nullptr && clip_scale_y != nullptr)
    LayerClipScale(sized, clip_scale_x, clip_scale_y, full_screen && scene_sprite);
  return framebuffer;
}

uint32_t FrameDrawSampleCount() {
  // The layer FrameBindDrawTargets is about to pick.
  const GuestLayer layer = g_marker_seen ? GuestLayer::kComposite : g_layer;
  const GuestTarget* target = BoundColorTarget(0, layer);
  if (target == nullptr)
    target = BoundDepthTarget(layer);
  return target != nullptr ? target->samples : 1;
}

bool FrameUiLayerBegin(RenderCommandList* commands) {
  if (!g_layers.draw)
    return false;
  BindFramebuffer(commands, g_layers.draw_depth ? g_layers.framebuffer_depth.get()
                                                : g_layers.framebuffer.get());
  return true;
}

void FrameUiLayerEnd(RenderCommandList* commands) {
  if (g_layers.guest_framebuffer != nullptr)
    BindFramebuffer(commands, g_layers.guest_framebuffer);
}

const void* FrameCurrentColorTexture() {
  GuestTarget* color = BoundColorTarget(0);
  return color != nullptr ? static_cast<const void*>(color->texture.get()) : nullptr;
}

bool FrameDescribeBoundColor(uint32_t* base_tile, uint32_t* guest_width, uint32_t* guest_height,
                             uint32_t* host_width, uint32_t* host_height) {
  GuestTarget* color = BoundColorTarget(0);
  if (color == nullptr)
    return false;
  if (base_tile)
    *base_tile = color->base_tile;
  if (guest_width)
    *guest_width = color->width;
  if (guest_height)
    *guest_height = color->height;
  if (host_width)
    *host_width = color->host_width;
  if (host_height)
    *host_height = color->host_height;
  return true;
}

void ApplyPendingExtent();

// Not the place to count frames: the readback path can flush the frame's work
// mid frame, and the fresh command list that follows would look like a new one.
void FrameNotifyCommandListBegun() {
  g_bound_framebuffer = nullptr;
  // Only the batches whose frame the GPU has actually finished with. See
  // RetiredBatch: being here at all is not evidence of that, because the present
  // waits a frame further back than the one it just submitted.
  while (!g_retired.empty() && PlumeFrameRetired(g_retired.front().frame))
    g_retired.pop_front();
  g_retired_batches_held = g_retired.size();
  // After the drain, so the targets it retires get a full frame rather than
  // being freed by the very next list this opens. It declines to run on a mid
  // frame flush, which is why it tests the frame counter itself.
  ApplyPendingExtent();
}

// --- The present probe ---
//
// Logs the identity of the presented image every frame, plus how much work went
// into the frame that produced it, to find full-screen alternation: any column
// that ping-pongs between two values while the scene is static.
//
// Off unless `ES_PRESENT_PROBE` is set; its value is how many frames to log
// (default 120), following the ES_DUMP_PS convention.
uint32_t PresentProbeFrames() {
  static const uint32_t frames = [] {
    const char* value = std::getenv("ES_PRESENT_PROBE");
    if (value == nullptr)
      return 0u;
    const int parsed = std::atoi(value);
    return parsed > 0 ? uint32_t(parsed) : 120u;
  }();
  return frames;
}
uint32_t g_present_probe_logged = 0;
uint64_t g_present_probe_last_resolves = 0;
uint64_t g_present_probe_last_clears = 0;

// --- The present blit ---
//
// The guest renders at a fixed 1280x720 and the window is any size, so the
// present is a textured draw rather than a copy, which cannot scale.
//
// The scaling lives entirely in the viewport the draw is issued under, so
// stretching and letterboxing differ only in that rectangle. `present_letterbox`
// (the SDK's own cvar, default true) picks between them.
struct BlitResources {
  std::unique_ptr<RenderShader> vertex_shader;
  std::unique_ptr<RenderShader> pixel_shader;
  std::unique_ptr<RenderPipelineLayout> pipeline_layout;
  std::unique_ptr<RenderPipeline> pipeline;
  std::unique_ptr<RenderSampler> sampler;
  std::unique_ptr<RenderSampler> sampler_nearest;
  std::unique_ptr<RenderDescriptorSet> descriptor_set;

  // Which of the two the set currently holds, so a cvar change rewrites it.
  bool bound_linear = true;

  // What the set currently points at. Rewriting a descriptor set that a
  // recorded draw still reads changes that draw; it is safe here only
  // because the present fence waits before the next frame records anything.
  const RenderTexture* bound_texture = nullptr;

  bool initialized = false;
  bool failed = false;
};

BlitResources g_blit;

void PresentBlitForgetTexture() { g_blit.bound_texture = nullptr; }

bool EnsureBlitResources(RenderDevice* device) {
  if (g_blit.initialized)
    return true;
  if (g_blit.failed || device == nullptr)
    return false;

  RenderDescriptorRange ranges[] = {
      RenderDescriptorRange(RenderDescriptorRangeType::TEXTURE, 0, 1),
      RenderDescriptorRange(RenderDescriptorRangeType::SAMPLER, 1, 1),
  };
  RenderDescriptorSetDesc descriptor_set_desc(ranges, 2);

  const RenderPushConstantRange push_constants(0, 0, 0, sizeof(float),
                                               RenderShaderStageFlag::PIXEL);

  RenderPipelineLayoutDesc layout_desc;
  layout_desc.pushConstantRanges = &push_constants;
  layout_desc.pushConstantRangesCount = 1;
  layout_desc.descriptorSetDescs = &descriptor_set_desc;
  layout_desc.descriptorSetDescsCount = 1;
  layout_desc.allowInputLayout = false;
  g_blit.pipeline_layout = device->createPipelineLayout(layout_desc);

  const RenderShaderFormat shader_format = PlumeShaderFormat();
#ifdef _WIN32
  if (shader_format == RenderShaderFormat::DXIL) {
    g_blit.vertex_shader =
        device->createShader(blitVertBlobDXIL, sizeof(blitVertBlobDXIL), "VSMain", shader_format);
    g_blit.pixel_shader = device->createShader(blitPresentFragBlobDXIL,
                                               sizeof(blitPresentFragBlobDXIL), "PSMain",
                                               shader_format);
  } else
#endif
      if (shader_format == RenderShaderFormat::SPIRV) {
    g_blit.vertex_shader =
        device->createShader(blitVertBlobSPIRV, sizeof(blitVertBlobSPIRV), "VSMain", shader_format);
    g_blit.pixel_shader = device->createShader(blitPresentFragBlobSPIRV,
                                               sizeof(blitPresentFragBlobSPIRV), "PSMain",
                                               shader_format);
  }

  RenderSamplerDesc sampler_desc;
  sampler_desc.minFilter = RenderFilter::LINEAR;
  sampler_desc.magFilter = RenderFilter::LINEAR;
  sampler_desc.mipmapMode = RenderMipmapMode::NEAREST;
  sampler_desc.addressU = RenderTextureAddressMode::CLAMP;
  sampler_desc.addressV = RenderTextureAddressMode::CLAMP;
  sampler_desc.addressW = RenderTextureAddressMode::CLAMP;
  g_blit.sampler = device->createSampler(sampler_desc);
  sampler_desc.minFilter = RenderFilter::NEAREST;
  sampler_desc.magFilter = RenderFilter::NEAREST;
  g_blit.sampler_nearest = device->createSampler(sampler_desc);

  if (g_blit.vertex_shader && g_blit.pixel_shader && g_blit.pipeline_layout) {
    RenderGraphicsPipelineDesc pipeline_desc;
    pipeline_desc.pipelineLayout = g_blit.pipeline_layout.get();
    pipeline_desc.vertexShader = g_blit.vertex_shader.get();
    pipeline_desc.pixelShader = g_blit.pixel_shader.get();
    // The presented image's format, not the guest targets' one. They are the
    // same everywhere except Android; see PlumeSwapChainFormat.
    pipeline_desc.renderTargetFormat[0] = PlumeSwapChainFormat();
    pipeline_desc.renderTargetCount = 1;
    pipeline_desc.renderTargetBlend[0] = RenderBlendDesc::Copy();
    pipeline_desc.cullMode = RenderCullMode::NONE;
    pipeline_desc.depthEnabled = false;
    pipeline_desc.depthWriteEnabled = false;
    pipeline_desc.primitiveTopology = RenderPrimitiveTopology::TRIANGLE_LIST;
    g_blit.pipeline = device->createGraphicsPipeline(pipeline_desc);
  }

  g_blit.descriptor_set = device->createDescriptorSet(descriptor_set_desc);

  if (!g_blit.pipeline || !g_blit.sampler || !g_blit.sampler_nearest || !g_blit.descriptor_set) {
    REXLOG_ERROR(
        "native_renderer: could not create the present blit pipeline, so the guest's image "
        "cannot be presented");
    g_blit.failed = true;
    return false;
  }

  g_blit.initialized = true;
  return true;
}

// The SDK's presenter cvar, read every present so the setting takes effect
// without a restart. Anything other than an explicit "false" letterboxes, which
// is both the cvar's own default and the safer answer if it ever goes missing.
bool PresentLetterbox() { return rex::cvar::GetFlagByName("present_letterbox") != "false"; }

// Debug switch: with ES_NO_WINDOW_EXTENT set, the extent never follows the
// window and every resolution target stays on the cvar's own scale. Here to tell
// a resize fault that is this code's from one that was already in the swap chain
// path, which no amount of reading either can separate.
bool WindowExtentDisabled() {
  static const bool disabled = std::getenv("ES_NO_WINDOW_EXTENT") != nullptr;
  return disabled;
}

void FrameNotePresentPhase(bool active) { g_in_present = active; }

void FrameBeginWorld() {
  g_layer = GuestLayer::kWorld;
  g_marker_seen = false;
}

void FrameNoteLayerBoundary() {
  if (UiLayerDisabled())
    return;
  if (!g_marker_seen)
    ++g_layer_boundaries;
  g_marker_seen = true;
}

void FrameResetLayer() {
  // A frame that follows one with no marker is assumed to be another menu frame
  // and starts already composited, so the whole of it is drawn at the window's
  // size. A frame that follows a 3D one starts in the world layer and waits for
  // its own marker.
  g_previous_frame_had_marker = g_marker_seen;
  g_layer = (UiLayerDisabled() || g_previous_frame_had_marker) ? GuestLayer::kWorld
                                                              : GuestLayer::kComposite;
  g_marker_seen = false;
}

void FrameNoteWindowExtent(uint32_t width, uint32_t height) {
  // A new sample count rebuilds every target through the same apply a resize
  // uses, at the extent already in effect.
  if (g_target_samples != 0 && !g_extent_apply_pending &&
      NativeRenderMsaaSamples() != g_requested_samples) {
    g_requested_samples = NativeRenderMsaaSamples();
    const uint32_t samples = SupportedSamples(g_requested_samples);
    if (samples != g_target_samples) {
      g_extent_apply_pending = true;
      g_apply_extent_width = g_render_extent_width;
      g_apply_extent_height = g_render_extent_height;
      g_apply_composite_width = g_composite_extent_width;
      g_apply_composite_height = g_composite_extent_height;
      g_apply_samples = samples;
      REXLOG_INFO("native_renderer: multisampling becomes {}x", samples);
      return;
    }
  }

  if (WindowExtentDisabled())
    return;
  // A minimised window is zero sized. Keeping the extent it had is what lets the
  // guest keep rendering into targets that are still the right size when it
  // comes back, rather than tearing every one of them down and back up.
  if (width == 0 || height == 0)
    return;

  // The scale is now a fraction of the window rather than a multiple of the
  // guest's 1280x720, which is what makes 1.0 mean "render at the window's own
  // resolution" instead of "render 720p and upscale at present".
  const double pct = double(NativeRenderScale());
  constexpr uint32_t kMaxExtent = 16384;

  // Normalized render scale: at 30% render height matches 30% of 720p (216p)
  // regardless of screen resolution, scaling smoothly up to the window height.
  double target_height = double(height);
  double target_width = double(width);
  if (pct < 1.0 && height > 216) {
    constexpr double kBaseGrainyHeight = 216.0;
    const double t = std::clamp((pct - 0.30) / (1.0 - 0.30), 0.0, 1.0);
    target_height = kBaseGrainyHeight + t * (double(height) - kBaseGrainyHeight);
    target_width = double(width) * (target_height / double(height));
  } else if (pct > 1.0) {
    target_height = double(height) * pct;
    target_width = double(width) * pct;
  }
  const uint32_t want_width =
      uint32_t(std::clamp<int64_t>(std::llround(target_width), 1, kMaxExtent));
  const uint32_t want_height =
      uint32_t(std::clamp<int64_t>(std::llround(target_height), 1, kMaxExtent));

  // The window's own size is the composite layer's extent, and it is compared
  // too: a scale change that happens to leave the world extent alone still has
  // to be able to move the composite one, and vice versa.
  const uint32_t want_composite_width = std::clamp<uint32_t>(width, 1, kMaxExtent);
  const uint32_t want_composite_height = std::clamp<uint32_t>(height, 1, kMaxExtent);

  if (want_width == g_render_extent_width && want_height == g_render_extent_height &&
      want_composite_width == g_composite_extent_width &&
      want_composite_height == g_composite_extent_height) {
    g_pending_extent_width = 0;
    g_pending_extent_height = 0;
    return;
  }

  // Nothing has been built yet on the first publication, so there is nothing to
  // debounce and waiting would only mean a few frames rendered at the fallback
  // scale and then thrown away.
  const bool first = g_render_extent_width == 0;
  if (!first) {
    if (want_width != g_pending_extent_width || want_height != g_pending_extent_height) {
      g_pending_extent_width = want_width;
      g_pending_extent_height = want_height;
      g_pending_extent_frame = g_frame;
      return;
    }
    if (g_frame - g_pending_extent_frame < kExtentSettleFrames)
      return;
  }

  g_pending_extent_width = 0;
  g_pending_extent_height = 0;

  // The debounce above is what makes this safe to write to disk: a window being
  // dragged by its corner gets here once, when it stops.
  if (!first)
    PersistWindowSize();

  // The first publication has nothing built yet, so there is nothing to tear
  // down and it can take effect immediately.
  if (first) {
    g_render_extent_width = want_width;
    g_render_extent_height = want_height;
    g_composite_extent_width = want_composite_width;
    g_composite_extent_height = want_composite_height;
    ++g_extent_generation;
    REXLOG_INFO("native_renderer: render extent is {}x{} for a {}x{} window at {}x", want_width,
               want_height, width, height, pct);
    return;
  }

  // Queued rather than applied. This runs from inside the present, after the
  // frame's command list has been recorded and while it is about to be
  // submitted, so retiring what it draws into here would free those images one
  // command-list open later -- while the GPU is still reading them.
  g_extent_apply_pending = true;
  g_apply_extent_width = want_width;
  g_apply_extent_height = want_height;
  g_apply_composite_width = want_composite_width;
  g_apply_composite_height = want_composite_height;
  REXLOG_INFO("native_renderer: window is now {}x{}, so the render extent becomes {}x{} at {}x",
             width, height, want_width, want_height, pct);
}

// Retire everything built at the old extent. Only safe at the top of a frame's
// first command list: the lists are drained there, so what goes in now outlives
// the frame that was still reading it.
void ApplyPendingExtent() {
  if (!g_extent_apply_pending || g_in_present)
    return;
  g_extent_apply_pending = false;
  g_render_extent_width = g_apply_extent_width;
  g_render_extent_height = g_apply_extent_height;
  g_composite_extent_width = g_apply_composite_width;
  g_composite_extent_height = g_apply_composite_height;
  ++g_extent_generation;
  if (g_apply_samples != 0)
    g_target_samples = g_apply_samples;
  g_apply_samples = 0;

  // Same reason as the per destination rebuild: the draw path's texture sets
  // name these images by pointer and a new allocation lands on a freed one's
  // address, which the cache reads as a hit.
  DrawForgetTextureBindings();
  PresentBlitForgetTexture();

  // Explicitly, rather than letting AcquireTarget's scan decide. The scan
  // matches on geometry, so targets built at the old extent would not be found
  // again and a second set would quietly appear beside them while the guest's
  // resolves kept reading the first.
  const size_t retired_targets = g_targets.size();
  for (auto& target : g_targets) {
    target->retired = true;
    target->retired_frame = g_frame;
    RetireBatch().targets.push_back(std::move(target));
  }
  g_targets.clear();
  for (auto& entry : g_framebuffers) {
    if (entry.framebuffer)
      RetireBatch().framebuffers.push_back(std::move(entry.framebuffer));
  }
  g_framebuffers.clear();
  g_bound_framebuffer = nullptr;
  g_ripple_last_target = nullptr;

  // Every depth resolve set names a *target's* depth texture and is rebuilt only
  // when that pointer changes. A destination that sees no depth resolve before
  // the retired targets are freed keeps naming a dead address, which a target
  // allocated a frame or two later can land on; the pointer then compares equal
  // and the set keeps a view onto a texture that no longer exists. Dropping them
  // costs one rebuild per destination per resize.
  for (auto& destination : g_resolved) {
    if (destination->depth_set)
      RetireBatch().sets.push_back(std::move(destination->depth_set));
    if (destination->depth_source_view)
      RetireBatch().views.push_back(std::move(destination->depth_source_view));
    destination->depth_set_source = nullptr;
  }

  // The resolve destinations rebuild themselves on their next resolve, off the
  // generation above, so the present blit keeps the image it already has until
  // something draws over it.
  ++g_extent_rebuilds;
  REXLOG_DEBUG("native_renderer: render extent now {}x{}; {} target(s) retired",
              g_render_extent_width, g_render_extent_height, retired_targets);
}

// One-off capture of the guest image the present blit samples. It is the guest
// output before the host overlays (ImGui) are drawn on the swapchain. A request
// arms the next frame, whose end records the readbacks.
struct CaptureReadback {
  std::unique_ptr<RenderBuffer> buffer;
  uint8_t* mapped = nullptr;
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t row_bytes = 0;

  void Reset() {
    if (buffer && mapped != nullptr)
      buffer->unmap();
    buffer.reset();
    mapped = nullptr;
  }
};

struct PresentCaptureState {
  std::atomic<bool> requested{false};
  bool pending = false;
  uint64_t frame = 0;
  CaptureReadback base;
  CaptureReadback ui;
};
PresentCaptureState g_capture;

bool RecordReadback(RenderCommandList* commands, RenderTexture* texture,
                    RenderTextureLayout& layout, uint32_t w, uint32_t h,
                    CaptureReadback& readback) {
  RenderDevice* device = PlumeDevice();
  readback.Reset();
  if (device == nullptr || texture == nullptr || w == 0 || h == 0)
    return false;
  readback.row_bytes = AlignUp(w * 4, kReadbackRowAlignment);
  readback.buffer = device->createBuffer(
      RenderBufferDesc::ReadbackBuffer(uint64_t(readback.row_bytes) * h));
  if (!readback.buffer)
    return false;
  readback.mapped = static_cast<uint8_t*>(readback.buffer->map());
  if (readback.mapped == nullptr) {
    readback.buffer.reset();
    return false;
  }
  readback.width = w;
  readback.height = h;
  Transition(commands, texture, layout, RenderBarrierStage::COPY,
             RenderTextureLayout::COPY_SOURCE);
  commands->copyTextureRegion(
      RenderTextureCopyLocation::PlacedFootprint(readback.buffer.get(), kColorFormat, w, h, 1,
                                                 readback.row_bytes / 4),
      RenderTextureCopyLocation::Subresource(texture), 0, 0, 0, nullptr);
  return true;
}

void RecordPresentCapture(RenderCommandList* commands, ResolvedTexture* source) {
  g_capture.ui.Reset();
  if (g_layers.snapped && g_layers.screen != nullptr && g_layers.ui) {
    RenderTexture* ui = g_layers.ui.get();
    RenderTextureLayout* ui_layout = &g_layers.ui_layout;
    if (g_layers.samples > 1) {
      Transition(commands, g_layers.ui.get(), g_layers.ui_layout, RenderBarrierStage::COPY,
                 RenderTextureLayout::RESOLVE_SOURCE);
      Transition(commands, g_layers.ui_single.get(), g_layers.ui_single_layout,
                 RenderBarrierStage::COPY, RenderTextureLayout::RESOLVE_DEST);
      commands->resolveTexture(g_layers.ui_single.get(), g_layers.ui.get());
      ui = g_layers.ui_single.get();
      ui_layout = &g_layers.ui_single_layout;
    }
    if (RecordReadback(commands, g_layers.game.get(), g_layers.game_layout, g_layers.width,
                       g_layers.height, g_capture.base) &&
        RecordReadback(commands, ui, *ui_layout, g_layers.width, g_layers.height,
                       g_capture.ui)) {
      g_capture.pending = true;
      g_capture.frame = g_frame;
      return;
    }
    g_capture.ui.Reset();
  }
  const uint32_t w = source->image_width != 0 ? source->image_width : source->width;
  const uint32_t h = source->image_height != 0 ? source->image_height : source->height;
  if (!RecordReadback(commands, source->texture.get(), source->layout, w, h, g_capture.base))
    return;
  Transition(commands, source->texture.get(), source->layout, RenderBarrierStage::GRAPHICS,
             RenderTextureLayout::SHADER_READ);
  g_capture.pending = true;
  g_capture.frame = g_frame;
}

bool FramePreparePresent(RenderCommandList* commands) {
  // Whatever path this takes, the next frame snaps its own layers.
  struct LayerFrameEnd {
    ~LayerFrameEnd() {
      g_layers.snapped = false;
      g_layers.draw = false;
      g_layers.screen = nullptr;
      g_layers.guest_framebuffer = nullptr;
    }
  } layer_frame_end;
  ++g_frame;
  if (g_frame == 60)
    StartTargetReserve();
  ReadbackSettle(g_frame);
  ResolvedTexture* source = g_present_texture;
  PollCaptureKey();
  RippleProbeFlush();
  if (g_present_probe_logged < PresentProbeFrames()) {
    ++g_present_probe_logged;
    REXLOG_WARN(
        "native_renderer: present probe frame {} source=0x{:08X} texture={:016X} {}x{} | this "
        "frame: resolves={} clears={} | targets={} resolved={}",
        g_present_probe_logged, source ? source->address : 0,
        source ? uintptr_t(source->texture.get()) : 0, source ? source->width : 0,
        source ? source->height : 0, g_resolves_copied - g_present_probe_last_resolves,
        g_clears_applied - g_present_probe_last_clears, g_targets.size(), g_resolved.size());
    g_present_probe_last_resolves = g_resolves_copied;
    g_present_probe_last_clears = g_clears_applied;
  }
  if (source == nullptr || !source->texture) {
    ++g_composites_skipped;
    return false;
  }

  if (source->width == 0 || source->height == 0) {
    ++g_composites_skipped;
    return false;
  }
  if (!EnsureBlitResources(PlumeDevice())) {
    ++g_composites_skipped;
    return false;
  }

  // The draw reads it, so it is transitioned here rather than in the pass: the
  // pass has the framebuffer bound, and Plume's Vulkan backend ends the render
  // pass around a barrier issued inside one.
  Transition(commands, source->texture.get(), source->layout, RenderBarrierStage::GRAPHICS,
             RenderTextureLayout::SHADER_READ);
  // A request arms the frame about to begin; its own end takes the readbacks.
  if (g_layers.armed) {
    RecordPresentCapture(commands, source);
    g_layers.armed = false;
  } else if (!g_capture.pending && g_capture.requested.exchange(false)) {
    g_layers.armed = true;
  }

  const bool linear = !NativeRenderPixelatedScaling();
  if (g_blit.bound_texture != source->texture.get() || g_blit.bound_linear != linear) {
    g_blit.bound_texture = source->texture.get();
    g_blit.bound_linear = linear;
    g_blit.descriptor_set->setTexture(0, source->texture.get(), RenderTextureLayout::SHADER_READ);
    g_blit.descriptor_set->setSampler(
        1, linear ? g_blit.sampler.get() : g_blit.sampler_nearest.get());
  }
  return true;
}

void FramePresentGuestImage(RenderCommandList* commands, uint32_t width, uint32_t height) {
  ResolvedTexture* source = g_present_texture;
  if (source == nullptr || !source->texture || !g_blit.initialized || width == 0 || height == 0)
    return;

  // Where the guest's image lands in the window. Stretching is the whole target;
  // letterboxing is the largest rectangle of the source's aspect ratio that fits
  // inside it, centred, with the bars left to the caller's clear.
  float x = 0.0f;
  float y = 0.0f;
  float w = float(width);
  float h = float(height);
  // Fit the image that exists, not the guest's 16:9 idea of it. A world layer
  // copy is already the window's shape with no margin to mark it as framed, so
  // measuring the guest size here pillarboxes it for the frame it is presented.
  const uint32_t source_w = source->image_width != 0 ? source->image_width : source->width;
  const uint32_t source_h = source->image_height != 0 ? source->image_height : source->height;
  if (PresentLetterbox() && source_w != 0 && source_h != 0) {
    const float scale = std::min(w / float(source_w), h / float(source_h));
    w = float(source_w) * scale;
    h = float(source_h) * scale;
    x = (float(width) - w) * 0.5f;
    y = (float(height) - h) * 0.5f;
  }

  commands->setViewports(RenderViewport(x, y, w, h));
  commands->setScissors(RenderRect(int32_t(x), int32_t(y), int32_t(x + w), int32_t(y + h)));
  commands->setPipeline(g_blit.pipeline.get());
  commands->setGraphicsPipelineLayout(g_blit.pipeline_layout.get());
  commands->setGraphicsDescriptorSet(g_blit.descriptor_set.get(), 0);
  const float inv_gamma = 1.0f / eternalsonata::DisplayGamma();
  commands->setGraphicsPushConstants(0, &inv_gamma, 0, sizeof(inv_gamma));
  commands->drawInstanced(3, 1, 0, 0);

  // Whatever draws next (the overlay) expects the whole window, and this is the
  // only place that narrows it.
  commands->setViewports(RenderViewport(0.0f, 0.0f, float(width), float(height)));
  commands->setScissors(RenderRect(0, 0, int32_t(width), int32_t(height)));

  ++g_composites;
}

void RequestPresentCapture() { g_capture.requested.store(true); }

bool TakePresentCapture(std::vector<uint8_t>& rgba, int& width, int& height) {
  std::vector<uint8_t> ui;
  return TakePresentCaptureLayers(rgba, width, height, ui);
}

bool TakePresentCaptureLayers(std::vector<uint8_t>& rgba, int& width, int& height,
                              std::vector<uint8_t>& ui_rgba) {
  if (!g_capture.pending || !PlumeFrameRetired(g_capture.frame))
    return false;
  g_capture.pending = false;
  ui_rgba.clear();
  if (!g_capture.base.mapped) {
    g_capture.ui.Reset();
    return false;
  }
  const uint32_t w = g_capture.base.width;
  const uint32_t h = g_capture.base.height;
  rgba.resize(size_t(w) * h * 4);
  for (uint32_t y = 0; y < h; ++y) {
    const uint8_t* in = g_capture.base.mapped + size_t(y) * g_capture.base.row_bytes;
    uint8_t* out = rgba.data() + size_t(y) * w * 4;
    for (uint32_t x = 0; x < w; ++x) {
      out[x * 4 + 0] = in[x * 4 + 2];
      out[x * 4 + 1] = in[x * 4 + 1];
      out[x * 4 + 2] = in[x * 4 + 0];
      out[x * 4 + 3] = 255;
    }
  }
  // The layer is premultiplied; PNG and canvas want straight alpha. Additive
  // light over nothing has colour but no coverage, so its brightest channel
  // stands in for the coverage it lacks.
  bool any_ui = false;
  if (g_capture.ui.mapped && g_capture.ui.width == w && g_capture.ui.height == h) {
    ui_rgba.resize(size_t(w) * h * 4);
    for (uint32_t y = 0; y < h; ++y) {
      const uint8_t* in = g_capture.ui.mapped + size_t(y) * g_capture.ui.row_bytes;
      uint8_t* out = ui_rgba.data() + size_t(y) * w * 4;
      for (uint32_t x = 0; x < w; ++x) {
        const uint32_t r = in[x * 4 + 2];
        const uint32_t g = in[x * 4 + 1];
        const uint32_t b = in[x * 4 + 0];
        const uint32_t a = std::max({uint32_t(in[x * 4 + 3]), r, g, b});
        if (a == 0) {
          std::memset(out + x * 4, 0, 4);
          continue;
        }
        any_ui = true;
        out[x * 4 + 0] = uint8_t((r * 255 + a / 2) / a);
        out[x * 4 + 1] = uint8_t((g * 255 + a / 2) / a);
        out[x * 4 + 2] = uint8_t((b * 255 + a / 2) / a);
        out[x * 4 + 3] = uint8_t(a);
      }
    }
  }
  if (!any_ui)
    ui_rgba.clear();
  width = int(w);
  height = int(h);
  // The one-off buffers are not kept: a capture is rare.
  g_capture.base.Reset();
  g_capture.ui.Reset();
  return true;
}

RenderFormat FrameColorFormat() { return kColorFormat; }
RenderFormat FrameDepthFormat() { return kDepthFormat; }

void ShutdownFrameTargets() {
  // Release the worker's references while the device is still alive.
  if (g_preparing_targets.valid())
    g_preparing_targets.wait();
  g_preparing_targets = {};
  g_spare_targets.clear();
  // Before the buffers go: the readback layer holds pointers into them and has
  // guest pages protected on their behalf, and leaving those protected would
  // fault the guest on memory nothing is watching any more.
  ReadbackForgetAll();
  g_capture.pending = false;
  g_capture.base.Reset();
  g_capture.ui.Reset();
  g_layers.armed = false;
  g_layers.snapped = false;
  g_layers.draw = false;
  g_layers.screen = nullptr;
  g_layers.guest_framebuffer = nullptr;
  LayerCaptureRelease(false);
  for (auto& resolved : g_resolved) {
    if (resolved->readback && resolved->readback_mapped != nullptr) {
      resolved->readback->unmap();
      resolved->readback_mapped = nullptr;
    }
  }

  g_bound_framebuffer = nullptr;
  g_retired.clear();
  g_framebuffers.clear();
  g_targets.clear();
  g_resolved.clear();
  for (bool& bound : g_bound_color_valid)
    bound = false;
  g_bound_depth_valid = false;
  g_present_texture = nullptr;
  // The probe's ids are raw pointers into what was just destroyed, so a new
  // texture could land on an old address and inherit its id.
  g_ripple_texture_ids.clear();
  g_ripple_last_target = nullptr;
  // So a device that comes back up republishes the extent rather than believing
  // targets it no longer has are the right size.
  g_render_extent_width = 0;
  g_render_extent_height = 0;
  g_pending_extent_width = 0;
  g_pending_extent_height = 0;
}

}  // namespace eternalsonata

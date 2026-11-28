// eternalsonata - ReXGlue Recompiled Project
//
// The guest frame, expressed as host render targets.
//
// The mirror in native_renderer_d3d.cpp decodes what the guest asked for; this
// turns that into Plume resources and records work into the frame's command
// list.
//
// The model follows the console rather than D3D9. A 360 title renders into
// EDRAM, which the surface objects carve up by tile, and then resolves a
// rectangle of it out to main memory where it becomes sampleable. A host
// render target is keyed by the EDRAM region a surface occupies, not by the
// surface object's address: the guest can create and destroy surface objects
// over the same tiles, and two surfaces over the same tiles are the same image
// as far as the hardware is concerned.
//
// No Plume types appear in this header; the guest facing hooks include it, and
// Plume drags in d3d12.h and windows.h behind it.

#pragma once

#include <cstdint>

#include "native_renderer_d3d.h"

namespace eternalsonata {

// Bind state, mirrored from the guest's own. Passing the decoded surface rather
// than its guest address keeps the decode (and its validity check) on the mirror
// side, where the layout is documented.
void FrameSetColorSurface(uint32_t index, const Surface* surface);
void FrameSetDepthSurface(const Surface* surface);

// D3DDevice__Clear, applied to whatever is bound. `flags` is D3DCLEAR_TARGET,
// _ZBUFFER and _STENCIL; `argb` is the packed D3DCOLOR the guest passed.
void FrameClear(uint32_t flags, uint32_t argb, float z, uint32_t stencil);

// D3DDevice__Resolve. `source` is the low 3 bits of the resolve flags: 0..3 are
// the colour targets, 4 is the depth stencil.
//
// The destination is described by the guest resource it names: its base address
// (which is what a later texture bind is recognised by) and its size. The
// rectangle is the region of the render target being resolved and (dest_x,
// dest_y) is where it lands in the destination. This title renders 720p through
// EDRAM in horizontal bands and resolves each band to its own row range of the
// same destination texture, so ignoring the offset would stretch one band over
// the whole screen.
//
// `dest_fetch` is the destination resource's own fetch constant rather than
// just its address and extent, because the readback path lays the image out the
// way the guest expects to read it: format, tiling, pitch and endianness all
// come from there. `memory_base` is the guest memory base the same path writes
// through.
void FrameResolve(uint32_t source, uint8_t* memory_base, const TextureFetch& dest_fetch,
                  int32_t src_x1, int32_t src_y1, int32_t src_x2, int32_t src_y2, int32_t dest_x,
                  int32_t dest_y);

// Counters for the swap-time summary.
// Look up a resolved texture by guest base address. Returns nullptr if the
// address is not a resolve destination. This is what connects a SetTexture
// bind to the render target the frame layer produced.
//
// The extent the caller is sampling at has to match the one that was resolved.
// An address is not a render target forever: the guest can free the buffer and
// load an ordinary texture into it, and without this an old render target would
// keep being served in its place.
// `format`, when known, is checked against the resolve's and a mismatch logged.
constexpr uint32_t kAnyFormat = ~0u;
void* FrameResolveTextureByAddress(uint32_t address, uint32_t width, uint32_t height,
                                   uint32_t format = kAnyFormat);

// True when that same lookup would hand back a render target whose host image is
// not the guest's own size, i.e. one the render scale shrank or grew. The guest's
// own end of frame composite quad samples one of these, so it is what upscales
// the world to the window and it does so with the sampler the guest asked for.
bool FrameResolveTextureIsScaled(uint32_t address, uint32_t width, uint32_t height);

// The host:guest size ratio of the freshest resolve at that address and size,
// 1:1 when there is none or it is not scaled. The draw state shader needs it to
// widen the footprint of a scaled tap (see footprint_texture0); IsScaled is a
// lighter way to ask the same question without the ratios.
bool FrameResolveTextureScale(uint32_t address, uint32_t width, uint32_t height, float* scale_x,
                              float* scale_y);

// The host texture currently bound as colour target 0, for the read-write
// hazard check in the draw layer: a resolve destination handed back by
// FrameResolveTextureByAddress is the render target itself rather than a copy
// of it, so a shader that samples the scene behind itself can end up reading
// the very image it is writing.
const void* FrameCurrentColorTexture();

// Samples per pixel of the targets the next draw lands in, for the pipeline it
// is built with.
uint32_t FrameDrawSampleCount();

// Which guest surface colour target 0 currently stands for, for the layer probe
// in the draw layer: the question it answers is whether the UI draws into the
// banded screen target or into a surface of its own, and a target is only
// distinguishable by the tile and the guest extent behind it.
bool FrameDescribeBoundColor(uint32_t* base_tile, uint32_t* guest_width, uint32_t* guest_height,
                             uint32_t* host_width, uint32_t* host_height);

// The host frame currently being recorded, counted at the present. The readback
// path needs it to know whether a copy it recorded has actually run yet: a
// resolve in an earlier frame has completed by definition, because the present
// waits on its fence.
uint64_t FrameIndex();

// Scene setup selects world targets before any clears or draws.
void FrameBeginWorld();

// The guest has crossed from the world half of its frame into the UI half, so
// every draw from here to the end of the frame belongs to the composite layer,
// which is rendered at the window's own size rather than at the render scale.
// Idempotent within a frame.
void FrameNoteLayerBoundary();

// Back to the world layer. Called once per guest swap, which is the only real
// frame boundary the draw path has.
void FrameResetLayer();

// Shared by scene geometry and camera based shadow projections.
void FrameWorldClipScale(float* x, float* y);

void LogFrameSummary();

}  // namespace eternalsonata

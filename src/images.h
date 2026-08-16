// ============================================================================
//  images.h - asset pack access and software compositing.
//
//  assets.qpk is embedded as an RCDATA resource: pre-scaled BGRA bitmaps, each
//  zlib-deflated. Storing raw pixels rather than PNG means no image decoder is
//  needed - mz is already linked for the save format, so inflate is free.
//
//  Compositing is done in software into a 32bpp buffer rather than with GDI,
//  because GDI has no alpha-correct path without pulling in msimg32, and the
//  banner/face/scrim stack needs real per-pixel alpha.
// ============================================================================
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <string>
#include <vector>
#include <cstdint>

namespace img {

// 0xAARRGGBB, straight (non-premultiplied) alpha.
struct Image {
    int w = 0, h = 0;
    std::vector<uint32_t> px;
    bool valid() const { return w > 0 && h > 0 && (int)px.size() == w * h; }
    uint32_t at(int x, int y) const { return px[(size_t)y * w + x]; }
};

// Loads and caches by name; returns nullptr if the pack lacks that entry.
// Names: "banner_epilogue", "banner_ch1".."banner_ch9", "face_<CharacterId>".
const Image* Get(const char* name);

// Chapter art for a save. actName is the raw id ("Act8A", "Prologue",
// "Epilogue"). The sheet has no prologue stripe and no chapter 10 stripe, so
// the prologue borrows chapter 5 and Act10 falls back to chapter 9.
const Image* BannerForAct(const std::string& actName);
const Image* FaceForCharacter(const std::string& characterId);

// --- compositing ------------------------------------------------------------

// Scale src to fill dst's full extent, cropping overflow (centre anchored).
void DrawCover(Image& dst, const Image& src);

// As DrawCover, but with the crop window scaled by 'zoom' (>1 = closer) and
// slid by panX/panY, each in the range -1..1 across the available slack.
// Driving these from a slow oscillator gives the still art a sense of depth.
void DrawCoverPanZoom(Image& dst, const Image& src, float zoom, float panX, float panY);

// Alpha-blend src into dst at (x,y), scaled to sw x sh. Nearest-neighbour is
// enough: assets are stored close to their display size.
void DrawScaled(Image& dst, const Image& src, int x, int y, int sw, int sh,
                int alpha = 255);

// Multiply the whole image toward black. 0 = untouched, 255 = black.
void Darken(Image& dst, int amount);

// Horizontal scrim: full strength at the left edge, fading out by 'width'.
void ScrimLeft(Image& dst, int width, int strength);

// Flat colour fill.
void Fill(Image& dst, COLORREF c);

// Glass overlay: a broad diagonal sheen, a bright hairline along the top edge,
// a darker one along the bottom, and a soft corner vignette. Applied after the
// content so it reads as a pane sitting over the art rather than part of it.
void GlassOverlay(Image& dst, float sweep);

// Blit an Image to a DC. Honours the DC's clip region, so callers can select a
// rounded region first to get rounded corners.
void Blit(HDC dc, int x, int y, const Image& src);

} // namespace img

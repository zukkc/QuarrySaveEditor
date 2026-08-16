#include "images.h"
#include "comp/deflate.h"
#include "resource.h"
#include <cstring>
#include <map>
#include <algorithm>
#include <cmath>

namespace img {

namespace {

#pragma pack(push, 1)
struct PakEntry {
    char     name[24];
    uint32_t w, h, off, comp, raw;
};
#pragma pack(pop)

struct Pack {
    const uint8_t* base = nullptr;   // resource bytes
    size_t         size = 0;
    const PakEntry* table = nullptr;
    uint32_t        count = 0;
    const uint8_t*  data = nullptr;
    bool            ready = false;
};

Pack g_pack;
std::map<std::string, Image> g_cache;

void EnsurePack()
{
    if (g_pack.ready) return;
    g_pack.ready = true;                       // only try once

    HMODULE mod = GetModuleHandleW(nullptr);
    HRSRC r = FindResourceW(mod, MAKEINTRESOURCEW(IDR_ASSETS), RT_RCDATA);
    if (!r) return;
    HGLOBAL g = LoadResource(mod, r);
    if (!g) return;
    const uint8_t* p = (const uint8_t*)LockResource(g);
    DWORD n = SizeofResource(mod, r);
    if (!p || n < 8) return;
    if (memcmp(p, "QPK1", 4) != 0) return;

    uint32_t cnt;
    memcpy(&cnt, p + 4, 4);
    size_t tableBytes = (size_t)cnt * sizeof(PakEntry);
    if (8 + tableBytes > n) return;

    g_pack.base  = p;
    g_pack.size  = n;
    g_pack.count = cnt;
    g_pack.table = (const PakEntry*)(p + 8);
    g_pack.data  = p + 8 + tableBytes;
}

inline uint32_t Blend(uint32_t dst, uint32_t src, int extraAlpha)
{
    int a = (int)((src >> 24) & 0xFF);
    if (extraAlpha < 255) a = a * extraAlpha / 255;
    if (a == 0)   return dst;
    if (a == 255) return src | 0xFF000000u;

    int sr = (src >> 16) & 0xFF, sg = (src >> 8) & 0xFF, sb = src & 0xFF;
    int dr = (dst >> 16) & 0xFF, dg = (dst >> 8) & 0xFF, db = dst & 0xFF;
    int r = (sr * a + dr * (255 - a)) / 255;
    int gg = (sg * a + dg * (255 - a)) / 255;
    int b = (sb * a + db * (255 - a)) / 255;
    return 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)gg << 8) | (uint32_t)b;
}

} // namespace

// ---------------------------------------------------------------------------
const Image* Get(const char* name)
{
    if (!name || !*name) return nullptr;
    auto it = g_cache.find(name);
    if (it != g_cache.end())
        return it->second.valid() ? &it->second : nullptr;

    EnsurePack();
    Image& out = g_cache[name];               // negative results cache too
    if (!g_pack.base) return nullptr;

    const PakEntry* e = nullptr;
    for (uint32_t i = 0; i < g_pack.count; ++i) {
        char nm[25]; memcpy(nm, g_pack.table[i].name, 24); nm[24] = 0;
        if (strcmp(nm, name) == 0) { e = &g_pack.table[i]; break; }
    }
    if (!e) return nullptr;

    size_t dataOff = (size_t)(g_pack.data - g_pack.base);
    if (dataOff + e->off + e->comp > g_pack.size) return nullptr;
    if (e->raw != e->w * e->h * 4u) return nullptr;

    std::vector<uint8_t> raw;
    if (!util::comp::inflateZlib(g_pack.data + e->off, e->comp, raw, e->raw))
        return nullptr;
    if (raw.size() != e->raw) return nullptr;

    out.w = (int)e->w;
    out.h = (int)e->h;
    out.px.resize((size_t)out.w * out.h);
    // stored BGRA -> 0xAARRGGBB
    for (size_t i = 0; i < out.px.size(); ++i) {
        uint8_t b = raw[i * 4 + 0], g = raw[i * 4 + 1],
                r = raw[i * 4 + 2], a = raw[i * 4 + 3];
        out.px[i] = ((uint32_t)a << 24) | ((uint32_t)r << 16) |
                    ((uint32_t)g << 8)  | (uint32_t)b;
    }
    return &out;
}

// ---------------------------------------------------------------------------
const Image* BannerForAct(const std::string& act)
{
    if (act.empty()) return Get("banner_ch5");
    if (act == "Epilogue") return Get("banner_epilogue");
    if (act == "Prologue") return Get("banner_ch5");   // no prologue stripe

    if (act.compare(0, 3, "Act") == 0) {
        // "Act8A" / "Act10C" -> leading digits only
        int n = 0; size_t i = 3;
        while (i < act.size() && act[i] >= '0' && act[i] <= '9') {
            n = n * 10 + (act[i] - '0'); ++i;
        }
        if (n >= 10) n = 9;                            // no chapter 10 stripe
        if (n >= 1) {
            char buf[32];
            wsprintfA(buf, "banner_ch%d", n);
            return Get(buf);
        }
    }
    return Get("banner_ch5");
}

const Image* FaceForCharacter(const std::string& id)
{
    if (id.empty()) return nullptr;
    std::string n = "face_" + id;
    return Get(n.c_str());
}

// ---------------------------------------------------------------------------
void Fill(Image& dst, COLORREF c)
{
    uint32_t v = 0xFF000000u | ((uint32_t)GetRValue(c) << 16) |
                 ((uint32_t)GetGValue(c) << 8) | (uint32_t)GetBValue(c);
    for (uint32_t& p : dst.px) p = v;
}

void DrawCover(Image& dst, const Image& src)
{
    if (!dst.valid() || !src.valid()) return;
    // scale factor that covers both axes, then centre the crop
    double sx = (double)dst.w / src.w, sy = (double)dst.h / src.h;
    double s = (sx > sy) ? sx : sy;
    double cw = dst.w / s, ch = dst.h / s;          // source rect size
    double ox = (src.w - cw) * 0.5, oy = (src.h - ch) * 0.5;

    for (int y = 0; y < dst.h; ++y) {
        int syi = (int)(oy + (y + 0.5) * ch / dst.h);
        if (syi < 0) syi = 0;
        if (syi >= src.h) syi = src.h - 1;
        uint32_t* drow = &dst.px[(size_t)y * dst.w];
        for (int x = 0; x < dst.w; ++x) {
            int sxi = (int)(ox + (x + 0.5) * cw / dst.w);
            if (sxi < 0) sxi = 0;
            if (sxi >= src.w) sxi = src.w - 1;
            drow[x] = src.at(sxi, syi) | 0xFF000000u;
        }
    }
}

void DrawCoverPanZoom(Image& dst, const Image& src, float zoom, float panX, float panY)
{
    if (!dst.valid() || !src.valid()) return;
    if (zoom < 1.0f) zoom = 1.0f;

    double sx = (double)dst.w / src.w, sy = (double)dst.h / src.h;
    double s = ((sx > sy) ? sx : sy) * zoom;
    double cw = dst.w / s, ch = dst.h / s;          // source rect to sample
    double slackX = (src.w - cw) * 0.5, slackY = (src.h - ch) * 0.5;
    double ox = slackX + slackX * panX;
    double oy = slackY + slackY * panY;
    if (ox < 0) ox = 0;
    if (oy < 0) oy = 0;
    if (ox + cw > src.w) ox = src.w - cw;
    if (oy + ch > src.h) oy = src.h - ch;

    for (int y = 0; y < dst.h; ++y) {
        int syi = (int)(oy + (y + 0.5) * ch / dst.h);
        if (syi < 0) syi = 0;
        if (syi >= src.h) syi = src.h - 1;
        uint32_t* drow = &dst.px[(size_t)y * dst.w];
        for (int x = 0; x < dst.w; ++x) {
            int sxi = (int)(ox + (x + 0.5) * cw / dst.w);
            if (sxi < 0) sxi = 0;
            if (sxi >= src.w) sxi = src.w - 1;
            drow[x] = src.at(sxi, syi) | 0xFF000000u;
        }
    }
}

void DrawScaled(Image& dst, const Image& src, int x0, int y0, int sw, int sh,
                int alpha)
{
    if (!dst.valid() || !src.valid() || sw <= 0 || sh <= 0) return;
    for (int y = 0; y < sh; ++y) {
        int dy = y0 + y;
        if (dy < 0 || dy >= dst.h) continue;
        int syi = y * src.h / sh;
        if (syi >= src.h) syi = src.h - 1;
        uint32_t* drow = &dst.px[(size_t)dy * dst.w];
        for (int x = 0; x < sw; ++x) {
            int dx = x0 + x;
            if (dx < 0 || dx >= dst.w) continue;
            int sxi = x * src.w / sw;
            if (sxi >= src.w) sxi = src.w - 1;
            drow[dx] = Blend(drow[dx], src.at(sxi, syi), alpha);
        }
    }
}

void Darken(Image& dst, int amount)
{
    if (amount <= 0) return;
    if (amount > 255) amount = 255;
    int keep = 255 - amount;
    for (uint32_t& p : dst.px) {
        int r = ((p >> 16) & 0xFF) * keep / 255;
        int g = ((p >> 8)  & 0xFF) * keep / 255;
        int b = ( p        & 0xFF) * keep / 255;
        p = 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
    }
}

void ScrimLeft(Image& dst, int width, int strength)
{
    if (!dst.valid() || width <= 0) return;
    if (strength > 255) strength = 255;
    for (int x = 0; x < width && x < dst.w; ++x) {
        // quadratic falloff reads more naturally than linear here
        int t = (width - x) * 255 / width;
        int a = strength * t * t / (255 * 255);
        if (a <= 0) continue;
        int keep = 255 - a;
        for (int y = 0; y < dst.h; ++y) {
            uint32_t& p = dst.px[(size_t)y * dst.w + x];
            int r = ((p >> 16) & 0xFF) * keep / 255;
            int g = ((p >> 8)  & 0xFF) * keep / 255;
            int b = ( p        & 0xFF) * keep / 255;
            p = 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
        }
    }
}

void GlassOverlay(Image& dst, float sweep)
{
    if (!dst.valid()) return;
    const int w = dst.w, h = dst.h;
    const float fw = (float)(w > 1 ? w - 1 : 1);
    const float fh = (float)(h > 1 ? h - 1 : 1);

    for (int y = 0; y < h; ++y) {
        float fy = y / fh;
        uint32_t* row = &dst.px[(size_t)y * w];
        for (int x = 0; x < w; ++x) {
            float fx = x / fw;
            int r = (row[x] >> 16) & 0xFF, g = (row[x] >> 8) & 0xFF, b = row[x] & 0xFF;

            float add = 0.0f;

            // 1. Aero's defining feature: a bright glossy upper half with a
            //    hard horizontal break at the midline, dimmer below.
            if (fy < 0.5f) {
                float k = 1.0f - fy / 0.5f;          // 1 at top, 0 at midline
                add += 30.0f + 34.0f * k * k;
            } else {
                float k = (fy - 0.5f) / 0.5f;
                add += 10.0f * (1.0f - k);
            }

            // 2. diagonal specular streak travelling across the pane
            float d = (fx * 0.75f + (1.0f - fy) * 0.25f) - sweep;
            add += expf(-(d * d) / 0.012f) * 46.0f;

            // 3. edge hairlines: bright top, bright-ish left, dark bottom
            if (y == 0)          add += 70.0f;
            else if (y == 1)     add += 40.0f;
            else if (y == 2)     add += 16.0f;
            if (x <= 1)          add += 26.0f;
            if (y >= h - 2)      add -= 34.0f;
            if (x >= w - 2)      add -= 10.0f;

            r += (int)add; g += (int)add; b += (int)(add * 1.06f);   // cool tint

            // 4. corner vignette for depth
            float cx = fx - 0.5f, cy = fy - 0.5f;
            float v = 1.0f - 0.9f * (cx * cx * 0.9f + cy * cy);
            if (v < 0.62f) v = 0.62f;
            r = (int)(r * v); g = (int)(g * v); b = (int)(b * v);

            r = (r < 0) ? 0 : (r > 255 ? 255 : r);
            g = (g < 0) ? 0 : (g > 255 ? 255 : g);
            b = (b < 0) ? 0 : (b > 255 ? 255 : b);
            row[x] = 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
        }
    }
}

void Blit(HDC dc, int x, int y, const Image& src)
{
    if (!src.valid()) return;
    BITMAPINFO bi;
    ZeroMemory(&bi, sizeof(bi));
    bi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth       = src.w;
    bi.bmiHeader.biHeight      = -src.h;         // top-down
    bi.bmiHeader.biPlanes      = 1;
    bi.bmiHeader.biBitCount    = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    SetDIBitsToDevice(dc, x, y, src.w, src.h, 0, 0, 0, src.h,
                      src.px.data(), &bi, DIB_RGB_COLORS);
}

} // namespace img

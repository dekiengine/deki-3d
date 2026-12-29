#include "Raster3D.h"
#include "Math3D.h"
#include "deki-rendering/Upscale.h"
#include "deki-rendering/PixelFormat.h"

#include <deki/LogSystem.h>

#include <algorithm>
#include <chrono>
#if defined(__XTENSA__)
#include <xtensa/config/core-isa.h>  // XCHAL_HAVE_FP_RECIP
#endif
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <type_traits>
#include <thread>

#if defined(ESP_PLATFORM)
#include "esp_pthread.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#endif

#if defined(ESP32)
#else
#endif
namespace Deki3D
{
namespace
{

// Screen coordinates are 28.4: four fractional bits give the edge functions
// sub-pixel precision without the products leaving 64 bits.
constexpr int kSubBits = 4;
constexpr int kSubScale = 1 << kSubBits;

// Depth is 24.8 over a 16-bit depth range. 16 fractional bits would push the
// accumulator past INT32_MAX at the far plane; eight is already more than the
// depth buffer can resolve.
constexpr int kDepthFrac = 8;
constexpr int32_t kDepthMax = 0xFFFF;

// Texture coordinates are 16.16 texels. A 1024-texel axis leaves plenty of
// headroom before the accumulator overflows, and wrapping is a mask.
constexpr int kUvFrac = 16;

inline Deki::Vector3 ReadVec3(const void* vertex, int16_t offset)
{
    const float* f = reinterpret_cast<const float*>(static_cast<const uint8_t*>(vertex) + offset);
    return Deki::Vector3(f[0], f[1], f[2]);
}

inline void ReadUV(const void* vertex, int16_t offset, float& u, float& v)
{
    const float* f = reinterpret_cast<const float*>(static_cast<const uint8_t*>(vertex) + offset);
    u = f[0];
    v = f[1];
}

inline uint32_t ReadColor(const void* vertex, int16_t offset)
{
    uint32_t c;
    std::memcpy(&c, static_cast<const uint8_t*>(vertex) + offset, sizeof(c));
    return c;
}

/// 0xAABBGGRR down to RGB565.
inline uint16_t To565(uint32_t rgba)
{
    const uint32_t r = (rgba >> 0) & 0xFF;
    const uint32_t g = (rgba >> 8) & 0xFF;
    const uint32_t b = (rgba >> 16) & 0xFF;
    return static_cast<uint16_t>(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

/// Scales an RGB565 pixel by a shade per channel in 0..64 (32 is the colour
/// as it is), kept within each channel.
inline uint16_t Shade565RGB(uint16_t c, uint32_t sr, uint32_t sg, uint32_t sb)
{
    const uint32_t r = std::min<uint32_t>(((c >> 11) * sr) >> 5, 31);
    const uint32_t g = std::min<uint32_t>((((c >> 5) & 0x3Fu) * sg) >> 5, 63);
    const uint32_t b = std::min<uint32_t>(((c & 0x1Fu) * sb) >> 5, 31);
    return static_cast<uint16_t>((r << 11) | (g << 5) | b);
}

/// Scales an RGB565 pixel by shade in 0..32 with one multiply: green moved up
/// to bits 21..26 leaves every channel the shade's 5 bits to grow into below
/// the next, so each comes out as its own multiply would make it (checked for
/// every colour and shade), with one mask the span loop can keep.
inline uint16_t Shade565(uint16_t c, uint32_t shade)
{
    uint32_t x = (static_cast<uint32_t>(c) | (static_cast<uint32_t>(c) << 16)) & 0x07E0F81Fu;
    x = (x * shade >> 5) & 0x07E0F81Fu;
    return static_cast<uint16_t>(x | (x >> 16));
}

/// Plane gradients of a screen-linear attribute across a triangle. invW, z,
/// u/w and v/w are all linear in screen space, which is why the span loop can
/// step them with adds.
struct Gradient
{
    float dx = 0.0f;
    float dy = 0.0f;
    float at0 = 0.0f;
};

inline Gradient MakeGradient(float f0, float f1, float f2, float x0, float y0, float x1, float y1, float x2, float y2,
                             float invArea)
{
    Gradient g;
    g.at0 = f0;
    g.dx = ((f1 - f0) * (y2 - y0) - (f2 - f0) * (y1 - y0)) * invArea;
    g.dy = ((f2 - f0) * (x1 - x0) - (f1 - f0) * (x2 - x0)) * invArea;
    return g;
}

// floor and ceil by a cast, which truncates toward zero, and a correction:
// the same results as std::floor and std::ceil for anything an int holds, and
// a few instructions, where those are calls on some cores (Xtensa's).
inline int FloorToInt(float f)
{
    const int i = static_cast<int>(f);
    return i - (f < static_cast<float>(i) ? 1 : 0);
}

inline int CeilToInt(float f)
{
    const int i = static_cast<int>(f);
    return i + (f > static_cast<float>(i) ? 1 : 0);
}

// 1 / x, for x not 0. On an Xtensa FPU (the ESP32-S3's) a divide is a
// library call, costing a span about 76 cycles with its register-window
// spills; there it is the FPU's reciprocal estimate and two Newton steps,
// inline, each doubling its correct bits to the float's 24, within an ulp of
// the divide. Elsewhere the divide itself.
inline float Reciprocal(float x)
{
#if defined(__XTENSA__) && XCHAL_HAVE_FP_RECIP
    float r;
    __asm__("recip0.s %0, %1" : "=f"(r) : "f"(x));
    r = r + r * (1.0f - x * r);
    r = r + r * (1.0f - x * r);
    return r;
#else
    return 1.0f / x;
#endif
}

inline float Eval(const Gradient& g, float dxFromV0, float dyFromV0)
{
    return g.at0 + g.dx * dxFromV0 + g.dy * dyFromV0;
}

/// True when the mesh's bounding box is wholly outside the view.
///
/// Moves the eight corners to clip space and checks whether all of them fail
/// one of the six planes. Conservative: a box straddling two planes without
/// touching the frustum is kept, but nothing visible is ever culled. Eight
/// transforms, against the thousands the mesh would cost.
bool BoxOutsideFrustum(const Deki::Vector3& lo, const Deki::Vector3& hi, const Deki::Mat4& mvp)
{
    // No bounds is min == max == 0; culling on that would hide the mesh
    // whenever the origin left the view.
    if (lo.x > hi.x || lo.y > hi.y || lo.z > hi.z)
    {
        return false;
    }
    if (lo.x == hi.x && lo.y == hi.y && lo.z == hi.z)
    {
        return false;
    }

    int outside[6] = { 0, 0, 0, 0, 0, 0 };
    for (int corner = 0; corner < 8; ++corner)
    {
        const Deki::Vector3 point((corner & 1) ? hi.x : lo.x, (corner & 2) ? hi.y : lo.y, (corner & 4) ? hi.z : lo.z);
        float w = 1.0f;
        const Deki::Vector3 clip = Deki3D::TransformPoint(mvp, point, w);
        if (clip.x < -w)
        {
            ++outside[0];
        }
        if (clip.x > w)
        {
            ++outside[1];
        }
        if (clip.y < -w)
        {
            ++outside[2];
        }
        if (clip.y > w)
        {
            ++outside[3];
        }
        if (clip.z < -w)
        {
            ++outside[4];
        }
        if (clip.z > w)
        {
            ++outside[5];
        }
    }
    for (int plane = 0; plane < 6; ++plane)
    {
        if (outside[plane] == 8)
        {
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// The inner loop, one instance per texture layout and framebuffer format.
// ---------------------------------------------------------------------------

/// What a span needs from its triangle, fixed across the span.
struct SpanArgs
{
    uint8_t* fbRow;      // start of this scanline in the framebuffer
    uint16_t* depthRow;  // indexed by x, like fbRow
    int x0, x1;          // inclusive
    int32_t u, v, z;     // at x0, fixed point
    int32_t du, dv, dz;
    const Texture3D* tex;
    bool alphaTest;
    bool lit;
    // The light per channel, 0..64 (32 is the colour as it is); grey when
    // the three are one value no brighter than the colour, which Shade565
    // does with two multiplies.
    uint32_t shadeR, shadeG, shadeB;
    bool grey;
    uint16_t flat565;  // untextured colour, as RGB565 and as 8-bit channels
    uint8_t flatR, flatG, flatB;
    int uMask, vMask, wShift;
    bool depthTest, depthWrite;
};

/// The texture side of a span: none (the flat colour), a palette of RGB565 or
/// of 24-bit colours, or texels of one TexelFormat.
enum class TexKind
{
    Flat,
    Palette,
    Palette888,
    Palette888Blocked,
    RGB565,
    RGB565A8,
    RGB888,
    RGBA8888,
    ALPHA8
};

constexpr bool IsPalette888(TexKind kind)
{
    return kind == TexKind::Palette888 || kind == TexKind::Palette888Blocked;
}

/// The texel of a texture of kind `K` at `u`, `v` in 16.16.
template <TexKind K>
inline int TexelAt(int32_t u, int32_t v, int uMask, int vMask, int wShift)
{
    const int x = (u >> kUvFrac) & uMask;
    const int y = (v >> kUvFrac) & vMask;
    if constexpr (K == TexKind::Palette888Blocked)
    {
        return static_cast<int>(BlockedTexel(x, y, wShift));
    }
    else
    {
        return (y << wShift) + x;
    }
}

/// Scales 8-bit channels by a shade each in 0..64, as Shade565RGB does for a
/// 565 pixel.
inline void Shade8(uint8_t& r, uint8_t& g, uint8_t& b, uint32_t sr, uint32_t sg, uint32_t sb)
{
    r = static_cast<uint8_t>(std::min<uint32_t>((r * sr) >> 5, 255));
    g = static_cast<uint8_t>(std::min<uint32_t>((g * sg) >> 5, 255));
    b = static_cast<uint8_t>(std::min<uint32_t>((b * sb) >> 5, 255));
}

/// Scales a 32-bit pixel, held as its red and blue (0x00RR00BB) and its
/// green (0x0000GG00), by shade in 0..32, as Shade8 does each channel, with
/// two multiplies: red and blue are 16 bits apart, so each has room for the
/// shade's 5 bits below the other, and neither carries into it. No clamp is
/// needed, since a shade of 32 or less never brightens.
inline void Shade8888(uint32_t& rb, uint32_t& g, uint32_t shade)
{
    rb = (rb * shade >> 5) & 0x00FF00FFu;
    g = (g * shade >> 5) & 0x0000FF00u;
}

/// The same by a shade per channel in 0..64, clamped within each.
inline void Shade8888RGB(uint32_t& rb, uint32_t& g, uint32_t sr, uint32_t sg, uint32_t sb)
{
    const uint32_t r = std::min<uint32_t>(((rb >> 16) * sr) >> 5, 255);
    const uint32_t b = std::min<uint32_t>(((rb & 0xFFu) * sb) >> 5, 255);
    rb = (r << 16) | b;
    g = std::min<uint32_t>(((g >> 8) * sg) >> 5, 255) << 8;
}

/// Fills one span and returns how many pixels it wrote: any framebuffer
/// format and texture, through 8-bit channels and the 2D blitter's pixel
/// helpers. An RGB565 framebuffer with a flat, palette or RGB565 texture
/// takes FillSpan565 instead, an ARGB8888 one with a flat, RGB565, RGB888 or
/// RGBA8888 texture FillSpan8888, and an RGB888 one with a flat, palette,
/// RGB565 or RGB888 texture FillSpan888. With alphaTest, a texel whose
/// alpha is below half is a hole.
/// `Wide`: a word a pixel, as a tile's scratch keeps an RGB888 one.
template <TexKind K, Deki::ColorFormat F, bool Wide = false>
uint32_t FillSpan(const SpanArgs& a)
{
    int32_t u = a.u, v = a.v, z = a.z;
    uint32_t written = 0;
    for (int x = a.x0; x <= a.x1; ++x)
    {
        const int32_t depth = z >> kDepthFrac;
        if (!a.depthTest || depth < static_cast<int32_t>(a.depthRow[x]))
        {
            bool write = true;
            int texel = 0;
            if constexpr (K != TexKind::Flat)
            {
                texel = TexelAt<K>(u, v, a.uMask, a.vMask, a.wShift);
            }

            uint8_t r = a.flatR, g = a.flatG, b = a.flatB, al = 255;
            if constexpr (K == TexKind::Palette)
            {
                const uint8_t idx = a.tex->pixels[texel];
                if (a.alphaTest && idx == 0)
                {
                    write = false;
                }
                else
                {
                    DekiPixel::UnpackRGB565(a.tex->palette[idx], r, g, b);
                }
            }
            else if constexpr (IsPalette888(K))
            {
                const uint8_t idx = a.tex->pixels[texel];
                if (a.alphaTest && idx == 0)
                {
                    write = false;
                }
                else
                {
                    const uint32_t c = a.tex->palette888[idx];
                    r = static_cast<uint8_t>(c);
                    g = static_cast<uint8_t>(c >> 8);
                    b = static_cast<uint8_t>(c >> 16);
                }
            }
            else if constexpr (K == TexKind::RGB565)
            {
                const uint16_t c = DekiPixel::FromMemory565(reinterpret_cast<const uint16_t*>(a.tex->pixels)[texel]);
                if (a.alphaTest && c == 0xF81F)
                {
                    write = false;
                }
                else
                {
                    DekiPixel::UnpackRGB565(c, r, g, b);
                }
            }
            else if constexpr (K == TexKind::RGB565A8)
            {
                DekiPixel::ReadSrcPixel<DekiPixel::SrcKind::RGB565A8>(a.tex->pixels + texel * 3, true, r, g, b, al);
            }
            else if constexpr (K == TexKind::RGB888)
            {
                DekiPixel::ReadSrcPixel<DekiPixel::SrcKind::RGB888>(a.tex->pixels + texel * 3, false, r, g, b, al);
            }
            else if constexpr (K == TexKind::RGBA8888)
            {
                DekiPixel::ReadSrcPixel<DekiPixel::SrcKind::RGBA8888>(a.tex->pixels + texel * 4, true, r, g, b, al);
            }
            else if constexpr (K == TexKind::ALPHA8)
            {
                // Coverage only: the colour is the material's.
                al = a.tex->pixels[texel];
            }
            if (a.alphaTest && al < 128)
            {
                write = false;
            }
            if (write)
            {
                if (a.lit)
                {
                    Shade8(r, g, b, a.shadeR, a.shadeG, a.shadeB);
                }
                if constexpr (Wide)
                {
                    reinterpret_cast<uint32_t*>(a.fbRow)[x] =
                        static_cast<uint32_t>(r) | (static_cast<uint32_t>(g) << 8) | (static_cast<uint32_t>(b) << 16);
                }
                else
                {
                    DekiPixel::WriteDstPixel<F>(a.fbRow, static_cast<size_t>(x), r, g, b, 255);
                }
            }

            if (write)
            {
                if (a.depthWrite)
                {
                    a.depthRow[x] = static_cast<uint16_t>(depth);
                }
                ++written;
            }
        }
        if constexpr (K != TexKind::Flat)
        {
            u += a.du;
            v += a.dv;
        }
        z += a.dz;
    }
    return written;
}

/// An RGB565 framebuffer with a flat, palette or RGB565 texture: 565
/// arithmetic and magenta holes. This path must stay pixel-identical, since
/// the RGB565 device output depends on it. The arithmetic is on 565 values;
/// texels and the framebuffer hold them in memory's byte order
/// (DekiPixel::ToMemory565), so they are converted on the way in and out,
/// which costs nothing unless the board is big-endian.
///
/// The span's settings are read once into locals, so the loop keeps them in
/// registers: through the framebuffer and depth stores the compiler cannot
/// tell they do not change, and it read them again for every pixel. The
/// shading (`Shade`: none, grey, per channel), the cutout, and the depth test
/// and write both on (`Depth`, as they are but for an effect) are chosen
/// once per triangle, not tested per pixel. It counts the pixels it skips,
/// which are few, rather than those it writes: the count is off the path of
/// a pixel written, where the loop has no register to spare for it.
template <TexKind K, int Shade, bool Cutout, bool Depth>
uint32_t FillSpan565(const SpanArgs& a)
{
    uint16_t* const fb = reinterpret_cast<uint16_t*>(a.fbRow);
    uint16_t* const depthRow = a.depthRow;
    const bool depthTest = Depth || a.depthTest;
    const bool depthWrite = Depth || a.depthWrite;
    const uint8_t* const pixels = K != TexKind::Flat ? a.tex->pixels : nullptr;
    const uint16_t* const palette = K == TexKind::Palette ? a.tex->palette : nullptr;
    const uint16_t flat = a.flat565;
    const int uMask = a.uMask, vMask = a.vMask, wShift = a.wShift;
    const int32_t du = a.du, dv = a.dv, dz = a.dz;
    const uint32_t shadeR = a.shadeR, shadeG = a.shadeG, shadeB = a.shadeB;
    const int x1 = a.x1;
    int32_t u = a.u, v = a.v, z = a.z;
    uint32_t skipped = 0;
    for (int x = a.x0; x <= x1; ++x)
    {
        const int32_t depth = z >> kDepthFrac;
        if (depthTest && depth >= static_cast<int32_t>(depthRow[x]))
        {
            ++skipped;
        }
        else
        {
            uint16_t color = flat;
            bool write = true;
            if constexpr (K != TexKind::Flat)
            {
                const int texel = (((v >> kUvFrac) & vMask) << wShift) + ((u >> kUvFrac) & uMask);
                if constexpr (K == TexKind::Palette)
                {
                    const uint8_t idx = pixels[texel];
                    if (Cutout && idx == 0)
                    {
                        write = false;
                    }
                    else
                    {
                        color = palette[idx];
                    }
                }
                else
                {
                    color = DekiPixel::FromMemory565(reinterpret_cast<const uint16_t*>(pixels)[texel]);
                    if (Cutout && color == 0xF81F)  // magenta is the hole
                    {
                        write = false;
                    }
                }
            }
            if (write)
            {
                if constexpr (Shade == 1)
                {
                    color = Shade565(color, shadeR);
                }
                else if constexpr (Shade == 2)
                {
                    color = Shade565RGB(color, shadeR, shadeG, shadeB);
                }
                fb[x] = DekiPixel::ToMemory565(color);
                if (depthWrite)
                {
                    depthRow[x] = static_cast<uint16_t>(depth);
                }
            }
            else
            {
                ++skipped;
            }
        }
        if constexpr (K != TexKind::Flat)
        {
            u += du;
            v += dv;
        }
        z += dz;
    }
    return a.x1 >= a.x0 ? static_cast<uint32_t>(a.x1 - a.x0 + 1) - skipped : 0;
}

/// An ARGB8888 framebuffer (a handheld's, the desktop's) with a flat, RGB565,
/// RGB888 or RGBA8888 texture: FillSpan565's loop for 32-bit pixels, and
/// pixel-identical to the generic one, which an RGB888 framebuffer still
/// takes and the tests compare it against. A pixel is kept as its red and
/// blue (0x00RR00BB) and its green (0x0000GG00), so a grey light shades it
/// with two multiplies and it is put together with two ors. A flat colour is
/// shaded once, before the loop, since it is the same at every pixel; it and
/// an RGB888 texture have no holes, so they take no cutout. As in
/// FillSpan565, the settings are read once into locals, the shading, cutout
/// and depth are chosen per triangle, and it counts the pixels it skips.
template <TexKind K, int Shade, bool Cutout, bool Depth>
uint32_t FillSpan8888(const SpanArgs& a)
{
    uint32_t* const fb = reinterpret_cast<uint32_t*>(a.fbRow);
    uint16_t* const depthRow = a.depthRow;
    const bool depthTest = Depth || a.depthTest;
    const bool depthWrite = Depth || a.depthWrite;
    const uint8_t* const pixels = K != TexKind::Flat ? a.tex->pixels : nullptr;
    const int uMask = a.uMask, vMask = a.vMask, wShift = a.wShift;
    const int32_t du = a.du, dv = a.dv, dz = a.dz;
    const uint32_t shadeR = a.shadeR, shadeG = a.shadeG, shadeB = a.shadeB;
    uint32_t flat = 0;
    if constexpr (K == TexKind::Flat)
    {
        uint32_t rb = (static_cast<uint32_t>(a.flatR) << 16) | a.flatB;
        uint32_t g = static_cast<uint32_t>(a.flatG) << 8;
        if constexpr (Shade == 1)
        {
            Shade8888(rb, g, shadeR);
        }
        else if constexpr (Shade == 2)
        {
            Shade8888RGB(rb, g, shadeR, shadeG, shadeB);
        }
        flat = 0xFF000000u | rb | g;
    }
    const int x1 = a.x1;
    int32_t u = a.u, v = a.v, z = a.z;
    uint32_t skipped = 0;
    for (int x = a.x0; x <= x1; ++x)
    {
        const int32_t depth = z >> kDepthFrac;
        if (depthTest && depth >= static_cast<int32_t>(depthRow[x]))
        {
            ++skipped;
        }
        else
        {
            uint32_t color = flat;
            bool write = true;
            if constexpr (K != TexKind::Flat)
            {
                const int texel = (((v >> kUvFrac) & vMask) << wShift) + ((u >> kUvFrac) & uMask);
                uint32_t rb = 0, g = 0;
                if constexpr (K == TexKind::RGB565)
                {
                    const uint32_t c = DekiPixel::FromMemory565(reinterpret_cast<const uint16_t*>(pixels)[texel]);
                    if (Cutout && c == 0xF81Fu)  // magenta is the hole
                    {
                        write = false;
                    }
                    // Each channel shifted up to its top bits, as UnpackRGB565.
                    rb = ((c & 0xF800u) << 8) | ((c & 0x001Fu) << 3);
                    g = (c & 0x07E0u) << 5;
                }
                else if constexpr (K == TexKind::RGB888)
                {
                    const uint8_t* const p = pixels + texel * 3;
                    rb = (static_cast<uint32_t>(p[0]) << 16) | p[2];
                    g = static_cast<uint32_t>(p[1]) << 8;
                }
                else  // RGBA8888
                {
                    const uint8_t* const p = pixels + texel * 4;
                    if (Cutout && p[3] < 128)
                    {
                        write = false;
                    }
                    rb = (static_cast<uint32_t>(p[0]) << 16) | p[2];
                    g = static_cast<uint32_t>(p[1]) << 8;
                }
                if constexpr (Shade == 1)
                {
                    Shade8888(rb, g, shadeR);
                }
                else if constexpr (Shade == 2)
                {
                    Shade8888RGB(rb, g, shadeR, shadeG, shadeB);
                }
                color = 0xFF000000u | rb | g;
            }
            if (write)
            {
                fb[x] = color;
                if (depthWrite)
                {
                    depthRow[x] = static_cast<uint16_t>(depth);
                }
            }
            else
            {
                ++skipped;
            }
        }
        if constexpr (K != TexKind::Flat)
        {
            u += du;
            v += dv;
        }
        z += dz;
    }
    return a.x1 >= a.x0 ? static_cast<uint32_t>(a.x1 - a.x0 + 1) - skipped : 0;
}

/// A 24-bit pixel, red in the low byte: three bytes, or a word of its own as
/// a tile's scratch keeps it (TileTarget::pixelBytes).
template <int Bytes>
inline void StorePixel888(uint8_t* out, uint32_t color)
{
    if constexpr (Bytes == 4)
    {
        *reinterpret_cast<uint32_t*>(out) = color;
    }
    else
    {
        out[0] = static_cast<uint8_t>(color);
        out[1] = static_cast<uint8_t>(color >> 8);
        out[2] = static_cast<uint8_t>(color >> 16);
    }
}

/// An RGB888 framebuffer (an HDMI screen's) with a flat, palette, RGB565 or
/// RGB888 texture: FillSpan8888's loop for three bytes a pixel, and
/// pixel-identical to the generic one. A pixel is kept as its red and blue
/// (0x00BB00RR) and its green (0x0000GG00), red in the low byte, as they are
/// in memory.
template <TexKind K, int Shade, bool Cutout, bool Depth, int Bytes = 3>
[[gnu::always_inline]] inline uint32_t FillSpan888(const SpanArgs& a)
{
    uint16_t* const depthRow = a.depthRow;
    const bool depthTest = Depth || a.depthTest;
    const bool depthWrite = Depth || a.depthWrite;
    const uint8_t* const pixels = K != TexKind::Flat ? a.tex->pixels : nullptr;
    const uint16_t* const palette = K == TexKind::Palette ? a.tex->palette : nullptr;
    const uint32_t* const palette888 = IsPalette888(K) ? a.tex->palette888 : nullptr;
    const int uMask = a.uMask, vMask = a.vMask, wShift = a.wShift;
    const int32_t du = a.du, dv = a.dv, dz = a.dz;
    const uint32_t shadeR = a.shadeR, shadeG = a.shadeG, shadeB = a.shadeB;
    // Shade8888 keeps each channel in its place, so the halves may hold blue
    // above red as well; the shade a channel takes changes places with it.
    auto shaded = [shadeR, shadeG, shadeB](uint32_t rb, uint32_t g)
    {
        if constexpr (Shade == 1)
        {
            Shade8888(rb, g, shadeR);
        }
        else if constexpr (Shade == 2)
        {
            Shade8888RGB(rb, g, shadeB, shadeG, shadeR);
        }
        return rb | g;
    };
    uint32_t flat = 0;
    if constexpr (K == TexKind::Flat)
    {
        flat = shaded((static_cast<uint32_t>(a.flatB) << 16) | a.flatR, static_cast<uint32_t>(a.flatG) << 8);
    }
    const int x1 = a.x1;
    uint8_t* out = a.fbRow + static_cast<size_t>(a.x0) * Bytes;
    int32_t u = a.u, v = a.v, z = a.z;
    uint32_t skipped = 0;
    for (int x = a.x0; x <= x1; ++x, out += Bytes)
    {
        const int32_t depth = z >> kDepthFrac;
        if (depthTest && depth >= static_cast<int32_t>(depthRow[x]))
        {
            ++skipped;
        }
        else
        {
            uint32_t color = flat;
            bool write = true;
            if constexpr (K != TexKind::Flat)
            {
                const int texel = TexelAt<K>(u, v, uMask, vMask, wShift);
                if constexpr (IsPalette888(K))
                {
                    const uint8_t idx = pixels[texel];
                    if (Cutout && idx == 0)
                    {
                        write = false;
                    }
                    color = palette888[idx];
                    if constexpr (Shade != 0)
                    {
                        color = shaded(color & 0x00FF00FFu, color & 0x0000FF00u);
                    }
                }
                else if constexpr (K == TexKind::RGB888)
                {
                    const uint8_t* const p = pixels + texel * 3;
                    color = shaded((static_cast<uint32_t>(p[2]) << 16) | p[0], static_cast<uint32_t>(p[1]) << 8);
                }
                else
                {
                    uint32_t c = 0;
                    if constexpr (K == TexKind::Palette)
                    {
                        const uint8_t idx = pixels[texel];
                        if (Cutout && idx == 0)
                        {
                            write = false;
                        }
                        c = palette[idx];
                    }
                    else
                    {
                        c = DekiPixel::FromMemory565(reinterpret_cast<const uint16_t*>(pixels)[texel]);
                        if (Cutout && c == 0xF81Fu)  // magenta is the hole
                        {
                            write = false;
                        }
                    }
                    // Each channel shifted up to its top bits, as UnpackRGB565.
                    color = shaded(((c & 0x001Fu) << 19) | ((c & 0xF800u) >> 8), (c & 0x07E0u) << 5);
                }
            }
            if (write)
            {
                StorePixel888<Bytes>(out, color);
                if (depthWrite)
                {
                    depthRow[x] = static_cast<uint16_t>(depth);
                }
            }
            else
            {
                ++skipped;
            }
        }
        if constexpr (K != TexKind::Flat)
        {
            u += du;
            v += dv;
        }
        z += dz;
    }
    return a.x1 >= a.x0 ? static_cast<uint32_t>(a.x1 - a.x0 + 1) - skipped : 0;
}

/// The loops a palette texture on a 24-bit screen takes, in fast memory
/// where a board has it (DEKI_FAST_ATTR, which a template cannot carry).
template <TexKind K, bool Cutout>
[[gnu::always_inline]] inline uint32_t FastSpan(const SpanArgs& a)
{
    return FillSpan888<K, 0, Cutout, true>(a);
}
DEKI_FAST_ATTR uint32_t FillBlocks888(const SpanArgs& a)
{
    return FastSpan<TexKind::Palette888Blocked, false>(a);
}
DEKI_FAST_ATTR uint32_t FillBlocksCut888(const SpanArgs& a)
{
    return FastSpan<TexKind::Palette888Blocked, true>(a);
}

/// The loop that fills a span, chosen once per triangle: its texture kind,
/// the framebuffer's format, and for an RGB565, RGB888 or ARGB8888
/// framebuffer its shading and cutout, which `a` already holds.
using SpanFn = uint32_t (*)(const SpanArgs&);

template <TexKind K, bool Cutout>
SpanFn Span565For(const SpanArgs& a)
{
    const bool depth = a.depthTest && a.depthWrite;
    if (!a.lit)
    {
        return depth ? &FillSpan565<K, 0, Cutout, true> : &FillSpan565<K, 0, Cutout, false>;
    }
    if (a.grey)
    {
        return depth ? &FillSpan565<K, 1, Cutout, true> : &FillSpan565<K, 1, Cutout, false>;
    }
    return depth ? &FillSpan565<K, 2, Cutout, true> : &FillSpan565<K, 2, Cutout, false>;
}

template <TexKind K, bool Cutout>
SpanFn Span8888For(const SpanArgs& a)
{
    const bool depth = a.depthTest && a.depthWrite;
    if (!a.lit)
    {
        return depth ? &FillSpan8888<K, 0, Cutout, true> : &FillSpan8888<K, 0, Cutout, false>;
    }
    if (a.grey)
    {
        return depth ? &FillSpan8888<K, 1, Cutout, true> : &FillSpan8888<K, 1, Cutout, false>;
    }
    return depth ? &FillSpan8888<K, 2, Cutout, true> : &FillSpan8888<K, 2, Cutout, false>;
}

template <TexKind K, bool Cutout>
SpanFn Span888For(const SpanArgs& a)
{
    const bool depth = a.depthTest && a.depthWrite;
    if constexpr (K == TexKind::Palette888Blocked)
    {
        if (depth && !a.lit)
        {
            return Cutout ? &FillBlocksCut888 : &FillBlocks888;
        }
    }
    if (!a.lit)
    {
        return depth ? &FillSpan888<K, 0, Cutout, true> : &FillSpan888<K, 0, Cutout, false>;
    }
    if (a.grey)
    {
        return depth ? &FillSpan888<K, 1, Cutout, true> : &FillSpan888<K, 1, Cutout, false>;
    }
    return depth ? &FillSpan888<K, 2, Cutout, true> : &FillSpan888<K, 2, Cutout, false>;
}

/// The same into a tile's scratch, a word a pixel.
template <TexKind K>
SpanFn SpanWideFor(const SpanArgs& a)
{
    if constexpr (K == TexKind::RGB565A8 || K == TexKind::RGBA8888 || K == TexKind::ALPHA8)
    {
        return &FillSpan<K, Deki::ColorFormat::RGB888, true>;
    }
    else
    {
        constexpr bool kHoles = K != TexKind::Flat && K != TexKind::RGB888;
        const bool depth = a.depthTest && a.depthWrite;
        const int shade = !a.lit ? 0 : a.grey ? 1 : 2;
        auto pick = [depth, shade](auto cutout) -> SpanFn
        {
            constexpr bool kCutout = decltype(cutout)::value;
            switch (shade)
            {
                case 0: return depth ? &FillSpan888<K, 0, kCutout, true, 4> : &FillSpan888<K, 0, kCutout, false, 4>;
                case 1: return depth ? &FillSpan888<K, 1, kCutout, true, 4> : &FillSpan888<K, 1, kCutout, false, 4>;
                default: return depth ? &FillSpan888<K, 2, kCutout, true, 4> : &FillSpan888<K, 2, kCutout, false, 4>;
            }
        };
        if constexpr (kHoles)
        {
            if (a.alphaTest)
            {
                return pick(std::true_type{});
            }
        }
        return pick(std::false_type{});
    }
}

template <TexKind K>
SpanFn SpanFor(Deki::ColorFormat format, const SpanArgs& a, bool wide)
{
    if (wide)
    {
        return SpanWideFor<K>(a);
    }
    if constexpr (K == TexKind::Flat || K == TexKind::Palette || K == TexKind::RGB565)
    {
        if (format == Deki::ColorFormat::RGB565)
        {
            return a.alphaTest ? Span565For<K, true>(a) : Span565For<K, false>(a);
        }
    }
    if constexpr (K == TexKind::Flat || K == TexKind::RGB888)
    {
        if (format == Deki::ColorFormat::ARGB8888)
        {
            return Span8888For<K, false>(a);  // nothing to cut out
        }
        if (format == Deki::ColorFormat::RGB888)
        {
            return Span888For<K, false>(a);
        }
    }
    if constexpr (K == TexKind::Palette || IsPalette888(K) || K == TexKind::RGB565)
    {
        if (format == Deki::ColorFormat::RGB888)
        {
            return a.alphaTest ? Span888For<K, true>(a) : Span888For<K, false>(a);
        }
    }
    if constexpr (K == TexKind::RGB565 || K == TexKind::RGBA8888)
    {
        if (format == Deki::ColorFormat::ARGB8888)
        {
            return a.alphaTest ? Span8888For<K, true>(a) : Span8888For<K, false>(a);
        }
    }
    switch (format)
    {
        case Deki::ColorFormat::RGB565: return &FillSpan<K, Deki::ColorFormat::RGB565>;
        case Deki::ColorFormat::RGB888: return &FillSpan<K, Deki::ColorFormat::RGB888>;
        case Deki::ColorFormat::ARGB8888: return &FillSpan<K, Deki::ColorFormat::ARGB8888>;
        case Deki::ColorFormat::RGB565A8: return &FillSpan<K, Deki::ColorFormat::RGB565A8>;
    }
    return nullptr;
}

/// `wide`: an RGB888 pixel is a word (TileTarget::pixelBytes).
SpanFn ChooseSpan(TexKind kind, Deki::ColorFormat format, const SpanArgs& a, bool wide)
{
    switch (kind)
    {
        case TexKind::Flat: return SpanFor<TexKind::Flat>(format, a, wide);
        case TexKind::Palette: return SpanFor<TexKind::Palette>(format, a, wide);
        case TexKind::Palette888: return SpanFor<TexKind::Palette888>(format, a, wide);
        case TexKind::Palette888Blocked: return SpanFor<TexKind::Palette888Blocked>(format, a, wide);
        case TexKind::RGB565: return SpanFor<TexKind::RGB565>(format, a, wide);
        case TexKind::RGB565A8: return SpanFor<TexKind::RGB565A8>(format, a, wide);
        case TexKind::RGB888: return SpanFor<TexKind::RGB888>(format, a, wide);
        case TexKind::RGBA8888: return SpanFor<TexKind::RGBA8888>(format, a, wide);
        case TexKind::ALPHA8: return SpanFor<TexKind::ALPHA8>(format, a, wide);
    }
    return nullptr;
}

// A loop kept a function of its own: within a larger one its numbers do not
// all stay in registers, which costs it more than the call.
#if defined(__GNUC__)
#define DEKI_OWN_LOOP __attribute__((noinline))
#elif defined(_MSC_VER)
#define DEKI_OWN_LOOP __declspec(noinline)
#else
#define DEKI_OWN_LOOP
#endif

/// A triangle over a 24-bit palette texture in blocks, its texture and depth
/// stepping evenly: what Raster3D::FillQuick draws a tile's part of. A row
/// divides nothing and converts nothing: its ends are the last row's plus a
/// step, and so are its values. Positions are pixels from the target's first;
/// a checkerboard's pixel k of a row is at 2k + aside.
struct QuickTriangle
{
    /// Rows between two corners' heights: where they begin and end, in 16.16,
    /// so that the first and the last position inside are those rounded down.
    struct Piece
    {
        int32_t leftX, leftStep, rightX, rightStep;
        int rows;
    };
    Piece pieces[3];
    int count;
    // The one the next row is in
    int piece;
    // The first and last position drawn
    int fromX, toX;
    // Of the next row: the other of 0 and 1 a row on
    int32_t aside;
    // The next row's first pixel
    uint8_t* colour;
    ptrdiff_t colourStep;
    uint16_t* depth;
    ptrdiff_t depthStep;
    // At the next row's position 0, a position on and a row down. Fixed
    // point, turning over freely.
    uint32_t z, zX, zY;
    uint32_t u, v, uX, vX, uY, vY;
    const Texture3D* tex;
    // Pixels looked at
    uint32_t covered;
};

/// Passes the rows that show nothing: those with no pixel's middle inside, or
/// hidden by what was drawn before. False when that is all of them. `kShift`
/// is 1 for a checkerboard.
template <int kShift>
DEKI_OWN_LOOP bool FindQuickRow(QuickTriangle& t)
{
    const int32_t first = t.fromX, last = t.toX;
    const uint16_t* depth = t.depth;
    const ptrdiff_t depthStep = t.depthStep;
    const uint32_t zX = t.zX, zY = t.zY;
    const int32_t dz = static_cast<int32_t>(zX << kShift);
    uint32_t rowZ = t.z;
    int32_t aside = t.aside;
    uint32_t covered = 0;
    int passed = 0;
    bool found = false;
    for (; t.piece < t.count; ++t.piece)
    {
        QuickTriangle::Piece& half = t.pieces[t.piece];
        int32_t leftX = half.leftX, rightX = half.rightX;
        const int32_t leftStep = half.leftStep, rightStep = half.rightStep;
        int rows = half.rows;
        for (; rows > 0; --rows)
        {
            int32_t from = leftX >> 16, to = rightX >> 16;
            from = from < first ? first : from;
            to = to > last ? last : to;
            if constexpr (kShift != 0)
            {
                from = (from - aside + 1) >> 1;
                to = (to - aside) >> 1;
            }
            if (from <= to)
            {
                int32_t z = static_cast<int32_t>(rowZ + zX * static_cast<uint32_t>((from << kShift) + aside));
                const uint16_t* d = depth + from;
                const uint16_t* const end = depth + to;
                do
                {
                    if ((z >> kDepthFrac) < static_cast<int32_t>(*d))
                    {
                        found = true;
                        break;
                    }
                    z += dz;
                } while (++d <= end);
                if (found)
                {
                    break;
                }
                covered += static_cast<uint32_t>(to - from + 1);
            }
            leftX += leftStep;
            rightX += rightStep;
            rowZ += zY;
            depth += depthStep;
            ++passed;
            if constexpr (kShift != 0)
            {
                aside ^= 1;
            }
        }
        half.leftX = leftX;
        half.rightX = rightX;
        half.rows = rows;
        if (found)
        {
            break;
        }
    }
    t.depth += depthStep * passed;
    t.colour += t.colourStep * passed;
    t.z = rowZ;
    t.aside = aside;
    t.covered += covered;
    return found;
}

/// A texel's place in a texture in blocks, stepped as one number across and
/// one down that lie in each other's gaps: across keeps bits 0 to 3 and from
/// 7 up, down bits 4 to 6 and those past the width's, each above kFrac bits
/// of its own fraction. A step has every bit of the other's set, so a carry
/// runs through them; a mask then clears them. The two together, less the
/// fraction, are where the texel is.
struct BlockSteps
{
    static constexpr int kFrac = 11;
    static constexpr uint32_t kFraction = (1u << kFrac) - 1;
    uint32_t uKeep, vKeep;
    // How far up down's higher bits begin
    int vHigh;

    explicit BlockSteps(const Texture3D& tex)
    {
        // A blocked texture is at least 16 by 8.
        const uint32_t uTexels = static_cast<uint32_t>(tex.width - 1), vTexels = static_cast<uint32_t>(tex.height - 1);
        vHigh = kFrac + 3 + tex.widthShift;
        uKeep = kFraction | (15u << kFrac) | ((uTexels & ~15u) << (kFrac + 3));
        vKeep = kFraction | (7u << (kFrac + 4)) | ((vTexels >> 3) << vHigh);
    }
    /// Out of 16.16.
    uint32_t Across(uint32_t u) const
    {
        constexpr uint32_t kLow = (16u << kFrac) - 1;
        return ((u >> (16 - kFrac)) & kLow) | ((u >> (13 - kFrac)) & uKeep & ~kLow);
    }
    uint32_t Down(uint32_t v) const
    {
        return ((v >> (16 - kFrac)) & kFraction) | ((v >> (12 - kFrac)) & (7u << (kFrac + 4))) |
               (((v >> 19) << vHigh) & vKeep);
    }
};

/// How FillQuickRows leaves a pixel: three bytes, a word of a tile's scratch
/// (StorePixel888), or an ARGB8888 one.
enum class QuickPixel
{
    Bytes,
    Word,
    Argb
};

/// Draws the rows left; the pixels written.
template <QuickPixel P, int kShift>
DEKI_OWN_LOOP uint32_t FillQuickRows(QuickTriangle& t)
{
    constexpr int kBytes = P == QuickPixel::Bytes ? 3 : 4;
    const uint8_t* const pixels = t.tex->pixels;
    const uint32_t* const palette = t.tex->palette888;
    const BlockSteps steps(*t.tex);
    const uint32_t uKeep = steps.uKeep, vKeep = steps.vKeep;
    // Read out of `t` once: the compiler cannot tell that the pixels written
    // are not it.
    const uint32_t uX = t.uX, vX = t.vX, zX = t.zX, uY = t.uY, vY = t.vY, zY = t.zY;
    const int32_t first = t.fromX, last = t.toX;
    const ptrdiff_t colourStep = t.colourStep, depthStep = t.depthStep;
    const uint32_t acrossStep = steps.Across(uX << kShift) | ~uKeep, downStep = steps.Down(vX << kShift) | ~vKeep;
    const int32_t dz = static_cast<int32_t>(zX << kShift);
    uint32_t rowU = t.u, rowV = t.v, rowZ = t.z;
    uint8_t* colour = t.colour;
    uint16_t* depth = t.depth;
    int32_t aside = t.aside;
    uint32_t written = 0, covered = 0;
    for (int p = t.piece; p < t.count; ++p)
    {
        const QuickTriangle::Piece half = t.pieces[p];
        int32_t leftX = half.leftX, rightX = half.rightX;
        for (int rows = half.rows; rows > 0; --rows)
        {
            int32_t from = leftX >> 16, to = rightX >> 16;
            leftX += half.leftStep;
            rightX += half.rightStep;
            from = from < first ? first : from;
            to = to > last ? last : to;
            if constexpr (kShift != 0)
            {
                from = (from - aside + 1) >> 1;
                to = (to - aside) >> 1;
            }
            if (from <= to)
            {
                uint32_t at = static_cast<uint32_t>((from << kShift) + aside);
                int32_t z = static_cast<int32_t>(rowZ + zX * at);
                uint16_t* d = depth + from;
                uint16_t* const end = depth + to + 1;
                covered += static_cast<uint32_t>(to - from + 1);
                do
                {
                    // Behind something: on to the first pixel that is not.
                    if ((z >> kDepthFrac) >= static_cast<int32_t>(*d))
                    {
                        z += dz;
                        ++d;
                        continue;
                    }
                    from = static_cast<int32_t>(d - depth);
                    at = static_cast<uint32_t>((from << kShift) + aside);
                    uint32_t across = steps.Across(rowU + uX * at), down = steps.Down(rowV + vX * at);
                    uint8_t* out = colour + static_cast<ptrdiff_t>(from) * kBytes;
                    int32_t deep = z >> kDepthFrac;
                    // A texel is read a pixel before it is needed, so that a
                    // slow memory's answer is waited for while there is
                    // something else to do. The one past a run's end is read
                    // for nothing: any place in a texture is one of its own.
                    uint32_t texel = pixels[(across | down) >> BlockSteps::kFrac];
                    do
                    {
                        across = (across + acrossStep) & uKeep;
                        down = (down + downStep) & vKeep;
                        const uint32_t ahead = pixels[(across | down) >> BlockSteps::kFrac];
                        *d = static_cast<uint16_t>(deep);
                        z += dz;
                        ++d;
                        const uint32_t colour888 = palette[texel];
                        texel = ahead;
                        deep = z >> kDepthFrac;
                        if constexpr (P == QuickPixel::Argb)
                        {
                            *reinterpret_cast<uint32_t*>(out) = 0xFF000000u | ((colour888 & 0xFFu) << 16) |
                                                                (colour888 & 0xFF00u) | ((colour888 >> 16) & 0xFFu);
                        }
                        else
                        {
                            StorePixel888<kBytes>(out, colour888);
                        }
                        out += kBytes;
                    } while (d != end && deep < static_cast<int32_t>(*d));
                    written += static_cast<uint32_t>(d - depth) - static_cast<uint32_t>(from);
                } while (d != end);
            }
            rowU += uY;
            rowV += vY;
            rowZ += zY;
            colour += colourStep;
            depth += depthStep;
            if constexpr (kShift != 0)
            {
                aside ^= 1;
            }
        }
    }
    t.covered += covered;
    return written;
}

/// The loop for where the pixels go.
inline uint32_t DrawQuick(QuickTriangle& t, Deki::ColorFormat format, int pixelBytes, int shift)
{
    if (format == Deki::ColorFormat::ARGB8888)
    {
        return shift != 0 ? FillQuickRows<QuickPixel::Argb, 1>(t) : FillQuickRows<QuickPixel::Argb, 0>(t);
    }
    if (pixelBytes == 4)
    {
        return shift != 0 ? FillQuickRows<QuickPixel::Word, 1>(t) : FillQuickRows<QuickPixel::Word, 0>(t);
    }
    return FillQuickRows<QuickPixel::Bytes, 0>(t);
}

/// num / den rounded down, for num >= 0 and den > 0, where only answers up to
/// `limit` (a pixel in the tile, so under 512) matter: anything past it is
/// limit + 1. A row's edge values outgrow 32 bits on big triangles, and a
/// 64-bit division is a slow library call on 32-bit ARM and on Xtensa, so the
/// 64-bit case finds the few bits by shifting and subtracting instead: the
/// same answer, no division.
template <typename Edge>
Edge PixelsUpTo(Edge num, Edge den, Edge limit)
{
    if constexpr (sizeof(Edge) <= 4)
    {
        return num / den;
    }
    else
    {
        if (num >= (limit + 1) * den)
        {
            return limit + 1;
        }
        Edge quotient = 0;
        for (Edge bit = Edge(1) << 9; bit > 0; bit >>= 1)
        {
            if (bit <= limit && den * bit <= num)
            {
                num -= den * bit;
                quotient += bit;
            }
        }
        return quotient;
    }
}

/// 1 / n for a span's steps, n up to kReciprocals: a span's length is at most
/// its subdivision or its tile's width. Each entry is the division itself, so
/// a span steps exactly as it did dividing. Filled by the first call, which
/// BeginFrame makes before any thread fills a tile: two threads filling it at
/// once could read it half made.
constexpr int kReciprocals = 256;
const float* Reciprocals()
{
    static float table[kReciprocals + 1] = {};
    static bool filled = false;
    if (!filled)
    {
        for (int n = 1; n <= kReciprocals; ++n)
        {
            table[n] = 1.0f / static_cast<float>(n);
        }
        filled = true;
    }
    return table;
}

/// Brings a span's texel coordinates (16.16) back by whole turns of a texture
/// that repeats, when they are too far round it to fit the int32 a span steps
/// them in: both ends by the same turns, so the step between them is kept.
/// Coordinates that fit are left exactly as they are. (Past what an int32
/// holds the conversion is undefined, and each processor made its own
/// picture of it.)
inline void WrapToFit(float& start, float& end, float period)
{
    constexpr float kFits = 1.0e9f;
    if (std::fabs(start) < kFits && std::fabs(end) < kFits)
    {
        return;
    }
    if (!std::isfinite(start) || !std::isfinite(end))
    {
        start = end = 0.0f;
        return;
    }
    const float turns = std::floor(start / period) * period;
    start -= turns;
    end = std::clamp(end - turns, -kFits, kFits);
}

TexKind KindOfTexture(const Texture3D* tex)
{
    if (!tex || !tex->Valid())
    {
        return TexKind::Flat;
    }
    if (tex->palette888)
    {
        return tex->blocked ? TexKind::Palette888Blocked : TexKind::Palette888;
    }
    if (tex->palette)
    {
        return TexKind::Palette;
    }
    switch (tex->format)
    {
        case TexelFormat::RGB565: return TexKind::RGB565;
        case TexelFormat::RGB565A8: return TexKind::RGB565A8;
        case TexelFormat::RGB888: return TexKind::RGB888;
        case TexelFormat::RGBA8888: return TexKind::RGBA8888;
        case TexelFormat::ALPHA8: return TexKind::ALPHA8;
        case TexelFormat::ETC2_RGB8:
        case TexelFormat::ETC2_RGBA8:
        {
            // Compressed for a GPU: a build for a board without one stores
            // its textures uncompressed, so this is a GPU target drawing on
            // the CPU.
            static bool s_Told = false;
            if (!s_Told)
            {
                s_Told = true;
                DEKI_LOG_WARNING("deki-3d: a compressed (ETC2) texture is drawn by the software rasteriser, which "
                                 "cannot read it; it draws untextured");
            }
            return TexKind::Flat;
        }
    }
    return TexKind::Flat;
}

}  // namespace

// ---------------------------------------------------------------------------
// Frame setup
// ---------------------------------------------------------------------------

void Raster3D::BeginFrame(uint8_t* buffer, int32_t width, int32_t height, Deki::ColorFormat format,
                          const RasterConfig& config)
{
    m_Buffer = buffer;
    m_Width = width;
    m_Height = height;
    m_Format = format;
    m_BytesPerPixel = Deki::FrameBufferBytes(format, 1, 1);
    m_HasBackground = false;
    m_Config = config;
    Reciprocals();  // made here, on this thread, before the fill threads read it
    if (m_Config.tileSize < 8)
    {
        m_Config.tileSize = 8;
    }
    if (m_Config.spanSubdivision < 1)
    {
        m_Config.spanSubdivision = 1;
    }

    m_Config.lightCount = std::min(std::max(m_Config.lightCount, 0), RasterConfig::kMaxLights);
    for (int i = 0; i < m_Config.lightCount; ++i)
    {
        Deki::Vector3& d = m_Config.lights[i].direction;
        if (d.LengthSquared() > 0.0f)
        {
            d.Normalize();
        }
    }

    // The triangles are placed for it, so it holds for the whole frame: not
    // where a batch may be filled on the way, whose depth is the frame's.
    if (m_Config.pixels == Mesh3DPixels::Quarter && (m_Buffer || !DekiRendering::CanUpscale(m_Format)))
    {
        m_Config.pixels = Mesh3DPixels::Half;
    }
    m_Shrink = m_Config.pixels == Mesh3DPixels::Quarter ? 1 : 0;
    if (m_Shrink != 0)
    {
        m_Config.tileSize += m_Config.tileSize & 1;
        m_Config.tileWidth += m_Config.tileWidth & 1;
    }

    const int tile = m_Config.tileSize;
    m_TileWidth = m_Config.tileWidth > 0 && SamplesNow() == 1 ? std::max(m_Config.tileWidth, 8) : tile;
    m_TilesX = (width + m_TileWidth - 1) / m_TileWidth;
    m_TilesY = (height + tile - 1) / tile;

    // Keep the capacity the last frame grew into. Reassigning would free and
    // reallocate one vector per tile every frame, which costs more than the
    // rasterising on light scenes.
    m_BatchCount = 0;
    m_Materials.clear();
    const size_t tileCount = static_cast<size_t>(m_TilesX) * m_TilesY;
    if (m_Bins.size() != tileCount)
    {
        m_Bins.clear();
        m_Bins.resize(tileCount);
    }
    else
    {
        for (RegionArray<uint32_t>& bin : m_Bins)
        {
            bin.Clear();
        }
    }
    if (m_Config.batchTriangles < 1)
    {
        m_Config.batchTriangles = 1;
    }
    m_FrameDepthActive = false;
    m_FrameFull = false;

    // One scratch depth buffer per fill thread, sized once and kept. The
    // calling thread is one of them, so `threads - 1` workers are needed.
    if (m_Config.threadCount > RasterConfig::kMaxThreads)
    {
        static bool s_Warned = false;
        if (!s_Warned)
        {
            s_Warned = true;
            DEKI_LOG_WARNING("Raster3D: %d threads asked for; drawing on %d, the most it shares the work between",
                             m_Config.threadCount, RasterConfig::kMaxThreads);
        }
        m_Config.threadCount = RasterConfig::kMaxThreads;
    }
    const int threads = m_Config.threadCount < 1 ? 1 : m_Config.threadCount;
    const size_t depthCells = static_cast<size_t>(m_TileWidth) * tile;
    // Its tiles of colour, where a pixel takes several samples or not all of
    // them are drawn.
    const int samples = SamplesNow();
    size_t depthBytes = depthCells * sizeof(uint16_t);
    size_t colourBytes = samples > 1 ? depthCells * m_BytesPerPixel * static_cast<size_t>(samples) : 0;
    if (PixelsNow() != Mesh3DPixels::All)
    {
        const size_t cells = static_cast<size_t>(DekiRendering::HalfColumns(m_TileWidth)) * DekiRendering::HalfRows(tile);
        depthBytes = std::max(depthBytes, cells * sizeof(uint16_t));
        colourBytes = cells * DekiRendering::HeldBytes(m_Format) +
                      DekiRendering::UpscaleWords(m_TileWidth, m_Format) * sizeof(uint32_t);
    }
    m_TileDepth.resize(static_cast<size_t>(threads));
    m_TileColour.resize(static_cast<size_t>(threads));
    // The large ones first, while fast memory still has a block for each.
    for (TileScratch& colour : m_TileColour)
    {
        colour.Hold(colourBytes);
    }
    for (int i = 0; i < threads; ++i)
    {
        m_TileDepth[static_cast<size_t>(i)].Hold(depthBytes);
    }
    // And one geometry lane per thread, each with its own vertex cache.
    if (static_cast<int>(m_Lanes.size()) != threads)
    {
        m_Lanes.resize(static_cast<size_t>(threads));
    }
    for (GeometryLane& lane : m_Lanes)
    {
        lane.tris.Clear();
        lane.staging = false;
        if (lane.cache.size() != static_cast<size_t>(kVertexCacheSize))
        {
            lane.cache.resize(kVertexCacheSize);
        }
    }

    if (static_cast<int>(m_Workers.size()) != threads - 1)
    {
        StartWorkers(threads - 1);
    }

    m_Stats.Reset();
}

// ---------------------------------------------------------------------------
// Geometry: transform, clip, project, bin
// ---------------------------------------------------------------------------

void Raster3D::DrawMesh(const Mesh3D& mesh, const Material3D* materials, uint16_t materialCount, const Deki::Mat4& mvp,
                        const Deki::Mat4& normalMatrix, const Deki::Mat4& model)
{
    if (!mesh.vertices || !mesh.indices || mesh.layout.positionOffset < 0)
    {
        return;
    }

    // Eight transforms to decide whether thousands are needed at all.
    if (BoxOutsideFrustum(mesh.boundsMin, mesh.boundsMax, mvp))
    {
        ++m_Stats.meshesCulled;
        return;
    }

    // Its time, less any batch filled on the way, is the geometry's.
    const auto started = std::chrono::steady_clock::now();
    const uint32_t fillBefore = m_Stats.fillMicros;
    struct Timer
    {
        RasterStats& stats;
        std::chrono::steady_clock::time_point started;
        uint32_t fillBefore;
        ~Timer()
        {
            const auto spent =
                std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - started)
                    .count();
            stats.geometryMicros += static_cast<uint32_t>(spent) - (stats.fillMicros - fillBefore);
        }
    } timer{ m_Stats, started, fillBefore };

    PickLights(mesh, model);

    // The eye in the mesh's own space: the point that projects to no x, y or
    // w. A triangle's corners p0, p1 and p2 turn the way it is seen from there
    // whichever of them are behind it.
    Deki::Vector3 eye;
    float eyeScale;
    {
        const auto& m = mvp.m;
        auto minor = [&m](int a, int b, int c)
        {
            return m[a][0] * (m[b][1] * m[c][3] - m[c][1] * m[b][3]) - m[b][0] * (m[a][1] * m[c][3] - m[c][1] * m[a][3]) +
                   m[c][0] * (m[a][1] * m[b][3] - m[b][1] * m[a][3]);
        };
        eye = Deki::Vector3(-minor(1, 2, 3), minor(0, 2, 3), -minor(0, 1, 3));
        eyeScale = minor(0, 1, 2);
    }
    m_PartsInView.clear();
    uint32_t total = 0;
    for (uint16_t s = 0; s < mesh.submeshCount; ++s)
    {
        const Submesh3D& sub = mesh.submeshes[s];
        const uint32_t triangles = sub.indexCount / 3;
        // A coat is laid over its solid, which is a GPU's to do: drawn solid
        // here it would hide the solid instead.
        if (materials && sub.materialIndex < materialCount && materials[sub.materialIndex].coat)
        {
            continue;
        }
        // A part out of view, as a whole mesh is: a model of many parts
        // (a building, a level) seen from inside has most of them behind or
        // beside the camera.
        if (sub.hasBounds && BoxOutsideFrustum(sub.boundsMin, sub.boundsMax, mvp))
        {
            ++m_Stats.submeshesCulled;
            m_Stats.trianglesIn += triangles;
            continue;
        }
        // Copy the material now: the span loop reads it in EndFrame, when the
        // caller's material may be gone.
        if (m_Materials.size() >= 0xFFFFu)
        {
            break;
        }
        const uint16_t materialIndex = static_cast<uint16_t>(m_Materials.size());
        m_Materials.push_back((materials && sub.materialIndex < materialCount) ? materials[sub.materialIndex]
                                                                               : Material3D{});
        const Material3D& material = m_Materials.back();
        m_Stats.trianglesIn += triangles;

        MeshPart part;
        part.mesh = &mesh;
        part.mvp = &mvp;
        part.normalMatrix = &normalMatrix;
        part.model = &model;
        part.ambient = m_Config.ambient;
        part.ambientGround = m_Config.ambientGround;
        part.firstIndex = sub.firstIndex;
        part.materialIndex = materialIndex;
        part.shading = material.shading;
        part.cullBack = m_Config.backfaceCull && !material.doubleSided;
        part.vertexLit = material.shading == ShadingModel::VertexLit && mesh.layout.HasNormals();
        part.joins = m_Config.linearError > 0.0f && TakesQuick(material, m_Config, m_Format);
        // Each sample moves it, by less than what is worked out can.
        part.prepares = part.joins && SamplesNow() == 1;
        part.eye = eye;
        part.eyeScale = eyeScale;

        m_PartsInView.push_back({ part, triangles });
        total += triangles;
    }

    // Shared out between the threads where there are several and the mesh is
    // large enough to be worth waking them, its parts together, as many are
    // too small on their own, and in pieces that fit the batch: a triangle
    // makes at most two once near-clipped, so a piece of half the batch's
    // room never fills it, and the batch fills where it would have on one
    // thread. The rest, and a frame whose batch is nearly full, go triangle
    // by triangle, as on one thread. The same triangles reach the same tiles
    // in the same order either way, so the picture does not depend on the
    // threads.
    for (GeometryLane& lane : m_Lanes)
    {
        lane.EmptyCache();
    }
    size_t at = 0;
    uint32_t done = 0;
    while (at < m_PartsInView.size())
    {
        const size_t batch = static_cast<size_t>(m_Config.batchTriangles);
        const size_t room = batch - std::min(m_BatchCount, batch);
        const uint32_t piece = static_cast<uint32_t>(std::min<size_t>(total, room / 2));
        if (m_Lanes.size() > 1 && !m_Workers.empty() && !m_FrameFull && piece >= kParallelTriangles)
        {
            // Blocks of a part each, of an even number of triangles but for
            // its last: two that make one flat face stay together.
            const uint32_t lanes = static_cast<uint32_t>(m_Lanes.size());
            const uint32_t each = std::clamp<uint32_t>((piece / (lanes * kBlocksPerLane) + 1) & ~1u, 32, kGeometryBlock);
            const size_t atBefore = at;
            const uint32_t doneBefore = done;
            m_ShadeBlocks.clear();
            uint32_t taken = 0;
            while (taken < piece && at < m_PartsInView.size())
            {
                const uint32_t left = m_PartsInView[at].triangles - done;
                uint32_t count = std::min(left, each);
                if (count > piece - taken)
                {
                    count = (piece - taken) & ~1u;
                    if (count == 0)
                    {
                        break;
                    }
                }
                if (count > 0)
                {
                    m_ShadeBlocks.push_back({ static_cast<uint32_t>(at), done, done + count, 0, 0 });
                }
                taken += count;
                done += count;
                if (done == m_PartsInView[at].triangles)
                {
                    ++at;
                    done = 0;
                }
            }
            if (ShadeInLanes())
            {
                total -= taken;
                continue;
            }
            at = atBefore;
            done = doneBefore;
        }
        const uint32_t step = std::min(m_PartsInView[at].triangles - done, kParallelTriangles);
        ShadeTriangles(m_PartsInView[at].part, done, done + step, m_Lanes[0]);
        done += step;
        total -= step;
        if (done == m_PartsInView[at].triangles)
        {
            ++at;
            done = 0;
        }
    }
}

void Raster3D::GeometryLane::EmptyCache()
{
    for (CachedVertex& cached : cache)
    {
        cached.index = UINT32_MAX;
    }
}

inline const Raster3D::CachedVertex& Raster3D::Corner(const MeshPart& part, uint32_t index, GeometryLane& lane) const
{
    CachedVertex& cached = lane.cache.data()[index & (kVertexCacheSize - 1)];
    if (cached.index == index)
    {
        return cached;
    }
    const VertexLayout& layout = part.mesh->layout;
    const void* vtx = part.mesh->VertexAt(index);
    cached.index = index;
    cached.lit = false;
    cached.position = ReadVec3(vtx, layout.positionOffset);
    ClipVertex& cv = cached.clip;
    float w = 1.0f;
    const Deki::Vector3 clip = Deki3D::TransformPoint(*part.mvp, cached.position, w);
    cv.x = clip.x;
    cv.y = clip.y;
    cv.z = clip.z;
    cv.w = w;
    if (layout.HasUVs())
    {
        ReadUV(vtx, layout.uvOffset, cv.u, cv.v);
    }
    else
    {
        cv.u = cv.v = 0.0f;
    }
    cv.color = layout.HasColors() ? ReadColor(vtx, layout.colorOffset) : 0xFFFFFFFFu;
    cv.lightR = cv.lightG = cv.lightB = 1.0f;
    if (layout.HasNormals())
    {
        cached.normal = ReadVec3(vtx, layout.normalOffset);
    }
    // As EmitTriangle's clip decides it
    cached.inFront = cv.z + cv.w >= 0.0f;
    cached.screen = Project(cv);
    return cached;
}

void Raster3D::ShadeTriangles(const MeshPart& part, uint32_t first, uint32_t end, GeometryLane& lane)
{
    const Mesh3D& mesh = *part.mesh;
    const VertexLayout& layout = mesh.layout;
    const Deki::Mat4& mvp = *part.mvp;
    const Deki::Mat4& normalMatrix = *part.normalMatrix;
    const Deki::Mat4& model = *part.model;
    const Deki::Vector3 ambient = part.ambient;
    const Deki::Vector3 ambientGround = part.ambientGround;
    const ShadingModel shading = part.shading;
    const bool cullBack = part.cullBack;
    const bool vertexLit = part.vertexLit;
    const uint32_t endIndex = part.firstIndex + end * 3;
    for (uint32_t i = part.firstIndex + first * 3; i < endIndex; i += 3)
    {
        const uint32_t indices[3] = { mesh.IndexAt(i), mesh.IndexAt(i + 1), mesh.IndexAt(i + 2) };
        // Facing away, told from where its corners are in the mesh before any
        // is projected: nearly half of a closed shape's triangles. One seen
        // almost edge on is left to its projected corners below.
        if (cullBack)
        {
            const Deki::Vector3 p0 = ReadVec3(mesh.VertexAt(indices[0]), layout.positionOffset);
            const Deki::Vector3 a = ReadVec3(mesh.VertexAt(indices[1]), layout.positionOffset) - p0;
            const Deki::Vector3 b = ReadVec3(mesh.VertexAt(indices[2]), layout.positionOffset) - p0;
            const float x = (a.y * b.z - a.z * b.y) * (part.eye.x - part.eyeScale * p0.x);
            const float y = (a.z * b.x - a.x * b.z) * (part.eye.y - part.eyeScale * p0.y);
            const float z = (a.x * b.y - a.y * b.x) * (part.eye.z - part.eyeScale * p0.z);
            constexpr float kSure = 1.0e-4f;
            if (x + y + z > (std::fabs(x) + std::fabs(y) + std::fabs(z)) * kSure)
            {
                continue;
            }
        }
        CachedVertex* corner[3];
        for (int k = 0; k < 3; ++k)
        {
            corner[k] = const_cast<CachedVertex*>(&Corner(part, indices[k], lane));
        }
        const ClipVertex& c0 = corner[0]->clip;
        const ClipVertex& c1 = corner[1]->clip;
        const ClipVertex& c2 = corner[2]->clip;

        // Wholly outside one side of the view: nothing to light or bin.
        if ((c0.x < -c0.w && c1.x < -c1.w && c2.x < -c2.w) || (c0.x > c0.w && c1.x > c1.w && c2.x > c2.w) ||
            (c0.y < -c0.w && c1.y < -c1.w && c2.y < -c2.w) || (c0.y > c0.w && c1.y > c1.w && c2.y > c2.w) ||
            (c0.z > c0.w && c1.z > c1.w && c2.z > c2.w) || (c0.z < -c0.w && c1.z < -c1.w && c2.z < -c2.w))
        {
            continue;
        }
        // Facing away, decided from the projected corners when all three
        // are in front of the eye, as BinFan decides it, but before the
        // lighting is paid for. One crossing the near plane is left to
        // BinFan, after the clip.
        if (cullBack && c0.w > 0.0f && c1.w > 0.0f && c2.w > 0.0f)
        {
            const ScreenVertex& s0 = corner[0]->screen;
            const ScreenVertex& s1 = corner[1]->screen;
            const ScreenVertex& s2 = corner[2]->screen;
            if ((s1.x - s0.x) * (s2.y - s0.y) - (s2.x - s0.x) * (s1.y - s0.y) >= 0.0f)
            {
                continue;
            }
        }

        // Lighting is computed here, at vertex rate, so the span loop
        // needs no normals or dot products.
        if (vertexLit)
        {
            // A triangle wholly in front of the eye takes its first corner's
            // light (BinFan); only one the near plane cuts mixes all three.
            const bool cut = !corner[0]->inFront || !corner[1]->inFront || !corner[2]->inFront;
            for (int k = 0; k < (cut ? 3 : 1); ++k)
            {
                CachedVertex* v = corner[k];
                if (v->lit)
                {
                    continue;
                }
                Deki::Vector3 n = Deki3D::TransformDirection(normalMatrix, v->normal);
                if (n.LengthSquared() > 0.0f)
                {
                    n.Normalize();
                }
                float w = 1.0f;
                const Deki::Vector3 at = Deki3D::TransformPoint(model, v->position, w);
                const Deki::Vector3 light = LightAt(AmbientAt(ambient, ambientGround, n), m_MeshLights,
                                                    m_MeshLightCount, at, n, CloudShadeAt(m_Config.clouds, at));
                v->clip.lightR = light.x;
                v->clip.lightG = light.y;
                v->clip.lightB = light.z;
                v->lit = true;
            }
            EmitCorners(corner, c0, c1, c2, part, indices, nullptr, lane);
        }
        else if (shading == ShadingModel::Flat)
        {
            const Deki::Vector3& p0 = corner[0]->position;
            const Deki::Vector3& p1 = corner[1]->position;
            const Deki::Vector3& p2 = corner[2]->position;
            Deki::Vector3 faceNormal = (p1 - p0).Cross(p2 - p0);
            faceNormal = Deki3D::TransformDirection(normalMatrix, faceNormal);
            if (faceNormal.LengthSquared() > 0.0f)
            {
                faceNormal.Normalize();
            }
            // At the face's middle, with its normal.
            float w = 1.0f;
            const Deki::Vector3 middle = (p0 + p1 + p2) * (1.0f / 3.0f);
            const Deki::Vector3 at = Deki3D::TransformPoint(model, middle, w);
            const Deki::Vector3 light = LightAt(AmbientAt(ambient, ambientGround, faceNormal), m_MeshLights,
                                                m_MeshLightCount, at, faceNormal, CloudShadeAt(m_Config.clouds, at));
            ClipVertex cv[3] = { c0, c1, c2 };
            for (ClipVertex& v : cv)
            {
                v.lightR = light.x;
                v.lightG = light.y;
                v.lightB = light.z;
            }
            EmitCorners(corner, cv[0], cv[1], cv[2], part, indices, nullptr, lane);
        }
        else
        {
            uint32_t next[3];
            const bool pair = part.joins && i + 3 < endIndex;
            if (pair)
            {
                next[0] = mesh.IndexAt(i + 3);
                next[1] = mesh.IndexAt(i + 4);
                next[2] = mesh.IndexAt(i + 5);
            }
            if (EmitCorners(corner, c0, c1, c2, part, indices, pair ? next : nullptr, lane))
            {
                i += 3;
            }
        }
    }
}

void Raster3D::PickLights(const Mesh3D& mesh, const Deki::Mat4& model)
{
    // Every light, if there are few enough; otherwise the ones that reach the
    // mesh most, at its middle, allowing for its size.
    m_MeshLightCount = 0;
    if (m_Config.lightCount <= kLightsPerMesh)
    {
        for (int i = 0; i < m_Config.lightCount; ++i)
        {
            m_MeshLights[m_MeshLightCount++] = m_Config.lights[i];
        }
        return;
    }
    float w = 1.0f;
    const Deki::Vector3 middle = Deki3D::TransformPoint(model, (mesh.boundsMin + mesh.boundsMax) * 0.5f, w);
    const float size = (mesh.boundsMax - mesh.boundsMin).Length() * 0.5f;
    float score[RasterConfig::kMaxLights];
    int order[RasterConfig::kMaxLights];
    for (int i = 0; i < m_Config.lightCount; ++i)
    {
        const Light3D& l = m_Config.lights[i];
        const float strength = l.color.x + l.color.y + l.color.z;
        float reach = 1.0f;
        if (l.kind != Light3D::Kind::Directional)
        {
            const float d = std::max((l.position - middle).Length() - size, 0.0f);
            reach = std::max(1.0f - (d * d) / (l.range * l.range), 0.0f);
        }
        score[i] = strength * reach;
        order[i] = i;
    }
    std::sort(order, order + m_Config.lightCount, [&](int a, int b) { return score[a] > score[b]; });
    for (int i = 0; i < kLightsPerMesh && score[order[i]] > 0.0f; ++i)
    {
        m_MeshLights[m_MeshLightCount++] = m_Config.lights[order[i]];
    }
}

bool Raster3D::EmitCorners(const CachedVertex* const corner[3], const ClipVertex& a, const ClipVertex& b,
                           const ClipVertex& c, const MeshPart& part, const uint32_t indices[3],
                           const uint32_t* next, GeometryLane& lane)
{
    const uint16_t materialIndex = part.materialIndex;
    if (!corner[0]->inFront || !corner[1]->inFront || !corner[2]->inFront)
    {
        EmitTriangle(a, b, c, materialIndex, lane);
        return false;
    }
    // What the clip would pass through unchanged, projected once per vertex.
    const Material3D& material = m_Materials[materialIndex];
    const ScreenVertex& s0 = corner[0]->screen;
    const ScreenVertex& s1 = corner[1]->screen;
    const ScreenVertex& s2 = corner[2]->screen;
    // Which way it turns and what is dropped: BinFan's rules.
    const float area2 = (s1.x - s0.x) * (s2.y - s0.y) - (s2.x - s0.x) * (s1.y - s0.y);
    if (area2 == 0.0f || (area2 > 0.0f && m_Config.backfaceCull && !material.doubleSided))
    {
        return false;
    }
    const int second = area2 < 0.0f ? 2 : 1, third = 3 - second;
    RasterTri tri;
    float u[3], v[3];
    const int order[3] = { 0, second, third };
    for (int k = 0; k < 3; ++k)
    {
        const CachedVertex& from = *corner[order[k]];
        const ScreenVertex& sv = from.screen;
        tri.v[k] = TriVertex{ sv.x, sv.y, sv.invW, sv.z, sv.uOverW, sv.vOverW };
        u[k] = from.clip.u;
        v[k] = from.clip.v;
    }
    tri.color = a.color;
    tri.lightR = a.lightR;
    tri.lightG = a.lightG;
    tri.lightB = a.lightB;
    tri.materialIndex = materialIndex;
    tri.linear = false;
    MakeLinear(tri, material, u, v);
    if (next && tri.linear)
    {
        const CachedVertex* const turned[3] = { corner[0], corner[second], corner[third] };
        const uint32_t own[3] = { indices[0], indices[second], indices[third] };
        if (Join(tri, turned, own, part, next, lane))
        {
            Keep(tri, lane, part.prepares);
            return true;
        }
    }
    Keep(tri, lane, part.prepares);
    return false;
}

bool Raster3D::Join(RasterTri& tri, const CachedVertex* const corner[3], const uint32_t indices[3],
                    const MeshPart& part, const uint32_t next[3], GeometryLane& lane)
{
    // Which corner of each is not the other's.
    auto apart = [](const uint32_t* a, const uint32_t* b)
    {
        int only = -1;
        for (int i = 0; i < 3; ++i)
        {
            if (a[i] != b[0] && a[i] != b[1] && a[i] != b[2])
            {
                only = only < 0 ? i : 3;
            }
        }
        return only;
    };
    const int mine = apart(indices, next), its = apart(next, indices);
    if (mine < 0 || mine > 2 || its < 0 || its > 2)
    {
        return false;
    }
    // Around the same way: the shared edge the other way around.
    const int one = (mine + 1) % 3, two = (mine + 2) % 3;
    const uint32_t before = next[(its + 2) % 3], after = next[(its + 1) % 3];
    const bool flipped = indices[one] == after;
    if (!(flipped ? indices[two] == before : indices[one] == before && indices[two] == after))
    {
        return false;
    }
    // Reading the vertex may put it over a corner of this one in the cache:
    // what is needed of them is in `tri`.
    const uint32_t color = corner[0]->clip.color;
    const CachedVertex& other = Corner(part, next[its], lane);
    if (!other.inFront || other.clip.color != color)
    {
        return false;
    }
    const TriVertex a = tri.v[mine], b = tri.v[one], c = tri.v[two];
    const float x = other.screen.x, y = other.screen.y;
    // Every corner turns the same way.
    auto turn = [](float x0, float y0, float x1, float y1, float x2, float y2)
    { return (x1 - x0) * (y2 - y0) - (x2 - x0) * (y1 - y0); };
    const float area = turn(a.x, a.y, b.x, b.y, c.x, c.y);
    if (!(area > 0.0f) || !(turn(b.x, b.y, x, y, c.x, c.y) > 0.0f) || !(turn(a.x, a.y, b.x, b.y, x, y) > 0.0f) ||
        !(turn(a.x, a.y, x, y, c.x, c.y) > 0.0f))
    {
        return false;
    }
    // In one plane, its texture too: what the first says is there, there.
    const float over = Reciprocal(area);
    const float toB = turn(a.x, a.y, x, y, c.x, c.y) * over, toC = turn(a.x, a.y, b.x, b.y, x, y) * over;
    auto off = [toB, toC](float at0, float at1, float at2, float is)
    { return std::fabs(at0 + (at1 - at0) * toB + (at2 - at0) * toC - is); };
    const Texture3D& tex = *m_Materials[tri.materialIndex].texture;
    constexpr float kFlat = 1.0e-4f;
    if (off(a.z, b.z, c.z, other.screen.z) > kFlat ||
        off(a.uOverW, b.uOverW, c.uOverW, other.clip.u) * tex.width > m_Config.linearError ||
        off(a.vOverW, b.vOverW, c.vOverW, other.clip.v) * tex.height > m_Config.linearError)
    {
        return false;
    }
    tri.v[0] = a;
    tri.v[1] = b;
    tri.v[2] = c;
    tri.x3 = x;
    tri.y3 = y;
    tri.four = true;
    return true;
}

void Raster3D::Keep(RasterTri& tri, GeometryLane& lane, bool prepare)
{
    if (!lane.staging)
    {
        ++m_Stats.trianglesClipped;
        Bin(tri, prepare);
        return;
    }
    // Into the lane's reserved room, for ShadeInLanes to bin in order.
    ++lane.trianglesClipped;
    TileRect rect;
    if (TilesOf(tri, rect))
    {
        if (prepare && tri.linear)
        {
            Prepare(tri);
        }
        lane.tris.PushReserved(tri);
        lane.rects.PushReserved(rect);
    }
}

void Raster3D::EmitTriangle(const ClipVertex& a, const ClipVertex& b, const ClipVertex& c, uint16_t materialIndex,
                            GeometryLane& lane)
{
    // Near-clip only. Clamping the screen bounding box handles the other
    // four planes, which is cheaper and just as correct for a rasteriser that
    // walks pixels rather than edges.
    const ClipVertex in[3] = { a, b, c };
    ClipVertex out[4];
    int outCount = 0;

    auto dist = [](const ClipVertex& v) { return v.z + v.w; };  // near plane: z + w = 0

    for (int i = 0; i < 3; ++i)
    {
        const ClipVertex& cur = in[i];
        const ClipVertex& next = in[(i + 1) % 3];
        const float dCur = dist(cur);
        const float dNext = dist(next);

        if (dCur >= 0.0f)
        {
            out[outCount++] = cur;
        }

        if ((dCur >= 0.0f) != (dNext >= 0.0f))
        {
            const float t = dCur / (dCur - dNext);
            ClipVertex v;
            v.x = cur.x + (next.x - cur.x) * t;
            v.y = cur.y + (next.y - cur.y) * t;
            v.z = cur.z + (next.z - cur.z) * t;
            v.w = cur.w + (next.w - cur.w) * t;
            v.u = cur.u + (next.u - cur.u) * t;
            v.v = cur.v + (next.v - cur.v) * t;
            v.lightR = cur.lightR + (next.lightR - cur.lightR) * t;
            v.lightG = cur.lightG + (next.lightG - cur.lightG) * t;
            v.lightB = cur.lightB + (next.lightB - cur.lightB) * t;
            v.color = cur.color;  // vertex colour is not interpolated across the cut
            out[outCount++] = v;
            if (outCount == 4)
            {
                break;
            }
        }
    }

    if (outCount >= 3)
    {
        ProjectAndBin(out, outCount, materialIndex, lane);
    }
}

Raster3D::ScreenVertex Raster3D::Project(const ClipVertex& c) const
{
    const float half = m_Shrink != 0 ? 0.25f : 0.5f;
    const float halfW = static_cast<float>(m_Width) * half;
    const float halfH = static_cast<float>(m_Height) * half;
    ScreenVertex sv;
    const float invW = (c.w != 0.0f) ? 1.0f / c.w : 0.0f;
    sv.invW = invW;
    sv.x = (c.x * invW + 1.0f) * halfW;
    sv.y = (1.0f - c.y * invW) * halfH;  // clip space is Y up, the framebuffer is Y down
    sv.z = c.z * invW;
    sv.uOverW = c.u * invW;
    sv.vOverW = c.v * invW;
    sv.color = c.color;
    sv.lightR = c.lightR;
    sv.lightG = c.lightG;
    sv.lightB = c.lightB;

    if (m_Config.vertexSnap)
    {
        sv.x = std::floor(sv.x + 0.5f);
        sv.y = std::floor(sv.y + 0.5f);
    }
    return sv;
}

void Raster3D::ProjectAndBin(const ClipVertex* poly, int count, uint16_t materialIndex, GeometryLane& lane)
{
    ScreenVertex sv[4];
    for (int i = 0; i < count; ++i)
    {
        sv[i] = Project(poly[i]);
    }
    BinFan(sv, count, materialIndex, lane);
}

void Raster3D::BinFan(ScreenVertex* sv, int count, uint16_t materialIndex, GeometryLane& lane)
{
    // Fan the clipped polygon back into triangles.
    for (int i = 1; i + 1 < count; ++i)
    {
        RasterTri tri;
        const ScreenVertex* corners[3] = { &sv[0], &sv[i], &sv[i + 1] };
        for (int k = 0; k < 3; ++k)
        {
            const ScreenVertex& c = *corners[k];
            tri.v[k] = TriVertex{ c.x, c.y, c.invW, c.z, c.uOverW, c.vOverW };
        }
        tri.color = sv[0].color;
        tri.lightR = sv[0].lightR;
        tri.lightG = sv[0].lightG;
        tri.lightB = sv[0].lightB;
        tri.materialIndex = materialIndex;
        tri.linear = false;

        const float area2 = (tri.v[1].x - tri.v[0].x) * (tri.v[2].y - tri.v[0].y) -
                            (tri.v[2].x - tri.v[0].x) * (tri.v[1].y - tri.v[0].y);

        // Front faces are counter-clockwise in world space, which is negative
        // signed area once Y points down.
        const Material3D& material = m_Materials[materialIndex];
        if (m_Config.backfaceCull && !material.doubleSided && area2 >= 0.0f)
        {
            continue;
        }
        if (area2 == 0.0f)
        {
            continue;
        }

        // The filler's inside test is "all three edge functions >= 0", which
        // needs positive area. Front faces are negative, so they get flipped;
        // a double-sided back face is already positive.
        if (area2 < 0.0f)
        {
            std::swap(tri.v[1], tri.v[2]);
        }

        MakeLinear(tri, material);
        Keep(tri, lane);
    }
}

void Raster3D::MakeLinear(RasterTri& tri, const Material3D& material, const float* ownU, const float* ownV) const
{
    if (m_Config.linearError <= 0.0f || !m_Config.perspectiveCorrect || !material.texture)
    {
        return;
    }
    const TriVertex* const v = tri.v;
    const float low = std::min(v[0].invW, std::min(v[1].invW, v[2].invW));
    const float high = std::max(v[0].invW, std::max(v[1].invW, v[2].invW));
    // Stepped evenly, a texture is off by the most halfway along an edge: by
    // about a quarter of the edge times how much nearer one end is.
    if (!(low > 0.0f) || high > low * 2.0f)
    {
        return;
    }
    float u[3], uv[3];
    for (int k = 0; k < 3; ++k)
    {
        if (ownU)
        {
            u[k] = ownU[k];
            uv[k] = ownV[k];
            continue;
        }
        const float w = Reciprocal(v[k].invW);
        u[k] = v[k].uOverW * w;
        uv[k] = v[k].vOverW * w;
    }
    const float acrossU = std::max(u[0], std::max(u[1], u[2])) - std::min(u[0], std::min(u[1], u[2]));
    const float acrossV = std::max(uv[0], std::max(uv[1], uv[2])) - std::min(uv[0], std::min(uv[1], uv[2]));
    const float across = std::max(acrossU * material.texture->width, acrossV * material.texture->height);
    if ((high - low) * across * 0.25f > m_Config.linearError * low)
    {
        return;
    }
    tri.linear = true;
    for (int k = 0; k < 3; ++k)
    {
        tri.v[k].uOverW = u[k];
        tri.v[k].vOverW = uv[k];
    }
}

bool Raster3D::TilesOf(const RasterTri& tri, TileRect& rect) const
{
    float minXf = tri.v[0].x, maxXf = tri.v[0].x;
    float minYf = tri.v[0].y, maxYf = tri.v[0].y;
    for (int i = 1; i < 3; ++i)
    {
        minXf = std::min(minXf, tri.v[i].x);
        maxXf = std::max(maxXf, tri.v[i].x);
        minYf = std::min(minYf, tri.v[i].y);
        maxYf = std::max(maxYf, tri.v[i].y);
    }
    if (tri.four)
    {
        minXf = std::min(minXf, tri.x3);
        maxXf = std::max(maxXf, tri.x3);
        minYf = std::min(minYf, tri.y3);
        maxYf = std::max(maxYf, tri.y3);
    }

    // A sample moves the triangle by less than half a pixel.
    // Where not all are drawn, a tile draws the pixels just around it too,
    // which its outermost ones are smoothed with.
    const float around = m_Config.pixels == Mesh3DPixels::Half ? 2.0f
                         : m_Shrink != 0                       ? 1.0f
                         : m_Config.softwareSamples > 1        ? 0.5f
                                                               : 0.0f;
    const int minX = std::max(0, FloorToInt(minXf - around));
    const int minY = std::max(0, FloorToInt(minYf - around));
    const int maxX = std::min(static_cast<int>(m_Width + m_Shrink) >> m_Shrink, CeilToInt(maxXf + around) + 1) - 1;
    const int maxY = std::min(static_cast<int>(m_Height + m_Shrink) >> m_Shrink, CeilToInt(maxYf + around) + 1) - 1;
    if (minX > maxX || minY > maxY)
    {
        return false;
    }
    const int tile = m_Config.tileSize >> m_Shrink;
    const int across = m_TileWidth >> m_Shrink;
    rect.x0 = static_cast<int16_t>(minX / across);
    rect.x1 = static_cast<int16_t>(maxX / across);
    rect.y0 = static_cast<int16_t>(minY / tile);
    rect.y1 = static_cast<int16_t>(maxY / tile);
    return true;
}

bool Raster3D::Room(const TileRect& rect, bool withTri)
{
    // Room for the triangle and an entry in each tile it touches, or the
    // batch so far is filled first: a full batch, or memory that will not
    // stretch to one.
    if (m_BatchCount >= static_cast<size_t>(m_Config.batchTriangles))
    {
        return false;
    }
    RegionArray<RasterTri>& tris = m_Lanes[0].tris;
    if (withTri && !tris.Reserve(tris.Size() + 1))
    {
        return false;
    }
    for (int ty = rect.y0; ty <= rect.y1; ++ty)
    {
        for (int tx = rect.x0; tx <= rect.x1; ++tx)
        {
            RegionArray<uint32_t>& bin = m_Bins[static_cast<size_t>(ty) * m_TilesX + tx];
            if (!bin.Reserve(bin.Size() + 1))
            {
                return false;
            }
        }
    }
    return true;
}

void Raster3D::PushEntries(uint32_t entry, const TileRect& rect)
{
    ++m_BatchCount;
    for (int ty = rect.y0; ty <= rect.y1; ++ty)
    {
        for (int tx = rect.x0; tx <= rect.x1; ++tx)
        {
            m_Bins[static_cast<size_t>(ty) * m_TilesX + tx].PushReserved(entry);
            ++m_Stats.trianglesBinned;
        }
    }
}

void Raster3D::Bin(RasterTri& tri, bool prepare)
{
    TileRect rect;
    if (!TilesOf(tri, rect))
    {
        return;
    }
    if (m_FrameFull || (!Room(rect, true) && (!FlushBatch() || !Room(rect, true))))
    {
        ++m_Stats.trianglesDropped;
        return;
    }
    RegionArray<RasterTri>& tris = m_Lanes[0].tris;
    const size_t index = tris.Size();
    if (prepare && tri.linear)
    {
        Prepare(tri);
    }
    tris.PushReserved(tri);
    PushEntries(Entry(0, index), rect);
}

void Raster3D::BinStaged(int lane, size_t index)
{
    const GeometryLane& from = m_Lanes[static_cast<size_t>(lane)];
    const TileRect rect = from.rects[index - from.stagedFrom];
    if (m_FrameFull || (!Room(rect, false) && (!FlushBatch() || !Room(rect, false))))
    {
        ++m_Stats.trianglesDropped;
        return;
    }
    PushEntries(Entry(lane, index), rect);
}

bool Raster3D::ShadeInLanes()
{
    // Every lane's room first, here: the lanes must not allocate (the
    // allocator's bookkeeping is the calling thread's), and a triangle makes
    // at most two.
    const size_t lanes = m_Lanes.size(), blocks = m_ShadeBlocks.size();
    for (size_t l = 0; l < lanes; ++l)
    {
        GeometryLane& lane = m_Lanes[l];
        size_t most = 0;
        for (size_t b = l; b < blocks; b += lanes)
        {
            most += static_cast<size_t>(m_ShadeBlocks[b].end - m_ShadeBlocks[b].first) * 2;
        }
        lane.rects.Clear();
        if (!lane.tris.Reserve(lane.tris.Size() + most) || !lane.rects.Reserve(most))
        {
            return false;
        }
    }
    for (GeometryLane& lane : m_Lanes)
    {
        lane.staging = true;
        lane.stagedFrom = lane.tris.Size();
        lane.trianglesClipped = 0;
    }
    RunLanes();

    // Into the tiles in the order one thread would have put them.
    for (size_t b = 0; b < blocks; ++b)
    {
        for (uint32_t index = m_ShadeBlocks[b].from; index < m_ShadeBlocks[b].to; ++index)
        {
            BinStaged(static_cast<int>(b % lanes), index);
        }
    }
    for (GeometryLane& lane : m_Lanes)
    {
        lane.staging = false;
        m_Stats.trianglesClipped += lane.trianglesClipped;
    }
    return true;
}

void Raster3D::ShadeLane(int index)
{
    GeometryLane& lane = m_Lanes[static_cast<size_t>(index)];
    for (size_t b = static_cast<size_t>(index); b < m_ShadeBlocks.size(); b += m_Lanes.size())
    {
        ShadeBlock& block = m_ShadeBlocks[b];
        block.from = static_cast<uint32_t>(lane.tris.Size());
        ShadeTriangles(m_PartsInView[block.part].part, block.first, block.end, lane);
        block.to = static_cast<uint32_t>(lane.tris.Size());
    }
}

bool Raster3D::FlushBatch()
{
    if (m_BatchCount == 0)
    {
        return true;  // nothing to make room from: the memory is not there
    }
    if (!m_Buffer)
    {
        // Drawn in strips, there is nowhere to fill yet
        m_FrameFull = true;
        return false;
    }
    if (!m_FrameDepthActive)
    {
        const size_t cells = static_cast<size_t>(m_Width) * m_Height;
        if (m_FrameDepthCells != cells)
        {
            if (m_FrameDepth)
            {
                Deki::Memory::Free(m_FrameDepth);
            }
            m_FrameDepth = Deki::Memory::AllocateArray<uint16_t>(cells, Deki::Memory::External);
            m_FrameDepthCells = m_FrameDepth ? cells : 0;
        }
        if (!m_FrameDepth)
        {
            m_FrameFull = true;
            if (!m_DropReported)
            {
                m_DropReported = true;
                DEKI_LOG_WARNING("Raster3D: a frame has more triangles than one batch (%d), and there is no memory "
                                 "for the %zu-byte depth buffer that drawing it in batches needs: it draws its first "
                                 "batch and no more",
                                 m_Config.batchTriangles, cells * sizeof(uint16_t));
            }
            return false;
        }
        std::fill(m_FrameDepth, m_FrameDepth + cells, static_cast<uint16_t>(kDepthMax));
        m_FrameDepthActive = true;
    }
    FillAll();
    m_BatchCount = 0;
    for (RegionArray<uint32_t>& bin : m_Bins)
    {
        bin.Clear();
    }
    // Mid-way through binning what the lanes made, the lanes keep it: what
    // is still to bin is there.
    if (!m_Lanes[0].staging)
    {
        for (GeometryLane& lane : m_Lanes)
        {
            lane.tris.Clear();
        }
    }
    return true;
}

size_t Raster3D::WorkingBytes(int32_t width, int32_t height, const RasterConfig& config)
{
    const size_t batch = static_cast<size_t>(std::max(config.batchTriangles, 1));
    const int tile = std::max(config.tileSize, 8);
    const int across = std::max(config.tileWidth > 0 ? config.tileWidth : tile, 8);
    const size_t tiles = static_cast<size_t>((width + across - 1) / across) * ((height + tile - 1) / tile);
    const int threads = std::max(config.threadCount, 1);
    // A triangle's tile entries: most touch one or two tiles; four each is
    // the bound for one no larger than a tile, and larger ones are few. And
    // its tiles while the threads share the geometry out (ShadeInLanes).
    return batch * sizeof(RasterTri) + batch * 4 * sizeof(uint32_t) + batch * sizeof(TileRect) +
           tiles * sizeof(RegionArray<uint32_t>) + static_cast<size_t>(width) * height * sizeof(uint16_t) +
           static_cast<size_t>(threads) * across * tile * sizeof(uint16_t);
}

// ---------------------------------------------------------------------------
// Fill
// ---------------------------------------------------------------------------

void Raster3D::StartWorkers(int count)
{
    StopWorkers();
    if (count <= 0)
    {
        return;
    }
    m_StopWorkers = false;
    m_WorkerStats.Reset();
    m_WorkerHasWork.assign(static_cast<size_t>(count), 0);
    // Every worker plus the calling thread. Set before any thread exists, so
    // no worker reads a container the main thread is still growing.
    m_WorkersBusy = 0;
    m_Workers.reserve(static_cast<size_t>(count));
    for (int i = 0; i < count; ++i)
    {
#if defined(ESP_PLATFORM) && !defined(CONFIG_FREERTOS_UNICORE)
        // On the core the engine is not on, as Lighting2D's worker is: a
        // std::thread there starts wherever the scheduler puts it, which was
        // the engine's own core, so the fill gained nothing from a second.
        esp_pthread_cfg_t cfg = esp_pthread_get_default_config();
        cfg.pin_to_core = (xPortGetCoreID() + 1 + i) % portNUM_PROCESSORS;
        cfg.prio = uxTaskPriorityGet(nullptr);
        cfg.thread_name = "deki_fill";
        // Room for the geometry's clip and lighting as well as the fill.
        cfg.stack_size = std::max<size_t>(cfg.stack_size, 4096);
        esp_pthread_set_cfg(&cfg);
#endif
        m_Workers.emplace_back([this, i] { WorkerLoop(i); });
    }
}

void Raster3D::StopWorkers()
{
    if (m_Workers.empty())
    {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(m_WorkMutex);
        m_StopWorkers = true;
    }
    m_WorkReady.notify_all();
    for (std::thread& worker : m_Workers)
    {
        worker.join();
    }
    m_Workers.clear();
    m_WorkerHasWork.clear();
}

Raster3D::Fill* Raster3D::FillWithTiles()
{
    // The one being finished first.
    for (int i = 0; i < 2; ++i)
    {
        Fill& fill = m_Fills[m_FillNow ^ i];
        if (fill.open && fill.nextTile.load(std::memory_order_relaxed) < fill.tileEnd)
        {
            return &fill;
        }
    }
    return nullptr;
}

void Raster3D::WorkerLoop(int index)
{
    std::unique_lock<std::mutex> lock(m_WorkMutex);
    while (true)
    {
        Fill* fill = nullptr;
        m_WorkReady.wait(lock,
                         [this, index, &fill]
                         {
                             fill = FillWithTiles();
                             return m_StopWorkers || fill || m_WorkerHasWork[static_cast<size_t>(index)] != 0;
                         });
        if (m_StopWorkers)
        {
            return;
        }
        // Outside the lock. Worker `index` takes tiles no other has, or lane
        // index + 1, and touches nothing another worker touches.
        if (fill)
        {
            ++fill->inside;
            lock.unlock();
            RasterStats stats;
            FillTiles(*fill, index, stats);
            lock.lock();
            m_WorkerStats.pixelsTested += stats.pixelsTested;
            m_WorkerStats.pixelsWritten += stats.pixelsWritten;
            if (--fill->inside == 0)
            {
                m_WorkDone.notify_one();
            }
            continue;
        }
        m_WorkerHasWork[static_cast<size_t>(index)] = 0;
        lock.unlock();
        ShadeLane(index + 1);
        lock.lock();
        if (--m_WorkersBusy == 0)
        {
            m_WorkDone.notify_one();
        }
    }
}

void Raster3D::SetBackground(const uint8_t* pixel)
{
    // Left alone when it is the same: a strip ahead may be reading it.
    const size_t bytes = std::min(m_BytesPerPixel, sizeof(m_Background));
    if (std::memcmp(m_Background, pixel, bytes) != 0)
    {
        std::memcpy(m_Background, pixel, bytes);
    }
    m_HasBackground = true;
}

void Raster3D::FillBackground(const TileTarget& target, int maxX, int maxY)
{
    // Before the tile's triangles: its lines of the frame come into the cache
    // once, here, and the triangles write into them there.
    const int count = maxX - target.originX + 1;
    for (int y = target.originY; y <= maxY; ++y)
    {
        uint8_t* row = target.colour + (y - target.originY) * target.colourStride;
        if (target.pixelBytes == 2)
        {
            uint16_t pixel;
            std::memcpy(&pixel, m_Background, 2);
            std::fill_n(reinterpret_cast<uint16_t*>(row), count, pixel);
            continue;
        }
        if (target.pixelBytes == 4)
        {
            // Three bytes in a word leave its last one 0.
            uint32_t pixel = 0;
            std::memcpy(&pixel, m_Background, m_BytesPerPixel);
            std::fill_n(reinterpret_cast<uint32_t*>(row), count, pixel);
            continue;
        }
        DekiRendering::FillPixels888(row, m_Background, count);
    }
}

Mesh3DPixels Raster3D::PixelsNow() const
{
    // As for samples: in batches the depth is the whole frame's.
    return m_FrameDepthActive || !DekiRendering::CanUpscale(m_Format) ? Mesh3DPixels::All : m_Config.pixels;
}

void Raster3D::TileScratch::Hold(size_t bytes)
{
    // Read and written over and over: in internal memory where it is small
    // enough to have, which a cache in front of slow memory does not replace.
    constexpr size_t kFast = 16 * 1024;
    // A block too large for there is not kept for a small one: a picture with
    // several samples a pixel would leave every one after it in slow memory.
    if (bytes <= held && (bytes > kFast || held <= kFast))
    {
        return;
    }
    Free();
    constexpr size_t kAlign = 16;
    const size_t whole = bytes + kAlign;
    if (bytes <= kFast)
    {
        block = Deki::Memory::Allocate(whole, Deki::Memory::Internal);
    }
    if (!block)
    {
        block = Deki::Memory::Allocate(whole, Deki::Memory::External);
    }
    if (!block)
    {
        // As a vector did: nothing can be drawn without it.
        std::abort();
    }
    held = bytes;
    data = reinterpret_cast<uint8_t*>((reinterpret_cast<uintptr_t>(block) + kAlign - 1) & ~(kAlign - 1));
}

void Raster3D::TileScratch::Free()
{
    if (block)
    {
        Deki::Memory::Free(block);
    }
    block = nullptr;
    data = nullptr;
    held = 0;
}

int Raster3D::SamplesNow() const
{
    if (m_Config.pixels != Mesh3DPixels::All)
    {
        return 1;
    }
    // In batches the depth is the frame's, one a pixel. RGB565 with alpha
    // has its halves across bytes no average keeps.
    if (m_FrameDepthActive || m_Format == Deki::ColorFormat::RGB565A8)
    {
        return 1;
    }
    return m_Config.softwareSamples >= 4 ? 4 : m_Config.softwareSamples >= 2 ? 2 : 1;
}

void Raster3D::Resolve(const uint8_t* samples, int count, uint8_t* frame, int originX, int originY, int maxX, int maxY)
{
    const size_t tileRow = static_cast<size_t>(m_TileWidth) * m_BytesPerPixel;
    const size_t tileBytes = tileRow * static_cast<size_t>(m_Config.tileSize);
    const size_t pixels = static_cast<size_t>(maxX - originX + 1);
    const int shift = count == 4 ? 2 : 1;
    for (int y = originY; y <= maxY; ++y)
    {
        const uint8_t* const from = samples + static_cast<size_t>(y - originY) * tileRow;
        uint8_t* const to = frame + (static_cast<size_t>(y) * m_Width + originX) * m_BytesPerPixel;
        if (m_BytesPerPixel == 2)
        {
            // Red and blue apart from green, so each has room to add up in.
            for (size_t x = 0; x < pixels; ++x)
            {
                uint32_t sum = 0x00200801u << (shift - 1);
                for (int i = 0; i < count; ++i)
                {
                    uint16_t c;
                    std::memcpy(&c, from + static_cast<size_t>(i) * tileBytes + x * 2, 2);
                    const uint32_t v = DekiPixel::FromMemory565(c);
                    sum += (v & 0xF81Fu) | ((v & 0x07E0u) << 16);
                }
                sum >>= shift;
                const uint16_t c =
                    DekiPixel::ToMemory565(static_cast<uint16_t>((sum & 0xF81Fu) | ((sum >> 16) & 0x07E0u)));
                std::memcpy(to + x * 2, &c, 2);
            }
            continue;
        }
        // Four bytes at a time, every other one on its own, whatever channel
        // each is.
        const size_t bytes = pixels * m_BytesPerPixel;
        const uint32_t half = 0x00010001u << (shift - 1);
        size_t at = 0;
        for (; at + 4 <= bytes; at += 4)
        {
            uint32_t even = half, odd = half;
            for (int i = 0; i < count; ++i)
            {
                uint32_t v;
                std::memcpy(&v, from + static_cast<size_t>(i) * tileBytes + at, 4);
                even += v & 0x00FF00FFu;
                odd += (v >> 8) & 0x00FF00FFu;
            }
            const uint32_t v = ((even >> shift) & 0x00FF00FFu) | (((odd >> shift) & 0x00FF00FFu) << 8);
            std::memcpy(to + at, &v, 4);
        }
        for (; at < bytes; ++at)
        {
            uint32_t sum = 1u << (shift - 1);
            for (int i = 0; i < count; ++i)
            {
                sum += from[static_cast<size_t>(i) * tileBytes + at];
            }
            to[at] = static_cast<uint8_t>(sum >> shift);
        }
    }
}

void Raster3D::EndFrame()
{
    if (!m_Buffer)
    {
        return;
    }
    FillAll();
}

bool Raster3D::PlaceStrip(const Strip& strip, Fill& fill) const
{
    if (!strip.buffer || strip.rows <= 0)
    {
        return false;
    }
    // Where the frame's first row would be: nothing above the strip is
    // written.
    const size_t pitch = static_cast<size_t>(m_Width) * m_BytesPerPixel;
    fill.buffer =
        reinterpret_cast<uint8_t*>(reinterpret_cast<uintptr_t>(strip.buffer) - static_cast<size_t>(strip.top) * pitch);
    fill.rowFirst = std::max(0, static_cast<int>(strip.top));
    fill.rowEnd = std::min(static_cast<int>(m_Height), static_cast<int>(strip.top + strip.rows));
    fill.columnFirst = 0;
    fill.columnEnd = m_Width;
    const Deki::Rect& part = strip.part;
    if (part.right > part.left && part.bottom > part.top)
    {
        fill.rowFirst = std::max(fill.rowFirst, static_cast<int>(strip.top + part.top));
        fill.rowEnd = std::min(fill.rowEnd, static_cast<int>(strip.top + part.bottom));
        fill.columnFirst = std::max(0, static_cast<int>(part.left));
        fill.columnEnd = std::min(fill.columnEnd, static_cast<int>(part.right));
    }
    return fill.rowFirst < fill.rowEnd && fill.columnFirst < fill.columnEnd;
}

void Raster3D::FillStrip(uint8_t* buffer, int32_t top, int32_t rows, const Deki::Rect& part, const StripAhead* ahead)
{
    if (m_Buffer || !buffer || rows <= 0)
    {
        return;
    }
    // The other one is not open, or is this strip, begun already.
    Fill& next = m_Fills[m_FillNow ^ 1];
    Fill place;
    const bool any = PlaceStrip({ buffer, top, rows, part }, place);
    const bool begun = next.open && any && next.buffer == place.buffer && next.rowFirst == place.rowFirst &&
                       next.rowEnd == place.rowEnd && next.columnFirst == place.columnFirst &&
                       next.columnEnd == place.columnEnd;
    if (!begun)
    {
        EndAhead();
        if (any)
        {
            next.buffer = place.buffer;
            next.rowFirst = place.rowFirst;
            next.rowEnd = place.rowEnd;
            next.columnFirst = place.columnFirst;
            next.columnEnd = place.columnEnd;
            next.hasBackground = m_HasBackground;
        }
    }
    if (any)
    {
        {
            std::lock_guard<std::mutex> lock(m_WorkMutex);
            m_FillNow ^= 1;
        }
        if (!begun)
        {
            OpenFill(next);
        }
        FinishFill(next, ahead);
    }
    // The next strip says what it starts from itself.
    m_HasBackground = false;
}

void Raster3D::EndAhead()
{
    std::unique_lock<std::mutex> lock(m_WorkMutex);
    Fill& fill = m_Fills[m_FillNow ^ 1];
    if (fill.open)
    {
        fill.open = false;
        fill.nextTile.store(fill.tileEnd, std::memory_order_relaxed);
        m_WorkDone.wait(lock, [&fill] { return fill.inside == 0; });
    }
}

void Raster3D::OpenFill(Fill& fill)
{
    const int tile = m_Config.tileSize;
    {
        std::lock_guard<std::mutex> lock(m_WorkMutex);
        fill.tileX = fill.columnFirst / m_TileWidth;
        fill.tileY = fill.rowFirst / tile;
        fill.tilesAcross = (fill.columnEnd + m_TileWidth - 1) / m_TileWidth - fill.tileX;
        fill.tileEnd = fill.tilesAcross * ((fill.rowEnd + tile - 1) / tile - fill.tileY);
        fill.nextTile.store(0, std::memory_order_relaxed);
        fill.open = true;
    }
    if (!m_Workers.empty())
    {
        m_WorkReady.notify_all();
    }
}

void Raster3D::FinishFill(Fill& fill, const StripAhead* ahead)
{
    ++m_Stats.batches;
    const auto started = std::chrono::steady_clock::now();
    // A tile at a time to whichever thread is free: geometry clusters, so a
    // fixed share would give one thread the empty tiles and another all the
    // work.
    fill.ahead.store(m_Workers.empty() ? nullptr : ahead);
    FillTiles(fill, static_cast<int>(m_Workers.size()), m_Stats);
    // Asked by a worker, that worker is still counted inside.
    fill.ahead.store(nullptr);
    {
        std::unique_lock<std::mutex> lock(m_WorkMutex);
        fill.open = false;
        // While others are on their last tiles, some of the next strip's.
        Fill& next = m_Fills[m_FillNow ^ 1];
        while (fill.inside != 0 && next.open)
        {
            lock.unlock();
            const int index = next.nextTile.fetch_add(1, std::memory_order_relaxed);
            const bool any = index < next.tileEnd;
            if (any)
            {
                FillTile(next, next.tileX + index % next.tilesAcross, next.tileY + index / next.tilesAcross,
                         static_cast<int>(m_Workers.size()), m_Stats);
            }
            lock.lock();
            if (!any)
            {
                break;
            }
        }
        m_WorkDone.wait(lock, [&fill] { return fill.inside == 0; });
        m_Stats.pixelsTested += m_WorkerStats.pixelsTested;
        m_Stats.pixelsWritten += m_WorkerStats.pixelsWritten;
        m_WorkerStats.Reset();
    }
    m_Stats.fillMicros += static_cast<uint32_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - started).count());
}

void Raster3D::FillAll()
{
    Fill& fill = m_Fills[m_FillNow];
    fill.buffer = m_Buffer;
    fill.rowFirst = 0;
    fill.rowEnd = m_Height;
    fill.columnFirst = 0;
    fill.columnEnd = m_Width;
    fill.hasBackground = m_HasBackground;
    OpenFill(fill);
    FinishFill(fill, nullptr);
    // The background goes only into the frame's first fill: later batches
    // draw over it.
    m_HasBackground = false;
}

void Raster3D::RunLanes()
{
    {
        std::lock_guard<std::mutex> lock(m_WorkMutex);
        m_WorkersBusy = static_cast<int>(m_Workers.size());
        for (char& hasWork : m_WorkerHasWork)
        {
            hasWork = 1;
        }
    }
    m_WorkReady.notify_all();

    // The calling thread takes lane 0 instead of idling.
    ShadeLane(0);

    std::unique_lock<std::mutex> lock(m_WorkMutex);
    m_WorkDone.wait(lock, [this] { return m_WorkersBusy == 0; });
}

Raster3D::~Raster3D()
{
    StopWorkers();
    if (m_FrameDepth)
    {
        Deki::Memory::Free(m_FrameDepth);
    }
}

void Raster3D::BeginAhead(const Fill& fill, const StripAhead& ahead)
{
    Fill& next = m_Fills[m_FillNow ^ 1];
    Strip strip;
    if (ahead.take(ahead.user, strip) && PlaceStrip(strip, next))
    {
        next.hasBackground = fill.hasBackground;
        OpenFill(next);
    }
}

void Raster3D::FillTiles(Fill& fill, int thread, RasterStats& stats)
{
    const int last = fill.tileEnd - 1 - static_cast<int>(m_Workers.size());
    while (true)
    {
        const int index = fill.nextTile.fetch_add(1, std::memory_order_relaxed);
        const StripAhead* const ahead = index >= last ? fill.ahead.exchange(nullptr) : nullptr;
        if (ahead)
        {
            BeginAhead(fill, *ahead);
        }
        if (index >= fill.tileEnd)
        {
            return;
        }
        FillTile(fill, fill.tileX + index % fill.tilesAcross, fill.tileY + index / fill.tilesAcross, thread, stats);
    }
}

namespace
{
/// Which of a tile's triangles drew any of its pixels, by their place in its
/// bin: the others have no edge to smooth. Past what it holds, any may have.
struct Shown
{
    static constexpr size_t kMost = 1024;
    uint32_t bits[kMost / 32];
    explicit Shown(size_t count)
    {
        const size_t words = (std::min(count, kMost) + 31) / 32;
        std::fill(bits, bits + words, 0u);
    }
    void Mark(size_t i)
    {
        if (i < kMost)
        {
            bits[i / 32] |= 1u << (i % 32);
        }
    }
    bool Has(size_t i) const { return i >= kMost || ((bits[i / 32] >> (i % 32)) & 1u) != 0; }
};
}  // namespace

DEKI_FAST_ATTR void Raster3D::FillTile(const Fill& fill, int tileX, int tileY, int thread, RasterStats& stats)
{
    const RegionArray<uint32_t>& bin = m_Bins[static_cast<size_t>(tileY) * m_TilesX + tileX];
    if (bin.Empty() && !fill.hasBackground)
    {
        return;
    }

    const int tile = m_Config.tileSize;
    // Only what is being filled, where a strip or a part of one ends inside a
    // tile.
    const int originX = std::max(tileX * m_TileWidth, fill.columnFirst);
    const int originY = std::max(tileY * tile, fill.rowFirst);
    const int maxX = std::min((tileX + 1) * m_TileWidth, fill.columnEnd) - 1;
    const int maxY = std::min((tileY + 1) * tile, fill.rowEnd) - 1;
    if (originX > maxX || originY > maxY)
    {
        return;
    }

    // In batches, the frame's depth, which earlier batches wrote. Otherwise
    // this thread's scratch buffer, reset and reused for every tile it takes.
    TileTarget target;
    target.colourStride = static_cast<ptrdiff_t>(m_Width) * static_cast<ptrdiff_t>(m_BytesPerPixel);
    target.colour = fill.buffer + static_cast<ptrdiff_t>(originY) * target.colourStride +
                    static_cast<ptrdiff_t>(originX) * static_cast<ptrdiff_t>(m_BytesPerPixel);
    target.depth = reinterpret_cast<uint16_t*>(m_TileDepth[static_cast<size_t>(thread)].data);
    target.depthStride = m_TileWidth;
    target.pixelBytes = static_cast<int>(m_BytesPerPixel);
    target.originX = originX;
    target.originY = originY;
    target.tileX = tileX * m_TileWidth;
    target.tileY = tileY * tile;
    if (m_FrameDepthActive)
    {
        target.depth = m_FrameDepth + static_cast<size_t>(originY) * m_Width + originX;
        target.depthStride = m_Width;
    }
    const size_t depthCells = static_cast<size_t>(maxY - originY + 1) * m_TileWidth;
    // All ones is the farthest.
    static_assert(kDepthMax == 0xFFFF);
    auto clearDepth = [&target, depthCells]() { std::memset(target.depth, 0xFF, depthCells * sizeof(uint16_t)); };

    // Fewer than all the pixels, and the rest worked out from them. Half only
    // over a background known here, as a picture drawn before would be lost,
    // and a tile nothing is in is its background either way.
    if (!bin.Empty() && (m_Shrink != 0 || (fill.hasBackground && PixelsNow() == Mesh3DPixels::Half &&
                                           ((originX | originY | (maxX + 1) | (maxY + 1)) & 1) == 0)))
    {
        FillFewer(bin, target, fill.hasBackground, originX, originY, maxX, maxY, thread, stats);
        return;
    }

    // Several samples: the tile that many times over in colour of its own,
    // each a part of a pixel aside, and their average. Only where the frame
    // is cleared to a colour known here; over a picture drawn before, each
    // sample starts from what is there.
    const int samples = bin.Empty() ? 1 : SamplesNow();
    if (samples > 1)
    {
        static constexpr float kShift2[2][2] = { { -0.25f, -0.25f }, { 0.25f, 0.25f } };
        static constexpr float kShift4[4][2] = {
            { -0.125f, -0.375f }, { 0.375f, -0.125f }, { 0.125f, 0.375f }, { -0.375f, 0.125f }
        };
        uint8_t* const colour = m_TileColour[static_cast<size_t>(thread)].data;
        const uint8_t* const frame = target.colour;
        const ptrdiff_t frameStride = target.colourStride;
        const size_t rowBytes = static_cast<size_t>(maxX - originX + 1) * m_BytesPerPixel;
        target.colourStride = static_cast<ptrdiff_t>(m_TileWidth) * static_cast<ptrdiff_t>(m_BytesPerPixel);
        for (int i = 0; i < samples; ++i)
        {
            target.colour = colour + static_cast<ptrdiff_t>(i) * target.colourStride * tile;
            if (fill.hasBackground)
            {
                FillBackground(target, maxX, maxY);
            }
            else
            {
                for (int y = 0; y <= maxY - originY; ++y)
                {
                    std::memcpy(target.colour + y * target.colourStride, frame + y * frameStride, rowBytes);
                }
            }
            clearDepth();
            const float* const shift = samples == 4 ? kShift4[i] : kShift2[i];
            for (uint32_t entry : bin)
            {
                FillTriangleInTile(TriAt(entry), maxX, maxY, target, shift[0], shift[1], stats);
            }
        }
        Resolve(colour, samples, fill.buffer, originX, originY, maxX, maxY);
        return;
    }

    if (!m_FrameDepthActive && !bin.Empty())
    {
        // Only for a tile with triangles: one with none draws its background
        // and reads no depth.
        clearDepth();
    }
    if (fill.hasBackground)
    {
        FillBackground(target, maxX, maxY);
    }
    Shown shown(bin.Size());
    for (size_t i = 0; i < bin.Size(); ++i)
    {
        const RasterTri& tri = TriAt(bin[i]);
        const auto before = stats.pixelsWritten;
        if (tri.prepared)
        {
            FillPrepared(tri, maxX, maxY, target, stats);
        }
        else
        {
            FillTriangleInTile(tri, maxX, maxY, target, 0.0f, 0.0f, stats);
        }
        if (stats.pixelsWritten != before)
        {
            shown.Mark(i);
        }
    }
    // Not in batches: a later one may still draw over an edge, or past it.
    if (m_Config.smoothEdges && !m_FrameDepthActive && target.pixelBytes >= 3)
    {
        for (size_t i = 0; i < bin.Size(); ++i)
        {
            if (shown.Has(i))
            {
                SmoothEdges(TriAt(bin[i]), maxX, maxY, target);
            }
        }
    }
}

DEKI_FAST_ATTR void Raster3D::FillFewer(const RegionArray<uint32_t>& bin, TileTarget& target, bool hasBackground,
                                        int originX, int originY, int maxX, int maxY, int thread, RasterStats& stats)
{
    uint8_t* const colour = m_TileColour[static_cast<size_t>(thread)].data;
    uint8_t* const to = target.colour;
    const size_t toStride = static_cast<size_t>(target.colourStride);
    const int width = maxX - originX + 1, height = maxY - originY + 1;
    const int columns = DekiRendering::HalfColumns(m_TileWidth);
    const bool half = m_Shrink == 0;
    target.checkerboard = half;
    target.pixelBytes = DekiRendering::HeldBytes(m_Format);
    target.colour = colour;
    target.colourStride = static_cast<ptrdiff_t>(columns) * target.pixelBytes;
    target.depthStride = columns;
    // From a row before the tile to a row after it; of a quarter, from a
    // column before it to one after it too.
    int lastX, lastY;
    if (half)
    {
        target.originX = originX / 2;
        target.originY = originY - 1;
        lastX = target.originX + width / 2;
        lastY = maxY + 1;
    }
    else
    {
        target.originX = (originX >> 1) - 1;
        target.originY = (originY >> 1) - 1;
        target.tileX >>= 1;
        target.tileY >>= 1;
        lastX = (maxX >> 1) + 1;
        lastY = (maxY >> 1) + 1;
    }
    // Whole rows of the scratch: one stretch of memory. All ones is the
    // farthest.
    const int cells = (lastY - target.originY + 1) * columns;
    DekiRendering::FillWords(reinterpret_cast<uint32_t*>(target.depth), 0xFFFFFFFFu, cells / 2);
    if (!hasBackground)
    {
        // What is there, one pixel in four: those around it are not in reach.
        const size_t bytes = m_BytesPerPixel;
        std::memset(colour, 0, static_cast<size_t>(cells) * static_cast<size_t>(target.pixelBytes));
        for (int y = target.originY; y <= lastY; ++y)
        {
            const uint8_t* const row = to + static_cast<size_t>(std::clamp(y * 2, originY, maxY) - originY) * toStride;
            uint8_t* const held = colour + (y - target.originY) * target.colourStride;
            for (int x = target.originX; x <= lastX; ++x)
            {
                std::memcpy(held + (x - target.originX) * target.pixelBytes,
                            row + static_cast<size_t>(std::clamp(x * 2, originX, maxX) - originX) * bytes, bytes);
            }
        }
    }
    else if (target.pixelBytes == 4)
    {
        uint32_t pixel = 0;
        std::memcpy(&pixel, m_Background, m_BytesPerPixel);
        DekiRendering::FillWords(reinterpret_cast<uint32_t*>(colour), pixel, cells);
    }
    else
    {
        FillBackground(target, lastX, lastY);
    }
    Shown shown(bin.Size());
    for (size_t i = 0; i < bin.Size(); ++i)
    {
        const RasterTri& tri = TriAt(bin[i]);
        const auto before = stats.pixelsWritten;
        if (tri.prepared)
        {
            FillPrepared(tri, lastX, lastY, target, stats);
        }
        else
        {
            FillTriangleInTile(tri, lastX, lastY, target, 0.0f, 0.0f, stats);
        }
        if (stats.pixelsWritten != before)
        {
            shown.Mark(i);
        }
    }
    if (m_Config.smoothEdges && !half && target.pixelBytes == 4)
    {
        for (size_t i = 0; i < bin.Size(); ++i)
        {
            if (shown.Has(i))
            {
                SmoothEdges(TriAt(bin[i]), lastX, lastY, target);
            }
        }
    }
    const size_t stride = static_cast<size_t>(target.colourStride);
    uint32_t* const scratch =
        reinterpret_cast<uint32_t*>(colour + stride * static_cast<size_t>(DekiRendering::HalfRows(m_Config.tileSize)));
    if (half)
    {
        DekiRendering::FromCheckerboard(colour, stride, to, toStride, width, height, m_Format, scratch);
    }
    else
    {
        DekiRendering::FromQuarter(colour, stride, to, toStride, originX & 1, originY & 1, width, height, m_Format,
                                   scratch);
    }
}

bool Raster3D::TakesQuick(const Material3D& material, const RasterConfig& config, Deki::ColorFormat format)
{
    const Texture3D* const tex = material.texture;
    return tex && tex->blocked && tex->palette888 &&
           (format == Deki::ColorFormat::RGB888 || format == Deki::ColorFormat::ARGB8888) &&
           material.shading == ShadingModel::Unlit && !material.alphaTest && config.depthTest && config.depthWrite &&
           KindOfTexture(tex) == TexKind::Palette888Blocked;
}

bool Raster3D::FillQuick(const RasterTri& tri, int maxX, int maxY, const TileTarget& target, float shiftX,
                         float shiftY, RasterStats& stats)
{
    const Material3D& mat = m_Materials[tri.materialIndex];
    const Texture3D* const tex = mat.texture;
    const bool perspective = !tri.linear;
    if (!TakesQuick(mat, m_Config, m_Format) ||
        (perspective && (!m_Config.perspectiveCorrect || !(m_Config.linearError > 0.0f))))
    {
        return false;
    }
    const int lastRow = maxY - target.originY;
    // From the target's first pixel: a checkerboard's pixel k of a row is at
    // 2k + aside, where aside is 1 on an even row of the frame and 0 on an
    // odd one.
    const int shift = target.checkerboard ? 1 : 0;
    const int firstX = target.originX * (1 << shift) - shift;
    const float tileX = static_cast<float>(firstX) - shiftX, tileY = static_cast<float>(target.originY) - shiftY;
    const float x0 = tri.v[0].x - tileX, y0 = tri.v[0].y - tileY;
    const float x1 = tri.v[1].x - tileX, y1 = tri.v[1].y - tileY;
    const float x2 = tri.v[2].x - tileX, y2 = tri.v[2].y - tileY;
    const float x3 = tri.four ? tri.x3 - tileX : x0, y3 = tri.four ? tri.y3 - tileY : y0;
    // Everything in 32 bits: corners within 512 pixels of the tile, and
    // depths off the ends of their range by more than whole steps can be out.
    constexpr float kFar = 511.0f;
    constexpr float kDeep = 0.9997f;
    auto within = [](float a, float b, float c, float most)
    { return std::fabs(a) < most && std::fabs(b) < most && std::fabs(c) < most; };
    if (!within(x0, x1, x2, kFar) || !within(y0, y1, y2, kFar) ||
        !within(x3, y3, 0.0f, kFar) || !within(tri.v[0].z, tri.v[1].z, tri.v[2].z, kDeep))
    {
        return false;
    }

    // The corners in 28.4, as FillTriangleInTile's, the way around that goes
    // from the top down its right side.
    struct Corner
    {
        int32_t x, y;
    };
    auto corner = [](float x, float y) -> Corner
    {
        // Above zero first, where a cast rounds down.
        constexpr float kUp = 1024.0f * kSubScale;
        return { static_cast<int32_t>(x * kSubScale + (kUp + 0.5f)) - static_cast<int32_t>(kUp),
                 static_cast<int32_t>(y * kSubScale + (kUp + 0.5f)) - static_cast<int32_t>(kUp) };
    };
    Corner corners[4] = { corner(x0, y0), corner(x1, y1), corner(x2, y2), {} };
    int count = 3;
    if (tri.four)
    {
        corners[3] = corners[2];
        corners[2] = corner(x3, y3);
        count = 4;
    }
    int top = 0, bottom = 0;
    for (int i = 1; i < count; ++i)
    {
        top = corners[i].y < corners[top].y ? i : top;
        bottom = corners[i].y > corners[bottom].y ? i : bottom;
    }
    // The next corner down the right side (1) or the left (0).
    auto down = [count](int i, int right) { return right ? (i + 1 == count ? 0 : i + 1) : (i == 0 ? count : i) - 1; };
    // The first row whose middle is at a height or below it.
    auto rowAt = [](int32_t y) { return static_cast<int>((y + kSubScale / 2 - 1) >> kSubBits); };
    const int start = std::max(0, rowAt(corners[top].y)), stop = std::min(lastRow + 1, rowAt(corners[bottom].y));
    if (start >= stop)
    {
        return true;
    }
    // Beside the tile: it was put here by the box around it. An edge with all
    // of the tile past it says so.
    {
        const int32_t wide = ((maxX - target.originX + 1) << shift) * kSubScale, high = (lastRow + 1) * kSubScale;
        auto past = [wide, high](const Corner& a, const Corner& b, bool right)
        {
            const int32_t x = b.x - a.x, y = b.y - a.y;
            return right ? x * ((x > 0 ? high : 0) - a.y) + y * (a.x + 1) < 0
                         : x * ((x > 0 ? 0 : high) - a.y) - y * (wide - a.x + 1) > 0;
        };
        for (int right = 0; right < 2; ++right)
        {
            for (int i = top; i != bottom;)
            {
                const int j = down(i, right);
                if (past(corners[i], corners[j], right != 0))
                {
                    return true;
                }
                i = j;
            }
        }
    }

    // Where an edge crosses the middle of each row, in 16.16: worked out
    // from its own ends, so two triangles that share it, and the tiles and
    // strips it passes through, agree on it. Rounding takes it less than
    // kOut off, and each side reaches that much further, so that no gap can
    // open beside a triangle the other loop draws.
    struct Edge
    {
        int32_t x, step;
    };
    constexpr int32_t kOut = 1200;
    auto edge = [&](const Corner& a, const Corner& b, int row) -> Edge
    {
        const float slope = static_cast<float>(b.x - a.x) * 65536.0f * Reciprocal(static_cast<float>(b.y - a.y));
        const int first = rowAt(a.y);
        const int32_t in = first * kSubScale + kSubScale / 2 - a.y;
        const int32_t step = static_cast<int32_t>(slope);
        return { static_cast<int32_t>(static_cast<uint32_t>(a.x * (65536 / kSubScale) - 0x8000) +
                                      static_cast<uint32_t>(static_cast<int32_t>(slope * static_cast<float>(in) *
                                                                                 (1.0f / kSubScale))) +
                                      static_cast<uint32_t>(step) * static_cast<uint32_t>(row - first)),
                 step };
    };

    // What a value steps by, per pixel across and down.
    const float area = (x1 - x0) * (y2 - y0) - (x2 - x0) * (y1 - y0);
    if (area == 0.0f)
    {
        return true;
    }
    float acrossB = 0.0f, acrossC = 0.0f, downB = 0.0f, downC = 0.0f;
    struct Plane
    {
        float at, x, y;
    };
    auto plane = [&](float a, float b, float c) -> Plane
    { return { a, (b - a) * acrossB - (c - a) * acrossC, (c - a) * downC - (b - a) * downB }; };
    QuickTriangle quick;

    // Its depth: from the pixel its first corner is in.
    const float inverse = Reciprocal(area);
    acrossB = (y2 - y0) * inverse;
    acrossC = (y1 - y0) * inverse;
    downB = (x2 - x0) * inverse;
    downC = (x1 - x0) * inverse;
    {
        constexpr float kDepthScale = static_cast<float>(kDepthMax) * 0.5f * (1 << kDepthFrac);
        const Plane z = plane(tri.v[0].z * kDepthScale + kDepthScale, tri.v[1].z * kDepthScale + kDepthScale,
                              tri.v[2].z * kDepthScale + kDepthScale);
        const int atX = FloorToInt(x0), atY = FloorToInt(y0);
        const float zAt =
            z.at + z.x * (static_cast<float>(atX) + 0.5f - x0) + z.y * (static_cast<float>(atY) + 0.5f - y0);
        if (!within(z.x, z.y, zAt * 0.5f, 1.0e9f))
        {
            return false;
        }
        quick.zX = static_cast<uint32_t>(static_cast<int32_t>(z.x));
        quick.zY = static_cast<uint32_t>(static_cast<int32_t>(z.y));
        quick.z = static_cast<uint32_t>(static_cast<int32_t>(zAt)) - quick.zX * static_cast<uint32_t>(atX) +
                  quick.zY * static_cast<uint32_t>(start - atY);
    }

    // The rows' ends: down both sides at once, from corner to corner.
    {
        int at[2] = { top, top }, until[2] = { start, start };
        Edge side[2] = {};
        int pieces = 0;
        for (int row = start; row < stop && pieces < 3;)
        {
            for (int right = 0; right < 2; ++right)
            {
                while (until[right] <= row && at[right] != bottom)
                {
                    const int from = at[right], to = down(from, right);
                    at[right] = to;
                    until[right] = std::min(stop, rowAt(corners[to].y));
                    if (until[right] > row)
                    {
                        side[right] = edge(corners[from], corners[to], row);
                    }
                }
            }
            const int end = std::min(until[0], until[1]);
            if (end <= row)
            {
                break;
            }
            quick.pieces[pieces++] = { side[0].x + 0xFFFF - kOut, side[0].step, side[1].x + kOut - 1, side[1].step,
                                       end - row };
            for (Edge& e : side)
            {
                e.x = static_cast<int32_t>(static_cast<uint32_t>(e.x) +
                                           static_cast<uint32_t>(e.step) * static_cast<uint32_t>(end - row));
            }
            row = end;
        }
        quick.count = pieces;
    }
    quick.piece = 0;
    quick.fromX = 0;
    quick.toX = ((maxX - target.originX) << shift) + shift;
    quick.aside = shift & ~(target.originY + start);
    quick.colour = target.colour + static_cast<ptrdiff_t>(start) * target.colourStride;
    quick.colourStep = target.colourStride;
    quick.depth = target.depth + static_cast<ptrdiff_t>(start) * target.depthStride;
    quick.depthStep = target.depthStride;
    quick.tex = tex;
    quick.covered = 0;
    // Many of a detailed model's triangles in a tile cover no pixel's middle
    // or show none, and are done with here.
    if (!(shift != 0 ? FindQuickRow<1>(quick) : FindQuickRow<0>(quick)))
    {
        stats.pixelsTested += quick.covered;
        return true;
    }
    const float uScale = static_cast<float>(tex->width) * (1 << kUvFrac);
    const float vScale = static_cast<float>(tex->height) * (1 << kUvFrac);
    const Plane u = plane(tri.v[0].uOverW * uScale, tri.v[1].uOverW * uScale, tri.v[2].uOverW * uScale);
    const Plane v = plane(tri.v[0].vOverW * vScale, tri.v[1].vOverW * vScale, tri.v[2].vOverW * vScale);
    // Perspective: a texture that does not step evenly does nearly so across
    // a few pixels. The part of the triangle in its whole tile, whichever
    // strip of it is drawn now, is cut into columns narrow enough that
    // stepping evenly in each is out by no more than linearError, and each
    // steps as the texture does in its middle.
    int columns = 1;
    Plane w{ 1.0f, 0.0f, 0.0f };
    float left = 0.0f, wide = 0.0f, middleY = y0;
    if (perspective)
    {
        const float wholeX = static_cast<float>(target.tileX - firstX);
        const float wholeY = static_cast<float>(target.tileY - target.originY);
        left = std::max(std::min(x0, std::min(x1, x2)), wholeX);
        const float right = std::min(std::max(x0, std::max(x1, x2)), wholeX + static_cast<float>(m_TileWidth >> m_Shrink));
        const float high = std::max(std::min(y0, std::min(y1, y2)), wholeY);
        const float low =
            std::min(std::max(y0, std::max(y1, y2)), wholeY + static_cast<float>(m_Config.tileSize >> m_Shrink));
        middleY = (high + low) * 0.5f;
        w = plane(tri.v[0].invW, tri.v[1].invW, tri.v[2].invW);
        const float middleX = (left + right) * 0.5f;
        const float here = w.at + w.x * (middleX - x0) + w.y * (middleY - y0);
        if (!(here > 0.0f))
        {
            return false;
        }
        const float over = Reciprocal(here);
        const float uHere = (u.at + u.x * (middleX - x0) + u.y * (middleY - y0)) * over;
        const float vHere = (v.at + v.x * (middleX - x0) + v.y * (middleY - y0)) * over;
        const float stepX = std::max(std::fabs(u.x - uHere * w.x), std::fabs(v.x - vHere * w.x)) * over;
        const float stepY = std::max(std::fabs(u.y - uHere * w.y), std::fabs(v.y - vHere * w.y)) * over;
        const float halfX = (right - left) * 0.5f, halfY = (low - high) * 0.5f;
        const float turnX = std::fabs(w.x) * over, turnY = std::fabs(w.y) * over;
        const float most = m_Config.linearError * (1 << kUvFrac);
        // How far out at a corner: how much w changes from the middle times
        // how far the texture goes.
        constexpr int kMostColumns = 8;
        float half = halfX;
        while ((turnX * half + turnY * halfY) * (stepX * half + stepY * halfY) > most)
        {
            if (++columns > kMostColumns)
            {
                return false;
            }
            half = halfX / static_cast<float>(columns);
        }
        wide = (right - left) / static_cast<float>(columns);
    }

    // Rows from the first one seen, whose place in the tile this is.
    const int row = static_cast<int>((quick.depth - target.depth) / target.depthStride);
    const int lastX = quick.toX;
    const uint32_t covered = quick.covered;
    uint32_t written = 0;
    for (int column = 0; column < columns; ++column)
    {
        const float columnX = left + wide * static_cast<float>(column);
        quick.fromX = column == 0 ? 0 : std::max(0, FloorToInt(columnX));
        quick.toX = column == columns - 1
                        ? lastX
                        : std::min(lastX, FloorToInt(left + wide * static_cast<float>(column + 1)) - 1);
        // The texture's value and steps at a pixel of the column's middle,
        // and in whole numbers from there.
        const int atX = FloorToInt(perspective ? columnX + wide * 0.5f : x0), atY = FloorToInt(middleY);
        const float offX = static_cast<float>(atX) + 0.5f - x0, offY = static_cast<float>(atY) + 0.5f - y0;
        float uAt = u.at + u.x * offX + u.y * offY, vAt = v.at + v.x * offX + v.y * offY;
        float uX = u.x, uY = u.y, vX = v.x, vY = v.y;
        if (perspective)
        {
            const float over = Reciprocal(w.at + w.x * offX + w.y * offY);
            uAt *= over;
            vAt *= over;
            uX = (uX - uAt * w.x) * over;
            uY = (uY - uAt * w.y) * over;
            vX = (vX - vAt * w.x) * over;
            vY = (vY - vAt * w.y) * over;
        }
        constexpr float kFits = 1.0e9f;
        if (!within(uX, uY, uAt * 0.5f, kFits) || !within(vX, vY, vAt * 0.5f, kFits))
        {
            // Turned too steeply for the numbers: the other loop's, which
            // finds what the columns before drew and leaves it.
            stats.pixelsWritten += written;
            return false;
        }
        auto whole = [](float f) { return static_cast<uint32_t>(static_cast<int32_t>(f)); };
        quick.uX = whole(uX);
        quick.uY = whole(uY);
        quick.vX = whole(vX);
        quick.vY = whole(vY);
        const uint32_t acrossTo = static_cast<uint32_t>(-atX), downTo = static_cast<uint32_t>(row - atY);
        quick.u = whole(uAt) + quick.uX * acrossTo + quick.uY * downTo;
        quick.v = whole(vAt) + quick.vX * acrossTo + quick.vY * downTo;
        written += DrawQuick(quick, m_Format, target.pixelBytes, shift);
    }
    stats.pixelsTested += columns > 1 ? covered + written : quick.covered;
    stats.pixelsWritten += written;
    return true;
}

namespace
{
/// The first row whose middle is at a height, in 28.4, or below it.
inline int RowAt(int32_t y)
{
    return static_cast<int>((y + kSubScale / 2 - 1) >> kSubBits);
}
/// How far past where a side's rounding puts it a row reaches, in 16.16
/// (FillQuick).
constexpr int32_t kQuickOut = 1200;
}  // namespace

bool Raster3D::Prepare(RasterTri& tri) const
{
    const int count = tri.four ? 4 : 3;
    const float cornerX[4] = { tri.v[0].x, tri.v[1].x, tri.four ? tri.x3 : tri.v[2].x, tri.v[2].x };
    const float cornerY[4] = { tri.v[0].y, tri.v[1].y, tri.four ? tri.y3 : tri.v[2].y, tri.v[2].y };
    // Within what 28.4 holds in 16 bits, and depths a whole step inside
    // their range.
    constexpr float kFar = 2000.0f, kDeep = 0.9997f;
    for (int i = 0; i < count; ++i)
    {
        if (!(std::fabs(cornerX[i]) < kFar) || !(std::fabs(cornerY[i]) < kFar))
        {
            return false;
        }
    }
    for (const TriVertex& v : tri.v)
    {
        if (!(std::fabs(v.z) < kDeep))
        {
            return false;
        }
    }
    const float x0 = tri.v[0].x, y0 = tri.v[0].y;
    const float bx = tri.v[1].x - x0, by = tri.v[1].y - y0, cx = tri.v[2].x - x0, cy = tri.v[2].y - y0;
    const float area = bx * cy - cx * by;
    if (area == 0.0f)
    {
        return false;
    }
    const float inverse = Reciprocal(area);
    const float acrossB = cy * inverse, acrossC = by * inverse, downB = cx * inverse, downC = bx * inverse;
    // From the pixel the first corner is in: whole numbers from there on.
    const int atX = FloorToInt(x0), atY = FloorToInt(y0);
    const float offX = static_cast<float>(atX) + 0.5f - x0, offY = static_cast<float>(atY) + 0.5f - y0;
    bool fits = true;
    auto plane = [&](float a, float b, float c, uint32_t& first, uint32_t& across, uint32_t& down)
    {
        b -= a;
        c -= a;
        const float stepX = b * acrossB - c * acrossC, stepY = c * downC - b * downB;
        const float at = a + stepX * offX + stepY * offY;
        constexpr float kFits = 1.0e9f;
        if (!(std::fabs(stepX) < kFits) || !(std::fabs(stepY) < kFits) || !(std::fabs(at) < 2.0f * kFits))
        {
            fits = false;
            return;
        }
        across = static_cast<uint32_t>(static_cast<int32_t>(stepX));
        down = static_cast<uint32_t>(static_cast<int32_t>(stepY));
        first = static_cast<uint32_t>(static_cast<int32_t>(at)) - across * static_cast<uint32_t>(atX) -
                down * static_cast<uint32_t>(atY);
    };
    Prepared ready;
    const Texture3D& tex = *m_Materials[tri.materialIndex].texture;
    constexpr float kDepthScale = static_cast<float>(kDepthMax) * 0.5f * (1 << kDepthFrac);
    const float uScale = static_cast<float>(tex.width) * (1 << kUvFrac);
    const float vScale = static_cast<float>(tex.height) * (1 << kUvFrac);
    plane(tri.v[0].z * kDepthScale + kDepthScale, tri.v[1].z * kDepthScale + kDepthScale,
          tri.v[2].z * kDepthScale + kDepthScale, ready.z, ready.zX, ready.zY);
    plane(tri.v[0].uOverW * uScale, tri.v[1].uOverW * uScale, tri.v[2].uOverW * uScale, ready.u, ready.uX, ready.uY);
    plane(tri.v[0].vOverW * vScale, tri.v[1].vOverW * vScale, tri.v[2].vOverW * vScale, ready.v, ready.vX, ready.vY);
    if (!fits)
    {
        return false;
    }
    int top = 0, bottom = 0;
    for (int i = 0; i < count; ++i)
    {
        // Above zero first, where a cast rounds down.
        constexpr float kUp = 2048.0f * kSubScale;
        ready.x[i] = static_cast<int16_t>(static_cast<int32_t>(cornerX[i] * kSubScale + (kUp + 0.5f)) -
                                          static_cast<int32_t>(kUp));
        ready.y[i] = static_cast<int16_t>(static_cast<int32_t>(cornerY[i] * kSubScale + (kUp + 0.5f)) -
                                          static_cast<int32_t>(kUp));
        top = ready.y[i] < ready.y[top] ? i : top;
        bottom = ready.y[i] > ready.y[bottom] ? i : bottom;
    }
    for (int i = 0; i < count; ++i)
    {
        const int next = i + 1 == count ? 0 : i + 1;
        const int32_t down = ready.y[next] - ready.y[i];
        ready.step[i] = down == 0 ? 0
                                  : static_cast<int32_t>(static_cast<float>(ready.x[next] - ready.x[i]) * 65536.0f *
                                                         Reciprocal(static_cast<float>(down)));
    }
    tri.ready = ready;
    tri.top = static_cast<uint8_t>(top);
    tri.bottom = static_cast<uint8_t>(bottom);
    tri.prepared = true;
    return true;
}

void Raster3D::FillPrepared(const RasterTri& tri, int maxX, int maxY, const TileTarget& target, RasterStats& stats)
{
    const Prepared& p = tri.ready;
    const int count = tri.four ? 4 : 3;
    const int start = std::max(target.originY, RowAt(p.y[tri.top]));
    const int stop = std::min(maxY + 1, RowAt(p.y[tri.bottom]));
    if (start >= stop)
    {
        return;
    }
    // As in FillQuick: a checkerboard's pixel k of a row is at 2k + aside
    // from the target's first.
    const int shift = target.checkerboard ? 1 : 0;
    const int firstX = target.originX * (1 << shift) - shift;
    const int32_t left = firstX * kSubScale;
    // Beside the tile, an edge with all of it past it says so: down each
    // side, the rows' ends at the same time.
    const int32_t wide = ((maxX - target.originX + 1) << shift) * kSubScale;
    const int32_t above = target.originY * kSubScale, high = (maxY + 1 - target.originY) * kSubScale;
    struct Side
    {
        int at;
        int until;
        int32_t x, step;
    };
    Side sides[2] = { { tri.top, start, 0, 0 }, { tri.top, start, 0, 0 } };
    QuickTriangle quick;
    int pieces = 0;
    for (int row = start; row < stop && pieces < 3;)
    {
        for (int right = 0; right < 2; ++right)
        {
            Side& side = sides[right];
            while (side.until <= row && side.at != tri.bottom)
            {
                const int from = side.at;
                const int to = right ? (from + 1 == count ? 0 : from + 1) : (from == 0 ? count : from) - 1;
                side.at = to;
                side.until = std::min(stop, RowAt(p.y[to]));
                if (side.until <= row)
                {
                    continue;
                }
                const int32_t ax = p.x[from] - left, ay = p.y[from];
                const int32_t x = p.x[to] - p.x[from], y = p.y[to] - ay, inY = ay - above;
                if (right ? x * ((x > 0 ? high : 0) - inY) + y * (ax + 1) < 0
                          : x * ((x > 0 ? 0 : high) - inY) - y * (wide - ax + 1) > 0)
                {
                    return;
                }
                // Where it crosses the middle of the row, from its upper end.
                side.step = p.step[right ? from : to];
                const int first = RowAt(ay);
                const int32_t in = first * kSubScale + kSubScale / 2 - ay;
                side.x = static_cast<int32_t>(
                    static_cast<uint32_t>(ax * (65536 / kSubScale) - 0x8000) +
                    static_cast<uint32_t>(static_cast<int32_t>((static_cast<int64_t>(side.step) * in) >> kSubBits)) +
                    static_cast<uint32_t>(side.step) * static_cast<uint32_t>(row - first));
            }
        }
        const int end = std::min(sides[0].until, sides[1].until);
        if (end <= row)
        {
            break;
        }
        quick.pieces[pieces++] = { sides[0].x + 0xFFFF - kQuickOut, sides[0].step, sides[1].x + kQuickOut - 1,
                                   sides[1].step, end - row };
        for (Side& side : sides)
        {
            side.x = static_cast<int32_t>(static_cast<uint32_t>(side.x) +
                                          static_cast<uint32_t>(side.step) * static_cast<uint32_t>(end - row));
        }
        row = end;
    }
    const int down = start - target.originY;
    quick.count = pieces;
    quick.piece = 0;
    quick.fromX = 0;
    quick.toX = ((maxX - target.originX) << shift) + shift;
    quick.aside = shift & ~start;
    quick.colour = target.colour + static_cast<ptrdiff_t>(down) * target.colourStride;
    quick.colourStep = target.colourStride;
    quick.depth = target.depth + static_cast<ptrdiff_t>(down) * target.depthStride;
    quick.depthStep = target.depthStride;
    quick.covered = 0;
    quick.zX = p.zX;
    quick.zY = p.zY;
    quick.z = p.z + p.zX * static_cast<uint32_t>(firstX) + p.zY * static_cast<uint32_t>(start);
    if (!(shift != 0 ? FindQuickRow<1>(quick) : FindQuickRow<0>(quick)))
    {
        stats.pixelsTested += quick.covered;
        return;
    }
    const uint32_t row = static_cast<uint32_t>(target.originY + (quick.depth - target.depth) / target.depthStride);
    quick.tex = m_Materials[tri.materialIndex].texture;
    quick.uX = p.uX;
    quick.uY = p.uY;
    quick.vX = p.vX;
    quick.vY = p.vY;
    quick.u = p.u + p.uX * static_cast<uint32_t>(firstX) + p.uY * row;
    quick.v = p.v + p.vX * static_cast<uint32_t>(firstX) + p.vY * row;
    stats.pixelsWritten += DrawQuick(quick, m_Format, target.pixelBytes, shift);
    stats.pixelsTested += quick.covered;
}

namespace
{
/// `over` parts in 256 of `b`, the rest of `a`: a byte a channel.
inline uint32_t Mixed(uint32_t a, uint32_t b, uint32_t over)
{
    const uint32_t even = a & 0x00FF00FFu, odd = (a >> 8) & 0x00FF00FFu;
    return ((even + ((((b & 0x00FF00FFu) - even) * over) >> 8)) & 0x00FF00FFu) |
           (((odd + (((((b >> 8) & 0x00FF00FFu) - odd) * over) >> 8)) & 0x00FF00FFu) << 8);
}

/// Along one edge, a step for each pixel of its longer way: of the two pixels
/// on either side of it, the one it runs through takes in the other, by how
/// much of it is across the edge.
struct EdgeWalk
{
    uint8_t* colour;
    uint16_t* depth;
    // From one step to the next, and to the next pixel across: of the colour,
    // in bytes.
    ptrdiff_t colourOn, depthOn, colourAcross, depthAcross;
    // Where the edge is across, in 16.16 of a pixel, and how that steps.
    int32_t at, step;
    int count;
    // The pixels across there are.
    int across;
    // -1 where outside is before the edge, 1 where past it.
    int outside;
    // The triangle's depth at the first pixel across of the first step.
    uint32_t z, zOn, zAcross;
};

/// `over` parts in 256 of the pixel at `b` into the one at `a`.
template <int kBytes>
inline void MixInto(uint8_t* a, const uint8_t* b, uint32_t over)
{
    if constexpr (kBytes == 4)
    {
        auto* const to = reinterpret_cast<uint32_t*>(a);
        *to = Mixed(*to, *reinterpret_cast<const uint32_t*>(b), over);
    }
    else
    {
        for (int c = 0; c < kBytes; ++c)
        {
            a[c] = static_cast<uint8_t>(a[c] + (((static_cast<int32_t>(b[c]) - a[c]) * static_cast<int32_t>(over)) >> 8));
        }
    }
}

template <int kBytes>
DEKI_OWN_LOOP void Smooth(const EdgeWalk& e)
{
    // How far off a depth worked out in another order may be.
    constexpr int32_t kNear = 6;
    int32_t at = e.at;
    uint32_t z = e.z;
    uint8_t* colour = e.colour;
    uint16_t* depth = e.depth;
    for (int i = 0; i < e.count; ++i, at += e.step, z += e.zOn, colour += e.colourOn, depth += e.depthOn)
    {
        // The last middle before the edge, or the first past it.
        const int32_t half = at - 0x8000;
        const int out = e.outside < 0 ? (half - 1) >> 16 : (half + 0xFFFF) >> 16;
        const int in = out - e.outside;
        if (out < 0 || in < 0 || out >= e.across || in >= e.across)
        {
            continue;
        }
        const int32_t away = e.outside < 0 ? half - out * 65536 : out * 65536 - half;
        const int32_t zIn = static_cast<int32_t>(z + e.zAcross * static_cast<uint32_t>(in)) >> kDepthFrac;
        const int32_t zOut = static_cast<int32_t>(z + e.zAcross * static_cast<uint32_t>(out)) >> kDepthFrac;
        // Only where the triangle is what shows inside, and what is outside is
        // behind it: not nearer, and not the same surface going on.
        const int32_t behind = static_cast<int32_t>(depth[out * e.depthAcross]) - zOut;
        if (behind <= kNear || std::abs(static_cast<int32_t>(depth[in * e.depthAcross]) - zIn) > kNear)
        {
            continue;
        }
        uint8_t* const outer = colour + out * e.colourAcross;
        uint8_t* const inner = colour + in * e.colourAcross;
        if (away < 0x8000)
        {
            MixInto<kBytes>(outer, inner, static_cast<uint32_t>(0x8000 - away) >> 8);
        }
        else
        {
            MixInto<kBytes>(inner, outer, static_cast<uint32_t>(away - 0x8000) >> 8);
        }
    }
}
}  // namespace

void Raster3D::SmoothEdges(const RasterTri& tri, int maxX, int maxY, const TileTarget& target) const
{
    const int count = tri.four ? 4 : 3;
    int32_t x[4], y[4];
    uint32_t z, zX, zY;
    if (tri.prepared)
    {
        const Prepared& p = tri.ready;
        for (int i = 0; i < count; ++i)
        {
            x[i] = p.x[i] - target.originX * kSubScale;
            y[i] = p.y[i] - target.originY * kSubScale;
        }
        zX = p.zX;
        zY = p.zY;
        z = p.z + zX * static_cast<uint32_t>(target.originX) + zY * static_cast<uint32_t>(target.originY);
    }
    else
    {
        const float left = static_cast<float>(target.originX), top = static_cast<float>(target.originY);
        const float cornerX[4] = { tri.v[0].x, tri.v[1].x, tri.four ? tri.x3 : tri.v[2].x, tri.v[2].x };
        const float cornerY[4] = { tri.v[0].y, tri.v[1].y, tri.four ? tri.y3 : tri.v[2].y, tri.v[2].y };
        for (int i = 0; i < count; ++i)
        {
            const float cx = (cornerX[i] - left) * kSubScale, cy = (cornerY[i] - top) * kSubScale;
            if (!(std::fabs(cx) < 16000.0f) || !(std::fabs(cy) < 16000.0f))
            {
                return;
            }
            x[i] = FloorToInt(cx + 0.5f);
            y[i] = FloorToInt(cy + 0.5f);
        }
        const float x0 = tri.v[0].x, y0 = tri.v[0].y;
        const float bx = tri.v[1].x - x0, by = tri.v[1].y - y0, cx = tri.v[2].x - x0, cy = tri.v[2].y - y0;
        const float area = bx * cy - cx * by;
        if (area == 0.0f)
        {
            return;
        }
        const float over = Reciprocal(area);
        constexpr float kScale = static_cast<float>(kDepthMax) * 0.5f * (1 << kDepthFrac);
        const float a = tri.v[0].z * kScale + kScale, b = (tri.v[1].z - tri.v[0].z) * kScale,
                    c = (tri.v[2].z - tri.v[0].z) * kScale;
        const float stepX = (b * cy - c * by) * over, stepY = (c * bx - b * cx) * over;
        const float at = a + stepX * (left + 0.5f - x0) + stepY * (top + 0.5f - y0);
        if (!(std::fabs(stepX) < 1.0e9f) || !(std::fabs(stepY) < 1.0e9f) || !(std::fabs(at) < 2.0e9f))
        {
            return;
        }
        zX = static_cast<uint32_t>(static_cast<int32_t>(stepX));
        zY = static_cast<uint32_t>(static_cast<int32_t>(stepY));
        z = static_cast<uint32_t>(static_cast<int32_t>(at));
    }
    const int wide = maxX - target.originX + 1, high = maxY - target.originY + 1;
    const ptrdiff_t bytes = target.pixelBytes;
    for (int i = 0; i < count; ++i)
    {
        const int next = i + 1 == count ? 0 : i + 1;
        const int32_t dx = x[next] - x[i], dy = y[next] - y[i];
        // The corners go around with what is inside on their right.
        const bool level = std::abs(dx) >= std::abs(dy);
        const int32_t along = level ? dx : dy, across = level ? dy : dx;
        if (along == 0)
        {
            continue;
        }
        const int from = along > 0 ? i : next, to = along > 0 ? next : i;
        const int32_t* const on = level ? x : y;
        const int32_t* const aside = level ? y : x;
        const int first = std::max(0, RowAt(on[from]));
        const int past = std::min(level ? wide : high, RowAt(on[to]));
        const int most = level ? high : wide;
        if (first >= past || std::max(aside[from], aside[to]) < -kSubScale ||
            std::min(aside[from], aside[to]) > (most + 1) * kSubScale)
        {
            continue;
        }
        EdgeWalk e;
        const float slope = static_cast<float>(across) * Reciprocal(static_cast<float>(along));
        e.step = static_cast<int32_t>(slope * 65536.0f);
        e.at = static_cast<int32_t>(
            (static_cast<float>(aside[from]) +
             slope * static_cast<float>(first * kSubScale + kSubScale / 2 - on[from])) *
            (65536.0f / kSubScale));
        e.count = past - first;
        e.across = most;
        e.outside = level ? (dx > 0 ? -1 : 1) : (dy > 0 ? 1 : -1);
        if (level)
        {
            e.colour = target.colour + first * bytes;
            e.depth = target.depth + first;
            e.colourOn = bytes;
            e.depthOn = 1;
            e.colourAcross = target.colourStride;
            e.depthAcross = target.depthStride;
            e.z = z + zX * static_cast<uint32_t>(first);
            e.zOn = zX;
            e.zAcross = zY;
        }
        else
        {
            e.colour = target.colour + first * target.colourStride;
            e.depth = target.depth + first * target.depthStride;
            e.colourOn = target.colourStride;
            e.depthOn = target.depthStride;
            e.colourAcross = bytes;
            e.depthAcross = 1;
            e.z = z + zY * static_cast<uint32_t>(first);
            e.zOn = zY;
            e.zAcross = zX;
        }
        if (bytes == 4)
        {
            Smooth<4>(e);
        }
        else
        {
            Smooth<3>(e);
        }
    }
}

DEKI_FAST_ATTR void Raster3D::FillTriangleInTile(const RasterTri& tri, int maxX, int maxY, const TileTarget& target,
                                                 float shiftX, float shiftY, RasterStats& stats)
{
    {
        const bool quick = FillQuick(tri, maxX, maxY, target, shiftX, shiftY, stats);
        if (quick)
        {
            return;
        }
        if (tri.four)
        {
            // Its two halves, the second's far corner worked out.
            RasterTri half = tri;
            half.four = false;
            FillTriangleInTile(half, maxX, maxY, target, shiftX, shiftY, stats);
            const TriVertex a = tri.v[0], b = tri.v[1], c = tri.v[2];
            const float over =
                Reciprocal((b.x - a.x) * (c.y - a.y) - (c.x - a.x) * (b.y - a.y));
            const float x = tri.x3 - a.x, y = tri.y3 - a.y;
            const float toB = (x * (c.y - a.y) - (c.x - a.x) * y) * over;
            const float toC = ((b.x - a.x) * y - x * (b.y - a.y)) * over;
            auto there = [toB, toC](float at0, float at1, float at2)
            { return at0 + (at1 - at0) * toB + (at2 - at0) * toC; };
            half.v[0] = { tri.x3,
                          tri.y3,
                          there(a.invW, b.invW, c.invW),
                          there(a.z, b.z, c.z),
                          there(a.uOverW, b.uOverW, c.uOverW),
                          there(a.vOverW, b.vOverW, c.vOverW) };
            half.v[1] = c;
            half.v[2] = b;
            FillTriangleInTile(half, maxX, maxY, target, shiftX, shiftY, stats);
            return;
        }
    }
    const int minX = target.originX;
    const int minY = target.originY;
    // A checkerboard's rows hold every other pixel, the odd ones from one
    // before: pixel k of row y lies at 2k - (y & 1).
    const int across = target.checkerboard ? 2 : 1;
    const int firstX = minX * across - (across - 1);
    TriVertex v0 = tri.v[0];
    TriVertex v1 = tri.v[1];
    TriVertex v2 = tri.v[2];
    for (TriVertex* v : { &v0, &v1, &v2 })
    {
        v->x += shiftX;
        v->y += shiftY;
    }

    // Clamp the walk to where this triangle actually is inside this tile.
    const float loX = std::min(v0.x, std::min(v1.x, v2.x));
    const float hiX = std::max(v0.x, std::max(v1.x, v2.x));
    const float loY = std::min(v0.y, std::min(v1.y, v2.y));
    const float hiY = std::max(v0.y, std::max(v1.y, v2.y));
    int bMinX = std::max(firstX, FloorToInt(loX));
    int bMaxX = std::min(maxX * across, CeilToInt(hiX));
    int bMinY = std::max(minY, FloorToInt(loY));
    int bMaxY = std::min(maxY, CeilToInt(hiY));
    if (bMinX > bMaxX || bMinY > bMaxY)
    {
        return;
    }

    // A floor rather than lrint: lrint honours the current rounding mode, so
    // it stays a libm call.
    auto fixed = [](float f) { return static_cast<int32_t>(FloorToInt(f * kSubScale + 0.5f)); };
    // From the target's first pixel, so what is on the screen is near.
    const int32_t left = firstX * kSubScale, above = minY * kSubScale;
    const int32_t x0 = fixed(v0.x) - left, y0 = fixed(v0.y) - above;
    const int32_t x1 = fixed(v1.x) - left, y1 = fixed(v1.y) - above;
    const int32_t x2 = fixed(v2.x) - left, y2 = fixed(v2.y) - above;

    // Edge functions, evaluated at the centre of the first pixel and stepped
    // by adds from there. One pixel is kSubScale in 28.4.
    const int32_t a01 = y0 - y1, b01 = x1 - x0;
    const int32_t a12 = y1 - y2, b12 = x2 - x1;
    const int32_t a20 = y2 - y0, b20 = x0 - x2;

    // A triangle within 512 pixels of its tile, as one on screen is, has
    // edge values well inside 32 bits (corner differences under 2^14 in
    // 28.4, products under 2^28), so its setup and walk need no 64-bit
    // arithmetic, which a 32-bit core does in several instructions each. One
    // reaching further off-screen takes the 64-bit setup and the check below.
    constexpr int32_t kNear = 1 << 13;
    auto near = [](int32_t v) { return v > -kNear && v < kNear; };
    const bool small = near(x0) && near(y0) && near(x1) && near(y1) && near(x2) && near(y2);
    auto edge = [small](int32_t ax, int32_t ay, int32_t bx, int32_t by, int32_t px, int32_t py) -> int64_t
    {
        if (small)
        {
            return (bx - ax) * (py - ay) - (by - ay) * (px - ax);
        }
        return static_cast<int64_t>(bx - ax) * (py - ay) - static_cast<int64_t>(by - ay) * (px - ax);
    };

    // dE/dpx is A, dE/dpy is B, both scaled by one pixel in 28.4. E0 is the
    // edge opposite v0, so it steps with the v1->v2 edge, and so on round. A
    // step is to the next pixel held, and to the next row of its kind.
    const int64_t stepX0 = static_cast<int64_t>(a12) * (kSubScale * across);
    const int64_t stepY0 = static_cast<int64_t>(b12) * (kSubScale * across);
    const int64_t stepX1 = static_cast<int64_t>(a20) * (kSubScale * across);
    const int64_t stepY1 = static_cast<int64_t>(b20) * (kSubScale * across);
    const int64_t stepX2 = static_cast<int64_t>(a01) * (kSubScale * across);
    const int64_t stepY2 = static_cast<int64_t>(b01) * (kSubScale * across);

    const float area2 = (v1.x - v0.x) * (v2.y - v0.y) - (v2.x - v0.x) * (v1.y - v0.y);
    if (area2 == 0.0f)
    {
        return;
    }
    const float invArea = Reciprocal(area2);

    Gradient gInvW = MakeGradient(v0.invW, v1.invW, v2.invW, v0.x, v0.y, v1.x, v1.y, v2.x, v2.y, invArea);
    const Gradient gZ = MakeGradient(v0.z, v1.z, v2.z, v0.x, v0.y, v1.x, v1.y, v2.x, v2.y, invArea);
    // Perspective-correct interpolates u/w and v/w, which are linear in screen
    // space, and divides back at the span endpoints. Affine interpolates u and
    // v directly, which are not: that error is the PlayStation-era warp, and
    // it grows with the triangle's screen size.
    const bool affine = !m_Config.perspectiveCorrect || tri.linear;
    // A linear triangle's corners hold u and v themselves already.
    const bool divide = !tri.linear;
    auto vertexU = [divide](const TriVertex& v)
    { return !divide ? v.uOverW : v.invW != 0.0f ? v.uOverW / v.invW : 0.0f; };
    auto vertexV = [divide](const TriVertex& v)
    { return !divide ? v.vOverW : v.invW != 0.0f ? v.vOverW / v.invW : 0.0f; };

    const Gradient gU =
        affine ? MakeGradient(vertexU(v0), vertexU(v1), vertexU(v2), v0.x, v0.y, v1.x, v1.y, v2.x, v2.y, invArea)
               : MakeGradient(v0.uOverW, v1.uOverW, v2.uOverW, v0.x, v0.y, v1.x, v1.y, v2.x, v2.y, invArea);
    const Gradient gV =
        affine ? MakeGradient(vertexV(v0), vertexV(v1), vertexV(v2), v0.x, v0.y, v1.x, v1.y, v2.x, v2.y, invArea)
               : MakeGradient(v0.vOverW, v1.vOverW, v2.vOverW, v0.x, v0.y, v1.x, v1.y, v2.x, v2.y, invArea);

    const Material3D& mat = m_Materials[tri.materialIndex];
    const Texture3D* tex = mat.texture;
    const bool textured = tex && tex->Valid();
    const TexKind kind = KindOfTexture(tex);
    const int uMask = textured ? (tex->width - 1) : 0;
    const int vMask = textured ? (tex->height - 1) : 0;
    const int wShift = textured ? tex->widthShift : 0;

    // Flat colour when there is no texture: the first vertex's colour times
    // the material tint. Vertex colours are not interpolated.
    const uint32_t tint = mat.tint;
    const uint32_t flatRgba = ((tri.color & 0xFF) * (tint & 0xFF) / 255) |
                              ((((tri.color >> 8) & 0xFF) * ((tint >> 8) & 0xFF) / 255) << 8) |
                              ((((tri.color >> 16) & 0xFF) * ((tint >> 16) & 0xFF) / 255) << 16);
    const uint16_t flatColor = To565(flatRgba);

    const bool lit = mat.shading != ShadingModel::Unlit;
    // The light of the triangle's first vertex, per channel: the same for every span.
    auto toShade = [](float l) { return static_cast<uint32_t>(std::min(64.0f, std::max(0.0f, l * 32.0f))); };
    const uint32_t shadeR = lit ? toShade(tri.lightR) : 32u;
    const uint32_t shadeG = lit ? toShade(tri.lightG) : 32u;
    const uint32_t shadeB = lit ? toShade(tri.lightB) : 32u;
    const int subdiv = m_Config.perspectiveCorrect ? m_Config.spanSubdivision : (bMaxX - bMinX + 1);

    // What every span of this triangle shares, and the loop that fills them,
    // set once: a span then sets only where it is and what it steps.
    SpanArgs span;
    span.tex = tex;
    span.alphaTest = mat.alphaTest;
    span.lit = lit;
    span.shadeR = shadeR;
    span.shadeG = shadeG;
    span.shadeB = shadeB;
    span.grey = shadeR == shadeG && shadeG == shadeB && shadeR <= 32u;
    span.flat565 = flatColor;
    span.flatR = static_cast<uint8_t>(flatRgba & 0xFF);
    span.flatG = static_cast<uint8_t>((flatRgba >> 8) & 0xFF);
    span.flatB = static_cast<uint8_t>((flatRgba >> 16) & 0xFF);
    span.uMask = uMask;
    span.vMask = vMask;
    span.wShift = wShift;
    span.depthTest = m_Config.depthTest;
    span.depthWrite = m_Config.depthWrite;
    const SpanFn fill = ChooseSpan(kind, m_Format, span, m_Format == Deki::ColorFormat::RGB888 && target.pixelBytes == 4);
    // Texels in 16.16 per unit of u and v. The width times 2^16 is exact, so
    // this is the product it was when the span multiplied by each in turn.
    const float uScale = textured ? static_cast<float>(tex->width) * (1 << kUvFrac) : 0.0f;
    const float vScale = textured ? static_cast<float>(tex->height) * (1 << kUvFrac) : 0.0f;
    const float* reciprocal = Reciprocals();

    // What a span works out, per unit of x from a row's base: u/w and v/w
    // already in texels (16.16), z already in depth units, so a span scales
    // nothing; and each row's value at x = 0 worked out once, so a span
    // keeps only the base and the step of each, which the FPU's registers
    // hold, where the whole gradients of all four did not and were read back
    // from the stack every span.
    auto scaled = [across](Gradient g, float k, float offset)
    {
        g.at0 = g.at0 * k + offset;
        g.dx *= k * static_cast<float>(across);
        g.dy *= k;
        return g;
    };
    // Along a row, per pixel held.
    gInvW.dx *= static_cast<float>(across);
    constexpr float kDepthScale = static_cast<float>(kDepthMax) * 0.5f * (1 << kDepthFrac);
    constexpr float kDepthTop = static_cast<float>(kDepthMax) * (1 << kDepthFrac);
    const Gradient sU = scaled(gU, uScale, 0.0f);
    const Gradient sV = scaled(gV, vScale, 0.0f);
    const Gradient sZ = scaled(gZ, kDepthScale, kDepthScale);
    // Depth is clamped to its range only where a corner lies outside it: the
    // pixels between lie between the corners.
    auto inRange = [&](float ndcZ)
    {
        const float d = ndcZ * kDepthScale + kDepthScale;
        return d >= 0.0f && d <= kDepthTop;
    };
    const bool clampZ = !inRange(v0.z) || !inRange(v1.z) || !inRange(v2.z);
    auto toDepth = [clampZ, kDepthTop](float d) -> int32_t
    {
        if (clampZ)
        {
            d = std::min(std::max(d, 0.0f), kDepthTop);
        }
        return static_cast<int32_t>(d);
    };

    // Without perspective every step is the same for the whole triangle, so
    // a row is one span and works out no more than where it starts. In
    // integers from the pixel its first corner is in, so where a tile or a
    // strip begins makes no difference. The depth is kept off the ends of its
    // range by more than those can be out.
    auto stepFits = [](const Gradient& g)
    { return std::fabs(g.dx) < 5.0e8f && std::fabs(g.dy) < 5.0e8f && std::fabs(g.at0) < 5.0e8f; };
    auto wellIn = [&](float ndcZ)
    {
        const float d = ndcZ * kDepthScale + kDepthScale;
        return d >= 8.0f * (1 << kDepthFrac) && d <= kDepthTop - 8.0f * (1 << kDepthFrac);
    };
    const bool even = small && (tri.linear || !textured) && wellIn(v0.z) && wellIn(v1.z) && wellIn(v2.z) &&
                      stepFits(sU) && stepFits(sV) && stepFits(sZ);
    const int fromRow = even ? FloorToInt(v0.y) : 0;
    const int fromX = even ? FloorToInt(v0.x) / across : 0;
    uint32_t uRow = 0, vRow = 0, zRow = 0;
    if (even)
    {
        span.du = static_cast<int32_t>(sU.dx);
        span.dv = static_cast<int32_t>(sV.dx);
        span.dz = static_cast<int32_t>(sZ.dx);
        uRow = static_cast<uint32_t>(static_cast<int32_t>(sU.dy));
        vRow = static_cast<uint32_t>(static_cast<int32_t>(sV.dy));
        zRow = static_cast<uint32_t>(static_cast<int32_t>(sZ.dy));
    }

    // The corners by height. A row above the middle one is bounded by the
    // two edges from the top corner, and a row from it down by the two to the
    // bottom corner: those two meet at a corner of the triangle, and between
    // them on that side of the middle lies only the triangle, so the third
    // edge cannot narrow the run. Two bounds a row, not three, and the same
    // pixels.
    const int32_t cornerY[3] = { y0, y1, y2 };
    int top = 0;
    int bottom = 0;
    for (int k = 1; k < 3; ++k)
    {
        top = cornerY[k] < cornerY[top] ? k : top;
        bottom = cornerY[k] >= cornerY[bottom] ? k : bottom;
    }
    const bool level = top == bottom || cornerY[top] == cornerY[bottom];
    const int middle = level ? 0 : 3 - top - bottom;
    const int32_t middleY = cornerY[middle];

    uint32_t tested = 0;
    uint32_t written = 0;
    // Every row, or a checkerboard's even ones and then its odd ones.
    for (int odd = 0; odd < across; ++odd)
    {
    const int firstRow = bMinY + (across == 2 ? (bMinY ^ odd) & 1 : 0);
    const int first = across == 2 ? std::max(minX, (bMinX + odd + 1) >> 1) : bMinX;
    const int last = across == 2 ? std::min(maxX, (bMaxX + odd) >> 1) : bMaxX;
    if (first > last || firstRow > bMaxY)
    {
        continue;
    }
    const int32_t px = (first * across - odd) * kSubScale + kSubScale / 2 - left;
    const int32_t py = firstRow * kSubScale + kSubScale / 2 - above;
    // Weight of v0
    const int64_t rowE0 = edge(x1, y1, x2, y2, px, py);
    // Weight of v1
    const int64_t rowE1 = edge(x2, y2, x0, y0, px, py);
    // Weight of v2
    const int64_t rowE2 = edge(x0, y0, x1, y1, px, py);
    // From the first corner to the middle of the pixel that would be held at
    // 0, in pixels held.
    const float fx = (0.5f - static_cast<float>(odd) - v0.x) / static_cast<float>(across);
    // At pixel 0 of row 0
    uint32_t uFrom = 0, vFrom = 0, zFrom = 0;
    if (even)
    {
        const float fy = static_cast<float>(fromRow) + 0.5f - v0.y;
        const float along = static_cast<float>(fromX) + fx;
        auto start = [&](const Gradient& g, int32_t dx, uint32_t dy)
        {
            return static_cast<uint32_t>(static_cast<int32_t>(g.at0 + g.dy * fy + g.dx * along)) -
                   static_cast<uint32_t>(dx) * static_cast<uint32_t>(fromX) - dy * static_cast<uint32_t>(fromRow);
        };
        uFrom = start(sU, span.du, uRow);
        vFrom = start(sV, span.dv, vRow);
        zFrom = start(sZ, span.dz, zRow);
    }
    // The edge walk adds three edge values per pixel. A 32-bit core takes
    // several instructions for a 64-bit add, so it walks in 32 bits wherever
    // the values over this tile's part of the triangle fit, which is any
    // triangle near the screen's size; only one reaching far off-screen needs
    // 64. The values are linear, so the corners of the walk bound them (the
    // walk steps once past its last pixel and row).
    const int64_t spanX = last - first + 1;
    const int64_t spanY = bMaxY - bMinY + 1;
    auto fits32 = [&](int64_t start, int64_t stepX, int64_t stepY)
    {
        for (int64_t cx : { int64_t(0), spanX })
        {
            for (int64_t cy : { int64_t(0), spanY })
            {
                const int64_t value = start + cx * stepX + cy * stepY;
                if (value <= INT32_MIN || value > INT32_MAX)
                {
                    return false;
                }
            }
        }
        return stepX > INT32_MIN && stepX <= INT32_MAX && stepY > INT32_MIN && stepY <= INT32_MAX;
    };
    const bool walk32 =
        small || (fits32(rowE0, stepX0, stepY0) && fits32(rowE1, stepX1, stepY1) && fits32(rowE2, stepX2, stepY2));

    auto walk = [&](auto zero)
    {
        using Edge = decltype(zero);
        const Edge rowEdgeStart[3] = { static_cast<Edge>(rowE0), static_cast<Edge>(rowE1), static_cast<Edge>(rowE2) };
        const Edge stepXOf[3] = { static_cast<Edge>(stepX0), static_cast<Edge>(stepX1), static_cast<Edge>(stepX2) };
        const Edge stepYOf[3] = { static_cast<Edge>(stepY0), static_cast<Edge>(stepY1), static_cast<Edge>(stepY2) };
        // Edge k is the one opposite corner k (rowE0 is v0's weight): the long
        // edge is opposite the middle corner, the top edge opposite the bottom
        // one and the bottom edge opposite the top one. Level in 28.4 (a
        // sliver), all three bound every row, as for any triangle.
        const int a = level ? 0 : middle;
        const int b = level ? 1 : bottom;
        const int c = level ? 2 : top;
        Edge rowA = rowEdgeStart[a], rowB = rowEdgeStart[b], rowC = rowEdgeStart[c];
        const Edge stepXA = stepXOf[a], stepXB = stepXOf[b], stepXC = stepXOf[c];
        const Edge stepYA = stepYOf[a], stepYB = stepYOf[b], stepYC = stepYOf[c];
        int32_t rowY = py;  // the row centre, in 28.4
        for (int row = firstRow; row <= bMaxY; row += across)
        {
            // This row's covered run, from the edges rather than by testing
            // each pixel of the box: each edge is linear in x, so where it is
            // >= 0 starts or ends at one division, and a triangle is convex,
            // so the run is the one stretch where they all are. Exactly the
            // pixels the test finds; a model of thin triangles has boxes that
            // are mostly empty.
            int spanStart = first;
            int spanEnd = last;
            const Edge most = static_cast<Edge>(last - first);
            auto bound = [&](Edge start, Edge step)
            {
                if (step > 0)
                {
                    // Rises with x: from the first pixel where it reaches 0.
                    if (start < 0)
                    {
                        Edge k = PixelsUpTo(-start, step, most);
                        if (k <= most && k * step != -start)
                        {
                            ++k;
                        }
                        spanStart = k > most ? last + 1 : std::max(spanStart, first + static_cast<int>(k));
                    }
                }
                else if (step < 0)
                {
                    // Falls with x: up to the last pixel still at or above 0.
                    if (start < 0)
                    {
                        spanEnd = first - 1;
                    }
                    else
                    {
                        const Edge k = PixelsUpTo(start, -step, most);
                        if (k < most)
                        {
                            spanEnd = std::min(spanEnd, first + static_cast<int>(k));
                        }
                    }
                }
                else if (start < 0)
                {
                    // Level with the row and outside it
                    spanEnd = first - 1;
                }
            };
            bound(rowA, stepXA);
            if (level || rowY < middleY)
            {
                bound(rowB, stepXB);
            }
            if (level || rowY >= middleY)
            {
                bound(rowC, stepXC);
            }
            if (spanStart <= spanEnd)
            {
                // The row's values at x = 0, from which its spans step.
                const float fy = static_cast<float>(row) + 0.5f - v0.y;
                const float baseW = gInvW.at0 + gInvW.dy * fy + gInvW.dx * fx;
                const float baseU = sU.at0 + sU.dy * fy + sU.dx * fx;
                const float baseV = sV.at0 + sV.dy * fy + sV.dx * fx;
                const float baseZ = sZ.at0 + sZ.dy * fy + sZ.dx * fx;
                uint8_t* const fbRow = target.colour + (row - minY) * target.colourStride -
                                       static_cast<ptrdiff_t>(minX) * target.pixelBytes;
                uint16_t* const depthRow =
                    target.depth + static_cast<ptrdiff_t>(row - minY) * target.depthStride - minX;
                int runX = spanStart;
                if (even)
                {
                    // The whole run at once, its steps the triangle's.
                    const uint32_t down = static_cast<uint32_t>(row), x = static_cast<uint32_t>(runX);
                    span.fbRow = fbRow;
                    span.depthRow = depthRow;
                    span.x0 = runX;
                    span.x1 = spanEnd;
                    span.u = static_cast<int32_t>(uFrom + uRow * down + static_cast<uint32_t>(span.du) * x);
                    span.v = static_cast<int32_t>(vFrom + vRow * down + static_cast<uint32_t>(span.dv) * x);
                    span.z = static_cast<int32_t>(zFrom + zRow * down + static_cast<uint32_t>(span.dz) * x);
                    written += fill(span);
                    tested += static_cast<uint32_t>(spanEnd - runX + 1);
                    runX = spanEnd + 1;
                }
                while (runX <= spanEnd)
                {
                    const int chunkEnd = std::min(runX + subdiv - 1, spanEnd);
                    const float xs = static_cast<float>(runX);
                    const float xe = static_cast<float>(chunkEnd);
                    const int chunkLen = chunkEnd - runX + 1;
                    const float inv = chunkLen <= 1                  ? 0.0f
                                      : chunkLen - 1 <= kReciprocals ? reciprocal[chunkLen - 1]
                                                                     : 1.0f / static_cast<float>(chunkLen - 1);

                    // The only divide in the whole loop: one per span, for
                    // the w at both its ends, and none on the affine path
                    // (Reciprocal: inline where a divide is a library call).
                    int32_t u = 0, v = 0, du = 0, dv = 0;
                    if (textured)
                    {
                        float uS = baseU + sU.dx * xs, uE = baseU + sU.dx * xe;
                        float vS = baseV + sV.dx * xs, vE = baseV + sV.dx * xe;
                        if (!affine)
                        {
                            const float invW0 = baseW + gInvW.dx * xs;
                            const float invW1 = baseW + gInvW.dx * xe;
                            const float both = invW0 * invW1;
                            const float r = (both != 0.0f) ? Reciprocal(both) : 0.0f;
                            const float w0 = invW1 * r;
                            const float w1 = invW0 * r;
                            uS *= w0;
                            vS *= w0;
                            uE *= w1;
                            vE *= w1;
                        }
                        WrapToFit(uS, uE, uScale);
                        WrapToFit(vS, vE, vScale);
                        u = static_cast<int32_t>(uS);
                        v = static_cast<int32_t>(vS);
                        du = (chunkLen > 1) ? static_cast<int32_t>((static_cast<int32_t>(uE) - u) * inv) : 0;
                        dv = (chunkLen > 1) ? static_cast<int32_t>((static_cast<int32_t>(vE) - v) * inv) : 0;
                    }

                    // Depth, also stepped with adds.
                    const int32_t z = toDepth(baseZ + sZ.dx * xs);
                    const int32_t zE = toDepth(baseZ + sZ.dx * xe);
                    const int32_t dz = (chunkLen > 1) ? static_cast<int32_t>((zE - z) * inv) : 0;

                    // Row bases, so the span indexes by x alone: a per-pixel
                    // multiply for the tile offset costs more than the depth
                    // test it feeds.
                    span.fbRow = fbRow;
                    span.depthRow = depthRow;
                    span.x0 = runX;
                    span.x1 = chunkEnd;
                    span.u = u;
                    span.v = v;
                    span.z = z;
                    span.du = du;
                    span.dv = dv;
                    span.dz = dz;

                    // ---- the inner loop: integer only, one instance per format pair ----
                    written += fill(span);
                    tested += static_cast<uint32_t>(chunkLen);
                    runX = chunkEnd + 1;
                }
            }

            rowA += stepYA;
            rowB += stepYB;
            rowC += stepYC;
            rowY += kSubScale * across;
        }
    };
    if (walk32)
    {
        walk(int32_t{});
    }
    else
    {
        walk(int64_t{});
    }
    }
    stats.pixelsTested += tested;
    stats.pixelsWritten += written;
}

}  // namespace Deki3D

namespace Deki3D
{

Mesh3DBackend* CreateSoftwareBackend()
{
    return new Raster3D();
}

void DestroySoftwareBackend(Mesh3DBackend* backend)
{
    delete backend;
}

}  // namespace Deki3D

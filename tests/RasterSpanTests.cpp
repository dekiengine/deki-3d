// Tests that the span loops of a 32-bit framebuffer (ARGB8888) and of a
// 24-bit one (RGB888) draw exactly what the generic loop draws, for every
// texture kind, shading, cutout and depth setting. The generic loop works out
// a pixel's 8-bit channels the same whatever it writes them into, so an
// RGB565A8 framebuffer, which keeps it, is the reference for the top bits of
// both; and each ARGB8888 pixel must be its RGB888 twin, opaque.

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <cstdlib>
#include <utility>
#include <vector>

#include "../Math3D.h"
#include "../Raster3D.h"
#include "deki-rendering/PixelFormat.h"

using namespace Deki3D;

namespace
{

constexpr int kTexShift = 4;  // 16 x 16 textures
constexpr int kTex = 1 << kTexShift;

// What the background is before a frame draws: no texel or light makes it.
constexpr uint8_t kBackground[3] = { 17, 34, 51 };

// One texture of each kind, with holes where the kind has them: magenta in
// RGB565, index 0 in a palette, alpha below half (127 among them, and 128
// just above) where it carries alpha.
struct Texture
{
    std::vector<uint8_t> texels;
    std::vector<uint16_t> palette;
    std::vector<uint32_t> palette888;
    Texture3D view;
};

enum class Kind
{
    Flat,
    Palette,
    Palette888,
    RGB565,
    RGB565A8,
    RGB888,
    RGBA8888,
    ALPHA8
};
const Kind kKinds[] = { Kind::Flat,     Kind::Palette, Kind::Palette888, Kind::RGB565,
                        Kind::RGB565A8, Kind::RGB888,  Kind::RGBA8888,   Kind::ALPHA8 };
const char* const kKindNames[] = { "flat",     "palette", "palette888", "RGB565",
                                   "RGB565A8", "RGB888",  "RGBA8888",   "ALPHA8" };

Texture MakeTexture(Kind kind)
{
    Texture t;
    if (kind == Kind::Flat)
    {
        return t;
    }
    for (int i = 0; i < 16; ++i)
    {
        t.palette.push_back(static_cast<uint16_t>((i * 4099u + 0x1234u) & 0xFFFFu));
        t.palette888.push_back((i * 1052689u + 0x123456u) & 0xFFFFFFu);
    }
    const TexelFormat format = kind == Kind::RGB565A8   ? TexelFormat::RGB565A8
                               : kind == Kind::RGB888   ? TexelFormat::RGB888
                               : kind == Kind::RGBA8888 ? TexelFormat::RGBA8888
                               : kind == Kind::ALPHA8   ? TexelFormat::ALPHA8
                                                        : TexelFormat::RGB565;
    const size_t bytes = kind == Kind::Palette || kind == Kind::Palette888 ? 1 : TexelBytes(format);
    t.texels.resize(static_cast<size_t>(kTex) * kTex * bytes);
    for (int i = 0; i < kTex * kTex; ++i)
    {
        const int x = i % kTex, y = i / kTex;
        const bool hole = ((x / 3 + y / 2) % 4) == 0;
        // Every channel value turns up somewhere, the brightest included.
        const uint8_t r = static_cast<uint8_t>(x * 17 + y * 3);
        const uint8_t g = static_cast<uint8_t>(255 - y * 13 - x);
        const uint8_t b = static_cast<uint8_t>((x * y * 7 + 250) & 0xFF);
        const uint8_t a = hole ? static_cast<uint8_t>((x + y) % 2 ? 127 : 0) : static_cast<uint8_t>(128 + x * 8);
        uint16_t v565 = DekiPixel::PackRGB565(r, g, b);
        if (hole)
        {
            v565 = 0xF81F;
        }
        else if (v565 == 0xF81F)
        {
            v565 = 0xF81E;
        }
        uint8_t* d = &t.texels[static_cast<size_t>(i) * bytes];
        switch (kind)
        {
            case Kind::Palette:
            case Kind::Palette888: d[0] = hole ? 0 : static_cast<uint8_t>(1 + (x + y * 3) % 15); break;
            case Kind::RGB565: DekiPixel::Store565(d, v565); break;
            case Kind::RGB565A8:
                DekiPixel::Store565(d, DekiPixel::PackRGB565(r, g, b));
                d[2] = a;
                break;
            case Kind::RGB888:
                d[0] = r;
                d[1] = g;
                d[2] = b;
                break;
            case Kind::RGBA8888:
                d[0] = r;
                d[1] = g;
                d[2] = b;
                d[3] = a;
                break;
            case Kind::ALPHA8: d[0] = a; break;
            case Kind::Flat: break;
        }
    }
    t.view.pixels = t.texels.data();
    t.view.palette = kind == Kind::Palette ? t.palette.data() : nullptr;
    t.view.palette888 = kind == Kind::Palette888 ? t.palette888.data() : nullptr;
    t.view.format = format;
    t.view.width = t.view.height = kTex;
    t.view.widthShift = t.view.heightShift = kTexShift;
    t.view.hasAlpha = kind != Kind::RGB888;
    return t;
}

// Cubes in a grid, turned and at staggered depths so they cut into each
// other, each face its own colour and facing its own way to the light.
struct Cubes
{
    std::vector<VertexPNTC> vertices;
    std::vector<uint16_t> indices;
    Submesh3D sub;
    Mesh3D mesh;
};

Cubes MakeCubes()
{
    Cubes c;
    const Deki::Vector3 normals[6] = {
        { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 }
    };
    const Deki::Vector3 us[6] = { { 0, 1, 0 }, { 0, 0, 1 }, { 0, 0, 1 }, { 1, 0, 0 }, { 1, 0, 0 }, { 0, 1, 0 } };
    const Deki::Vector3 vs[6] = { { 0, 0, 1 }, { 0, 1, 0 }, { 1, 0, 0 }, { 0, 0, 1 }, { 0, 1, 0 }, { 1, 0, 0 } };
    const float corners[4][2] = { { -1, -1 }, { 1, -1 }, { 1, 1 }, { -1, 1 } };
    int cube = 0;
    for (int gy = 0; gy < 3; ++gy)
    {
        for (int gx = 0; gx < 4; ++gx, ++cube)
        {
            const Deki::Mat4 place = Mul(Translate(-2.4f + gx * 1.6f, -1.4f + gy * 1.4f, -0.8f * ((gx + gy) % 3)),
                                         Mul(RotateY(0.5f + cube * 0.7f), RotateX(0.3f * cube)));
            for (int f = 0; f < 6; ++f)
            {
                const uint16_t base = static_cast<uint16_t>(c.vertices.size());
                const uint32_t colour = 0xFF000000u | ((40u + cube * 17u) & 0xFF) << 16 |
                                        ((90u + f * 31u) & 0xFF) << 8 | ((200u + cube * f) & 0xFF);
                for (int k = 0; k < 4; ++k)
                {
                    const Deki::Vector3 p = normals[f] + us[f] * corners[k][0] + vs[f] * corners[k][1];
                    float w = 1.0f;
                    VertexPNTC v;
                    v.position = TransformPoint(place, p * 0.75f, w);
                    v.normal = TransformDirection(place, normals[f]);
                    // More than once round the texture, so it wraps.
                    v.u = (corners[k][0] + 1.0f) * 0.8f;
                    v.v = (corners[k][1] + 1.0f) * 0.65f;
                    v.color = colour;
                    c.vertices.push_back(v);
                }
                for (uint16_t i : { 0, 1, 2, 0, 2, 3 })
                {
                    c.indices.push_back(static_cast<uint16_t>(base + i));
                }
            }
        }
    }
    c.sub.indexCount = static_cast<uint32_t>(c.indices.size());
    c.mesh.vertices = c.vertices.data();
    c.mesh.vertexCount = static_cast<uint32_t>(c.vertices.size());
    c.mesh.layout = LayoutPNTC();
    c.mesh.indices = c.indices.data();
    c.mesh.indexCount = static_cast<uint32_t>(c.indices.size());
    c.mesh.submeshes = &c.sub;
    c.mesh.submeshCount = 1;
    c.mesh.boundsMin = Deki::Vector3(-4, -3, -3);
    c.mesh.boundsMax = Deki::Vector3(4, 3, 2);
    return c;
}

struct Drawn
{
    std::vector<uint8_t> pixels;
    RasterStats stats;
};

Drawn Draw(const Cubes& cubes, const Material3D& material, const RasterConfig& config, Deki::ColorFormat format,
           int width, int height)
{
    Drawn drawn;
    drawn.pixels.resize(Deki::FrameBufferBytes(format, width, height));
    for (size_t i = 0; i < static_cast<size_t>(width) * height; ++i)
    {
        if (format == Deki::ColorFormat::RGB888)
        {
            DekiPixel::WriteDstPixel<Deki::ColorFormat::RGB888>(drawn.pixels.data(), i, kBackground[0], kBackground[1],
                                                                kBackground[2], 255);
        }
        else if (format == Deki::ColorFormat::RGB565)
        {
            DekiPixel::WriteDstPixel<Deki::ColorFormat::RGB565>(drawn.pixels.data(), i, kBackground[0], kBackground[1],
                                                                kBackground[2], 255);
        }
        else if (format == Deki::ColorFormat::RGB565A8)
        {
            DekiPixel::WriteDstPixel<Deki::ColorFormat::RGB565A8>(drawn.pixels.data(), i, kBackground[0],
                                                                  kBackground[1], kBackground[2], 255);
        }
        else
        {
            DekiPixel::WriteDstPixel<Deki::ColorFormat::ARGB8888>(drawn.pixels.data(), i, kBackground[0],
                                                                  kBackground[1], kBackground[2], 255);
        }
    }
    const Deki::Mat4 projection =
        Perspective(1.0f, static_cast<float>(width) / static_cast<float>(height), 0.1f, 50.0f);
    const Deki::Mat4 view = LookAt(Deki::Vector3(0.4f, 0.8f, 6.0f), Deki::Vector3(0, 0, 0), Deki::Vector3(0, 1, 0));
    Raster3D raster;
    raster.BeginFrame(drawn.pixels.data(), width, height, format, config);
    if (config.pixels != Mesh3DPixels::All)
    {
        // Drawn only over a background it knows.
        const std::vector<uint8_t> background(drawn.pixels.begin(), drawn.pixels.begin() + 4);
        raster.SetBackground(background.data());
    }
    raster.DrawMesh(cubes.mesh, &material, 1, Mul(projection, view), Deki::Mat4::Identity());
    raster.EndFrame();
    drawn.stats = raster.Stats();
    return drawn;
}

// The light, as the span sees it: none, grey no brighter than the colour (the
// one-multiply shading), and per channel, coloured or brighter than the
// colour (clamped).
enum class Lighting
{
    Unlit,
    Grey,
    Coloured,
    Bright
};
const char* const kLightingNames[] = { "unlit", "grey", "coloured", "bright" };

void Light(Lighting lighting, Material3D& material, RasterConfig& config)
{
    material.shading = lighting == Lighting::Unlit ? ShadingModel::Unlit : ShadingModel::VertexLit;
    if (lighting == Lighting::Coloured)
    {
        config.ambient = Deki::Vector3(0.3f, 0.15f, 0.45f);
        config.ambientGround = config.ambient;
        config.lights[0].color = Deki::Vector3(1.3f, 0.8f, 0.4f);
    }
    else if (lighting == Lighting::Bright)
    {
        config.ambient = Deki::Vector3(0.6f, 0.6f, 0.6f);
        config.ambientGround = config.ambient;
        config.lights[0].color = Deki::Vector3(1.2f, 1.2f, 1.2f);
    }
}

}  // namespace

// A texture in blocks (Texture3D::blocked) draws as the same one in rows.
TEST(RasterSpans, BlocksDrawWhatRowsDo)
{
    constexpr int kWidth = 96, kHeight = 72;
    const Cubes cubes = MakeCubes();
    const Texture rows = MakeTexture(Kind::Palette888);
    Texture blocks = MakeTexture(Kind::Palette888);
    for (int y = 0; y < kTex; ++y)
    {
        for (int x = 0; x < kTex; ++x)
        {
            blocks.texels[BlockedTexel(x, y, kTexShift)] = rows.texels[static_cast<size_t>(y) * kTex + x];
        }
    }
    blocks.view.blocked = true;
    for (const Deki::ColorFormat format :
         { Deki::ColorFormat::RGB565, Deki::ColorFormat::RGB888, Deki::ColorFormat::ARGB8888 })
    {
        for (bool cutout : { false, true })
        {
            Material3D material;
            material.alphaTest = cutout;
            material.shading = ShadingModel::Unlit;
            RasterConfig config;
            config.tileSize = 16;
            material.texture = &rows.view;
            const Drawn want = Draw(cubes, material, config, format, kWidth, kHeight);
            material.texture = &blocks.view;
            EXPECT_EQ(Draw(cubes, material, config, format, kWidth, kHeight).pixels, want.pixels);
        }
    }
}

// Tiles wider than tall draw the same picture, on any number of threads.
TEST(RasterSpans, WideTilesDrawWhatSquareOnesDo)
{
    constexpr int kWidth = 100, kHeight = 72;
    const Cubes cubes = MakeCubes();
    const Texture texture = MakeTexture(Kind::Palette888);
    Material3D material;
    material.texture = &texture.view;
    for (int samples : { 1, 4 })
    {
        RasterConfig config;
        config.tileSize = 16;
        config.softwareSamples = samples;
        const Drawn want = Draw(cubes, material, config, Deki::ColorFormat::RGB888, kWidth, kHeight);
        for (int width : { 24, 80, 1000 })
        {
            for (int threads : { 1, 2, 3 })
            {
                SCOPED_TRACE(::testing::Message() << width << " wide, " << threads << " threads, " << samples);
                config.tileWidth = width;
                config.threadCount = threads;
                const Drawn drawn = Draw(cubes, material, config, Deki::ColorFormat::RGB888, kWidth, kHeight);
                // Where a span starts moves its texels by a rounding.
                size_t differ = 0;
                for (size_t i = 0; i < want.pixels.size(); i += 3)
                {
                    differ += !std::equal(&want.pixels[i], &want.pixels[i] + 3, &drawn.pixels[i]);
                }
                EXPECT_LT(differ, want.pixels.size() / 3 / 50);
                if (samples == 1 && width == 1000)
                {
                    EXPECT_LT(drawn.stats.trianglesBinned, want.stats.trianglesBinned);
                }
            }
        }
    }
}

// A triangle drawn without perspective covers the same pixels, and its
// texture is off by no more than it was allowed.
TEST(RasterSpans, LinearTrianglesStayCloseToPerspective)
{
    constexpr int kWidth = 96, kHeight = 72;
    const Cubes cubes = MakeCubes();
    // A ramp: a texel off is a small step in colour.
    Texture ramp = MakeTexture(Kind::Palette888);
    ramp.palette888.resize(256);
    for (int i = 0; i < 256; ++i)
    {
        ramp.palette888[i] = static_cast<uint32_t>(i);
    }
    for (int i = 0; i < kTex * kTex; ++i)
    {
        // Up and down again, so it repeats without a jump.
        const int x = i % kTex;
        ramp.texels[i] = static_cast<uint8_t>(100 + 10 * (x < kTex / 2 ? x : kTex - 1 - x));
    }
    ramp.view.palette888 = ramp.palette888.data();
    Material3D material;
    material.texture = &ramp.view;
    material.shading = ShadingModel::Unlit;
    RasterConfig config;
    config.tileSize = 16;
    const Drawn want = Draw(cubes, material, config, Deki::ColorFormat::RGB888, kWidth, kHeight);
    config.linearError = 1.0f;
    const Drawn drawn = Draw(cubes, material, config, Deki::ColorFormat::RGB888, kWidth, kHeight);
    EXPECT_EQ(drawn.stats.pixelsWritten, want.stats.pixelsWritten);
    EXPECT_NE(drawn.pixels, want.pixels) << "no triangle was drawn without perspective";
    for (size_t i = 0; i < want.pixels.size(); i += 3)
    {
        // A texel for the error and one for where it falls between two.
        ASSERT_LE(std::abs(int(want.pixels[i]) - int(drawn.pixels[i])), 20) << "at " << i / 3;
    }
}

/// `picture` put together from half its pixels, in 8-bit channels: what a
/// checkerboard frame should be. Within its border, beyond which there are no
/// pixels to go by.
int SmoothedFromHalf(const std::vector<uint8_t>& picture, int width, int x, int y, int channel)
{
    auto at = [&](int ax, int ay)
    { return static_cast<int>(picture[(static_cast<size_t>(ay) * width + ax) * 3 + channel]); };
    if (((x + y) & 1) == 0)
    {
        return (4 * at(x, y) + at(x - 1, y - 1) + at(x + 1, y - 1) + at(x - 1, y + 1) + at(x + 1, y + 1)) / 8;
    }
    return (at(x - 1, y) + at(x + 1, y) + at(x, y - 1) + at(x, y + 1)) / 4;
}

TEST(RasterSpans, ACheckerboardIsTheFrameSmoothedFromHalfItsPixels)
{
    constexpr int kWidth = 96, kHeight = 72;
    const Cubes cubes = MakeCubes();
    for (int k = 0; k < 9; ++k)
    {
        // The last is a palette in blocks, which small triangles have a loop
        // of their own for.
        const bool blocked = k == 8;
        const Kind kind = blocked ? Kind::Palette888 : kKinds[k];
        Texture texture = MakeTexture(kind);
        if (blocked)
        {
            const std::vector<uint8_t> rows = texture.texels;
            for (int y = 0; y < kTex; ++y)
            {
                for (int x = 0; x < kTex; ++x)
                {
                    texture.texels[BlockedTexel(x, y, kTexShift)] = rows[static_cast<size_t>(y) * kTex + x];
                }
            }
            texture.view.pixels = texture.texels.data();
            texture.view.blocked = true;
        }
        for (float linearError : { 0.0f, 1000.0f })
        {
            for (int tileWidth : { 0, 40 })
            {
                SCOPED_TRACE(::testing::Message() << (blocked ? "blocks" : kKindNames[k]) << ", linear error "
                                                  << linearError << ", tiles " << tileWidth << " wide");
                Material3D material;
                material.texture = kind == Kind::Flat ? nullptr : &texture.view;
                material.shading = ShadingModel::Unlit;
                RasterConfig config;
                config.tileSize = 16;
                config.tileWidth = tileWidth;
                config.linearError = linearError;
                // Every pixel worked out with its own perspective, so both
                // pictures have the same ones.
                config.spanSubdivision = 1;
                const Drawn whole = Draw(cubes, material, config, Deki::ColorFormat::RGB888, kWidth, kHeight);
                config.pixels = Mesh3DPixels::Half;
                const Drawn half = Draw(cubes, material, config, Deki::ColorFormat::RGB888, kWidth, kHeight);
                EXPECT_LT(half.stats.pixelsWritten, whole.stats.pixelsWritten * 7 / 10);
                int apart = 0;
                for (int y = 1; y + 1 < kHeight; ++y)
                {
                    for (int x = 1; x + 1 < kWidth; ++x)
                    {
                        for (int c = 0; c < 3; ++c)
                        {
                            const int want = SmoothedFromHalf(whole.pixels, kWidth, x, y, c);
                            const int got = half.pixels[(static_cast<size_t>(y) * kWidth + x) * 3 + c];
                            apart += std::abs(want - got) > 3 ? 1 : 0;
                        }
                    }
                }
                // A texel's edge may fall on the other side of a pixel, as a
                // step twice as long is rounded once.
                EXPECT_LE(apart, kind == Kind::Flat ? 0 : kWidth * kHeight * 3 / 100);
            }
        }
    }
}

TEST(RasterSpans, ACheckerboardInOtherFormatsIsTheSame)
{
    constexpr int kWidth = 96, kHeight = 72;
    const Cubes cubes = MakeCubes();
    const Texture texture = MakeTexture(Kind::RGB565);
    Material3D material;
    material.texture = &texture.view;
    RasterConfig config;
    config.tileSize = 16;
    config.pixels = Mesh3DPixels::Half;
    const Drawn rgb = Draw(cubes, material, config, Deki::ColorFormat::RGB888, kWidth, kHeight);
    const Drawn argb = Draw(cubes, material, config, Deki::ColorFormat::ARGB8888, kWidth, kHeight);
    const Drawn small = Draw(cubes, material, config, Deki::ColorFormat::RGB565, kWidth, kHeight);
    for (size_t i = 0; i < static_cast<size_t>(kWidth) * kHeight; ++i)
    {
        for (int c = 0; c < 3; ++c)
        {
            ASSERT_EQ(rgb.pixels[i * 3 + c], argb.pixels[i * 4 + 2 - c]) << "at " << i;
        }
        const int v = small.pixels[i * 2] | (small.pixels[i * 2 + 1] << 8);
        const int five = (v >> 11) << 3;
        ASSERT_LE(std::abs(int(rgb.pixels[i * 3]) - five), 24) << "at " << i;
    }
}

TEST(RasterSpans, TunedLoopsDrawWhatTheGenericLoopDraws)
{
    constexpr int kWidth = 96, kHeight = 72;
    const Cubes cubes = MakeCubes();
    for (int k = 0; k < 8; ++k)
    {
        const Kind kind = kKinds[k];
        const Texture texture = MakeTexture(kind);
        for (int l = 0; l < 4; ++l)
        {
            for (int depth = 0; depth < 4; ++depth)
            {
                uint32_t writtenSolid = 0;
                for (bool cutout : { false, true })
                {
                    SCOPED_TRACE(::testing::Message()
                                 << kKindNames[k] << ", " << kLightingNames[l] << ", depth test " << (depth & 1)
                                 << " write " << (depth >> 1) << ", cutout " << cutout);
                    Material3D material;
                    material.texture = kind == Kind::Flat ? nullptr : &texture.view;
                    material.tint = 0xFFC0E0FFu;
                    material.alphaTest = cutout;
                    RasterConfig config;
                    config.tileSize = 16;
                    config.depthTest = (depth & 1) != 0;
                    config.depthWrite = (depth & 2) != 0;
                    Light(static_cast<Lighting>(l), material, config);

                    const Drawn generic = Draw(cubes, material, config, Deki::ColorFormat::RGB565A8, kWidth, kHeight);
                    const Drawn rgb888 = Draw(cubes, material, config, Deki::ColorFormat::RGB888, kWidth, kHeight);
                    const Drawn tuned = Draw(cubes, material, config, Deki::ColorFormat::ARGB8888, kWidth, kHeight);
                    int mismatches = 0;
                    for (int i = 0; i < kWidth * kHeight; ++i)
                    {
                        const uint8_t* rgb = &rgb888.pixels[static_cast<size_t>(i) * 3];
                        const uint8_t* top = &generic.pixels[static_cast<size_t>(i) * 3];
                        const int want565 = top[0] | (top[1] << 8);
                        uint8_t packed[2];
                        DekiPixel::Store565(packed, DekiPixel::PackRGB565(rgb[0], rgb[1], rgb[2]));
                        const int got565 = packed[0] | (packed[1] << 8);
                        if (got565 != want565 && ++mismatches <= 3)
                        {
                            ADD_FAILURE() << "RGB888 pixel " << i % kWidth << "," << i / kWidth << ": " << std::hex
                                          << got565 << ", the generic loop " << want565;
                        }
                        const uint32_t want = 0xFF000000u | (static_cast<uint32_t>(rgb[0]) << 16) |
                                              (static_cast<uint32_t>(rgb[1]) << 8) | rgb[2];
                        uint32_t got;
                        std::memcpy(&got, &tuned.pixels[static_cast<size_t>(i) * 4], 4);
                        if (got != want && ++mismatches <= 3)
                        {
                            ADD_FAILURE() << "pixel " << i % kWidth << "," << i / kWidth << ": " << std::hex << got
                                          << ", its RGB888 twin " << want;
                        }
                    }
                    EXPECT_EQ(mismatches, 0);
                    EXPECT_EQ(tuned.stats.pixelsWritten, generic.stats.pixelsWritten);
                    EXPECT_EQ(rgb888.stats.pixelsWritten, generic.stats.pixelsWritten);
                    EXPECT_GT(tuned.stats.pixelsWritten, 1000u) << "the cubes cover the frame";
                    if (!cutout)
                    {
                        writtenSolid = tuned.stats.pixelsWritten;
                    }
                    else if (kind != Kind::Flat && kind != Kind::RGB888)
                    {
                        EXPECT_LT(tuned.stats.pixelsWritten, writtenSolid) << "the holes are cut out";
                    }
                }
            }
        }
    }
}

// Several samples a pixel (RasterConfig::softwareSamples): the average of the
// picture moved by parts of a pixel, so an edge gets colours between its two
// sides, and what is one colour stays that colour.
TEST(RasterSamples, EdgesAreAveragedAndTheRestIsKept)
{
    constexpr int kWidth = 96, kHeight = 72;
    const Cubes cubes = MakeCubes();
    Material3D material;
    material.tint = 0xFFFFFFFFu;
    for (const Deki::ColorFormat format :
         { Deki::ColorFormat::RGB565, Deki::ColorFormat::RGB888, Deki::ColorFormat::ARGB8888 })
    {
        for (const int samples : { 2, 4 })
        {
            SCOPED_TRACE(::testing::Message() << "format " << static_cast<int>(format) << ", samples " << samples);
            RasterConfig config;
            config.tileSize = 16;
            const size_t bytes = Deki::FrameBufferBytes(format, 1, 1);
            const Drawn one = Draw(cubes, material, config, format, kWidth, kHeight);
            config.softwareSamples = samples;
            const Drawn some = Draw(cubes, material, config, format, kWidth, kHeight);
            // The tiles' size changes nothing: no triangle is lost at their
            // edges for having moved.
            config.tileSize = 64;
            EXPECT_EQ(Draw(cubes, material, config, format, kWidth, kHeight).pixels, some.pixels);
            auto same = [&](const Drawn& d, int a, int b)
            { return std::memcmp(&d.pixels[a * bytes], &d.pixels[b * bytes], bytes) == 0; };
            int kept = 0, averaged = 0;
            for (int y = 1; y < kHeight - 1; ++y)
            {
                for (int x = 1; x < kWidth - 1; ++x)
                {
                    const int at = y * kWidth + x;
                    bool inside = true;
                    for (int dy = -1; dy <= 1; ++dy)
                    {
                        for (int dx = -1; dx <= 1; ++dx)
                        {
                            inside = inside && same(one, at, at + dy * kWidth + dx);
                        }
                    }
                    const bool changed = std::memcmp(&one.pixels[at * bytes], &some.pixels[at * bytes], bytes) != 0;
                    if (inside)
                    {
                        EXPECT_FALSE(changed) << "a pixel far from any edge, " << x << "," << y;
                        ++kept;
                    }
                    averaged += changed ? 1 : 0;
                }
            }
            EXPECT_GT(kept, 1000);
            EXPECT_GT(averaged, 200);
        }
    }
}

// A batched frame has one depth a pixel, so it draws one sample.
TEST(RasterSamples, AFrameInBatchesDrawsOne)
{
    const Cubes cubes = MakeCubes();
    Material3D material;
    RasterConfig config;
    config.batchTriangles = 20;
    const Drawn one = Draw(cubes, material, config, Deki::ColorFormat::RGB888, 96, 72);
    ASSERT_GT(one.stats.batches, 1u);
    config.softwareSamples = 4;
    EXPECT_EQ(Draw(cubes, material, config, Deki::ColorFormat::RGB888, 96, 72).pixels, one.pixels);
}

namespace
{
/// The cubes' texture in blocks, which FillQuick draws in 24-bit colour.
Texture MakeBlocks()
{
    const Texture rows = MakeTexture(Kind::Palette888);
    Texture blocks = MakeTexture(Kind::Palette888);
    for (int y = 0; y < kTex; ++y)
    {
        for (int x = 0; x < kTex; ++x)
        {
            blocks.texels[BlockedTexel(x, y, kTexShift)] = rows.texels[static_cast<size_t>(y) * kTex + x];
        }
    }
    blocks.view.blocked = true;
    return blocks;
}

/// The background `drawn` starts from, as SetBackground takes it.
std::vector<uint8_t> BackgroundPixel(const Drawn& drawn)
{
    return std::vector<uint8_t>(drawn.pixels.begin(), drawn.pixels.begin() + 4);
}

/// The same frame as Draw's, in strips of `rows`, drawn in two buffers in
/// turn that hold garbage, and only across `parts` of each strip, one after
/// the other. With `ahead`, each is begun while the one before is finished,
/// as a display that lends two buffers allows.
Drawn DrawStrips(const Cubes& cubes, const Material3D& material, const RasterConfig& config, Deki::ColorFormat format,
                 int width, int height, int rows, const std::vector<std::pair<int, int>>& parts, bool ahead,
                 const std::vector<uint8_t>& background, int* begun)
{
    Drawn drawn;
    drawn.pixels.resize(Deki::FrameBufferBytes(format, width, height));
    const size_t bytes = Deki::FrameBufferBytes(format, 1, 1);
    for (size_t i = 0; i < drawn.pixels.size(); ++i)
    {
        drawn.pixels[i] = background[i % bytes];
    }
    const Deki::Mat4 projection =
        Perspective(1.0f, static_cast<float>(width) / static_cast<float>(height), 0.1f, 50.0f);
    const Deki::Mat4 view = LookAt(Deki::Vector3(0.4f, 0.8f, 6.0f), Deki::Vector3(0, 0, 0), Deki::Vector3(0, 1, 0));
    struct Feed
    {
        std::vector<Raster3D::Strip> strips;
        size_t next = 0;
        int begun = 0;
    } feed;
    std::vector<uint32_t> buffers[2];
    for (std::vector<uint32_t>& buffer : buffers)
    {
        buffer.assign(Deki::FrameBufferBytes(format, width, rows) / 4 + 1, 0xA5A5A5A5u);
    }
    for (int top = 0; top < height; top += rows)
    {
        for (const auto& [left, right] : parts)
        {
            Raster3D::Strip strip;
            strip.buffer = reinterpret_cast<uint8_t*>(buffers[feed.strips.size() & 1].data());
            strip.top = top;
            strip.rows = std::min(rows, height - top);
            strip.part = Deki::Rect{ left, 0, right, strip.rows };
            feed.strips.push_back(strip);
        }
    }
    const Raster3D::StripAhead give{ [](void* user, Raster3D::Strip& next)
                                     {
                                         Feed& f = *static_cast<Feed*>(user);
                                         if (f.next >= f.strips.size())
                                         {
                                             return false;
                                         }
                                         next = f.strips[f.next];
                                         ++f.begun;
                                         return true;
                                     },
                                     &feed };
    Raster3D raster;
    raster.BeginFrame(nullptr, width, height, format, config);
    raster.DrawMesh(cubes.mesh, &material, 1, Mul(projection, view), Deki::Mat4::Identity());
    for (size_t i = 0; i < feed.strips.size(); ++i)
    {
        const Raster3D::Strip& s = feed.strips[i];
        feed.next = i + 1;
        raster.SetBackground(background.data());
        raster.FillStrip(s.buffer, s.top, s.rows, s.part, ahead ? &give : nullptr);
        const size_t pitch = static_cast<size_t>(width) * bytes;
        for (int y = 0; y < s.rows; ++y)
        {
            const size_t from = static_cast<size_t>(y) * pitch + static_cast<size_t>(s.part.left) * bytes;
            std::memcpy(&drawn.pixels[static_cast<size_t>(s.top) * pitch + from], s.buffer + from,
                        static_cast<size_t>(s.part.right - s.part.left) * bytes);
        }
        // Sent: whatever it held is gone, the strip begun in the other stays.
        std::memset(s.buffer, 0x5A, pitch * static_cast<size_t>(s.rows));
    }
    drawn.stats = raster.Stats();
    *begun = feed.begun;
    return drawn;
}
}  // namespace

// A frame in strips, each begun by a worker while the one before is finished,
// is the frame drawn whole on one thread, however many threads and parts.
TEST(RasterStripsAhead, AreTheWholeFrame)
{
    constexpr int kWidth = 240, kHeight = 144;
    const Cubes cubes = MakeCubes();
    const Texture texture = MakeBlocks();
    Material3D material;
    material.shading = ShadingModel::Unlit;
    material.texture = &texture.view;
    for (const Deki::ColorFormat format :
         { Deki::ColorFormat::RGB565, Deki::ColorFormat::RGB888, Deki::ColorFormat::ARGB8888 })
    {
        for (int kind = 0; kind < 3; ++kind)
        {
            RasterConfig config;
            config.tileSize = 24;
            config.tileWidth = 48;
            config.linearError = 0.5f;
            config.pixels = kind == 1 ? Mesh3DPixels::Half : Mesh3DPixels::All;
            config.softwareSamples = kind == 2 ? 4 : 1;
            config.threadCount = 1;
            const Drawn whole = Draw(cubes, material, config, format, kWidth, kHeight);
            const std::vector<uint8_t> clear = BackgroundPixel(whole);
            std::vector<uint8_t> split;
            for (int threads : { 1, 2, 3 })
            {
                config.threadCount = threads;
                for (const auto& parts : { std::vector<std::pair<int, int>>{ { 0, kWidth } },
                                           std::vector<std::pair<int, int>>{ { 0, 64 }, { 64, 190 }, { 190, kWidth } } })
                {
                    for (int repeat = 0; repeat < 10; ++repeat)
                    {
                        SCOPED_TRACE(::testing::Message() << "format " << static_cast<int>(format) << ", kind " << kind
                                                          << ", " << threads << " threads, " << parts.size()
                                                          << " parts, time " << repeat);
                        int begun = 0;
                        const Drawn strips = DrawStrips(cubes, material, config, format, kWidth, kHeight, 24, parts,
                                                        true, clear, &begun);
                        ASSERT_EQ(strips.pixels.size(), whole.pixels.size());
                        if (parts.size() == 1)
                        {
                            ASSERT_TRUE(strips.pixels == whole.pixels);
                            EXPECT_EQ(strips.stats.pixelsWritten, whole.stats.pixelsWritten);
                        }
                        else
                        {
                            // A part that starts inside a tile steps along its
                            // texture from there: a pixel between two texels
                            // may take the other. The same on every thread.
                            if (split.empty())
                            {
                                split = strips.pixels;
                            }
                            ASSERT_TRUE(strips.pixels == split);
                            const size_t bytes = Deki::FrameBufferBytes(format, 1, 1);
                            int differ = 0;
                            for (size_t i = 0; i < split.size(); i += bytes)
                            {
                                differ += std::memcmp(&split[i], &whole.pixels[i], bytes) != 0;
                            }
                            EXPECT_LT(differ, kWidth * kHeight / 50);
                        }
                        EXPECT_EQ(begun, threads > 1 ? static_cast<int>(6 * parts.size()) - 1 : 0);
                    }
                }
            }
        }
    }
}

/// `picture`, half as wide and tall as the frame, made as large as it is.
int SmoothedFromQuarter(const std::vector<uint8_t>& picture, int width, int x, int y, int channel)
{
    auto at = [&](int ax, int ay)
    { return static_cast<int>(picture[(static_cast<size_t>(ay) * width + ax) * 3 + channel]); };
    const int nearX = x / 2, nearY = y / 2;
    const int farX = nearX + ((x & 1) != 0 ? 1 : -1), farY = nearY + ((y & 1) != 0 ? 1 : -1);
    return (9 * at(nearX, nearY) + 3 * at(farX, nearY) + 3 * at(nearX, farY) + at(farX, farY)) / 16;
}

TEST(RasterSpans, SmoothEdgesComeNearerToSeveralSamples)
{
    constexpr int kWidth = 240, kHeight = 144;
    const Cubes cubes = MakeCubes();
    // Of one colour, so that only the edges differ.
    Texture blocks = MakeBlocks();
    std::fill(blocks.texels.begin(), blocks.texels.end(), static_cast<uint8_t>(5));
    Material3D material;
    material.shading = ShadingModel::Unlit;
    material.texture = &blocks.view;
    for (float linearError : { 0.0f, 0.5f })
    {
        RasterConfig config;
        config.tileSize = 24;
        config.tileWidth = 48;
        config.linearError = linearError;
        config.spanSubdivision = 1;
        config.pixels = Mesh3DPixels::Quarter;
        config.softwareSamples = 1;
        const Drawn whole = Draw(cubes, material, config, Deki::ColorFormat::RGB888, kWidth, kHeight);
        const std::vector<uint8_t> clear = BackgroundPixel(whole);
        int begun = 0;
        auto draw = [&](bool smooth, int threads)
        {
            config.smoothEdges = smooth;
            config.threadCount = threads;
            return DrawStrips(cubes, material, config, Deki::ColorFormat::RGB888, kWidth, kHeight, 24,
                              { { 0, kWidth } }, true, clear, &begun);
        };
        const Drawn stairs = draw(false, 1), smooth = draw(true, 1), shared = draw(true, 2);
        EXPECT_EQ(smooth.pixels, shared.pixels);
        RasterConfig several = config;
        several.pixels = Mesh3DPixels::All;
        several.softwareSamples = 4;
        const Drawn best = Draw(cubes, material, several, Deki::ColorFormat::RGB888, kWidth, kHeight);
        auto off = [&best](const Drawn& drawn)
        {
            uint64_t sum = 0;
            for (size_t i = 0; i < best.pixels.size(); ++i)
            {
                const int d = static_cast<int>(drawn.pixels[i]) - best.pixels[i];
                sum += static_cast<uint64_t>(d * d);
            }
            return sum;
        };
        // The most there is to gain: a quarter of the pixels, of four samples
        // each.
        const Drawn small = Draw(cubes, material, several, Deki::ColorFormat::RGB888, kWidth / 2, kHeight / 2);
        Drawn most = best;
        for (int y = 2; y + 2 < kHeight; ++y)
        {
            for (int x = 2; x + 2 < kWidth; ++x)
            {
                for (int c = 0; c < 3; ++c)
                {
                    most.pixels[(static_cast<size_t>(y) * kWidth + x) * 3 + c] =
                        static_cast<uint8_t>(SmoothedFromQuarter(small.pixels, kWidth / 2, x, y, c));
                }
            }
        }
        EXPECT_LT(off(smooth), off(stairs));
        EXPECT_LT(off(smooth) - off(most), (off(stairs) - off(most)) / 2)
            << "linearError " << linearError << ": stairs " << off(stairs) << ", smooth " << off(smooth) << ", most "
            << off(most);
    }
}

TEST(RasterSpans, AQuarterIsTheSmallerFrameSmoothed)
{
    constexpr int kWidth = 240, kHeight = 144;
    const Cubes cubes = MakeCubes();
    const Texture blocks = MakeBlocks(), rows = MakeTexture(Kind::RGB565);
    for (const Texture* texture : { &blocks, &rows })
    {
        for (const Deki::ColorFormat format :
             { Deki::ColorFormat::RGB888, Deki::ColorFormat::ARGB8888, Deki::ColorFormat::RGB565 })
        {
            Material3D material;
            material.shading = ShadingModel::Unlit;
            material.texture = &texture->view;
            RasterConfig config;
            config.tileSize = 24;
            config.tileWidth = 48;
            config.linearError = 0.1f;
            config.spanSubdivision = 1;
            const Drawn small = Draw(cubes, material, config, Deki::ColorFormat::RGB888, kWidth / 2, kHeight / 2);
            const Drawn whole = Draw(cubes, material, config, format, kWidth, kHeight);
            config.pixels = Mesh3DPixels::Quarter;
            const std::vector<uint8_t> clear = BackgroundPixel(whole);
            int begun = 0;
            for (int threads : { 1, 2 })
            {
                config.threadCount = threads;
                // Parts that begin and end inside a two by two too.
                for (const auto& parts : { std::vector<std::pair<int, int>>{ { 0, kWidth } },
                                           std::vector<std::pair<int, int>>{ { 0, 65 }, { 65, 190 }, { 190, kWidth } } })
                {
                    const Drawn quarter =
                        DrawStrips(cubes, material, config, format, kWidth, kHeight, 24, parts, true, clear, &begun);
                    SCOPED_TRACE(::testing::Message() << "format " << static_cast<int>(format) << ", " << threads
                                                      << " threads, " << parts.size() << " parts, blocks "
                                                      << (texture == &blocks));
                    if (parts.size() == 1)
                    {
                        EXPECT_LT(quarter.stats.pixelsWritten, whole.stats.pixelsWritten * 4 / 10);
                    }
                    int apart = 0;
                    for (int y = 2; y + 2 < kHeight; ++y)
                    {
                        for (int x = 2; x + 2 < kWidth; ++x)
                        {
                            const size_t i = static_cast<size_t>(y) * kWidth + x;
                            for (int c = 0; c < 3; ++c)
                            {
                                const int want = SmoothedFromQuarter(small.pixels, kWidth / 2, x, y, c);
                                int got, most = 4;
                                if (format == Deki::ColorFormat::RGB565)
                                {
                                    const int v = quarter.pixels[i * 2] | (quarter.pixels[i * 2 + 1] << 8);
                                    got = c == 0 ? (v >> 11) << 3 : c == 1 ? ((v >> 5) & 63) << 2 : (v & 31) << 3;
                                    most = 24;
                                }
                                else if (format == Deki::ColorFormat::ARGB8888)
                                {
                                    got = quarter.pixels[i * 4 + 2 - c];
                                }
                                else
                                {
                                    got = quarter.pixels[i * 3 + c];
                                }
                                apart += std::abs(want - got) > most ? 1 : 0;
                            }
                        }
                    }
                    EXPECT_LT(apart, kWidth * kHeight * 3 / 50);
                }
            }
        }
    }
}

// What FillQuick draws is what the loop for any triangle does, but for an
// edge a hair to one side and a texel's rounding: nothing is missing, inside a
// face or where two meet.
TEST(RasterQuick, DrawsWhatTheOtherLoopDoes)
{
    constexpr int kWidth = 320, kHeight = 240;
    const Cubes cubes = MakeCubes();
    const Texture blocks = MakeBlocks(), rows = MakeTexture(Kind::Palette888);
    for (bool checkerboard : { false, true })
    {
        for (const Deki::ColorFormat format : { Deki::ColorFormat::RGB888, Deki::ColorFormat::ARGB8888 })
        {
            Material3D material;
            material.shading = ShadingModel::Unlit;
            RasterConfig config;
            config.tileSize = 24;
            config.pixels = checkerboard ? Mesh3DPixels::Half : Mesh3DPixels::All;
            config.linearError = 0.1f;
            material.texture = &rows.view;
            const Drawn other = Draw(cubes, material, config, format, kWidth, kHeight);
            material.texture = &blocks.view;
            const Drawn quick = Draw(cubes, material, config, format, kWidth, kHeight);
            const size_t bytes = Deki::FrameBufferBytes(format, 1, 1);
            int differ = 0, missing = 0, drawn = 0;
            for (size_t i = 0; i < static_cast<size_t>(kWidth) * kHeight; ++i)
            {
                const bool a = std::memcmp(&other.pixels[i * bytes], &other.pixels[0], bytes) != 0;
                const bool b = std::memcmp(&quick.pixels[i * bytes], &quick.pixels[0], bytes) != 0;
                drawn += a;
                missing += a && !b;
                differ += std::memcmp(&other.pixels[i * bytes], &quick.pixels[i * bytes], bytes) != 0;
            }
            SCOPED_TRACE(::testing::Message() << "checkerboard " << checkerboard << ", differ " << differ << ", missing "
                                              << missing << " of " << drawn);
            EXPECT_GT(drawn, 10000);
            EXPECT_LT(missing, drawn / 400);
            EXPECT_LT(differ, drawn / 8);
        }
    }
}

// Two triangles that make one flat face are drawn as one, and it shows only
// in how many there are.
TEST(RasterQuick, JoinsTheHalvesOfAFace)
{
    constexpr int kWidth = 320, kHeight = 240;
    const Cubes cubes = MakeCubes();
    // The same faces with every other triangle's twin far away in the list.
    Cubes apart = MakeCubes();
    std::vector<uint16_t> order;
    for (size_t half : { 0, 3 })
    {
        for (size_t i = half; i < cubes.indices.size(); i += 6)
        {
            order.insert(order.end(), cubes.indices.begin() + static_cast<ptrdiff_t>(i),
                         cubes.indices.begin() + static_cast<ptrdiff_t>(i) + 3);
        }
    }
    apart.indices = order;
    apart.mesh.indices = apart.indices.data();
    const Texture blocks = MakeBlocks();
    Material3D material;
    material.shading = ShadingModel::Unlit;
    material.texture = &blocks.view;
    RasterConfig config;
    config.tileSize = 24;
    config.linearError = 4.0f;
    const Drawn joined = Draw(cubes, material, config, Deki::ColorFormat::RGB888, kWidth, kHeight);
    const Drawn halves = Draw(apart, material, config, Deki::ColorFormat::RGB888, kWidth, kHeight);
    EXPECT_LT(joined.stats.trianglesClipped, halves.stats.trianglesClipped * 4 / 5);
    // A texture on one plane is not quite where it is on two, but the faces
    // cover the same pixels, the shared edge among them.
    int drawn = 0, differ = 0;
    for (size_t i = 0; i < joined.pixels.size(); i += 3)
    {
        const bool a = std::memcmp(&joined.pixels[i], &joined.pixels[0], 3) != 0;
        const bool b = std::memcmp(&halves.pixels[i], &halves.pixels[0], 3) != 0;
        drawn += a;
        differ += a != b;
    }
    EXPECT_GT(drawn, 10000);
    EXPECT_LT(differ, drawn / 400);
}

// By hand: how long a frame of textured, lit cubes takes to fill into an
// ARGB8888 framebuffer on this machine, for each texture kind an ARGB8888
// target is given and for several tile sizes, on one thread.
TEST(RasterSpans, DISABLED_Argb8888FillSpeed)
{
    const Cubes cubes = MakeCubes();
    const Kind kinds[] = { Kind::Flat, Kind::RGB565, Kind::RGB888, Kind::RGBA8888 };
    for (const int size : { 320, 640 })
    {
        const int width = size, height = size * 3 / 4;
        for (const Kind kind : kinds)
        {
            const Texture texture = MakeTexture(kind);
            for (const int tile : { 32, 64, 128 })
            {
                Material3D material;
                material.texture = kind == Kind::Flat ? nullptr : &texture.view;
                material.alphaTest = kind == Kind::RGBA8888;
                material.shading = ShadingModel::VertexLit;
                RasterConfig config;
                config.tileSize = tile;
                constexpr int kFrames = 200;
                Draw(cubes, material, config, Deki::ColorFormat::ARGB8888, width, height);  // warm
                const auto start = std::chrono::steady_clock::now();
                uint32_t fillMicros = 0;
                for (int f = 0; f < kFrames; ++f)
                {
                    fillMicros +=
                        Draw(cubes, material, config, Deki::ColorFormat::ARGB8888, width, height).stats.fillMicros;
                }
                const double total =
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
                std::printf("%dx%d %-8s tile %3d: fill %.3f ms (frame %.3f ms)\n", width, height,
                            kKindNames[static_cast<int>(kind)], tile, fillMicros / 1000.0 / kFrames, total / kFrames);
            }
        }
    }
}

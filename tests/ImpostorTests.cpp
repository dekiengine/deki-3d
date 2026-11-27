// What an impostor promises: its grid of directions finds every picture
// again, a bake pictures the mesh from all of them, and the file it is kept
// in reads back as it was written and refuses anything that is not one.

#include <gtest/gtest.h>

#include "../ImpostorAsset.h"
#include "../ImpostorFrames.h"
#include "../Raster3D.h"
#include "../editor/ImpostorBaker.h"
#include "deki-rendering/Etc2.h"
#include "deki-rendering/editor/Etc2Encoder.h"

#include <cmath>
#include <cstring>
#include <string>
#include <vector>

using namespace Deki3D;

namespace
{

/// A box twice as tall as it is wide, standing on the ground: red sides, a
/// green top.
struct Box
{
    std::vector<VertexPNTC> vertices;
    std::vector<uint16_t> indices;
    Submesh3D part;
    Mesh3D mesh;

    Box()
    {
        const uint32_t red = 0xFF0000FFu;  // 0xAABBGGRR
        const uint32_t green = 0xFF00FF00u;
        const auto face = [&](Deki::Vector3 a, Deki::Vector3 b, Deki::Vector3 c, Deki::Vector3 d, uint32_t color)
        {
            const uint16_t first = static_cast<uint16_t>(vertices.size());
            const Deki::Vector3 normal = (b - a).Cross(d - a).Normalized();
            for (const Deki::Vector3& corner : { a, b, c, d })
            {
                vertices.push_back(VertexPNTC{ corner, normal, 0.0f, 0.0f, color });
            }
            for (const int offset : { 0, 1, 2, 0, 2, 3 })
            {
                indices.push_back(static_cast<uint16_t>(first + offset));
            }
        };
        const float w = 1.0f;
        const float h = 4.0f;
        face({ -w, 0, w }, { w, 0, w }, { w, h, w }, { -w, h, w }, red);      // front
        face({ w, 0, -w }, { -w, 0, -w }, { -w, h, -w }, { w, h, -w }, red);  // back
        face({ w, 0, w }, { w, 0, -w }, { w, h, -w }, { w, h, w }, red);      // right
        face({ -w, 0, -w }, { -w, 0, w }, { -w, h, w }, { -w, h, -w }, red);  // left
        face({ -w, h, w }, { w, h, w }, { w, h, -w }, { -w, h, -w }, green);  // top
        part.indexCount = static_cast<uint32_t>(indices.size());
        mesh.vertices = vertices.data();
        mesh.vertexCount = static_cast<uint32_t>(vertices.size());
        mesh.layout = LayoutPNTC();
        mesh.indices = indices.data();
        mesh.indexCount = part.indexCount;
        mesh.submeshes = &part;
        mesh.submeshCount = 1;
        mesh.boundsMin = Deki::Vector3(-w, 0, -w);
        mesh.boundsMax = Deki::Vector3(w, h, w);
    }
};

bool BakeBox(BakedImpostor& baked)
{
    Box box;
    Raster3D raster;
    Material3D material;
    ImpostorBakeSettings settings;
    settings.frames = 4;
    settings.frameSize = 64;
    std::string error;
    return BakeImpostor(raster, box.mesh, &material, 1, settings, baked, error);
}

/// How many pixels of picture (i, j) the mesh covers, and how many of those are mostly green.
void Count(const BakedImpostor& baked, int i, int j, int& outCovered, int& outGreen)
{
    outCovered = 0;
    outGreen = 0;
    for (int y = 0; y < baked.frameHeight; ++y)
    {
        for (int x = 0; x < baked.frameWidth; ++x)
        {
            const uint8_t* pixel =
                baked.pixels.data() +
                (static_cast<size_t>(j * baked.frameHeight + y) * baked.Width() + i * baked.frameWidth + x) * 4;
            if (pixel[3] != 0)
            {
                ++outCovered;
                outGreen += pixel[1] > pixel[0] ? 1 : 0;
            }
        }
    }
}

TEST(Impostor, EveryPictureIsFoundAgainFromWhereItWasTaken)
{
    for (const uint16_t frames : { uint16_t(4), uint16_t(8), uint16_t(16) })
    {
        ImpostorShape shape;
        shape.frames = frames;
        shape.radius = 3.0f;
        shape.halfHeight = 5.0f;
        for (int j = 0; j < frames; ++j)
        {
            for (int i = 0; i < frames; ++i)
            {
                const ImpostorFrame frame = FrameAt(shape, i, j);
                EXPECT_NEAR(frame.toward.Length(), 1.0f, 1e-4f);
                EXPECT_NEAR(frame.right.Dot(frame.up), 0.0f, 1e-4f);
                EXPECT_NEAR(frame.right.Dot(frame.toward), 0.0f, 1e-4f);
                // Never pictured from further below than the lowest elevation.
                EXPECT_GE(frame.toward.y, std::sin(shape.lowest) - 1e-4f);
                float gridI = 0.0f;
                float gridJ = 0.0f;
                GridPlaceOf(shape, frame.toward, gridI, gridJ);
                EXPECT_NEAR(gridI, static_cast<float>(i), 1e-3f);
                EXPECT_NEAR(gridJ, static_cast<float>(j), 1e-3f);
            }
        }
    }
}

TEST(Impostor, ALineOfSightFromBelowTheLowestPictureTakesTheLowest)
{
    ImpostorShape shape;
    float gridI = 0.0f;
    float gridJ = 0.0f;
    GridPlaceOf(shape, Deki::Vector3(0.0f, -1.0f, 0.0f), gridI, gridJ);
    EXPECT_GE(gridI, 0.0f);
    EXPECT_LE(gridI, static_cast<float>(shape.frames - 1));
    EXPECT_GE(gridJ, 0.0f);
    EXPECT_LE(gridJ, static_cast<float>(shape.frames - 1));
}

TEST(Impostor, ABakePicturesTheMeshFromEveryDirection)
{
    BakedImpostor baked;
    ASSERT_TRUE(BakeBox(baked));
    EXPECT_EQ(baked.shape.frames, 4);
    // Twice as tall as wide: tall pictures.
    EXPECT_EQ(baked.frameWidth, 32);
    EXPECT_EQ(baked.frameHeight, 64);
    ASSERT_EQ(baked.pixels.size(), static_cast<size_t>(baked.Width()) * baked.Height() * 4);
    EXPECT_NEAR(baked.shape.middle.y, 2.0f, 1e-3f);
    EXPECT_GT(baked.shape.radius, 1.41f);

    int leastCovered = 1 << 30;
    int mostGreen = 0;
    int rimGreen = 0;
    for (int j = 0; j < 4; ++j)
    {
        for (int i = 0; i < 4; ++i)
        {
            int covered = 0;
            int green = 0;
            Count(baked, i, j, covered, green);
            leastCovered = std::min(leastCovered, covered);
            mostGreen = std::max(mostGreen, green);
            if (i == 0)
            {
                rimGreen = std::max(rimGreen, green);
            }
        }
    }
    // The box is in every picture; from above its green top shows, from the rim (below level) it does not.
    EXPECT_GT(leastCovered, 100);
    EXPECT_GT(mostGreen, 50);
    EXPECT_EQ(rimGreen, 0);
}

TEST(Impostor, WhatTheMeshDoesNotCoverTakesAColourFromNextToIt)
{
    BakedImpostor baked;
    ASSERT_TRUE(BakeBox(baked));
    // Next to a covered pixel, an uncovered one has alpha 0 and a colour that is not black.
    int spread = 0;
    for (int y = 0; y < baked.frameHeight; ++y)
    {
        for (int x = 0; x + 1 < baked.frameWidth; ++x)
        {
            const uint8_t* here = baked.pixels.data() + (static_cast<size_t>(y) * baked.Width() + x) * 4;
            const uint8_t* next = here + 4;
            if (here[3] == 0 && next[3] != 0)
            {
                EXPECT_GT(here[0] + here[1] + here[2], 0);
                ++spread;
            }
        }
    }
    EXPECT_GT(spread, 0);
}

TEST(Impostor, TheSurfaceImageSaysWhichWayEachPixelFaces)
{
    BakedImpostor baked;
    ASSERT_TRUE(BakeBox(baked));
    ASSERT_EQ(baked.surface.size(), baked.pixels.size());
    int up = 0;
    int sideways = 0;
    for (size_t at = 0; at < baked.pixels.size(); at += 4)
    {
        const uint8_t* colour = baked.pixels.data() + at;
        const uint8_t* facing = baked.surface.data() + at;
        if (colour[3] == 0)
        {
            continue;
        }
        const float x = facing[0] / 255.0f * 2.0f - 1.0f;
        const float y = facing[1] / 255.0f * 2.0f - 1.0f;
        const float z = facing[2] / 255.0f * 2.0f - 1.0f;
        ASSERT_NEAR(std::sqrt(x * x + y * y + z * z), 1.0f, 0.03f);
        if (colour[1] > colour[0])
        {
            // The green top faces up.
            ASSERT_GT(y, 0.97f);
            ++up;
        }
        else
        {
            // A red side faces level.
            ASSERT_NEAR(y, 0.0f, 0.03f);
            ++sideways;
        }
    }
    EXPECT_GT(up, 50);
    EXPECT_GT(sideways, 1000);
}

TEST(Impostor, TheSurfaceImageSaysHowNearEachPixelIs)
{
    BakedImpostor baked;
    ASSERT_TRUE(BakeBox(baked));
    // The box is 2 wide and 4 tall round its middle. What a picture shows of
    // it is the sides that face the picture: on the whole nearer than the
    // middle, some of it by about half the box's width, none of it by more
    // than the box reaches.
    const float reach = baked.shape.Reach();
    float nearest = -1.0f;
    double sum = 0.0;
    size_t covered = 0;
    for (size_t at = 0; at < baked.pixels.size(); at += 4)
    {
        if (baked.pixels[at + 3] == 0)
        {
            continue;
        }
        const float near = baked.surface[at + 3] / 255.0f * 2.0f - 1.0f;
        nearest = std::max(nearest, near);
        sum += near;
        ++covered;
    }
    ASSERT_GT(covered, 0u);
    EXPECT_GT(sum / static_cast<double>(covered), 0.0);
    EXPECT_LT(nearest * reach, reach);
    EXPECT_GT(nearest * reach, 1.0f);
}

TEST(Impostor, ThePicturesRoundALineOfSightShareItOut)
{
    ImpostorShape shape;
    shape.frames = 8;
    for (float gridJ = 0.0f; gridJ <= 7.0f; gridJ += 0.37f)
    {
        for (float gridI = 0.0f; gridI <= 7.0f; gridI += 0.37f)
        {
            const ImpostorBlend blend = BlendAt(shape, gridI, gridJ);
            EXPECT_NEAR(blend.share[0] + blend.share[1] + blend.share[2], 1.0f, 1e-4f);
            EXPECT_GE(blend.share[0], blend.share[1]);
            EXPECT_GE(blend.share[1], blend.share[2]);
            EXPECT_GE(blend.share[2], -1e-5f);
            // The shares put the place back together from the pictures' own.
            float backI = 0.0f;
            float backJ = 0.0f;
            for (int which = 0; which < 3; ++which)
            {
                EXPECT_GE(blend.i[which], 0);
                EXPECT_LE(blend.i[which], 7);
                EXPECT_GE(blend.j[which], 0);
                EXPECT_LE(blend.j[which], 7);
                backI += blend.share[which] * static_cast<float>(blend.i[which]);
                backJ += blend.share[which] * static_cast<float>(blend.j[which]);
            }
            EXPECT_NEAR(backI, gridI, 1e-3f);
            EXPECT_NEAR(backJ, gridJ, 1e-3f);
        }
    }
    // On a picture, all of it.
    const ImpostorBlend on = BlendAt(shape, 3.0f, 5.0f);
    EXPECT_NEAR(on.share[0], 1.0f, 1e-5f);
    EXPECT_EQ(on.i[0], 3);
    EXPECT_EQ(on.j[0], 5);
}

TEST(Impostor, ItsFileReadsBackAsItWasWritten)
{
    BakedImpostor baked;
    ASSERT_TRUE(BakeBox(baked));
    const std::vector<uint8_t> file = EncodeImpostorFile(baked);
    ImpostorAsset asset;
    ASSERT_TRUE(asset.LoadFromMemory(file.data(), file.size()));
    EXPECT_TRUE(asset.Valid());
    EXPECT_EQ(asset.Shape().frames, baked.shape.frames);
    EXPECT_EQ(asset.FrameWidth(), baked.frameWidth);
    EXPECT_EQ(asset.FrameHeight(), baked.frameHeight);
    EXPECT_FLOAT_EQ(asset.Shape().radius, baked.shape.radius);
    EXPECT_FLOAT_EQ(asset.Shape().halfHeight, baked.shape.halfHeight);
    EXPECT_FLOAT_EQ(asset.Shape().middle.y, baked.shape.middle.y);
    // Tall pictures: the surface image goes to their right.
    const Texture3D& pictures = asset.Pictures();
    EXPECT_EQ(pictures.surface, SurfaceLayer::Right);
    EXPECT_EQ(pictures.width, baked.Width() * 2);
    EXPECT_EQ(pictures.height, baked.Height());
    EXPECT_EQ(1 << pictures.widthShift, pictures.width);
    EXPECT_EQ(1 << pictures.heightShift, pictures.height);
    EXPECT_NE(pictures.revision, 0u);
    const size_t rowBytes = static_cast<size_t>(baked.Width()) * 4;
    for (int y = 0; y < baked.Height(); ++y)
    {
        const uint8_t* row = pictures.pixels + static_cast<size_t>(y) * pictures.width * 4;
        ASSERT_EQ(std::memcmp(row, baked.pixels.data() + y * rowBytes, rowBytes), 0);
        ASSERT_EQ(std::memcmp(row + rowBytes, baked.surface.data() + y * rowBytes, rowBytes), 0);
    }
}

// A target with a GPU gets the pictures as ETC2 (ImpostorEditor's export):
// the file reads back in that format, its blocks as they were written, one
// level, and a file whose size does not match its blocks is refused.
TEST(Impostor, ItsCompressedFileReadsBack)
{
    BakedImpostor baked;
    ASSERT_TRUE(BakeBox(baked));
    std::vector<uint8_t> file = EncodeImpostorFile(baked);
    ImpostorFileHeader header{};
    std::memcpy(&header, file.data(), sizeof(header));
    const int width = baked.Width() * 2;  // tall pictures: the surface to their right
    const int height = baked.Height();
    std::vector<uint8_t> blocks(DekiRendering::Etc2ImageBytes(DekiRendering::Etc2Format::RGBA8, width, height));
    DekiRendering::EncodeEtc2Image(DekiRendering::Etc2Format::RGBA8, file.data() + sizeof(header), width, height,
                                   blocks.data());
    header.format = static_cast<uint8_t>(TexelFormat::ETC2_RGBA8);
    header.padding[0] = 1;
    header.pixelBytes = static_cast<uint32_t>(blocks.size());
    std::vector<uint8_t> compressed(sizeof(header) + blocks.size());
    std::memcpy(compressed.data(), &header, sizeof(header));
    std::memcpy(compressed.data() + sizeof(header), blocks.data(), blocks.size());

    ImpostorAsset asset;
    ASSERT_TRUE(asset.LoadFromMemory(compressed.data(), compressed.size()));
    const Texture3D& pictures = asset.Pictures();
    EXPECT_EQ(pictures.format, TexelFormat::ETC2_RGBA8);
    EXPECT_EQ(pictures.mipLevels, 1);
    EXPECT_EQ(pictures.width, width);
    EXPECT_EQ(std::memcmp(pictures.pixels, blocks.data(), blocks.size()), 0);
    EXPECT_EQ(blocks.size() * 4, static_cast<size_t>(width) * height * 4 / 1)  // a quarter of RGBA8888's bytes
        << "16 bytes for 16 pixels";

    ImpostorAsset wrong;
    header.pixelBytes -= 16;
    std::memcpy(compressed.data(), &header, sizeof(header));
    EXPECT_FALSE(wrong.LoadFromMemory(compressed.data(), compressed.size() - 16));
}

TEST(Impostor, AFileThatIsNotOneIsRefused)
{
    BakedImpostor baked;
    ASSERT_TRUE(BakeBox(baked));
    const std::vector<uint8_t> good = EncodeImpostorFile(baked);
    ImpostorAsset asset;

    EXPECT_FALSE(asset.LoadFromMemory(nullptr, 0));
    EXPECT_FALSE(asset.LoadFromMemory(good.data(), sizeof(ImpostorFileHeader) - 1));
    // Cut short of its pictures.
    EXPECT_FALSE(asset.LoadFromMemory(good.data(), good.size() - 1));
    EXPECT_FALSE(asset.Valid());

    const auto broken = [&](auto change)
    {
        std::vector<uint8_t> file = good;
        ImpostorFileHeader header;
        std::memcpy(&header, file.data(), sizeof(header));
        change(header);
        std::memcpy(file.data(), &header, sizeof(header));
        return !asset.LoadFromMemory(file.data(), file.size()) && !asset.Valid();
    };
    EXPECT_TRUE(broken([](ImpostorFileHeader& h) { h.magic[0] = 'X'; }));
    EXPECT_TRUE(broken([](ImpostorFileHeader& h) { h.version = kImpostorFileVersion + 1; }));
    EXPECT_TRUE(broken([](ImpostorFileHeader& h) { h.frames = 3; }));  // not a power of two across
    EXPECT_TRUE(broken([](ImpostorFileHeader& h) { h.frameWidth = 0; }));
    EXPECT_TRUE(broken([](ImpostorFileHeader& h) { h.format = static_cast<uint8_t>(TexelFormat::RGB888); }));
    EXPECT_TRUE(broken([](ImpostorFileHeader& h) { h.pixelBytes -= 4; }));
    EXPECT_TRUE(broken([](ImpostorFileHeader& h) { h.radius = 0.0f; }));
    EXPECT_TRUE(broken([](ImpostorFileHeader& h) { h.surface = 0; }));  // no surface image
}

}  // namespace

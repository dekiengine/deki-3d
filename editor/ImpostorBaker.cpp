#include "ImpostorBaker.h"

#include "../ImpostorAsset.h"
#include "../Math3D.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace Deki3D
{

namespace
{

/// The power of two nearest `value`, within `low` and `high`.
int PowerOfTwo(int value, int low, int high)
{
    int power = low;
    while (power < high && power * 3 / 2 < value)
    {
        power *= 2;
    }
    return power;
}

/// Three floats of vertex `vertex`, `offset` bytes into it.
Deki::Vector3 ThreeOf(const Mesh3D& mesh, uint32_t vertex, int16_t offset)
{
    const uint8_t* bytes =
        static_cast<const uint8_t*>(mesh.vertices) + static_cast<size_t>(vertex) * mesh.layout.stride + offset;
    float xyz[3];
    std::memcpy(xyz, bytes, sizeof(xyz));
    return Deki::Vector3(xyz[0], xyz[1], xyz[2]);
}

Deki::Vector3 PositionOf(const Mesh3D& mesh, uint32_t vertex)
{
    return ThreeOf(mesh, vertex, mesh.layout.positionOffset);
}

/// `mesh`'s vertices again, each coloured by its normal: drawn unlit, such a
/// mesh is a picture of which way its surface faces. A mesh without normals
/// faces away from `middle`, as something round would.
std::vector<VertexPNTC> ColouredByNormal(const Mesh3D& mesh, const Deki::Vector3& middle)
{
    std::vector<VertexPNTC> vertices(mesh.vertexCount);
    for (uint32_t i = 0; i < mesh.vertexCount; ++i)
    {
        VertexPNTC& vertex = vertices[i];
        vertex.position = PositionOf(mesh, i);
        Deki::Vector3 normal =
            mesh.layout.HasNormals() ? ThreeOf(mesh, i, mesh.layout.normalOffset) : vertex.position - middle;
        const float length = normal.Length();
        normal = length > 1e-6f ? normal / length : Deki::Vector3(0.0f, 1.0f, 0.0f);
        vertex.normal = normal;
        vertex.u = 0.0f;
        vertex.v = 0.0f;
        if (mesh.layout.HasUVs())
        {
            float uv[2];
            std::memcpy(uv,
                        static_cast<const uint8_t*>(mesh.vertices) + static_cast<size_t>(i) * mesh.layout.stride +
                            mesh.layout.uvOffset,
                        sizeof(uv));
            vertex.u = uv[0];
            vertex.v = uv[1];
        }
        const auto channel = [](float value)
        { return static_cast<uint32_t>(std::clamp(value * 0.5f + 0.5f, 0.0f, 1.0f) * 255.0f + 0.5f); };
        vertex.color = 0xFF000000u | (channel(normal.z) << 16) | (channel(normal.y) << 8) | channel(normal.x);
    }
    return vertices;
}

/// The holes of a texture, as a texture of coverage alone: a material that
/// cuts holes keeps cutting them while its mesh is drawn in other colours.
struct Coverage
{
    std::vector<uint8_t> pixels;
    Texture3D texture;
};

void CoverageOf(const Texture3D& from, Coverage& out)
{
    const size_t count = static_cast<size_t>(from.width) * from.height;
    out.pixels.assign(count, 255);
    for (size_t i = 0; i < count; ++i)
    {
        if (from.palette)
        {
            out.pixels[i] = from.pixels[i] == 0 ? 0 : 255;
            continue;
        }
        const uint8_t* texel = from.pixels + i * static_cast<size_t>(TexelBytes(from.format));
        switch (from.format)
        {
            case TexelFormat::RGBA8888: out.pixels[i] = texel[3]; break;
            case TexelFormat::RGB565A8: out.pixels[i] = texel[2]; break;
            case TexelFormat::ALPHA8: out.pixels[i] = texel[0]; break;
            case TexelFormat::RGB565:
            {
                uint16_t value;
                std::memcpy(&value, texel, sizeof(value));
                out.pixels[i] = value == 0xF81F ? 0 : 255;  // magenta is a hole
                break;
            }
            case TexelFormat::RGB888: break;
        }
    }
    out.texture = from;
    out.texture.pixels = out.pixels.data();
    out.texture.palette = nullptr;
    out.texture.format = TexelFormat::ALPHA8;
    out.texture.hasAlpha = true;
    out.texture.surface = SurfaceLayer::None;
    out.texture.revision = 0;  // lives for this bake only
}

/// A drawn picture, 0xAARRGGBB a pixel, into its place in an image of R, G,
/// B, A: what the mesh covers, and nothing where it does not.
void Place(const std::vector<uint32_t>& picture, uint8_t* image, int imageWidth, int left, int top, int width,
           int height)
{
    for (int y = 0; y < height; ++y)
    {
        uint8_t* to = image + (static_cast<size_t>(top + y) * imageWidth + left) * 4;
        const uint32_t* from = picture.data() + static_cast<size_t>(y) * width;
        for (int x = 0; x < width; ++x, to += 4)
        {
            const uint32_t color = from[x];
            const bool covered = (color >> 24) >= 128;
            to[0] = covered ? static_cast<uint8_t>(color >> 16) : 0;
            to[1] = covered ? static_cast<uint8_t>(color >> 8) : 0;
            to[2] = covered ? static_cast<uint8_t>(color) : 0;
            to[3] = covered ? 255 : 0;
        }
    }
}

/// Gives every pixel of a picture that the mesh does not cover the colour of
/// a covered pixel near it, `rounds` pixels out, leaving its alpha at 0.
void SpreadEdges(uint8_t* atlas, int atlasWidth, int left, int top, int width, int height, int rounds)
{
    std::vector<uint8_t> filled(static_cast<size_t>(width) * height);
    std::vector<uint8_t> next;
    const auto pixel = [&](int x, int y) { return atlas + (static_cast<size_t>(top + y) * atlasWidth + left + x) * 4; };
    for (int y = 0; y < height; ++y)
    {
        for (int x = 0; x < width; ++x)
        {
            filled[static_cast<size_t>(y) * width + x] = pixel(x, y)[3] != 0;
        }
    }
    for (int round = 0; round < rounds; ++round)
    {
        next = filled;
        for (int y = 0; y < height; ++y)
        {
            for (int x = 0; x < width; ++x)
            {
                if (filled[static_cast<size_t>(y) * width + x])
                {
                    continue;
                }
                int sum[3] = { 0, 0, 0 };
                int count = 0;
                for (int dy = -1; dy <= 1; ++dy)
                {
                    for (int dx = -1; dx <= 1; ++dx)
                    {
                        const int nx = x + dx;
                        const int ny = y + dy;
                        if (nx < 0 || ny < 0 || nx >= width || ny >= height ||
                            !filled[static_cast<size_t>(ny) * width + nx])
                        {
                            continue;
                        }
                        const uint8_t* from = pixel(nx, ny);
                        sum[0] += from[0];
                        sum[1] += from[1];
                        sum[2] += from[2];
                        ++count;
                    }
                }
                if (count > 0)
                {
                    uint8_t* to = pixel(x, y);
                    to[0] = static_cast<uint8_t>(sum[0] / count);
                    to[1] = static_cast<uint8_t>(sum[1] / count);
                    to[2] = static_cast<uint8_t>(sum[2] / count);
                    next[static_cast<size_t>(y) * width + x] = 1;
                }
            }
        }
        filled.swap(next);
    }
}

}  // namespace

bool BakeImpostor(Mesh3DBackend& backend, const Mesh3D& mesh, const Material3D* materials, uint16_t materialCount,
                  const ImpostorBakeSettings& settings, BakedImpostor& out, std::string& outError)
{
    if (!mesh.vertices || mesh.vertexCount == 0 || mesh.layout.positionOffset < 0 || !mesh.indices ||
        mesh.indexCount < 3)
    {
        outError = "the mesh has nothing to picture";
        return false;
    }

    // The upright cylinder round the mesh.
    Deki::Vector3 low = PositionOf(mesh, 0);
    Deki::Vector3 high = low;
    for (uint32_t i = 1; i < mesh.vertexCount; ++i)
    {
        const Deki::Vector3 at = PositionOf(mesh, i);
        low = Deki::Vector3(std::min(low.x, at.x), std::min(low.y, at.y), std::min(low.z, at.z));
        high = Deki::Vector3(std::max(high.x, at.x), std::max(high.y, at.y), std::max(high.z, at.z));
    }
    ImpostorShape shape;
    shape.middle = (low + high) * 0.5f;
    float radius = 0.0f;
    for (uint32_t i = 0; i < mesh.vertexCount; ++i)
    {
        const Deki::Vector3 at = PositionOf(mesh, i);
        radius = std::max(radius, std::hypot(at.x - shape.middle.x, at.z - shape.middle.z));
    }
    // A little room round it, so no picture touches its own edge.
    constexpr float kRoom = 1.03f;
    shape.radius = std::max(radius, 1e-4f) * kRoom;
    shape.halfHeight = std::max((high.y - low.y) * 0.5f, 1e-4f) * kRoom;
    shape.lowest = std::clamp(settings.lowest, -1.2f, 0.0f);
    shape.frames = static_cast<uint16_t>(PowerOfTwo(settings.frames, 4, 16));

    // A tall object gets tall pictures and a wide one wide pictures, so their
    // pixels are near enough square.
    const int size = PowerOfTwo(settings.frameSize, 16, 256);
    const float tall = shape.halfHeight / shape.radius;
    out.shape = shape;
    out.frameWidth = tall > 1.4f ? std::max(size / 2, 8) : size;
    out.frameHeight = tall < 0.7f ? std::max(size / 2, 8) : size;
    const int frameWidth = out.frameWidth;
    const int frameHeight = out.frameHeight;
    const int atlasWidth = out.Width();
    out.pixels.assign(static_cast<size_t>(atlasWidth) * out.Height() * 4, 0);

    out.surface.assign(out.pixels.size(), 0);

    // In its own colours: what draws the card lights it.
    std::vector<Material3D> unlit(materials, materials + (materials ? materialCount : 0));
    if (unlit.empty())
    {
        unlit.emplace_back();
    }
    for (Material3D& material : unlit)
    {
        material.shading = ShadingModel::Unlit;
        material.shader = nullptr;
    }

    // And again coloured by its normals. A texture that cuts holes still
    // cuts them, as coverage alone, so both pictures cover the same pixels.
    const std::vector<VertexPNTC> byNormal = ColouredByNormal(mesh, shape.middle);
    Mesh3D facing = mesh;
    facing.vertices = byNormal.data();
    facing.layout = LayoutPNTC();
    facing.revision = 0;  // lives for this bake only
    // And once more coloured by how near each corner is to where the picture
    // is taken from, which changes with every picture.
    std::vector<VertexPNTC> byDepth = byNormal;
    Mesh3D deep = facing;
    deep.vertices = byDepth.data();
    std::vector<uint8_t> depths(out.pixels.size(), 0);
    const float depthReach = shape.Reach();

    std::vector<Material3D> bare = unlit;
    std::vector<Coverage> holes(bare.size());
    for (size_t m = 0; m < bare.size(); ++m)
    {
        Material3D& material = bare[m];
        material.tint = 0xFFFFFFFFu;
        const Texture3D* texture = material.texture;
        material.texture = nullptr;
        if (texture && texture->Valid() && material.alphaTest)
        {
            CoverageOf(*texture, holes[m]);
            material.texture = &holes[m].texture;
        }
    }

    RasterConfig config;
    config.composeOnGpu = false;  // the picture is read from the buffer
    config.lightCount = 0;

    const float reach = std::hypot(shape.radius, shape.halfHeight) * 1.05f;
    std::vector<uint32_t> picture(static_cast<size_t>(frameWidth) * frameHeight);
    const auto take = [&](const Mesh3D& drawn, const std::vector<Material3D>& with, const Deki::Mat4& lens,
                          std::vector<uint8_t>& image, int i, int j)
    {
        std::fill(picture.begin(), picture.end(), 0u);
        backend.BeginFrame(reinterpret_cast<uint8_t*>(picture.data()), frameWidth, frameHeight,
                           Deki::ColorFormat::ARGB8888, config);
        backend.DrawMesh(drawn, with.data(), static_cast<uint16_t>(with.size()), lens, Deki::Mat4::Identity(),
                         Deki::Mat4::Identity());
        backend.EndFrame();
        Place(picture, image.data(), atlasWidth, i * frameWidth, j * frameHeight, frameWidth, frameHeight);
        SpreadEdges(image.data(), atlasWidth, i * frameWidth, j * frameHeight, frameWidth, frameHeight, 4);
    };
    for (int j = 0; j < shape.frames; ++j)
    {
        for (int i = 0; i < shape.frames; ++i)
        {
            const ImpostorFrame frame = FrameAt(shape, i, j);
            const Deki::Vector3 eye = shape.middle + frame.toward * (reach * 2.0f);
            const Deki::Mat4 lens =
                Mul(Ortho(-frame.halfWidth, frame.halfWidth, -frame.halfHeight, frame.halfHeight, reach, reach * 3.0f),
                    LookAt(eye, shape.middle, frame.up));
            take(mesh, unlit, lens, out.pixels, i, j);
            take(facing, bare, lens, out.surface, i, j);
            for (VertexPNTC& vertex : byDepth)
            {
                const float near = (vertex.position - shape.middle).Dot(frame.toward) / depthReach;
                const uint32_t grey = static_cast<uint32_t>(std::clamp(near * 0.5f + 0.5f, 0.0f, 1.0f) * 255.0f + 0.5f);
                vertex.color = 0xFF000000u | (grey << 16) | (grey << 8) | grey;
            }
            take(deep, bare, lens, depths, i, j);
        }
    }
    // The depth into the surface image's alpha: its coverage is the pictures'.
    for (size_t at = 0; at < out.surface.size(); at += 4)
    {
        const bool known = depths[at + 3] != 0 || depths[at] != 0;
        out.surface[at + 3] = known ? depths[at] : 128;
    }
    return true;
}

namespace
{

/// Where the surface image goes: beside the pictures or below them,
/// whichever leaves the whole image nearer square.
SurfaceLayer SurfacePlaceOf(const BakedImpostor& baked)
{
    return baked.Width() <= baked.Height() ? SurfaceLayer::Right : SurfaceLayer::Below;
}

}  // namespace

std::vector<uint8_t> EncodeImpostorFile(const BakedImpostor& baked)
{
    const SurfaceLayer place = SurfacePlaceOf(baked);
    const int width = baked.Width();
    const int height = baked.Height();
    const int imageWidth = place == SurfaceLayer::Right ? width * 2 : width;
    const int imageHeight = place == SurfaceLayer::Below ? height * 2 : height;

    ImpostorFileHeader header{};
    std::memcpy(header.magic, "DIMP", 4);
    header.version = kImpostorFileVersion;
    header.frames = baked.shape.frames;
    header.frameWidth = static_cast<uint16_t>(baked.frameWidth);
    header.frameHeight = static_cast<uint16_t>(baked.frameHeight);
    header.format = static_cast<uint8_t>(TexelFormat::RGBA8888);
    header.surface = static_cast<uint8_t>(place);
    header.middle[0] = baked.shape.middle.x;
    header.middle[1] = baked.shape.middle.y;
    header.middle[2] = baked.shape.middle.z;
    header.radius = baked.shape.radius;
    header.halfHeight = baked.shape.halfHeight;
    header.lowest = baked.shape.lowest;
    header.pixelBytes = static_cast<uint32_t>(static_cast<size_t>(imageWidth) * imageHeight * 4);

    std::vector<uint8_t> file(sizeof(header) + header.pixelBytes);
    std::memcpy(file.data(), &header, sizeof(header));
    uint8_t* image = file.data() + sizeof(header);
    const size_t rowBytes = static_cast<size_t>(width) * 4;
    for (int y = 0; y < height; ++y)
    {
        const uint8_t* pictures = baked.pixels.data() + static_cast<size_t>(y) * rowBytes;
        const uint8_t* surface = baked.surface.data() + static_cast<size_t>(y) * rowBytes;
        std::memcpy(image + static_cast<size_t>(y) * imageWidth * 4, pictures, rowBytes);
        uint8_t* beside = place == SurfaceLayer::Right ? image + static_cast<size_t>(y) * imageWidth * 4 + rowBytes
                                                       : image + static_cast<size_t>(height + y) * imageWidth * 4;
        std::memcpy(beside, surface, rowBytes);
    }
    return file;
}

}  // namespace Deki3D

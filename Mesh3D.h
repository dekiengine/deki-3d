#pragma once

// Geometry as a GPU wants it: one vertex buffer with a declared attribute
// layout, one index buffer, and submeshes that are (first index, count,
// material) ranges. The software rasterizer reads the same shape, so a GPU
// backend can take this data as it is; the span loop pays a little
// indirection at vertex rate for that.
//
// Attributes are float here. Quantising positions or dropping normals for a
// small target is a per-build choice of the asset compiler, expressed as a
// different VertexLayout over the same buffer, not a different runtime type.

#include <deki/Vector.h>
#include <deki/assets/TextureFilter.h>

#include <cstddef>
#include <cstdint>

namespace DekiRendering
{
class ShaderAsset;
}

namespace Deki3D
{

/// Byte offsets of each attribute within a vertex, -1 when the buffer does
/// not carry it. Mirrors a vertex attribute description in a graphics API.
struct VertexLayout
{
    uint16_t stride = 0;
    int16_t positionOffset = -1;  // 3 x float, required
    int16_t normalOffset = -1;    // 3 x float
    int16_t uvOffset = -1;        // 2 x float
    int16_t colorOffset = -1;     // uint32, 0xAABBGGRR
    // Eight bytes of the mesh's own, each read as 0 to 1, that a GPU shader
    // reads as f.data0 (the first four) and f.data1: a terrain's layers, say.
    // Only a mesh that has them pays for passing them on.
    int16_t dataOffset = -1;

    bool HasNormals() const { return normalOffset >= 0; }
    bool HasUVs() const { return uvOffset >= 0; }
    bool HasColors() const { return colorOffset >= 0; }
    bool HasData() const { return dataOffset >= 0; }
};

/// Position, normal, uv, colour: the default vertex layout.
struct VertexPNTC
{
    Deki::Vector3 position;
    Deki::Vector3 normal;
    float u, v;
    uint32_t color;
};

inline VertexLayout LayoutPNTC()
{
    VertexLayout l;
    l.stride = static_cast<uint16_t>(sizeof(VertexPNTC));
    l.positionOffset = static_cast<int16_t>(offsetof(VertexPNTC, position));
    l.normalOffset = static_cast<int16_t>(offsetof(VertexPNTC, normal));
    l.uvOffset = static_cast<int16_t>(offsetof(VertexPNTC, u));
    l.colorOffset = static_cast<int16_t>(offsetof(VertexPNTC, color));
    return l;
}

/// Position, normal, uv, colour and eight bytes of the mesh's own
/// (VertexLayout::dataOffset).
struct VertexPNTCD
{
    Deki::Vector3 position;
    Deki::Vector3 normal;
    float u, v;
    uint32_t color;
    uint8_t data[8];
};

inline VertexLayout LayoutPNTCD()
{
    VertexLayout l;
    l.stride = static_cast<uint16_t>(sizeof(VertexPNTCD));
    l.positionOffset = static_cast<int16_t>(offsetof(VertexPNTCD, position));
    l.normalOffset = static_cast<int16_t>(offsetof(VertexPNTCD, normal));
    l.uvOffset = static_cast<int16_t>(offsetof(VertexPNTCD, u));
    l.colorOffset = static_cast<int16_t>(offsetof(VertexPNTCD, color));
    l.dataOffset = static_cast<int16_t>(offsetof(VertexPNTCD, data));
    return l;
}

/// How a submesh is shaded. Every backend implements all of these, so content
/// using them runs anywhere. Custom shaders belong to the GPU tier, above
/// this enum.
enum class ShadingModel : uint8_t
{
    Unlit = 0,      // texture and/or vertex colour, no lighting
    VertexLit = 1,  // the scene's lights at a corner's normal; the software renderer shades a triangle by its first
    Flat = 2,       // lambert per triangle from the face normal
};

/// How a texture's pixels are laid out. Numbered like Texture2D's formats,
/// which is also what the mesh file stores.
enum class TexelFormat : uint8_t
{
    RGB888 = 0,    // 3 bytes: R, G, B
    RGBA8888 = 1,  // 4 bytes: R, G, B, A
    RGB565 = 2,    // 2 bytes, little-endian 565
    RGB565A8 = 3,  // 3 bytes: 565 lo, 565 hi, A
    ALPHA8 = 4,    // 1 byte of coverage; the colour is the material tint
    // Compressed (deki-rendering's Etc2.h), for a GPU: 4x4 blocks of 8 bytes,
    // or 16 with EAC alpha. The software rasteriser cannot read them; a GPU
    // that cannot either gets them unpacked when they are uploaded.
    ETC2_RGB8 = 5,
    ETC2_RGBA8 = 6,
};

/// Whether `format` is in blocks rather than texels.
inline bool IsCompressed(TexelFormat format)
{
    return format == TexelFormat::ETC2_RGB8 || format == TexelFormat::ETC2_RGBA8;
}

/// Bytes one mipmap level of a compressed `format` takes, `width` by `height`
/// texels: whole 4x4 blocks.
inline size_t CompressedLevelBytes(TexelFormat format, int width, int height)
{
    const size_t blocks = static_cast<size_t>((width + 3) / 4) * static_cast<size_t>((height + 3) / 4);
    return blocks * (format == TexelFormat::ETC2_RGBA8 ? 16 : 8);
}

/// Bytes one texel of `format` takes.
inline int TexelBytes(TexelFormat format)
{
    switch (format)
    {
        case TexelFormat::RGB888: return 3;
        case TexelFormat::RGBA8888: return 4;
        case TexelFormat::RGB565: return 2;
        case TexelFormat::RGB565A8: return 3;
        case TexelFormat::ALPHA8: return 1;
        case TexelFormat::ETC2_RGB8:
        case TexelFormat::ETC2_RGBA8: return 0;  // in blocks: CompressedLevelBytes
    }
    return 2;
}

/// A texture the rasterizer can sample: 8-bit indices into a palette, RGB565
/// or 24-bit, or texels of `format`. Dimensions are powers of two so the
/// sampler masks instead of dividing.
struct Texture3D
{
    const uint8_t* pixels = nullptr;
    const uint16_t* palette = nullptr;  // non-null => `pixels` are indices
    // A palette of 24-bit colours, 0x00BBGGRR, in place of `palette`: a byte a
    // texel with the colours of three, for a 24-bit screen, and a texture that
    // darkens or glows by changing 256 numbers. The software rasteriser only.
    const uint32_t* palette888 = nullptr;
    // With palette888 and at least 16 wide and 8 high: the texels lie in
    // blocks of 16 by 8 (BlockedTexel), not in rows. A block is one line of
    // a 128-byte cache, so a texture kept in slow memory, turned any way,
    // fetches few lines: rows fetch a new one with nearly every texel of a
    // texture drawn on its side. Best with `pixels` at a multiple of 128.
    bool blocked = false;
    TexelFormat format = TexelFormat::RGB565;
    uint16_t width = 0;
    uint16_t height = 0;
    uint8_t widthShift = 0;   // width == 1 << widthShift
    uint8_t heightShift = 0;  // height == 1 << heightShift
    // Holes, for a material with alphaTest: palette index 0, RGB565 magenta,
    // or alpha below half for the formats that carry alpha.
    bool hasAlpha = false;
    // How the GPU samples it (Deki::TextureFilter, its image's setting). The
    // software rasteriser draws Point.
    Deki::TextureFilter filter = Deki::TextureFilter::Point;
    // A compressed texture's mipmap levels, back to back in `pixels`, each half
    // the size of the one before (at least 1). 1: the image alone; the GPU
    // cannot make mipmaps of a compressed one itself.
    uint8_t mipLevels = 1;
    // Changes whenever the data behind the pointers does (NextRevision()), so
    // a GPU backend can keep its upload. 0: not tracked, uploaded each use.
    uint32_t revision = 0;
    // More than 1: an array of this many images, `height` each, one below
    // the other in `pixels`, which a shader reads by its number (a material's
    // shaderArray). Uncompressed, and with a revision.
    uint16_t layers = 1;

    bool Valid() const { return pixels != nullptr && width > 0 && height > 0; }
};

/// Where the texel at x, y is in the pixels of a blocked texture
/// (Texture3D::blocked) 1 << widthShift wide.
inline size_t BlockedTexel(int x, int y, int widthShift)
{
    return (static_cast<size_t>(y & ~7) << widthShift) | (static_cast<size_t>(x & ~15) << 3) |
           (static_cast<size_t>(y & 7) << 4) | static_cast<size_t>(x & 15);
}

struct Material3D
{
    const Texture3D* texture = nullptr;
    uint32_t tint = 0xFFFFFFFFu;  // 0xAABBGGRR, modulates the sampled colour
    ShadingModel shading = ShadingModel::Unlit;
    bool doubleSided = false;
    bool alphaTest = false;  // discard texels the texture calls holes
    // 1 is solid. Below 1 the material is laid over what is drawn already,
    // this much of it showing, times what its shader's Shade gives as alpha
    // for each pixel, and hides nothing drawn after it (it writes no depth).
    // Mesh3DPass draws a mesh with one after the solid meshes and the
    // backdrops, the farthest first, so what is behind it is there already;
    // a caller drawing by hand draws it last. The GPU only: the software
    // rasteriser draws every material solid.
    float opacity = 1.0f;
    // A material laid over (opacity below 1) that still hides what is drawn
    // after it, as water does the sky and the rain beyond it: it writes
    // depth where it is drawn, however little of it shows there.
    bool hides = false;
    // A coat on a solid drawn with the same corners: some of a mesh's own
    // triangles drawn a second time, laid over the first (opacity below 1).
    // It is drawn a hair nearer the eye, so the solid under it neither hides
    // it nor flickers through it, and casts no shadow of its own. The GPU
    // only: the software rasteriser leaves it out.
    bool coat = false;

    // A GPU shader drawing this material (deki-rendering's ShaderAsset), and
    // what it reads as uParams and uColor. The software rasteriser draws the
    // shading model and ignores them.
    const DekiRendering::ShaderAsset* shader = nullptr;
    Deki::Vector3 shaderParams;
    uint32_t shaderColor = 0xFFFFFFFFu;  // 0xAABBGGRR
    // A switch of the shader's own, 0 to 15, which it reads as uVariant. It
    // is written into the program made for the material, so the way a
    // shader takes for one value costs nothing for another: on a small GPU
    // a branch on a uniform carries the code of both ways.
    uint8_t shaderVariant = 0;
    // Which of `shader`'s programs draws the material: null for the meshes'
    // own ("mesh", with Shade() and Displace()), or the name of a use another
    // package registered (deki-rendering's ShaderUses.h) with its own vertex
    // and pixel stages, for what the meshes' cannot do: cards placed by the
    // GPU, say. Its head is the meshes' (editor/MeshShaderUse.h), so it reads
    // the same uniforms and vertices. A text that outlives the material, 23
    // letters at most. The GPU only.
    const char* shaderUse = nullptr;
    // More images for `shader`, which reads them as uTexture1 to uTexture6,
    // each with its own filter, mipmaps and wrapping (uTextures says which
    // are set, bit 0 for uTexture1). A texture of its own repeats on its own,
    // where a picture in a corner of one image has to be read with care. The
    // GPU only: the software rasteriser reads `texture` alone.
    static constexpr int kShaderTextures = 6;
    const Texture3D* shaderTextures[kShaderTextures] = {};
    // An array of images (Texture3D::layers) for `shader`, which reads it as
    // uTextureArray, an image by its number: as many as it needs for one
    // read of whichever. uTextures' bit 6 says it is set. The GPU only.
    const Texture3D* shaderArray = nullptr;
    // Whether the scene's haze (Haze3D) lays over it with distance. Off for
    // what is the haze's own colour: a sky. The GPU only.
    bool hazed = true;
    // Whether the shadow maps' shadows and the clouds' shade fall on it.
    // Off, a GPU reads neither for its pixels, which on a small one is a
    // third of a simple shader's time: for what shows them little, as water
    // does under what it mirrors. The GPU only.
    bool shadowed = true;
};

/// Air between the eye and what it sees: far things fade into the haze's
/// colour, which leans towards `sunColor` round the sun, as the sky at the
/// horizon does. A backdrop gives it (MeshSourceComponent::ProvideHaze), so
/// far ground fades into the sky behind it. The GPU only: worked out at each
/// corner, laid over each pixel with one blend.
struct Haze3D
{
    /// How much a unit of distance thickens it: ln 2 over the distance at
    /// which half of a thing shows. 0 is no haze.
    float density = 0.0f;
    Deki::Vector3 color = Deki::Vector3(0.7f, 0.8f, 0.9f);      // away from the sun, 0 to 1 a channel
    Deki::Vector3 sunColor = Deki::Vector3(0.9f, 0.85f, 0.8f);  // towards it
    Deki::Vector3 toward = Deki::Vector3(0.0f, 1.0f, 0.0f);     // towards the sun, a unit vector in the world
    /// Low fog in the haze's colour, lying over the ground: `fogDensity` a
    /// unit of distance (as `density`) at `fogFloor`, a height in the world,
    /// and below it, thinning to a third every `fogHeight` units above it.
    /// 0 is no fog.
    float fogDensity = 0.0f;
    float fogFloor = 0.0f;
    float fogHeight = 30.0f;
};

/// The frame's colour grade: how strong its colours are and how far apart
/// its lights and darks, 1 each for as they are, and how far its greens turn
/// towards yellow, 0 for not at all: a pure green is what a cheap picture is
/// made of, leaves in sunlight are warmer. A backdrop gives it
/// (MeshSourceComponent::ProvideGrade), a sky's look; every mesh on the GPU
/// is drawn through it, in a program made for it, so a frame without one
/// pays nothing.
///
/// With it, how lit meshes on the GPU take a light as they turn from it:
/// `lightStep` 0 as the angle has it, falling off smoothly, 1 lit or in shade
/// with a soft step between, as a painting has it, so a ridge's sunlit side
/// and its shaded side read apart.
struct Grade3D
{
    float saturation = 1.0f;
    float contrast = 1.0f;
    float yellowing = 0.0f;
    float lightStep = 0.0f;

    /// The colours as they are: no program made for the grade.
    bool Neutral() const { return saturation == 1.0f && contrast == 1.0f && yellowing == 0.0f; }
};

/// The weather on the scene's surfaces: how wet they are, and how much snow
/// lies on what faces up, each 0 to 1. A backdrop gives it
/// (MeshSourceComponent::ProvideWeather); lit meshes on the GPU take it:
/// wet ones are darker with a sheen of the sky, snow whitens what faces up.
struct Weather3D
{
    float wet = 0.0f;
    float snow = 0.0f;
};

/// The scene's wind (MeshSourceComponent::ProvideWind, a backdrop's: a sky
/// turns it and has it rise and fall): which way it blows, level (a unit x
/// and z), and how hard, 0 to 1. Grass and trees bend with it (SceneWind),
/// so they move the way the clouds go.
///
/// And how far the air near the ground has moved, in metres (x and z),
/// along whichever way the wind blew: 0 to kRepeat, as it starts again
/// there. Shaders read it as uWind.zw and roll gusts across the ground
/// by it, so a wind that turns changes the way they go and nothing jumps.
/// A pattern they roll should repeat every kRepeat metres.
struct Wind3D
{
    /// How far the air moves before movedX and movedZ start again, metres.
    static constexpr float kRepeat = 2048.0f;
    /// How fast the air near the ground moves at full strength, metres a
    /// second: how fast gusts roll across grass.
    static constexpr float kGustSpeed = 6.0f;

    float towardX = 0.83f;
    float towardZ = 0.56f;
    float strength = 1.0f;
    float movedX = 0.0f;
    float movedZ = 0.0f;
};

/// The shade clouds cast: a map laid flat over the world, repeating, whose
/// alpha says how much of the directional lights' light gets through (255
/// all of it). A backdrop gives it (MeshSourceComponent::ProvideCloudShade);
/// it is read once a corner, so its shade should be soft.
struct CloudShade3D
{
    const Texture3D* map = nullptr;  // ALPHA8, read bilinear
    float perMetre = 0.0f;           // repeats of the map a metre of world x and z; 0 for no shade
    float offsetX = 0.0f;            // where the world's x = 0, z = 0 falls on it, in repeats
    float offsetZ = 0.0f;
    // How much of the light gets through it all over, 0 to 1: what a
    // material no shadow falls on (Material3D::shadowed off) takes of the
    // directional lights, as it does not read the map.
    float through = 1.0f;
};

/// A range of the index buffer drawn with one material, like one draw call.
struct Submesh3D
{
    uint32_t firstIndex = 0;
    uint32_t indexCount = 0;
    uint16_t materialIndex = 0;
    // Object-space bounds of its triangles, for the software rasteriser to
    // skip a part out of view. Worked out when the mesh loads; a submesh
    // built by hand without them is never skipped.
    bool hasBounds = false;
    Deki::Vector3 boundsMin;
    Deki::Vector3 boundsMax;
};

/// The runtime form of a .mesh asset. The asset loader owns the buffers; this
/// is a trivially copyable view of them.
struct Mesh3D
{
    const void* vertices = nullptr;
    uint32_t vertexCount = 0;
    VertexLayout layout;

    // 16-bit (indexBytes 2) or 32-bit (4) indices. A mesh is stored with the
    // smaller whenever its vertices fit, so only one over 65535 vertices
    // pays for the larger.
    const void* indices = nullptr;
    uint32_t indexCount = 0;
    uint8_t indexBytes = 2;

    const Submesh3D* submeshes = nullptr;
    uint16_t submeshCount = 0;

    // Object-space bounds, for culling before anything is transformed.
    Deki::Vector3 boundsMin;
    Deki::Vector3 boundsMax;

    // Changes whenever the data behind the pointers does (NextRevision()), so
    // a GPU backend can keep its upload. 0: not tracked, uploaded each draw.
    uint32_t revision = 0;

    // What a GPU shader reads for an attribute the layout leaves out, the
    // same at every vertex. A mesh made anew every frame says here, once,
    // what all its corners share, and its vertices are that much smaller to
    // make and to send.
    Deki::Vector3 sharedNormal = Deki::Vector3(0.0f, 0.0f, 1.0f);
    float sharedU = 0.0f;
    float sharedV = 0.0f;
    uint32_t sharedColor = 0xFFFFFFFFu;  // 0xAABBGGRR

    // Small things standing on the ground (a Placement's trees and rocks): a
    // shadow map with a wide bias draws them nearer the light (ShadowMap::lift)
    // so they still shade the ground round them. Never the ground itself,
    // which would then shadow itself.
    bool standsOnGround = false;

    const void* VertexAt(uint32_t index) const
    {
        return static_cast<const uint8_t*>(vertices) + static_cast<size_t>(index) * layout.stride;
    }

    /// The i-th index, whichever width the mesh is stored at.
    uint32_t IndexAt(uint32_t i) const
    {
        return indexBytes == 4 ? static_cast<const uint32_t*>(indices)[i] : static_cast<const uint16_t*>(indices)[i];
    }
};

}  // namespace Deki3D

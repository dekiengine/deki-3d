#pragma once

// The runtime form of a baked impostor, and the file it is kept in.
//
// An impostor is a mesh drawn as one flat card, from pictures of it taken
// beforehand from a grid of directions (ImpostorFrames.h). The editor takes
// the pictures (editor/ImpostorBaker) and saves them as an .impostor file in
// the project; the device reads that file and nothing else.
//
// On disk, in order:
//   header
//   image      texels of `format`, top row first, in two halves. The first
//              is every picture, frames * frameWidth wide and frames *
//              frameHeight tall: picture (i, j) of the grid is at column i
//              and row j. The second, to its right or below it (`surface`),
//              is the same pictures of the surface: which way it faces at
//              each pixel, its normal in the object's own space. The GPU
//              lights the first from the second.

#include "Deki3DAPI.h"
#include "ImpostorFrames.h"
#include "Mesh3D.h"

#include <deki/providers/Buffer.h>

#include <cstddef>
#include <cstdint>

namespace Deki3D
{

/// 2: the surface image beside the pictures. Version 1 files have none and
/// are baked again.
constexpr uint16_t kImpostorFileVersion = 2;

/// File header. Little-endian, like every target the engine runs on.
struct ImpostorFileHeader
{
    char magic[4];         // "DIMP"
    uint16_t version;      // kImpostorFileVersion
    uint16_t frames;       // pictures to a side of the grid
    uint16_t frameWidth;   // pixels, a power of two
    uint16_t frameHeight;  // pixels, a power of two
    uint8_t format;        // TexelFormat of the image: RGBA8888
    uint8_t surface;       // SurfaceLayer: where the surface image is, Right or Below
    uint8_t padding[2];
    float middle[3];  // the cylinder round the object, in its own space
    float radius;
    float halfHeight;
    float lowest;         // the lowest elevation pictured, radians
    uint32_t pixelBytes;  // the size of the image that follows
};

/// A loaded impostor. Owns its pictures.
class DEKI_3D_API ImpostorAsset
{
public:
    /// What AssetRef<ImpostorAsset> asks the AssetManager for.
    static constexpr const char* kAssetTypeName = "Impostor";

    /// Parses an .impostor file's bytes. Returns false and leaves the asset
    /// empty on a bad magic, an unknown version, or anything that does not
    /// fit.
    bool LoadFromMemory(const uint8_t* data, size_t size);

    /// Reads an .impostor file, its pictures straight into their own buffer,
    /// through the engine's file system. Fails as LoadFromMemory does, and
    /// on a file that cannot be read.
    bool LoadFromFile(const char* path);

    bool Valid() const { return m_Pictures.Valid(); }

    /// The object the pictures are of, and the grid they are in.
    const ImpostorShape& Shape() const { return m_Shape; }
    /// Every picture, in one texture, with the surface image beside them
    /// (Texture3D::surface). Picture (i, j) starts FrameWidth() * i texels
    /// across it and FrameHeight() * j down.
    const Texture3D& Pictures() const { return m_Pictures; }
    uint16_t FrameWidth() const { return m_FrameWidth; }
    uint16_t FrameHeight() const { return m_FrameHeight; }

private:
    bool Adopt(const ImpostorFileHeader& header);
    void Clear();
    /// Logs why, empties everything, and returns false.
    bool Fail(const char* why);

    Deki::Buffer<uint8_t> m_Pixels;  // External: PSRAM where the board has it
    Texture3D m_Pictures;
    ImpostorShape m_Shape;
    uint16_t m_FrameWidth = 0;
    uint16_t m_FrameHeight = 0;
};

/// Registers the "Impostor" loader with the engine's AssetManager. Called
/// from a static initialiser in ImpostorAssetLoader.cpp and from
/// Deki3DInitSystem(); safe to call more than once.
DEKI_3D_API void Deki3DRegisterImpostorLoader();

}  // namespace Deki3D

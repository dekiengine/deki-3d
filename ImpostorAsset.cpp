#include "ImpostorAsset.h"

#include "Mesh3DBackend.h"  // NextRevision

#include <deki/LogSystem.h>
#include <deki/providers/FileSystem.h>
#include <deki/providers/IFileSystem.h>

#include <algorithm>
#include <cstring>

namespace Deki3D
{
namespace
{

/// The exponent of a power of two, or -1 when the value is not one.
int ShiftOf(uint32_t value)
{
    if (value == 0 || (value & (value - 1)) != 0)
    {
        return -1;
    }
    int shift = 0;
    while ((1u << shift) < value)
    {
        ++shift;
    }
    return shift;
}

/// The formats pictures are read in: RGBA8888 so far.
bool Reads(TexelFormat format)
{
    return format == TexelFormat::RGBA8888 || format == TexelFormat::ETC2_RGBA8;
}

}  // namespace

bool ImpostorAsset::LoadFromMemory(const uint8_t* data, size_t size)
{
    Clear();
    if (!data || size < sizeof(ImpostorFileHeader))
    {
        return Fail("the file is shorter than its header");
    }
    ImpostorFileHeader header;
    std::memcpy(&header, data, sizeof(header));
    if (!Adopt(header))
    {
        return false;
    }
    if (header.pixelBytes > size - sizeof(header))
    {
        return Fail("the file ends before its pictures do");
    }
    std::memcpy(m_Pixels.Data(), data + sizeof(header), header.pixelBytes);
    return true;
}

bool ImpostorAsset::LoadFromFile(const char* path)
{
    Clear();
    Deki::IFileSystem* files = Deki::FileSystem::GetFileSystemForPath(path);
    Deki::IFileSystem::FileHandle file =
        files ? files->OpenFile(path, Deki::IFileSystem::OpenMode::ReadBinary) : nullptr;
    if (!file)
    {
        DEKI_LOG_WARNING("ImpostorAsset: cannot open %s", path ? path : "(null)");
        return false;
    }
    ImpostorFileHeader header;
    bool loaded = files->ReadFile(file, &header, sizeof(header)) == sizeof(header) && Adopt(header);
    if (loaded && files->ReadFile(file, m_Pixels.Data(), header.pixelBytes) != header.pixelBytes)
    {
        loaded = Fail("the file ends before its pictures do");
    }
    files->CloseFile(file);
    return loaded;
}

bool ImpostorAsset::Adopt(const ImpostorFileHeader& header)
{
    if (std::memcmp(header.magic, "DIMP", 4) != 0)
    {
        return Fail("not an impostor file");
    }
    if (header.version != kImpostorFileVersion)
    {
        return Fail("an impostor file of a version this build does not read; bake it again");
    }
    const TexelFormat format = static_cast<TexelFormat>(header.format);
    const SurfaceLayer surface = static_cast<SurfaceLayer>(header.surface);
    if (surface != SurfaceLayer::Right && surface != SurfaceLayer::Below)
    {
        return Fail("no surface image beside its pictures");
    }
    // Both images: the pictures, and the surface to their right or below.
    const uint32_t width =
        static_cast<uint32_t>(header.frames) * header.frameWidth * (surface == SurfaceLayer::Right ? 2u : 1u);
    const uint32_t height =
        static_cast<uint32_t>(header.frames) * header.frameHeight * (surface == SurfaceLayer::Below ? 2u : 1u);
    const int widthShift = ShiftOf(width);
    const int heightShift = ShiftOf(height);
    if (header.frames < 2 || widthShift < 0 || heightShift < 0 || width > 0x8000u || height > 0x8000u || !Reads(format))
    {
        return Fail("pictures of a size or format that cannot be drawn");
    }
    // An ETC2 file holds its mipmap levels in the header's first spare byte
    // (0 as 1, as every file before had).
    const int levels = IsCompressed(format) ? std::max(1, static_cast<int>(header.padding[0])) : 1;
    uint64_t bytes = 0;
    for (int l = 0; l < levels; ++l)
    {
        const int w = std::max(1, static_cast<int>(width) >> l);
        const int h = std::max(1, static_cast<int>(height) >> l);
        bytes += IsCompressed(format) ? CompressedLevelBytes(format, w, h)
                                      : static_cast<uint64_t>(w) * h * static_cast<uint64_t>(TexelBytes(format));
    }
    if (header.pixelBytes != bytes || !(header.radius > 0.0f) || !(header.halfHeight > 0.0f))
    {
        return Fail("a header that does not agree with itself");
    }
    if (!m_Pixels.Allocate(header.pixelBytes, Deki::Memory::External))
    {
        return Fail("no memory for its pictures");
    }

    m_Shape.middle = Deki::Vector3(header.middle[0], header.middle[1], header.middle[2]);
    m_Shape.radius = header.radius;
    m_Shape.halfHeight = header.halfHeight;
    m_Shape.lowest = header.lowest;
    m_Shape.frames = header.frames;
    m_FrameWidth = header.frameWidth;
    m_FrameHeight = header.frameHeight;

    m_Pictures = Texture3D{};
    m_Pictures.pixels = m_Pixels.Data();
    m_Pictures.format = format;
    m_Pictures.mipLevels = static_cast<uint8_t>(levels);
    m_Pictures.width = static_cast<uint16_t>(width);
    m_Pictures.height = static_cast<uint16_t>(height);
    m_Pictures.widthShift = static_cast<uint8_t>(widthShift);
    m_Pictures.heightShift = static_cast<uint8_t>(heightShift);
    m_Pictures.hasAlpha = true;
    m_Pictures.surface = surface;
    m_Pictures.filter = Deki::TextureFilter::Bilinear;
    m_Pictures.revision = NextRevision();
    return true;
}

void ImpostorAsset::Clear()
{
    m_Pixels.Reset();
    m_Pictures = Texture3D{};
    m_Shape = ImpostorShape{};
    m_FrameWidth = 0;
    m_FrameHeight = 0;
}

bool ImpostorAsset::Fail(const char* why)
{
    DEKI_LOG_WARNING("ImpostorAsset: %s", why);
    Clear();
    return false;
}

}  // namespace Deki3D

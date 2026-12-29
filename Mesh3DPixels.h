#pragma once

#include <cstdint>

namespace Deki3D
{

/// How many of the frame's pixels the software rasteriser draws. The rest are
/// worked out from them, every pixel smoothed with those around it.
enum class Mesh3DPixels : uint8_t
{
    All = 0,
    // The squares of one colour of a chessboard
    Half = 1,
    // One for every two by two
    Quarter = 2,
};

}  // namespace Deki3D

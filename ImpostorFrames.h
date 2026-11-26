#pragma once

// Where an impostor's pictures are taken from, and which of them a line of
// sight is nearest.
//
// An impostor is an object drawn as one flat card, from pictures of it taken
// beforehand. The pictures are taken from a square grid of directions all
// round the object and above it: a hemisphere of directions folded flat into
// a square, so every picture has neighbours on all sides and the grid has no
// seam. Its rim is not level: it is the lowest elevation, a little below
// level, so an object seen from slightly underneath has pictures too.
//
// The baker (editor/ImpostorBaker) and what draws the card both use these, so
// a card is laid exactly where its picture was taken.

#include <deki/Vector.h>

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace Deki3D
{

/// The object an impostor is of, in its own space: an upright cylinder round
/// it. And the grid its pictures are in.
struct ImpostorShape
{
    Deki::Vector3 middle;     // of the cylinder
    float radius = 1.0f;      // of the cylinder
    float halfHeight = 1.0f;  // of the cylinder
    float lowest = -0.26f;    // the lowest elevation it is pictured from, radians: 15 degrees below level
    uint16_t frames = 8;      // pictures to a side of the grid, 2 or more

    /// How far the object reaches from its middle, any way: the depth a
    /// picture's surface is measured against.
    float Reach() const { return std::sqrt(radius * radius + halfHeight * halfHeight); }
};

/// One picture: where it was taken from and how it lies.
struct ImpostorFrame
{
    Deki::Vector3 toward;  // from the object's middle to where it was taken from, unit
    Deki::Vector3 right;   // the picture's axes, unit
    Deki::Vector3 up;
    float halfWidth = 1.0f;  // what the picture covers, from the middle
    float halfHeight = 1.0f;
};

namespace ImpostorMath
{
constexpr float kHalfPi = 1.57079633f;

inline Deki::Vector3 Cross(const Deki::Vector3& a, const Deki::Vector3& b)
{
    return Deki::Vector3(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x);
}

/// A picture's axes and reach, from the direction it is taken from.
inline ImpostorFrame FrameToward(const ImpostorShape& shape, const Deki::Vector3& toward)
{
    ImpostorFrame frame;
    frame.toward = toward;
    const float level = std::sqrt(toward.x * toward.x + toward.z * toward.z);
    // Straight down from above there is no level direction: any will do.
    frame.right =
        level > 1e-4f ? Deki::Vector3(toward.z / level, 0.0f, -toward.x / level) : Deki::Vector3(1.0f, 0.0f, 0.0f);
    frame.up = Cross(toward, frame.right);
    frame.halfWidth = shape.radius;
    // The cylinder's height as seen from there, and its top's and bottom's depth.
    frame.halfHeight = shape.halfHeight * level + shape.radius * std::fabs(toward.y);
    return frame;
}
}  // namespace ImpostorMath

/// The picture at place (`i`, `j`) of the grid, each from 0 to frames - 1.
inline ImpostorFrame FrameAt(const ImpostorShape& shape, int i, int j)
{
    const float last = static_cast<float>(std::max<int>(shape.frames, 2) - 1);
    const float u = static_cast<float>(i) / last * 2.0f - 1.0f;
    const float v = static_cast<float>(j) / last * 2.0f - 1.0f;
    // The square unfolded into a hemisphere: its middle is straight up, its edge the rim.
    const float x = (u + v) * 0.5f;
    const float z = (u - v) * 0.5f;
    const float y = 1.0f - std::fabs(x) - std::fabs(z);
    const float length = std::sqrt(x * x + y * y + z * z);
    const float folded = std::asin(std::clamp(y / length, 0.0f, 1.0f));
    // The rim is the lowest elevation, not level.
    const float elevation = shape.lowest + folded * (ImpostorMath::kHalfPi - shape.lowest) / ImpostorMath::kHalfPi;
    const float level = std::sqrt(x * x + z * z);
    const float headingX = level > 1e-5f ? x / level : 1.0f;
    const float headingZ = level > 1e-5f ? z / level : 0.0f;
    return ImpostorMath::FrameToward(
        shape, Deki::Vector3(headingX * std::cos(elevation), std::sin(elevation), headingZ * std::cos(elevation)));
}

/// The place on the grid of a line of sight: `toward` is from the object's
/// middle to the eye, unit, in the object's space. Each of `outI` and `outJ`
/// runs from 0 to frames - 1 and is not whole: the pictures round it are the
/// ones to blend, and the nearest whole place is the one picture to show.
inline void GridPlaceOf(const ImpostorShape& shape, const Deki::Vector3& toward, float& outI, float& outJ)
{
    const float elevation =
        std::clamp(std::asin(std::clamp(toward.y, -1.0f, 1.0f)), shape.lowest, ImpostorMath::kHalfPi);
    const float folded = (elevation - shape.lowest) / (ImpostorMath::kHalfPi - shape.lowest) * ImpostorMath::kHalfPi;
    const float level = std::sqrt(toward.x * toward.x + toward.z * toward.z);
    const float headingX = level > 1e-5f ? toward.x / level : 1.0f;
    const float headingZ = level > 1e-5f ? toward.z / level : 0.0f;
    const float x = headingX * std::cos(folded);
    const float y = std::sin(folded);
    const float z = headingZ * std::cos(folded);
    // Folded flat again.
    const float sum = std::fabs(x) + std::fabs(y) + std::fabs(z);
    const float flatX = x / sum;
    const float flatZ = z / sum;
    const float last = static_cast<float>(std::max<int>(shape.frames, 2) - 1);
    outI = std::clamp(((flatX + flatZ) * 0.5f + 0.5f) * last, 0.0f, last);
    outJ = std::clamp(((flatX - flatZ) * 0.5f + 0.5f) * last, 0.0f, last);
}

/// The three pictures round a place on the grid and how much of each a line
/// of sight there is made of: the shares add up to 1, largest first. The
/// grid's squares are each cut into two triangles, and these are the corners
/// of the triangle the place is in.
struct ImpostorBlend
{
    int i[3] = { 0, 0, 0 };
    int j[3] = { 0, 0, 0 };
    float share[3] = { 1.0f, 0.0f, 0.0f };
};

inline ImpostorBlend BlendAt(const ImpostorShape& shape, float gridI, float gridJ)
{
    const int last = std::max<int>(shape.frames, 2) - 1;
    const int cellI = std::clamp(static_cast<int>(gridI), 0, last - 1);
    const int cellJ = std::clamp(static_cast<int>(gridJ), 0, last - 1);
    const float alongI = std::clamp(gridI - static_cast<float>(cellI), 0.0f, 1.0f);
    const float alongJ = std::clamp(gridJ - static_cast<float>(cellJ), 0.0f, 1.0f);
    ImpostorBlend blend;
    // The corners the two triangles share.
    blend.i[1] = cellI + 1;
    blend.j[1] = cellJ;
    blend.i[2] = cellI;
    blend.j[2] = cellJ + 1;
    if (alongI + alongJ < 1.0f)
    {
        blend.i[0] = cellI;
        blend.j[0] = cellJ;
        blend.share[0] = 1.0f - alongI - alongJ;
        blend.share[1] = alongI;
        blend.share[2] = alongJ;
    }
    else
    {
        blend.i[0] = cellI + 1;
        blend.j[0] = cellJ + 1;
        blend.share[0] = alongI + alongJ - 1.0f;
        blend.share[1] = 1.0f - alongJ;
        blend.share[2] = 1.0f - alongI;
    }
    // Largest first.
    for (int a = 0; a < 2; ++a)
    {
        for (int b = a + 1; b < 3; ++b)
        {
            if (blend.share[b] > blend.share[a])
            {
                std::swap(blend.share[a], blend.share[b]);
                std::swap(blend.i[a], blend.i[b]);
                std::swap(blend.j[a], blend.j[b]);
            }
        }
    }
    return blend;
}

}  // namespace Deki3D

#pragma once

// Takes an impostor's pictures: draws a mesh from every direction of the grid
// (ImpostorFrames.h) into one image.
//
// It draws through a Mesh3DBackend, so the pictures are the mesh as the
// engine draws it: bake with the GPU's backend for a build that draws on the
// GPU, and with the software rasteriser for one that does not.
//
// Each picture is taken twice: once of the mesh unlit, in its own colours,
// and once of which way its surface faces at every pixel and how near it is.
// What draws the card lights the first from the second, so a picture is lit
// as its mesh is, and blends neighbouring pictures in register.

#include "../ImpostorFrames.h"
#include "../Mesh3D.h"
#include "../Mesh3DBackend.h"

#include <cstdint>
#include <string>
#include <vector>

namespace Deki3D
{

struct ImpostorBakeSettings
{
    int frames = 8;         // pictures to a side of the grid: 4, 8 or 16
    int frameSize = 64;     // pixels along a picture's longer side: a power of two, 16 to 256
    float lowest = -0.26f;  // the lowest elevation pictured, radians
};

struct BakedImpostor
{
    ImpostorShape shape;
    int frameWidth = 0;  // pixels, each a power of two
    int frameHeight = 0;
    // Every picture in one image, 4 bytes a pixel (R, G, B, A), top row
    // first. Picture (i, j) of the grid is at column i and row j of pictures.
    // A pixel the mesh does not cover has alpha 0, and the colour of the
    // nearest pixel it does, so a blurred or shrunk picture has no dark rim.
    std::vector<uint8_t> pixels;
    // The same image again, of the surface: at each pixel the mesh covers,
    // its normal in the mesh's own space, -1 to 1 as 0 to 255 in R, G and B,
    // and in A how near it is to where the picture was taken from: its
    // distance from the middle that way, minus to plus the shape's Reach()
    // as 0 to 255. What draws the card moves each texel by it to where the
    // surface is seen from another side, so neighbouring pictures laid over
    // each other land on the same spot.
    std::vector<uint8_t> surface;

    int Width() const { return shape.frames * frameWidth; }
    int Height() const { return shape.frames * frameHeight; }
};

/// Pictures `mesh`, drawn by `backend` with `materials`, into `out`. False,
/// with why in `outError`, for a mesh with nothing to picture.
bool BakeImpostor(Mesh3DBackend& backend, const Mesh3D& mesh, const Material3D* materials, uint16_t materialCount,
                  const ImpostorBakeSettings& settings, BakedImpostor& out, std::string& outError);

/// The bytes of an .impostor file (ImpostorAsset.h) holding `baked`.
std::vector<uint8_t> EncodeImpostorFile(const BakedImpostor& baked);

}  // namespace Deki3D

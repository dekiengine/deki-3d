#pragma once

#include "Deki3DAPI.h"
#include "Mesh3DPixels.h"

#include <deki/Component.h>
#include <deki/reflection/Property.h>

#include <cstdint>

namespace Deki3D
{

/// What draws the meshes (Mesh3DBackend.h).
enum class Mesh3DRenderer : uint8_t
{
    Auto = 0,      // the GPU where the build has one, software elsewhere
    Software = 1,  // always the software rasteriser
    GPU = 2,       // the GPU; software, with a warning, where there is none
};

/// How many samples a pixel the GPU draws the frame with, to smooth the
/// stairs along edges.
enum class Mesh3DAntialiasing : uint8_t
{
    Off = 1,
    TwoSamples = 2,
    FourSamples = 4,
};

/// Where the software rasteriser's tile size comes from.
enum class Mesh3DTiles : uint8_t
{
    Platform = 0,  // the platform's own, kPlatformTileSize
    Fixed = 1,     // Mesh3DSettings::tileSize, on every platform
};

// The tile edge of a scene that leaves it to the platform: the platform's
// DEKI_3D_TILE_SIZE, a define in its platform file ("defines":
// ["DEKI_3D_TILE_SIZE=64"]), or 32 where it names none. The depth buffer is
// one tile per fill thread, and 32 (2 KB) keeps it in a microcontroller's
// internal RAM; a Miyoo Mini draws faster with 64, and its platform file says
// so. The editor, which is no platform's build, previews with a desktop's
// 128.
inline constexpr int32_t kUnnamedPlatformTileSize = 32;
#if defined(DEKI_3D_TILE_SIZE)
inline constexpr int32_t kPlatformTileSize = DEKI_3D_TILE_SIZE;
#elif defined(DEKI_EDITOR)
inline constexpr int32_t kPlatformTileSize = 128;
#else
inline constexpr int32_t kPlatformTileSize = kUnnamedPlatformTileSize;
#endif
static_assert(kPlatformTileSize >= 8 && kPlatformTileSize <= 512, "DEKI_3D_TILE_SIZE must be 8 to 512 pixels");

/// How the 3D pass draws: the renderer, tile size, the retro switches and the
/// fill threads. The projection belongs to the scene's camera
/// (DekiRendering::CameraComponent with Projection = Perspective), and the
/// light to the scene's Light components. Put one anywhere in the scene,
/// usually on the camera. Without one the pass uses the defaults below.
DEKI_CATEGORY("3D")
DEKI_DESCRIPTION("How the 3D pass draws: renderer, tiles, texture and vertex switches, threads.")
class DEKI_3D_API Mesh3DSettings : public Deki::Component
{
public:
    DEKI_TOOLTIP("What draws the meshes. Auto uses the GPU where the platform has OpenGL and the software "
                 "rasteriser everywhere else. Software is the exact picture a "
                 "board without a GPU shows, so choose it to preview one in the editor; GPU is far faster where "
                 "there is one.")
    DEKI_EXPORT
    Mesh3DRenderer renderer = Mesh3DRenderer::Auto;

    DEKI_TOOLTIP("GPU only: build the frame on the GPU where the display presents through it, drawing the meshes "
                 "straight into it between layers of 2D instead of reading them back. Much faster on a handheld. "
                 "Turn it off if something later in the frame reads the whole picture back from the frame buffer "
                 "(a full-screen effect pass); with it on, that buffer holds only the 2D drawn after the meshes.")
    DEKI_EXPORT
    bool composeOnGpu = true;

    DEKI_TOOLTIP("GPU only, with Compose On GPU: draw the frame with several samples a pixel, which smooths the "
                 "stairs along edges and the shimmer of thin things far off, such as trees and grass. On a GPU "
                 "that resolves them as it writes each tile out (most handhelds and phones) it costs little; "
                 "elsewhere, and in the editor, it is ignored.")
    DEKI_EXPORT
    Mesh3DAntialiasing antialiasing = Mesh3DAntialiasing::Off;

    DEKI_TOOLTIP("Software only: draw each pixel with several samples, which smooths the stairs along edges and the "
                 "shimmer of small texels. The fill costs that many times over, so on a board it suits a picture that "
                 "stands still: a game can turn it off while something moves.")
    DEKI_EXPORT
    Mesh3DAntialiasing softwareAntialiasing = Mesh3DAntialiasing::Off;

    DEKI_TOOLTIP("Software only: where the tile size comes from. Platform uses each platform's own (its "
                 "DEKI_3D_TILE_SIZE define, or 32): 32 on a microcontroller, whose depth buffer must fit its internal "
                 "RAM, 64 on a Miyoo Mini, 128 in the editor. Fixed uses Tile Size everywhere. The picture is the "
                 "same at any size; only the speed changes.")
    DEKI_EXPORT
    Mesh3DTiles tiles = Mesh3DTiles::Platform;

    DEKI_TOOLTIP("Tile edge in pixels, on every platform. Software only. The depth buffer is one tile, so 32 costs "
                 "2 KB and suits a microcontroller, while a desktop can afford 128 or more.")
    DEKI_RANGE(8, 512)
    DEKI_VISIBLE_WHEN(tiles, Fixed)
    DEKI_EXPORT
    int32_t tileSize = 32;

    DEKI_TOOLTIP("Correct texture perspective. Turning it off gives the warping of PlayStation-era hardware, and saves "
                 "about a tenth of the fill cost.")
    DEKI_EXPORT
    bool perspectiveCorrect = true;

    DEKI_TOOLTIP("Software only: draws half of the pixels, as the squares of one colour of a chessboard, or a quarter "
                 "of them, and works out the rest, with soft edges: far more frames of a picture that moves, on a small "
                 "processor. The 2D stays sharp. A game may lower it as something starts to move and go back to All as "
                 "it stops. Quarter is for a frame drawn in strips; any other draws half.")
    DEKI_EXPORT
    Mesh3DPixels pixels = Mesh3DPixels::All;

    DEKI_TOOLTIP("Software only: smooths the stairs along edges, at a part of what several samples cost. For a screen "
                 "of 24 or 32 bits a pixel, with all of its pixels drawn or a quarter: half has soft edges already.")
    DEKI_EXPORT
    bool smoothEdges = false;

    DEKI_TOOLTIP("Software only: how far off, in texels, a texture may be to draw a small triangle without perspective, "
                 "which is faster. 0.5 is not seen; 0 draws every triangle in perspective.")
    DEKI_RANGE(0, 4)
    DEKI_EXPORT
    float linearError = 0.0f;

    DEKI_TOOLTIP("Round projected vertices to whole pixels, for the jitter of fixed-point era hardware.")
    DEKI_EXPORT
    bool vertexSnap = false;

    DEKI_TOOLTIP("Software only: how many threads draw on a device or desktop build: they fill the screen's tiles, "
                 "and share out the geometry of each part of a mesh of a few hundred triangles or more. 1 starts no "
                 "threads at all, 2 suits a dual-core board, and above the core count it stops helping. The editor "
                 "always previews with one thread, since it loads packages as unloadable DLLs; the picture is "
                 "identical either way.")
    DEKI_RANGE(1, 16)
    DEKI_EXPORT
    int32_t fillThreads = 1;

    /// The tile edge this build draws with.
    int32_t TileSize() const { return tiles == Mesh3DTiles::Fixed ? tileSize : kPlatformTileSize; }
};

}  // namespace Deki3D

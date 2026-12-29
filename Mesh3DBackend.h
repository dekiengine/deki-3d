#pragma once

// What draws Mesh3DPass's meshes: the software rasteriser (Raster3D), or the
// GPU backend (GLMesh3DBackend). Both take the same frame - BeginFrame,
// DrawMesh per mesh, EndFrame - into the same CPU framebuffer the 2D content
// draws into, so the pass, its sorting against 2D and every scene work the
// same whichever one draws.
//
// The GPU backend exists only where the platform has OpenGL
// (DEKI_CAPABILITY_OPENGL): a board without a GPU builds the software
// rasteriser alone.

#include <deki/Engine.h>  // Deki::ColorFormat
#include <deki/Vector.h>

#include "Deki3DAPI.h"
#include "Mesh3D.h"
#include "Mesh3DPixels.h"

#include <cstdint>
#include <string>
#include <vector>

namespace Deki3D
{

/// One light as the meshes see it, in world space: the scene's Light
/// components (deki-rendering's Light.h), as Mesh3DPass gathers them.
struct Light3D
{
    enum class Kind : uint8_t
    {
        Directional = 0,
        Point = 1,
        Spot = 2,
    };
    Kind kind = Kind::Directional;
    Deki::Vector3 color = Deki::Vector3(1.0f, 1.0f, 1.0f);       // times its intensity: 1 lights a colour as it is
    Deki::Vector3 position;                                      // point and spot
    Deki::Vector3 direction = Deki::Vector3(0.0f, -1.0f, 0.0f);  // the way it travels, unit: directional and spot
    float range = 1.0f;                                          // point and spot: where it fades to nothing
    float cosOuter = 0.0f;  // spot: the cosines of its cone's edge, and of where it starts to fade
    float cosInner = 0.0f;
    int shadow = -1;  // the shadow map it casts into (RasterConfig::shadows), or -1 for none
};

/// A shadow map: a light's view of the shadow casters, which the GPU draws
/// before the frame's meshes (Mesh3DBackend::DrawShadowCaster).
struct ShadowMap
{
    Deki::Mat4 viewProjection;  // world to the light's clip space
    int resolution = 1024;      // pixels on each side
    float bias = 0.002f;        // depth pushed back, against a surface shadowing itself
    // Of the depth, how much nearer the light a mesh standing on the ground
    // is drawn (Mesh3D::standsOnGround): the share of the bias a map as wide
    // as the sun's near one would not have, so a tree still shades the
    // ground round it in the sun's far map. 0 for any other map.
    float lift = 0.0f;
};

/// The light reaching a surface at `position` facing `normal` (unit), world
/// space: the ambient, plus each light by how near it is and how much the
/// surface faces it, capped at twice a colour; `clouds` of each directional
/// light (CloudShadeAt). The software rasteriser lights with it; the GPU's
/// mesh shader does the same sum (editor/MeshShaderUse.cpp).
DEKI_3D_API Deki::Vector3 LightAt(const Deki::Vector3& ambient, const Light3D* lights, int count,
                                  const Deki::Vector3& position, const Deki::Vector3& normal, float clouds = 1.0f);

/// How much of the directional lights' light `shade` lets through at world
/// `position`, 0 to 1: 1 without a map.
DEKI_3D_API float CloudShadeAt(const CloudShade3D& shade, const Deki::Vector3& position);

/// The ambient light on a surface facing `normal` (unit): `sky` facing up,
/// `ground` facing down, blended between by how far it faces up.
DEKI_3D_API Deki::Vector3 AmbientAt(const Deki::Vector3& sky, const Deki::Vector3& ground, const Deki::Vector3& normal);

struct RasterConfig
{
    /// Tile edge in pixels. The per-tile depth buffer is tileSize^2 * 2 bytes.
    /// Software only.
    int tileSize = 32;

    /// How wide a tile is, where wider than tall is faster: 0 is tileSize. A
    /// triangle is set up again for each tile it touches, so fewer tiles cost
    /// less wherever the frame's rows being filled are in fast memory, as a
    /// strip's are. A frame of several samples a pixel keeps square tiles,
    /// which its colour is held in. The picture is the same. Software only.
    int tileWidth = 0;

    /// Draws fewer pixels and works out the rest: for a picture that moves,
    /// on a small processor. The 2D is drawn whole. Only over a clear, where
    /// nothing is drawn before the meshes, and in place of several samples a
    /// pixel. A quarter is for a frame drawn in strips; in a buffer of its
    /// own, which may take several batches, it is half. Software only.
    Mesh3DPixels pixels = Mesh3DPixels::All;

    /// How far off, in texels, a texture may be for a triangle to be drawn
    /// without perspective, which steps evenly across it and costs a row a
    /// third: one that is small or faces the eye is the same to a part of a
    /// texel. 0 draws every triangle in perspective. Software only.
    float linearError = 0.0f;

    /// Smooths the edges of what is drawn: each pixel an edge runs beside
    /// takes in the colour across it by how much of the pixel the edge
    /// covers. One sample a pixel stays one, so it costs a part of what
    /// several do. For a frame of 24 or 32 bits a pixel, of one batch, that
    /// draws all of them or a quarter. Software only.
    bool smoothEdges = false;

    /// Splits each span and does the perspective divide at the split points,
    /// interpolating linearly between. The divide then costs once per
    /// `spanSubdivision` pixels instead of once per pixel, so correct
    /// texturing is nearly as cheap as affine. Off, texturing is affine, the
    /// warping of PlayStation-era hardware, on every backend.
    bool perspectiveCorrect = true;
    int spanSubdivision = 16;

    /// Rounds projected vertices to whole pixels, for the PlayStation look
    /// (its transform was integer).
    bool vertexSnap = false;

    bool backfaceCull = true;
    bool depthTest = true;
    bool depthWrite = true;

    /// How many threads draw. Tiles are independent and each owns its depth
    /// buffer, so the fill scales without coordination. The geometry of a
    /// part of at least a few hundred triangles (transform, lighting,
    /// clipping, projection) is shared out too, each thread making its
    /// triangles into its own memory, which the calling thread then bins in
    /// their order: the picture is the same on any number. 1 starts no
    /// threads, for a single-core target; 2 suits a dual-core
    /// microcontroller. At most kMaxThreads, which more is held to, with a
    /// warning. Software only.
    int threadCount = 1;
    static constexpr int kMaxThreads = 16;

    /// How many triangles the software rasteriser collects before it fills
    /// them: a frame with more is drawn in batches of this many, against one
    /// depth buffer for the whole screen, so any mesh draws in fixed memory.
    /// Each costs about 130 bytes, in PSRAM where the board has it. A frame
    /// within one batch fills tile by tile with no whole-screen depth buffer.
    /// Software only.
    int batchTriangles = 8192;

    /// A GPU backend may build the frame on the GPU when the display presents
    /// through one (deki-rendering's GLPresenter): the meshes then draw straight into
    /// the frame between layers of 2D, and the buffer is left transparent
    /// after a batch, holding only the 2D drawn since. Off, the backend writes
    /// its pixels into the buffer, which then holds the whole picture, as
    /// anything that reads the frame back afterwards needs.
    bool composeOnGpu = true;
    /// Samples a pixel of the frame built on the GPU (Mesh3DSettings's
    /// Anti-aliasing): 1 for none.
    int samples = 1;

    /// Samples a pixel in software, 1, 2 or 4, to smooth the stairs along
    /// edges and the shimmer of small texels: each tile is drawn that many
    /// times, a part of a pixel aside each time, and averaged, so the fill
    /// costs that many times over. A frame of more than one batch, and a
    /// framebuffer of RGB565 with alpha, take one.
    int softwareSamples = 1;

    /// The light of the lit shading models: the ambient, and up to kMaxLights
    /// lights. The default is a grey ambient and a sun from above, in front,
    /// to the left; Mesh3DPass sets the scene's. The ambient is `ambient` on
    /// what faces up and `ambientGround` on what faces down (AmbientAt).
    static constexpr int kMaxLights = 8;
    Deki::Vector3 ambient = Deki::Vector3(0.25f, 0.25f, 0.25f);
    Deki::Vector3 ambientGround = Deki::Vector3(0.25f, 0.25f, 0.25f);
    Light3D lights[kMaxLights];
    int lightCount = 1;

    /// Shadow maps, drawn only where the backend can (DrawsShadows).
    static constexpr int kMaxShadows = 2;
    ShadowMap shadows[kMaxShadows];
    int shadowCount = 0;
    /// shadows[1] is the far map of shadows[0]'s light, no light's own: read
    /// where a point is past shadows[0] (Mesh3DPass, in a wide world).
    bool farShadow = false;

    /// The scene's haze, and where the eye is, in the world, to measure it
    /// from. The GPU only; Mesh3DPass sets the scene's.
    Haze3D haze;
    Deki::Vector3 eye;

    /// The world to the camera's clip space. A GPU backend keeps it with the
    /// frame it hands the next one's shaders (uLastFrame). Mesh3DPass sets it.
    Deki::Mat4 toClip;

    /// The shade the scene's clouds cast on the directional lights' light.
    /// Mesh3DPass sets the scene's.
    CloudShade3D clouds;

    /// How wet the surfaces are and how much snow lies on them. The GPU
    /// only; Mesh3DPass sets the scene's.
    Weather3D weather;

    /// The frame's colour grade. The GPU only; Mesh3DPass sets the scene's.
    Grade3D grade;

    /// The scene's wind, which a GPU's shaders read as uWind: which way it
    /// blows (xy) and how far its air has moved (zw, Wind3D). Mesh3DPass
    /// sets the scene's.
    Wind3D wind;

    /// The height of the scene's water (MeshComponent's levelWater), which
    /// a GPU's shaders read as uWaterLevel; far below everything without
    /// any. Mesh3DPass sets the scene's.
    float waterLevel = -1e30f;

    RasterConfig()
    {
        lights[0].color = Deki::Vector3(0.75f, 0.75f, 0.75f);
        lights[0].direction = Deki::Vector3(-0.4f, -0.8f, -0.45f);
    }
};

struct RasterStats
{
    uint32_t meshesCulled = 0;      // skipped whole, their bounds being off-screen
    uint32_t submeshesCulled = 0;   // parts of a mesh skipped the same way
    uint32_t trianglesIn = 0;       // handed to DrawMesh
    uint32_t trianglesClipped = 0;  // survived near-clip and culling
    uint32_t trianglesBinned = 0;   // counted once per tile they touch
    uint32_t pixelsTested = 0;      // reached the depth test
    uint32_t pixelsWritten = 0;     // passed it and were shaded
    uint32_t batches = 0;           // fills of the frame: 1, or more for a frame past batchTriangles
    uint32_t trianglesDropped = 0;  // not drawn: the memory for another batch was not there
    // Where the frame's time went, in microseconds: transforming, lighting,
    // clipping and binning, and filling pixels (a batch filled mid-mesh is
    // fill). Software only.
    uint32_t geometryMicros = 0;
    uint32_t fillMicros = 0;

    void Reset() { *this = RasterStats{}; }
};

/// What a GPU backend drew for one frame of one picture: how much work the
/// meshes are for a GPU, by where it went. A triangle count is what tells a
/// small GPU's vertex work, which no frame time on a desktop shows. The
/// editor's mesh_stats tool reads the last of them (LastMeshStats).
struct MeshFrameStats
{
    int32_t width = 0;  // the picture's size, which tells the Play view's from the Scene view's
    int32_t height = 0;
    uint32_t draws = 0;  // into the frame: a material of a mesh each
    uint32_t triangles = 0;
    uint32_t mirrorDraws = 0;  // into the mirror image (BeginMirror)
    uint32_t mirrorTriangles = 0;
    uint32_t shadowDraws = 0;  // into the shadow maps; 0 in a frame that kept them
    uint32_t shadowTriangles = 0;
    uint32_t programs = 0;  // programs the frame's meshes drew with, counted at each change of one
};

/// Keeps `stats` as the last frame of a picture its size (Mesh3DPass, at
/// each frame's end).
DEKI_3D_API void NoteMeshStats(const MeshFrameStats& stats);
/// The last frame's stats of each picture size drawn lately, up to `room`
/// of them, the newest first. How many there are.
DEKI_3D_API int LastMeshStats(MeshFrameStats* out, int room);

/// One draw of a frame, timed on its own: a GPU backend draws it again into
/// a picture of its own, cleared, a few times, and takes off what the same
/// picture costs empty. A tile-based GPU (a handheld's Mali) shades a whole
/// picture's pixels after all its draws are in, so no timer round a draw in
/// the frame can tell its cost; drawn alone, it can. Alone, nothing in front
/// hides any of its pixels, so a draw that is mostly hidden in the frame
/// costs more here: the order of the draws is what to read, more than the
/// sum.
struct DrawTime
{
    std::string object;  // the name of the object whose mesh it is
    uint16_t part = 0;   // the mesh's part (Submesh3D) drawn
    uint32_t triangles = 0;
    float ms = 0.0f;
    bool mirror = false;     // drawn into the mirror image, at half the size
    bool ownShader = false;  // its material draws with a shader of its own
};

/// What one frame's draws cost, each on its own (DrawTime).
struct DrawTimes
{
    std::vector<DrawTime> draws;  // in the order they were drawn
    int32_t width = 0;            // the picture's size
    int32_t height = 0;
    int repeats = 0;      // times each draw was drawn to time it
    uint32_t serial = 0;  // one more for each frame timed
};

/// Has the next frame a GPU backend draws time each of its draws on its own
/// (DrawTime). It stalls that frame for as long as its draws take a few
/// times over. On a device whose profiler is on (DekiRendering::
/// RenderProfiler), one frame some seconds in is timed by itself.
DEKI_3D_API void RequestDrawTimes();
/// Whether a frame is wanted timed, and no longer: for the backend to start
/// one.
DEKI_3D_API bool TakeDrawTimesRequest();
/// Keeps a frame's draw times as the last, and writes them to the log, the
/// costliest first, with each object's together.
DEKI_3D_API void NoteDrawTimes(DrawTimes&& times);
/// The last frame timed; false before any.
DEKI_3D_API bool LastDrawTimes(DrawTimes& out);

class Mesh3DBackend
{
public:
    virtual ~Mesh3DBackend() = default;

    /// Targets a framebuffer and starts a batch. The buffer is not cleared:
    /// the caller owns the background, as in the 2D path, and the meshes draw
    /// over it with a depth buffer of their own.
    virtual void BeginFrame(uint8_t* buffer, int32_t width, int32_t height, Deki::ColorFormat format,
                            const RasterConfig& config) = 0;

    /// Draws one mesh, or queues it. `mvp` takes object space to clip space;
    /// `normalMatrix` takes object-space normals to world space and `model`
    /// positions to world space, read only by the lit shading models (a light
    /// that is near or far needs the world position). The materials need only
    /// live for the call.
    virtual void DrawMesh(const Mesh3D& mesh, const Material3D* materials, uint16_t materialCount,
                          const Deki::Mat4& mvp, const Deki::Mat4& normalMatrix,
                          const Deki::Mat4& model = Deki::Mat4::Identity()) = 0;

    /// Finishes the batch. Nothing need reach the framebuffer before this.
    virtual void EndFrame() = 0;

    /// Whether this backend draws shadows: the GPU's does, the software
    /// rasteriser does not.
    virtual bool DrawsShadows() const { return false; }

    /// Called before the casters of shadow map `slot`, with what they make
    /// it: `key` changes whenever the light's view or any caster does, 0 for
    /// a map that may change every frame. True when the map still holds
    /// what `key` says, drawn in an earlier frame: then nothing need be drawn
    /// into it. Otherwise it is made empty, ready for DrawShadowCaster.
    virtual bool KeepsShadowMap([[maybe_unused]] int slot, [[maybe_unused]] uint64_t key) { return false; }

    /// Draws `mesh` into shadow map `slot` of the batch's config, depth only:
    /// a shadow caster as its light sees it. Called after BeginFrame and before
    /// its first DrawMesh, for each caster and each map; the maps then hold
    /// for every batch of the frame. Each material's shader moves the vertices
    /// and its texture cuts holes, as when the mesh is drawn.
    virtual void DrawShadowCaster([[maybe_unused]] int slot, [[maybe_unused]] const Mesh3D& mesh,
                                  [[maybe_unused]] const Material3D* materials, [[maybe_unused]] uint16_t materialCount,
                                  [[maybe_unused]] const Deki::Mat4& model)
    {
    }

    /// What it drew since the last time this was asked, for the stats of a
    /// frame (MeshFrameStats, without the picture's size); nothing from a
    /// backend that does not count.
    virtual MeshFrameStats TakeStats() { return MeshFrameStats{}; }

    /// Whether this frame times each draw on its own (RequestDrawTimes):
    /// the pass then names what it draws (NameDraws). Asked after BeginFrame.
    virtual bool TimesDraws() const { return false; }
    /// Names the object whose meshes the draws from here on are, for the
    /// draw times.
    virtual void NameDraws([[maybe_unused]] const char* object) {}
    /// The draws this frame has timed so far, in the order drawn; null when
    /// it times none.
    virtual const std::vector<DrawTime>* DrawTimesSoFar() const { return nullptr; }

    /// Whether this backend draws a mirror image (BeginMirror): the GPU's
    /// does, the software rasteriser does not.
    virtual bool DrawsMirror() const { return false; }

    /// Starts the frame's mirror image: the scene as a level mirror shows
    /// it, at half the frame's size, which the frame's shaders then read
    /// (uMirror). Called after BeginFrame and the shadow maps and before the
    /// first DrawMesh of the frame itself; every DrawMesh up to EndMirror
    /// goes into it, its `mvp` through the mirrored camera. `eye` is where
    /// that camera is: the frame's, mirrored.
    virtual void BeginMirror([[maybe_unused]] const Deki::Vector3& eye) {}
    virtual void EndMirror() {}

    /// Whether this backend keeps a reflection probe (BeginProbeFace): the
    /// GPU's does.
    virtual bool DrawsProbe() const { return false; }
    /// Starts drawing view `face` of the reflection probe, from `eye`: 0 +X,
    /// 1 -X, 2 +Z, 3 -Z, 4 +Y (up), each kProbeFace square, 90 degrees
    /// across (the shaders' ProbeAt). Called after BeginFrame and before the
    /// frame's first DrawMesh; every DrawMesh up to EndProbeFace goes into it.
    virtual void BeginProbeFace([[maybe_unused]] int face, [[maybe_unused]] const Deki::Vector3& eye) {}
    virtual void EndProbeFace() {}
    /// Where the probe was taken from, for the frame's shaders; `ready` once
    /// every face has been drawn.
    virtual void SetProbePlace([[maybe_unused]] const Deki::Vector3& place, [[maybe_unused]] bool ready) {}
    /// A probe face's side, in pixels.
    static constexpr int kProbeFace = 256;
    /// Its faces: the four round and the one up.
    static constexpr int kProbeFaces = 5;

    /// Whether the batch's meshes reach the frame through the buffer: the
    /// software rasteriser's do, and a GPU backend's that it reads back. A
    /// GPU backend drawing straight into a frame the display builds on the
    /// GPU writes none. Asked after EndFrame; where the 2D is drawn on the
    /// GPU too (QuadBlit::BlitSink), what a batch wrote is composed over that
    /// frame in its place. The default is yes.
    virtual bool WritesBuffer() const { return true; }

    /// For the editor's Frame Debugger: the picture the batch draws into, as
    /// it is now, RGBA8, rows packed, top row first. False for a backend that
    /// draws straight into the frame (the software rasteriser), whose drawing
    /// shows in the frame itself.
    virtual bool ReadTarget([[maybe_unused]] std::vector<uint8_t>& rgba, [[maybe_unused]] int32_t& width,
                            [[maybe_unused]] int32_t& height)
    {
        return false;
    }
};

#ifdef DEKI_CAPABILITY_OPENGL
/// A GPU backend (GLMesh3DBackend.cpp), or null when the GPU cannot be used
/// here (no driver, no context): the pass then draws in software. Only
/// DestroyGpuBackend may delete what this makes. At the end of the program,
/// or when the editor unloads the package, the backends still alive go
/// first, and DestroyGpuBackend on one of them does nothing.
DEKI_3D_API Mesh3DBackend* CreateGpuBackend();
DEKI_3D_API void DestroyGpuBackend(Mesh3DBackend* backend);
/// For the log: "OpenGL 3.3" or "OpenGL ES 3.0".
DEKI_3D_API const char* GpuBackendName();
#endif

/// The software rasteriser, for another package to draw with by hand: a
/// picture of a mesh taken in the editor, say. Only DestroySoftwareBackend
/// may delete what this makes.
DEKI_3D_API Mesh3DBackend* CreateSoftwareBackend();
DEKI_3D_API void DestroySoftwareBackend(Mesh3DBackend* backend);

/// A fresh, never-zero Mesh3D or Texture3D revision, for whoever builds one
/// over new data. A GPU backend keeps uploads by revision.
DEKI_3D_API uint32_t NextRevision();

}  // namespace Deki3D

#pragma once

// Tiled software triangle rasteriser.
//
// Draws into whatever framebuffer it is handed and uses only the engine's
// maths types and colour format enum, so it can be benchmarked and unit
// tested without a scene, a camera or an asset.
//
// How a frame works:
//   BeginFrame  target, size, format, configuration
//   DrawMesh    per mesh: transform, near-clip, project, bin into tiles; a
//               large part shared out between the threads, binned in order
//   EndFrame    per tile: clear its depth, fill the triangles binned to it
//
// Binning first and filling per tile keeps the depth buffer small. A
// full-screen 16-bit depth buffer at 320x240 is 150 KB, which a plain ESP32
// cannot spare; one 32x32 tile is 2 KB, reused across the frame. On a desktop
// the tile's depth and colour working set stays inside L1.
//
// A frame of more than RasterConfig::batchTriangles is filled in batches, so
// a mesh of any size draws in fixed memory: when the batch is full its tiles
// are filled and binning starts again. Later batches must depth-test against
// earlier ones, so from the first such fill the frame uses one depth buffer
// for the whole screen, in PSRAM where the board has it. The triangles and
// tile lists are there too (RegionArray): a std::vector would take a board's
// small internal heap, and abort it when that is full.
//
// Float does the per-vertex work: transform, clipping, projection, and the
// perspective divide at span endpoints. Fixed point does the per-pixel work:
// edge functions, depth, and attribute stepping. That suits a span loop on
// any hardware, and chips without an FPU pay float emulation only at vertex
// rate.

#include <deki/Engine.h>  // Deki::ColorFormat
#include <deki/Vector.h>
#include <deki/providers/Memory.h>

#include "Mesh3D.h"
#include "Mesh3DBackend.h"  // RasterConfig, RasterStats

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace Deki3D
{

class Raster3D : public Mesh3DBackend
{
public:
    Raster3D() = default;
    ~Raster3D() override;

    // Non-copyable: it owns worker threads.
    Raster3D(const Raster3D&) = delete;
    Raster3D& operator=(const Raster3D&) = delete;

    /// Targets a framebuffer and starts collecting geometry. The buffer is
    /// not cleared: the caller owns the background, as in the 2D path.
    void BeginFrame(uint8_t* buffer, int32_t width, int32_t height, Deki::ColorFormat format,
                    const RasterConfig& config) override;

    /// Transforms, clips and bins one mesh. `mvp` takes object space to clip
    /// space; `normalMatrix` normals and `model` positions to world space,
    /// read only by the lit shading models. A mesh is lit by the
    /// kLightsPerMesh lights that reach it most.
    void DrawMesh(const Mesh3D& mesh, const Material3D* materials, uint16_t materialCount, const Deki::Mat4& mvp,
                  const Deki::Mat4& normalMatrix, const Deki::Mat4& model = Deki::Mat4::Identity()) override;

    static constexpr int kLightsPerMesh = 4;

    /// The most memory a frame at `width` x `height` takes beyond the meshes
    /// themselves: a full batch of triangles, their tile lists, the
    /// whole-screen depth buffer of a frame past one batch, and each fill
    /// thread's tile depth. What a board's build counts for its 3D.
    static size_t WorkingBytes(int32_t width, int32_t height, const RasterConfig& config);

    /// Fills every tile. Nothing reaches the framebuffer before this, but in a
    /// frame of more than one batch, which fills its earlier batches as
    /// DrawMesh fills them up.
    void EndFrame() override;

    /// The frame's clear, one pixel of its format, for the frame's first fill
    /// to draw under its triangles, tile by tile, tiles without a triangle
    /// included: the caller then makes no clear of its own
    /// (QuadBlit::TakePendingClear). Set after BeginFrame, before anything is
    /// filled.
    void SetBackground(const uint8_t* pixel);

    /// For a frame drawn strip by strip: begun with a null buffer, its meshes
    /// drawn once, then filled a strip at a time, in place of EndFrame, which
    /// does nothing then. `buffer` holds rows [top, top + rows) of the frame,
    /// each a whole row. The triangles are kept, so every strip is filled
    /// from them; SetBackground is for the next strip alone. Quickest where a
    /// strip is whole rows of tiles. With `part`, in the strip's own pixels
    /// and not empty, nothing outside it is written. With `ahead`, a worker
    /// that finds no tile left goes on with the strip after this one while
    /// the caller finishes this one, instead of waiting for it: that strip
    /// must be the next FillStrip's, over the background this one had.
    struct Strip
    {
        uint8_t* buffer = nullptr;
        int32_t top = 0;
        int32_t rows = 0;
        Deki::Rect part = {};
    };
    struct StripAhead
    {
        /// The next strip, asked for once, when no thread has more than a tile
        /// of this one left, by whichever thread that is; false when there is
        /// none.
        bool (*take)(void* user, Strip& next);
        void* user;
    };
    void FillStrip(uint8_t* buffer, int32_t top, int32_t rows, const Deki::Rect& part = {},
                   const StripAhead* ahead = nullptr);
    /// Waits for a strip begun ahead that no FillStrip came for.
    void EndAhead();
    /// Whether the frame had more triangles than fit in one batch: drawn
    /// strip by strip, the rest of them are not in it.
    bool Overflowed() const { return m_FrameFull; }

    const RasterStats& Stats() const { return m_Stats; }
    const RasterConfig& Config() const { return m_Config; }

private:
    // A vertex after projection, in screen pixels, with the attributes the
    // span loop interpolates. Perspective correction uses uOverW, vOverW and
    // invW because they are linear in screen space; u and v are not.
    struct ScreenVertex
    {
        float x, y;
        float invW;
        float z;  // normalised device z in [-1, 1]
        float uOverW, vOverW;
        uint32_t color;
        float lightR, lightG, lightB;
    };

    // A binned triangle's corner: what the fill interpolates.
    struct TriVertex
    {
        float x, y;
        float invW;
        float z;
        float uOverW, vOverW;
    };
    // A triangle as binned. Its colour and light are its first corner's, the
    // only ones the fill reads, so they are kept once: 92 bytes, not 124,
    // written to PSRAM once a triangle and read back once a tile.
    /// What FillPrepared draws a tile's part of: a piece FillQuick would take
    /// whose texture steps evenly, worked out once instead of in every tile
    /// it touches.
    struct Prepared
    {
        // Its corners in 28.4, in the order that goes down its right side.
        int16_t x[4], y[4];
        // From each corner to the next, across for each row down, in 16.16.
        int32_t step[4];
        // At the middle of the screen's first pixel, one across and one down.
        // Fixed point, turning over freely.
        uint32_t z, zX, zY;
        uint32_t u, uX, uY;
        uint32_t v, vX, vY;
    };

    struct RasterTri
    {
        union
        {
            TriVertex v[3];
            Prepared ready;
        };
        uint32_t color;
        float lightR, lightG, lightB;
        // An index into m_Materials, not a pointer to the caller's material:
        // filling waits until EndFrame, when the caller's stack copy is gone.
        uint16_t materialIndex;
        // Drawn without perspective (RasterConfig::linearError): uOverW and
        // vOverW are u and v themselves.
        bool linear;
        // Four corners: the last one lies between v[1] and v[2], across from
        // v[0], and has what the other three say is there. Only for one that
        // FillQuick takes, so linear too.
        bool four = false;
        // `ready` instead of `v`, from its corner `top` to its corner
        // `bottom`.
        bool prepared = false;
        uint8_t top, bottom;
        float x3, y3;
    };

    // Clip space, before the divide. Sutherland-Hodgman against the near
    // plane works here because that plane is z + w = 0.
    struct ClipVertex
    {
        float x, y, z, w;
        float u, v;
        uint32_t color;
        // Set by the lighting, for the corners a triangle's light comes from.
        float lightR = 0.0f, lightG = 0.0f, lightB = 0.0f;
    };

    /// A growing array in Memory::External, which on a board without PSRAM
    /// is internal RAM: Reserve says when it cannot grow, where a std::vector
    /// would abort the board. For trivially copyable T. Its capacity is kept
    /// from frame to frame.
    template <typename T>
    class RegionArray
    {
    public:
        RegionArray() = default;
        RegionArray(const RegionArray&) = delete;
        RegionArray& operator=(const RegionArray&) = delete;
        RegionArray(RegionArray&& other) noexcept { *this = std::move(other); }
        RegionArray& operator=(RegionArray&& other) noexcept
        {
            if (this != &other)
            {
                Release();
                m_Data = other.m_Data;
                m_Count = other.m_Count;
                m_Capacity = other.m_Capacity;
                other.m_Data = nullptr;
                other.m_Count = other.m_Capacity = 0;
            }
            return *this;
        }
        ~RegionArray() { Release(); }

        /// Room for `count` in all, growing to at least twice the capacity.
        bool Reserve(size_t count)
        {
            if (count <= m_Capacity)
            {
                return true;
            }
            size_t capacity = m_Capacity < 16 ? 16 : m_Capacity * 2;
            if (capacity < count)
            {
                capacity = count;
            }
            T* data = Deki::Memory::AllocateArray<T>(capacity, Deki::Memory::External);
            if (!data)
            {
                return false;
            }
            const size_t kept = m_Count;
            if (kept > 0)
            {
                std::memcpy(data, m_Data, kept * sizeof(T));
            }
            Release();  // which empties it: the count is set again below
            m_Data = data;
            m_Count = kept;
            m_Capacity = capacity;
            return true;
        }
        /// After Reserve made the room.
        void PushReserved(const T& value) { m_Data[m_Count++] = value; }
        void Clear() { m_Count = 0; }
        size_t Size() const { return m_Count; }
        bool Empty() const { return m_Count == 0; }
        const T& operator[](size_t i) const { return m_Data[i]; }
        const T* begin() const { return m_Data; }
        const T* end() const { return m_Data + m_Count; }

    private:
        void Release()
        {
            if (m_Data)
            {
                Deki::Memory::Free(m_Data);
            }
            m_Data = nullptr;
            m_Count = 0;
            m_Capacity = 0;
        }
        T* m_Data = nullptr;
        size_t m_Count = 0;
        size_t m_Capacity = 0;
    };

    /// `c` in screen pixels, with its attributes.
    ScreenVertex Project(const ClipVertex& c) const;

    // The vertices DrawMesh transformed most recently, by index: a vertex is
    // shared by about six triangles, and neighbouring triangles mostly come
    // close together, so most corners are found here rather than read from
    // the mesh (PSRAM on a board) and transformed again. Lit only when a
    // front-facing triangle needs it. Emptied at each submesh, whose
    // material decides the lighting.
    struct CachedVertex
    {
        uint32_t index = UINT32_MAX;
        bool lit = false;
        // In front of the near plane, so a triangle of three such corners
        // needs no clip and takes `screen`, its projection, as it is.
        bool inFront = false;
        ClipVertex clip;
        ScreenVertex screen;     // its colour and light are the clip's, set when it is emitted
        Deki::Vector3 position;  // object space, for the lighting
        Deki::Vector3 normal;
    };
    static constexpr int kVertexCacheSize = 128;  // a power of two

    // The tiles a triangle touches, inclusive.
    struct TileRect
    {
        int16_t x0, x1, y0, y1;
    };

    // A thread's share of the geometry. Lane 0 is the calling thread's and
    // also holds every triangle binned as it is made; lane k > 0 is worker
    // k - 1's. A tile list entry names the lane of its triangle in its top
    // bits (Entry, TriAt).
    struct GeometryLane
    {
        std::vector<CachedVertex> cache;
        RegionArray<RasterTri> tris;
        // While staging, the triangles it makes wait here, and in `tris`
        // from `stagedFrom`, for the calling thread to bin them in order.
        bool staging = false;
        size_t stagedFrom = 0;
        RegionArray<TileRect> rects;
        uint32_t trianglesClipped = 0;
        void EmptyCache();
    };
    std::vector<GeometryLane> m_Lanes;
    static constexpr int kLaneShift = 28;
    static constexpr uint32_t kIndexMask = (1u << kLaneShift) - 1;
    static_assert(RasterConfig::kMaxThreads <= (1 << (32 - kLaneShift)), "every lane must fit an entry's top bits");
    static uint32_t Entry(int lane, size_t index)
    {
        return (static_cast<uint32_t>(lane) << kLaneShift) | static_cast<uint32_t>(index);
    }
    const RasterTri& TriAt(uint32_t entry) const { return m_Lanes[entry >> kLaneShift].tris[entry & kIndexMask]; }
    // Triangles binned since the last fill, against batchTriangles.
    size_t m_BatchCount = 0;

    // One submesh as DrawMesh draws it: what every lane reads, and nothing
    // any lane writes.
    struct MeshPart
    {
        const Mesh3D* mesh;
        const Deki::Mat4* mvp;
        const Deki::Mat4* normalMatrix;
        const Deki::Mat4* model;
        Deki::Vector3 ambient;
        Deki::Vector3 ambientGround;
        uint32_t firstIndex;
        uint16_t materialIndex;
        ShadingModel shading;
        bool cullBack;
        bool vertexLit;
        // Whether two triangles that make one flat face may be drawn as one
        // (RasterTri::four).
        bool joins;
        /// Its triangles are worked out for FillPrepared.
        bool prepares;
        // The eye in the mesh's own space times a scale, and the scale: 0 for
        // one that looks along a direction. A triangle that faces away is
        // told by it before its corners are worked out.
        Deki::Vector3 eye;
        float eyeScale;
    };
    /// Triangles [first, end) of the part, numbered from its first index,
    /// into `lane`.
    void ShadeTriangles(const MeshPart& part, uint32_t first, uint32_t end, GeometryLane& lane);
    /// The blocks in m_ShadeBlocks across every lane, then binned in their
    /// order; false, with nothing done, when the lanes' memory cannot be had.
    bool ShadeInLanes();
    /// The calling thread's (0) or a worker's share of ShadeInLanes.
    void ShadeLane(int lane);
    // A mesh's triangles are shared between the threads only from this many:
    // waking them costs tens of microseconds, about what a few dozen
    // triangles take.
    static constexpr uint32_t kParallelTriangles = 96;
    // At most this many in a block (on a T-Deck 256 is as fast as any), and
    // where a mesh allows it, a few blocks for each lane, so that none waits
    // long for another.
    static constexpr uint32_t kGeometryBlock = 256;
    static constexpr uint32_t kBlocksPerLane = 4;
    // DrawMesh's parts in view, and how many triangles each has.
    struct PartInView
    {
        MeshPart part;
        uint32_t triangles;
    };
    std::vector<PartInView> m_PartsInView;
    // ShadeInLanes' work, as the lanes read it. Block b is lane b % lanes',
    // which says from where to where in its triangles it put it.
    struct ShadeBlock
    {
        uint32_t part;
        uint32_t first, end;
        uint32_t from, to;
    };
    std::vector<ShadeBlock> m_ShadeBlocks;

    void EmitTriangle(const ClipVertex& a, const ClipVertex& b, const ClipVertex& c, uint16_t materialIndex,
                      GeometryLane& lane);
    void ProjectAndBin(const ClipVertex* poly, int count, uint16_t materialIndex, GeometryLane& lane);
    /// A triangle of three cached corners, with the clip vertices that carry
    /// their light: projected from the cache when no corner is behind the
    /// near plane, and clipped first otherwise.
    /// With `next`, the corners of the triangle after it: true when they were
    /// kept as one.
    bool EmitCorners(const CachedVertex* const corner[3], const ClipVertex& a, const ClipVertex& b, const ClipVertex& c,
                     const MeshPart& part, const uint32_t indices[3], const uint32_t* next, GeometryLane& lane);
    /// A vertex of the part, projected, from the lane's cache or into it.
    const CachedVertex& Corner(const MeshPart& part, uint32_t index, GeometryLane& lane) const;
    /// `tri` and the one after it as one, when that has the corners
    /// `indices`, shares two of them and lies as flat: true when they were
    /// joined, and the second is done with.
    bool Join(RasterTri& tri, const CachedVertex* const corner[3], const uint32_t indices[3], const MeshPart& part,
              const uint32_t next[3], GeometryLane& lane);
    /// The last step of a triangle that faces the camera or is double-sided,
    /// its corners set: into its tiles, or a staging lane.
    void Keep(RasterTri& tri, GeometryLane& lane, bool prepare = false);
    /// Fans a projected polygon into triangles and bins the ones that face
    /// the camera, or are double-sided, or stages them in a staging lane.
    void BinFan(ScreenVertex* sv, int count, uint16_t materialIndex, GeometryLane& lane);
    /// False for a triangle wholly off the screen.
    /// Marks a triangle that perspective would not change much
    /// (RasterConfig::linearError), and undoes the divide of its u and v.
    /// `u` and `v`: the corners' own where the caller has them, or null.
    void MakeLinear(RasterTri& tri, const Material3D& material, const float* u = nullptr,
                    const float* v = nullptr) const;
    bool TilesOf(const RasterTri& tri, TileRect& rect) const;
    void Bin(RasterTri& tri, bool prepare = false);
    /// A staged triangle into its tiles, as Bin puts one.
    void BinStaged(int lane, size_t index);
    /// Room in the batch, and in each tile list the rect covers, for one more
    /// triangle; `withTri` also for its record in lane 0.
    bool Room(const TileRect& rect, bool withTri);
    void PushEntries(uint32_t entry, const TileRect& rect);
    /// What tiles are filled into: the frame, or a strip of it. There are two,
    /// for a strip begun while the one before is finished.
    struct Fill
    {
        // Where the frame's first row is, or would be above a strip.
        uint8_t* buffer = nullptr;
        // The rows and columns being filled: all of the frame's, or a strip's.
        int rowFirst = 0, rowEnd = 0;
        int columnFirst = 0, columnEnd = 0;
        // Over m_Background, rather than what the buffer holds.
        bool hasBackground = false;
        // Its tiles, row by row from the one its first pixel is in, and the
        // next to fill, taken by whichever thread is free.
        int tileX = 0, tileY = 0, tilesAcross = 1;
        int tileEnd = 0;
        std::atomic<int> nextTile{ 0 };
        // What gives the strip after it, until a thread has asked.
        std::atomic<const StripAhead*> ahead{ nullptr };
        // Under m_WorkMutex: whether workers may join, and how many are in it.
        bool open = false;
        int inside = 0;
    };
    /// Fills tiles, each the next no thread has taken, until none is left,
    /// using `thread`'s scratch depth buffer and adding to `stats`. Both are
    /// per thread, which makes concurrent calls safe.
    /// Whichever comes to where the others may be on their last tile asks
    /// what comes next, so none waits for it.
    void FillTiles(Fill& fill, int thread, RasterStats& stats);
    /// Opens the strip `ahead` gives over the same background as `fill`.
    void BeginAhead(const Fill& fill, const StripAhead& ahead);
    void FillTile(const Fill& fill, int tileX, int tileY, int thread, RasterStats& stats);
    /// Where a tile's pixels go: the frame itself, or a tile of colour that
    /// is averaged into it (RasterConfig::softwareSamples). `colour` is the
    /// pixel (tileOriginX, tileOriginY), rows `colourStride` bytes apart;
    /// `depth` its depth, rows `depthStride` apart: the tile's scratch
    /// buffer, or the frame's.
    struct TileTarget
    {
        uint8_t* colour;
        ptrdiff_t colourStride;
        uint16_t* depth;
        int depthStride;
        // The first pixel and row it holds; as a checkerboard, the first of
        // every other pixel (FromCheckerboard's rows).
        int originX, originY;
        // The tile it is of, whole.
        int tileX, tileY;
        // As m_BytesPerPixel, but a word for an RGB888 pixel of a
        // checkerboard.
        int pixelBytes;
        bool checkerboard = false;
    };
    /// FillTriangleInTile for most of a detailed model in 24-bit colour:
    /// a palette888 texture in blocks, unlit and without holes, whose
    /// perspective may be out by RasterConfig::linearError, or one with four
    /// corners. False, with
    /// nothing said of it yet, for a triangle that is none of that or too
    /// large for it.
    /// Works out tri.ready, over tri.v. False, leaving it as it was, when it
    /// lies too far out for its numbers.
    bool Prepare(RasterTri& tri) const;
    /// RasterConfig::smoothEdges, for one triangle of a tile where all are
    /// drawn already.
    void SmoothEdges(const RasterTri& tri, int maxX, int maxY, const TileTarget& target) const;
    void FillPrepared(const RasterTri& tri, int maxX, int maxY, const TileTarget& target, RasterStats& stats);
    static bool TakesQuick(const Material3D& material, const RasterConfig& config, Deki::ColorFormat format);
    bool FillQuick(const RasterTri& tri, int maxX, int maxY, const TileTarget& target, float shiftX, float shiftY,
                   RasterStats& stats);
    /// `maxX` and `maxY`: the last pixel and row of `target`, counted as its
    /// first are. `shiftX` and `shiftY`: how far a sample's picture is moved,
    /// in pixels.
    void FillTriangleInTile(const RasterTri& tri, int maxX, int maxY, const TileTarget& target, float shiftX,
                            float shiftY, RasterStats& stats);
    Fill m_Fills[2];
    // The one being finished; the other is the one ahead, while it is open.
    int m_FillNow = 0;
    /// A strip's place in the frame into `fill`: false when nothing of it is
    /// on the screen.
    bool PlaceStrip(const Strip& strip, Fill& fill) const;
    /// Lets the workers into a fill whose place is set.
    void OpenFill(Fill& fill);
    /// The calling thread's share of an open fill, and then the wait for the
    /// workers' last tiles.
    void FinishFill(Fill& fill, const StripAhead* ahead);
    /// Fills the whole frame from the triangles binned so far.
    void FillAll();
    /// Fills the batch so far and empties it, keeping the frame's depth: false
    /// when the whole-screen depth buffer cannot be had, and the frame stops
    /// taking triangles.
    bool FlushBatch();

    uint8_t* m_Buffer = nullptr;
    // SetBackground's pixel, until the fill that writes it.
    bool m_HasBackground = false;
    uint8_t m_Background[4] = {};
    void FillBackground(const TileTarget& target, int maxX, int maxY);
    /// Samples a pixel in this fill (RasterConfig::softwareSamples).
    int SamplesNow() const;
    /// How many of its pixels this fill draws (RasterConfig::pixels).
    Mesh3DPixels PixelsNow() const;
    /// FillTile where half or a quarter of the pixels are drawn: the tile's
    /// place in the frame, whose pixel (originX, originY) is at `to`.
    void FillFewer(const RegionArray<uint32_t>& bin, TileTarget& target, bool hasBackground, int originX, int originY,
                   int maxX, int maxY, int thread, RasterStats& stats);
    /// The samples' tiles averaged into the frame at `frame`.
    void Resolve(const uint8_t* samples, int count, uint8_t* frame, int originX, int originY, int maxX, int maxY);
    int32_t m_Width = 0;
    int32_t m_Height = 0;
    // A quarter of the pixels drawn: triangles, and the tiles they are binned
    // in, are of a picture half as wide and tall. 1 then and 0 otherwise, to
    // shift by.
    int m_Shrink = 0;
    Deki::ColorFormat m_Format = Deki::ColorFormat::RGB565;
    size_t m_BytesPerPixel = 2;  // of m_Format
    RasterConfig m_Config;       // its lights' directions normalised
    // The lights of the mesh DrawMesh is on: the frame's that reach it most.
    Light3D m_MeshLights[kLightsPerMesh];
    int m_MeshLightCount = 0;
    void PickLights(const Mesh3D& mesh, const Deki::Mat4& model);

    int m_TileWidth = 0;
    int m_TilesX = 0;
    int m_TilesY = 0;

    // Materials copied from each DrawMesh call, so a caller's materials need
    // only live for the call.
    std::vector<Material3D> m_Materials;
    std::vector<RegionArray<uint32_t>> m_Bins;  // one list of triangle entries per tile

    // The frame's depth once it is filled in batches: width x height, kept
    // allocated for the next such frame. m_FrameDepthActive says this frame
    // uses it.
    uint16_t* m_FrameDepth = nullptr;
    size_t m_FrameDepthCells = 0;
    bool m_FrameDepthActive = false;
    // Set when another batch could not be had: the rest of the frame's
    // triangles are counted as dropped, and said once.
    bool m_FrameFull = false;
    bool m_DropReported = false;
    // One scratch depth buffer per fill thread, reused for every tile that
    // thread takes: 2 KB at a 32-pixel tile, against 150 KB for full screen.
    struct TileScratch
    {
        TileScratch() = default;
        TileScratch(TileScratch&& other) noexcept { *this = std::move(other); }
        TileScratch& operator=(TileScratch&& other) noexcept
        {
            std::swap(block, other.block);
            std::swap(data, other.data);
            std::swap(held, other.held);
            return *this;
        }
        ~TileScratch() { Free(); }
        /// Room for `bytes` at a multiple of 16, what it held gone if it grew.
        void Hold(size_t bytes);
        void Free();
        void* block = nullptr;
        uint8_t* data = nullptr;
        size_t held = 0;
    };
    std::vector<TileScratch> m_TileDepth;
    // Each thread's tiles of colour, one a sample, one after the other.
    std::vector<TileScratch> m_TileColour;

    RasterStats m_Stats;

    // --- the workers -------------------------------------------------------
    //
    // Created once and parked on a condition variable between frames.
    // Creating a thread costs tens of microseconds, more than the whole fill
    // of a 320x240 frame, so spawning per frame is slower than one thread.
    //
    // Workers fill tiles (FillTiles), each tile writing only its own
    // framebuffer pixels and its own scratch depth buffer, or shade triangles
    // (ShadeLane), each lane writing only its own lane, into memory the
    // calling thread reserved first: neither needs locking. The lock is for
    // handing out the work and learning when it is finished.
    void StartWorkers(int count);
    void StopWorkers();
    void WorkerLoop(int index);
    /// Runs ShadeLane on every worker and the calling thread, and waits for
    /// all.
    void RunLanes();
    /// The open fill a worker should join, or null. Under m_WorkMutex.
    Fill* FillWithTiles();

    std::vector<std::thread> m_Workers;
    std::mutex m_WorkMutex;
    std::condition_variable m_WorkReady;
    std::condition_variable m_WorkDone;
    // What the workers counted, until the calling thread adds it to m_Stats.
    // Under m_WorkMutex.
    RasterStats m_WorkerStats;
    // Its lane to shade: one flag per worker, raised by the issuing side and lowered only by its
    // own worker. Must not become a frame counter: a worker created while
    // frames run would need a starting value, and any value races with the
    // next frame.
    std::vector<char> m_WorkerHasWork;
    int m_WorkersBusy = 0;
    bool m_StopWorkers = false;
};

}  // namespace Deki3D

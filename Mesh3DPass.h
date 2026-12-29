#pragma once

#include "Deki3DAPI.h"
#include "Raster3D.h"

#include "deki-rendering/DekiRenderer.h"  // NextStrip
#include "deki-rendering/RenderPass.h"

// The camera the renderer draws through.
namespace DekiRendering
{
class CameraComponent;
class ShaderAsset;
}  // namespace DekiRendering
namespace Deki3D
{
class MeshComponent;

/// Draws every MeshComponent the renderer hands it, into the same framebuffer
/// the 2D content uses.
///
/// A pass, not a renderer: the engine holds exactly one renderer, chosen in
/// project settings, so a separate 3D renderer would rule out 2D. As a pass, a
/// mesh is one more item in the renderer's sort. It draws at its sorting
/// position, 2D interface composites on top, and the camera and clipping keep
/// working.
///
/// Nothing reaches the framebuffer until the tiles are filled, which lets the
/// depth buffer be one tile instead of one screen. So the pass batches
/// consecutive mesh objects and flushes them in PreExecute just before the
/// next 2D object draws. Consecutive meshes share one depth buffer and resolve
/// against each other; a 2D object between two meshes splits them into two
/// batches, as its sorting order asks.
class DEKI_3D_API Mesh3DPass : public DekiRendering::RenderPass
{
public:
    static constexpr const char* kRegistryName = "mesh3d";

    const char* Name() const override { return "3D meshes"; }

    uint32_t HookMask() const override
    {
        return DekiRendering::RenderPassHooks::BeginFrame | DekiRendering::RenderPassHooks::PreExecute |
               DekiRendering::RenderPassHooks::Execute | DekiRendering::RenderPassHooks::EndFrame;
    }

    /// It draws objects with a Mesh; the others only tell it that 2D is next
    /// (PreExecute).
    bool WantsObject(Deki::Object* obj) const override;

    Mesh3DPass() = default;
    ~Mesh3DPass() override;
    Mesh3DPass(const Mesh3DPass&) = delete;
    Mesh3DPass& operator=(const Mesh3DPass&) = delete;

    void BeginFrame(DekiRendering::RenderContext& ctx) override;
    void PreExecute(Deki::Object* obj, DekiRendering::RenderContext& ctx) override;
    void Execute(Deki::Object* obj, DekiRendering::RenderContext& ctx) override;
    void EndFrame(DekiRendering::RenderContext& ctx) override;

    /// It writes into the buffer only when a batch of meshes is filled, and
    /// says so itself, before (QuadBlit::BeforeWriting, or the software
    /// rasteriser takes the frame's clear and draws it under each tile) and
    /// after (NoteWritten), and only if its backend writes
    /// there: the GPU's, drawing into the display's frame, does not.
    bool WritesBuffer() const override { return false; }

    /// In software it draws in strips: the meshes are transformed and their
    /// triangles kept in the frame's first strip, and each strip is filled
    /// from them, in the fast memory strips are drawn in. A frame of more
    /// than one batch (a 2D object between meshes, or more triangles than
    /// Mesh3DSettings holds) cannot be drawn so, and whole frames are from
    /// then on, until another scene.
    bool DrawsInStrips(Deki::Scene* scene) const override;
    /// Not in software, which writes the pixels itself.
    bool DrawsInBlits(Deki::Scene* scene) const override;
    /// While there is no mesh in the scene: then it draws nothing.
    bool DrawsOnlyInBlits(Deki::Scene* scene) const override;

    /// Drawing in strips, it tells where a mesh was and is once any mesh,
    /// light or the camera changed since the last frame (a mesh's bounds on
    /// the screen, row by row), and fills only the part asked for: a 3D
    /// picture that stands still is then not drawn again, but for where 2D
    /// over it changed, and one that moves leaves what is around it. A mesh made in code is told by its revision
    /// (Mesh3D::revision); one without is taken to change every frame.
    bool ReportsChanges() const override { return m_Strips; }
    /// Also after a frame without a mesh, which left nothing of it to keep to
    /// a part.
    bool DrawsParts() const override { return m_Strips || !m_HadMesh; }
    void AddChanges(Deki::Object* obj, const DekiRendering::RenderContext& ctx,
                    DekiRendering::DirtyRegion& changed) override;
    void FinishChanges(const DekiRendering::RenderContext& ctx, DekiRendering::DirtyRegion& changed) override;

private:
    // What the frame being looked at (contentFrame m_MeasuredFrame) is made
    // of, as one number, and what m_Raster's triangles were made of; 0 for
    // what may change every frame.
    uint64_t m_Measured = 0;
    uint64_t m_Kept = 0;
    uint32_t m_MeasuredFrame = 0;
    bool m_KeptActive = false;
    // Where the meshes lie in each kSpanRows rows of the screen, left to
    // right, in the frame being looked at and in the last one drawn: the
    // columns that change once anything does. Empty where it is not known.
    struct Span
    {
        int32_t left, right;
    };
    static constexpr int kSpanRows = 8;
    std::vector<Span> m_Spans, m_LastSpans;
    Deki::Mat4 m_MeasuredToClip;
    /// Adds where a box lies on the screen to m_Spans, or empties them when
    /// it cannot be told: part of it is behind the eye.
    void AddSpans(const Deki::Vector3& boxMin, const Deki::Vector3& boxMax, const Deki::Mat4& toClip, int32_t width,
                  int32_t height);
    // The part of the strip to fill, in its own pixels; empty for all of it.
    Deki::Rect m_StripPart = {};
    /// Whether `scene`'s meshes are drawn by the software rasteriser, known
    /// before the frame starts.
    bool InSoftware(const Deki::Scene* scene) const;
    /// The frame's clear, taken as the colour under the next fill's
    /// triangles, or made now.
    void TakeClear();
    // Drawing strip by strip: which rows the strip has (m_Buffer holds only
    // them), whether it is a later one of a frame whose triangles are kept,
    // and whether its batch is filled.
    bool m_Strips = false;
    // A mesh was drawn in the last frame.
    bool m_HadMesh = false;
    bool m_LaterStrip = false;
    bool m_StripFilled = false;
    // This strip starts from the clear alone, which the raster draws.
    bool m_TookClear = false;
    int32_t m_StripTop = 0;
    int32_t m_StripRows = 0;
    // The frame (RenderContext::contentFrame) whose triangles m_Raster holds,
    // and whether it has a 3D camera.
    uint32_t m_StripFrame = 0;
    bool m_StripFrameActive = false;
    // The scene whose frames do not fit in one batch, by its serial, 0 for none.
    void NoStrips(const char* why);
    uint32_t m_WholeSceneSerial = 0;
    uint32_t m_SceneSerial = 0;

    /// Fills the tiles for everything binned so far and starts a fresh batch.
    void Flush(const DekiRendering::NextStrip* next = nullptr);
    /// Ends the batch, telling a GPU drawing the 2D what it wrote.
    /// `next`: the strip after this one (RenderContext::next), or null.
    void EndBatch(const DekiRendering::NextStrip* next = nullptr);
    /// Draws the batch's ground, held back until its other solid meshes drew.
    void DrawGround();
    /// Draws the batch's backdrops, held back until its other meshes drew.
    void DrawBackdrops();
    /// Draws the batch's overlays, after its backdrops.
    void DrawOverlays();
    void DrawLaidOver();
    /// Names `obj` to a backend timing each draw (Mesh3DBackend::NameDraws).
    void NameDraws(const Deki::Object* obj);
    /// A step of the frame the Frame Debugger takes (deki-rendering's
    /// FrameDebug.h): what `name` drew, with the picture it drew into.
    void DebugStep(const char* name, const Deki::Object* obj, const Mesh3D& geometry, size_t materials,
                   const DekiRendering::ShaderAsset* shader, float pixelsAcross);
    /// Works out the projection, once per frame, when the first object arrives.
    void Start(const Deki::Object* sceneObject);
    /// The scene's Lights into m_Config, in world space.
    void GatherLights(const Deki::Object* sceneObject);
    /// The shadow casters of the scene and the shadow maps of the lights that
    /// cast shadows (m_Config.shadows), fitted to them.
    void PlanShadows(const Deki::Object* sceneObject);
    /// Draws the shadow casters into the shadow maps.
    void DrawShadows();
    /// Draws the scene's mirror image for a mesh that is a level mirror
    /// (MeshComponent's mirrorsScene), where the backend can: every solid
    /// mesh and backdrop above the mirror, through the camera mirrored in
    /// it.
    void DrawMirror(const Deki::Object* sceneObject);
    /// Draws a face of the reflection probe, when a mesh wants one
    /// (MeshComponent's wantsProbe) and it needs drawing: its place moved,
    /// the sun turned, or a while has gone by (the clouds move).
    void DrawProbe(const Deki::Object* sceneObject);
    // The probe: where it was taken from, the sun's way then, the faces
    // still to draw, when it was last begun, and whether it has all of them.
    Deki::Vector3 m_ProbeAt;
    Deki::Vector3 m_ProbeSun;
    int m_ProbeFacesLeft = 0;
    uint32_t m_ProbeBegun = 0;
    bool m_ProbeWhole = false;
    /// The materials just built (BuildMaterials) without the shaders that
    /// move them (not a program of the shader's own, shaderUse), for a mesh
    /// that casts its shadow from its still shape (stillShadow).
    void StillShadow(const MeshComponent& mesh);
    /// The materials `mesh` draws with, in m_Materials: its asset's, with the
    /// component's settings over them, in `shading`.
    void BuildMaterials(const MeshComponent& mesh, ShadingModel shading);
    /// How many pixels across `mesh`'s bounds are on the screen, placed by
    /// `model` on an object scaled by `scale` at most.
    float PixelsAcross(const Mesh3D& mesh, const Deki::Mat4& model, float scale) const;
    /// The GPU backend, made on first use; null where there is none.
    Mesh3DBackend* Gpu();

    Raster3D m_Raster;
    // What draws this frame: m_Raster, or m_Gpu.
    Mesh3DBackend* m_Backend = &m_Raster;
    // Made by CreateGpuBackend, destroyed only by DestroyGpuBackend. Always
    // null where the platform has no OpenGL.
    Mesh3DBackend* m_Gpu = nullptr;
    bool m_GpuTried = false;
    RasterConfig m_Config;
    // Rebuilt per object from the mesh's materials and the component's
    // overrides. A member, so its storage is reused across objects and frames.
    std::vector<Material3D> m_Materials;
    std::vector<Material3D> m_StandInMaterials;
    Deki::Mat4 m_ViewProjection;
    // Its two parts, for the mirrored camera (DrawMirror).
    Deki::Mat4 m_View;
    Deki::Mat4 m_Projection;
    // How many pixels a length of 1 covers at a distance of 1 from the camera.
    float m_PixelsAtOne = 0.0f;
    // Where the meshes are seen from, in the world.
    Deki::Vector3 m_Eye;

    // The frame's target, kept so a flush can start the next batch on it.
    uint8_t* m_Buffer = nullptr;
    int32_t m_Width = 0;
    int32_t m_Height = 0;
    Deki::ColorFormat m_Format = Deki::ColorFormat::RGB565;
    // The GPU's picture for the Frame Debugger, reused.
    std::vector<uint8_t> m_DebugPixels;
    int32_t m_DebugWidth = 0;
    int32_t m_DebugHeight = 0;
    // The batch's timed draws (Mesh3DBackend::DrawTimesSoFar) a step has
    // already been given.
    size_t m_TimedSeen = 0;
    /// The timed draws since the last step: what they took together, or
    /// below 0 for none timed, and a detail saying so.
    float TimedDraws(std::vector<std::pair<std::string, std::string>>& details) const;
    /// Gives the step just added those draws as its draw calls, naming their
    /// objects when `objects`, and moves past them.
    void TimeStep(float ms, bool objects);

    DekiRendering::CameraComponent* m_Camera = nullptr;

    bool m_Started = false;  // Start() has run for this frame
    bool m_Active = false;   // false when the scene has no 3D camera
    bool m_Pending = false;  // geometry is binned and not yet filled
    bool m_Lit = false;      // the scene has a Light: the lit shading models light
    // The lights that cast shadows this frame (into m_Config.lights), and the
    // meshes that cast them.
    struct ShadowLight
    {
        int light;  // its index in m_Config.lights
        float resolution, bias;
    };
    std::vector<ShadowLight> m_ShadowLights;
    struct Caster
    {
        const Deki::Object* object;
        const MeshComponent* mesh;
        Deki::Mat4 model;
    };
    std::vector<Caster> m_Casters;
    // Each shadow map's last view of the sun: kept while the sun turns less
    // than a little and the casters' box is the same, so the map can be too.
    struct ShadowView
    {
        bool valid = false;
        Deki::Vector3 direction, centre;
        float radius = 0.0f;
        float nearest = 0.0f, farthest = 0.0f;
        Deki::Mat4 viewProjection;
    };
    ShadowView m_ShadowViews[RasterConfig::kMaxShadows];
    /// Places `map`, the sun's (towards `dir`) over the ground within `reach`
    /// of the eye, from casters in the box `lo` to `hi`: as `last` was while
    /// neither has moved, and while the sun has turned only a little when
    /// it is not this map's `turns`. Returns how much to scale its light's
    /// bias.
    float PlaceSunMap(float reach, const Deki::Vector3& dir, const Deki::Vector3& up, const Deki::Vector3& lo,
                      const Deki::Vector3& hi, bool turns, ShadowView& last, ShadowMap& map);
    // Frames counted, so the sun's near and far maps follow it in turns.
    uint32_t m_SunTurns = 0;
    // The batch's backdrops (MeshSourceComponent::IsBackdrop), drawn when it
    // ends. Kept across frames so their storage is reused; m_BackdropCount
    // are this batch's.
    struct Backdrop
    {
        const Mesh3D* geometry;
        const Deki::Object* object = nullptr;
        std::vector<Material3D> materials;
        Deki::Mat4 mvp, normalMatrix, model;
        float distance = 0.0f;  // of its middle from the eye, for the ones laid over
        // A laid-over mesh's parts that are laid over, when it has solid
        // ones too, which are drawn in their turn: empty for the whole mesh.
        std::vector<Submesh3D> parts;
    };
    std::vector<Backdrop> m_Backdrops;
    size_t m_BackdropCount = 0;
    // The batch's ground (MeshSourceComponent::IsGround), drawn before its
    // backdrops, the same way.
    std::vector<Backdrop> m_Ground;
    size_t m_GroundCount = 0;
    // The batch's overlays (MeshSourceComponent::IsOverlay), drawn after its
    // backdrops, the same way.
    std::vector<Backdrop> m_Overlays;
    size_t m_OverlayCount = 0;
    // The batch's meshes with a material laid over what is behind it
    // (Material3D::opacity below 1), as water is: drawn after the solid
    // meshes and the backdrops, the farthest first, so what shows through
    // them is there already wherever they are in the hierarchy.
    std::vector<Backdrop> m_LaidOver;
    size_t m_LaidOverCount = 0;
    std::vector<Submesh3D> m_SolidParts;  // of a mesh being split, while it is drawn
};

}  // namespace Deki3D

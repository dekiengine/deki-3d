#pragma once

#include "Deki3DAPI.h"
#include "Raster3D.h"

#include "deki-rendering/RenderPass.h"

// The camera the renderer draws through.
namespace DekiRendering
{
class CameraComponent;
class ShaderAsset;
}
namespace Deki3D
{
class MeshComponent;
class ImpostorAsset;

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

private:
    /// Fills the tiles for everything binned so far and starts a fresh batch.
    void Flush();
    /// Ends the batch, telling a GPU drawing the 2D what it wrote.
    void EndBatch();
    /// Draws the batch's backdrops, held back until its other meshes drew.
    void DrawBackdrops();
    /// Draws the batch's overlays, after its backdrops.
    void DrawOverlays();
    void DrawLaidOver();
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
    /// The materials `mesh` draws with, in m_Materials: its asset's, with the
    /// component's settings over them, in `shading`.
    void BuildMaterials(const MeshComponent& mesh, ShadingModel shading);
    /// How many pixels across `mesh`'s bounds are on the screen, placed by
    /// `model` on an object scaled by `scale` at most.
    float PixelsAcross(const Mesh3D& mesh, const Deki::Mat4& model, float scale) const;
    /// Draws `pictures` in place of the mesh of `obj`: one card, laid where
    /// the picture nearest the line of sight was taken. With `shows` below 1
    /// that much of it is laid over the mesh, which is drawn already.
    void DrawImpostor(const Deki::Object* obj, const ImpostorAsset& pictures, const Deki::Mat4& model,
                      const Deki::Mat4& rotation, ShadingModel shading, float shows);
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
        Deki::Mat4 viewProjection;
    };
    ShadowView m_ShadowViews[RasterConfig::kMaxShadows];
    // The batch's backdrops (MeshSourceComponent::IsBackdrop), drawn when it
    // ends. Kept across frames so their storage is reused; m_BackdropCount
    // are this batch's.
    struct Backdrop
    {
        const Mesh3D* geometry;
        std::vector<Material3D> materials;
        Deki::Mat4 mvp, normalMatrix, model;
        float distance = 0.0f;  // of its middle from the eye, for the ones laid over
        // A laid-over mesh's parts that are laid over, when it has solid
        // ones too, which are drawn in their turn: empty for the whole mesh.
        std::vector<Submesh3D> parts;
    };
    std::vector<Backdrop> m_Backdrops;
    size_t m_BackdropCount = 0;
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

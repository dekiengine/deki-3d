#pragma once

#include "Deki3DAPI.h"
#include "Mesh3D.h"
#include "MeshAsset.h"
#include "MeshSourceComponent.h"

#include "deki-rendering/RendererComponent.h"
#include "deki-rendering/ShaderAsset.h"
#include <deki/Color.h>
#include <deki/assets/AssetRef.h>
#include <deki/reflection/Property.h>

namespace Deki3D
{

/// Which built-in shape to draw when no mesh asset is assigned. A box and a
/// plane cover most blocking-out. Mesh assets are a separate property, not an
/// entry here.
enum class MeshPrimitive : uint8_t
{
    Cube = 0,
    Quad = 1,
    Pyramid = 2,
};

DEKI_CATEGORY("3D")
DEKI_DESCRIPTION(
    "Draws a 3D mesh. The object's transform places it, and the scene camera must be Perspective to see it.")
class DEKI_3D_API MeshComponent : public DekiRendering::RendererComponent
{
public:
    MeshComponent();
    ~MeshComponent() override;

    DEKI_TOOLTIP(
        "A compiled mesh asset. Assign an imported model here; leave it empty to draw the primitive below instead.")
    DEKI_EXPORT
    Deki::AssetRef<Deki3D::MeshAsset> mesh;

    DEKI_TOOLTIP("Which built-in shape to draw while no mesh asset is assigned.")
    DEKI_EXPORT
    MeshPrimitive primitive = MeshPrimitive::Cube;

    DEKI_TOOLTIP("Multiplies the mesh's own colours. White leaves them alone. Its alpha is how much of the mesh "
                 "shows: under 255 it is laid over what is behind it, at 0 it is not drawn.")
    DEKI_EXPORT
    Deki::Color tintColor = Deki::Color(255, 255, 255);

    DEKI_TOOLTIP("Unlit is flat colour. Vertex lit shades each triangle by the scene's lights, from the normals of "
                 "its corners. Flat shades each triangle from its own face, which is the faceted look. A scene without "
                 "a Light draws every mesh unlit.")
    DEKI_EXPORT
    Deki3D::ShadingModel shading = Deki3D::ShadingModel::VertexLit;

    DEKI_TOOLTIP("Draw the inside of the mesh as well as the outside. Costs roughly double the fill.")
    DEKI_EXPORT
    bool doubleSided = false;

    DEKI_TOOLTIP("Casts shadows from the lights that cast them (Light's Cast Shadows), where the display draws "
                 "through OpenGL.")
    DEKI_EXPORT
    bool castShadows = true;

    /// The mesh is a level mirror at its object's height, as water is: where
    /// the display draws through OpenGL, the scene's mirror image is drawn
    /// for its shader before the frame (uMirror, MirrorAt). Set by the
    /// component that makes the mesh (deki-terrain's Water); not saved.
    bool mirrorsScene = false;

    /// Casts its shadow from its still shape: its shader is not run into
    /// the shadow map. For a mesh whose shader only moves it a little with
    /// the time (swaying trees): its moving shadow would have the shadow map
    /// drawn again every frame, everything in it, where a still one is drawn
    /// once and kept. A material drawn with a program of its shader's own
    /// (shaderUse, an impostor's cards) keeps it. Set by the component that
    /// makes the mesh; not saved.
    bool stillShadow = false;

    /// Drawn in the scene's mirror image (a mirror's, such as water's). Off
    /// for what would not show there, so the mirror does not pay for it:
    /// grass, whose blades lie flat in it. Set by the component that makes
    /// the mesh; not saved.
    bool inMirror = true;

    /// The mesh reads the scene's reflection probe (uProbe, ProbeAt): views
    /// all round from just above its middle, drawn small and only now and
    /// then, so a shader can reflect the scene for one read a pixel. Set by
    /// the component that makes the mesh (deki-terrain's Water); not saved.
    bool wantsProbe = false;

    /// The mesh is the scene's water, level at its object's height: every
    /// mesh shader is told the height (uWaterLevel), so the ground can be
    /// wet where the water laps it. Set by the component that makes the
    /// mesh (deki-terrain's Water); not saved.
    bool levelWater = false;

    DEKI_TOOLTIP("An HLSL .shader that draws this mesh on the GPU. Its Shade() gets what the shading model above "
                 "would draw and returns the colour; a Displace() moves the vertices. A build for a board without "
                 "a GPU stops while a scene it ships uses one.")
    DEKI_EXPORT
    Deki::AssetRef<DekiRendering::ShaderAsset> shader;

    DEKI_TOOLTIP("Three numbers the shader reads as uParams: speeds, strengths, whatever it says it wants.")
    DEKI_EXPORT
    Deki::Vector3 shaderParams;

    DEKI_TOOLTIP("A colour the shader reads as uColor.")
    DEKI_EXPORT
    Deki::Color shaderColor = Deki::Color(255, 255, 255);

    /// The assigned mesh asset once it has loaded; null before that or when a
    /// primitive is drawn. The pass reads its material table.
    const Deki3D::MeshAsset* Asset() const;

    /// The geometry to draw this frame: what a MeshSourceComponent on the
    /// same object provides, else the mesh asset when one is assigned and
    /// loaded, otherwise the built-in primitive. Null while an assigned asset
    /// has not loaded, or a source has nothing to draw.
    const Deki3D::Mesh3D* Resolve() const;

    /// The geometry to draw at a size: what a MeshSourceComponent on the same
    /// object provides for a mesh `pixelsAcross` pixels across on the screen,
    /// which may be a cheaper one. Everything else is as Resolve() gives it.
    const Deki3D::Mesh3D* ResolveAt(float pixelsAcross) const;

    /// The geometry to draw as `view` sees it: what a MeshSourceComponent on
    /// the same object provides for that view, which may draw each of its
    /// parts at its own detail. Everything else is as ResolveAt gives it.
    const Deki3D::Mesh3D* ResolveSeen(const Deki3D::MeshView& view, float pixelsAcross) const;

    /// A second mesh laid over the first as `view` sees it, and its
    /// materials: a MeshSourceComponent's on the same object
    /// (ProvideLaidOver), else a MeshLaidOverComponent's; null without one.
    const Deki3D::Mesh3D* ResolveLaidOver(const Deki3D::MeshView& view, float pixelsAcross,
                                          const Deki3D::Material3D*& outMaterials, uint16_t& outCount) const;

    /// The materials of the mesh a MeshSourceComponent on the same object
    /// provides, and how many; null when the object has no source.
    const Deki3D::Material3D* SourceMaterials(uint16_t& outCount) const;

    /// Whether a MeshSourceComponent on the same object makes a backdrop
    /// (MeshSourceComponent::IsBackdrop).
    bool IsBackdrop() const;
    /// Whether a MeshSourceComponent on the same object makes an overlay
    /// (MeshSourceComponent::IsOverlay).
    bool IsOverlay() const;
    /// Whether a MeshSourceComponent on the same object makes ground
    /// (MeshSourceComponent::IsGround).
    bool IsGround() const;
    /// The haze a MeshSourceComponent on the same object gives the scene
    /// (MeshSourceComponent::ProvideHaze); false for none.
    bool ProvideHaze(Deki3D::Haze3D& out) const;
    /// The shade its clouds cast (MeshSourceComponent::ProvideCloudShade);
    /// false for none.
    bool ProvideCloudShade(Deki3D::CloudShade3D& out) const;
    /// The weather on the surfaces (MeshSourceComponent::ProvideWeather);
    /// false for none.
    bool ProvideWeather(Deki3D::Weather3D& out) const;
    /// The frame's colour grade (MeshSourceComponent::ProvideGrade); false
    /// for none.
    bool ProvideGrade(Deki3D::Grade3D& out) const;

    /// Returns false, so the 2D path draws nothing: Mesh3DPass rasterises the
    /// mesh instead. The component derives from RendererComponent because that
    /// puts it in the renderer's sort, next to the sprites.
    bool RenderContent(const Deki::Object* owner, QuadBlit::Source& outSource, float& outPivotX, float& outPivotY,
                       uint8_t& outTintR, uint8_t& outTintG, uint8_t& outTintB, uint8_t& outTintA) override;

    /// A lit mesh lights itself: the 2D light is laid over the frame before
    /// it draws, not over it.
    bool LightsItself() const override { return shading != Deki3D::ShadingModel::Unlit; }

private:
    mutable MeshPrimitive m_BuiltPrimitive = static_cast<MeshPrimitive>(0xFF);
    mutable Deki3D::Mesh3D m_Mesh;
    mutable void* m_Storage = nullptr;  // owns the vertex, index and submesh arrays
};

}  // namespace Deki3D

#pragma once

#include "Deki3DAPI.h"
#include "Mesh3D.h"

#include <deki/Component.h>

#include <cstdint>

namespace Deki3D
{

/// Where a mesh is seen from, in the mesh's own space, for a source whose
/// parts each have their own detail: a terrain draws the ground near the
/// camera finely and far ground coarsely, and leaves out what is off screen.
struct MeshView
{
    /// The mesh's own space to the clip space of what is drawn: the camera's
    /// view, or a light's while its shadows are drawn. A part all outside it
    /// can be left out.
    Deki::Mat4 toClip;
    /// The camera, in the mesh's own space. While shadows are drawn, still
    /// the camera's: their detail follows what is seen.
    Deki::Vector3 eye;
    /// How many pixels a length of 1 of the mesh's own covers at a distance
    /// of 1 from the eye: a part `size` long `distance` away covers
    /// size * pixelsAtOne / distance pixels.
    float pixelsAtOne = 0.0f;
    /// Drawn into a light's shadow map: a mesh may give a cheaper shape
    /// with the same outline, as only its shadow shows.
    bool shadow = false;
    /// Drawn into the sun's far shadow map, a texel a metre or more across:
    /// a mesh may give its cheapest shape, as only a blur of its shadow shows.
    bool farShadow = false;
    /// Drawn into the scene's mirror image (MeshComponent's mirrorsScene),
    /// at half the frame's size: a mesh may give a cheaper shape.
    bool mirror = false;
};

/// A component that makes a mesh in code: a tree grown from a few numbers, a
/// terrain from a height map. Derive from it and put it on an object beside a
/// MeshComponent, which then draws what it provides in place of a mesh asset
/// or a primitive.
///
/// The source owns the mesh and its materials, and keeps them alive while it
/// lives. When the data behind the mesh changes it gives the mesh a new
/// `revision` (NextRevision()), so a GPU backend uploads it again.
class MeshSourceComponent;

/// The wind of the scene `anyObject` is in: the first backdrop's that gives
/// one (MeshSourceComponent::ProvideWind). False, and `out` as it was, when
/// none does.
DEKI_3D_API bool SceneWind(const Deki::Object* anyObject, Wind3D& out);

class DEKI_3D_API MeshSourceComponent : public Deki::Component
{
public:
    virtual ~MeshSourceComponent() = 0;

    /// The whole mesh, or null while there is none. Its bounds are what the
    /// pass measures on the screen.
    virtual const Mesh3D* ProvideMesh() = 0;

    /// The mesh to draw at a size: `pixelsAcross` is how many pixels the
    /// whole mesh's bounds cover on the screen, across. A source with a
    /// cheaper mesh for a small one gives it here; without one, this gives
    /// the whole mesh. What it returns stays as it is until the next call,
    /// so one source can be drawn at several sizes in a frame.
    virtual const Mesh3D* ProvideMeshAt(float pixelsAcross)
    {
        (void)pixelsAcross;
        return ProvideMesh();
    }

    /// The mesh to draw as `view` sees it, `pixelsAcross` as ProvideMeshAt
    /// says. A source whose parts each have their own detail picks it from
    /// how far each is from the eye, and may leave out a part outside the
    /// view; without parts, this gives ProvideMeshAt(pixelsAcross). What it
    /// returns stays as it is until the next call.
    virtual const Mesh3D* ProvideMeshSeen(const MeshView& view, float pixelsAcross)
    {
        (void)view;
        return ProvideMeshAt(pixelsAcross);
    }

    /// The materials the mesh's submeshes index, and how many. The
    /// MeshComponent's tint, shading and shader go on top of them.
    virtual const Material3D* ProvideMaterials(uint16_t& outCount) = 0;

    /// A second mesh, laid over the first as `view` sees it: drawn after the
    /// batch's solid meshes and its ground, with the other meshes laid over
    /// what is behind them. The feet of what stands in a ground, drawn again
    /// as the ground, say (Material3D::coat). It is in the first mesh's
    /// space, with corners and materials of its own, and its materials are
    /// drawn as they are given: the MeshComponent's tint, shading and shader
    /// are not put on them. Null for none. The camera's view alone asks, on
    /// a GPU; what it returns stays as it is until the next call. A
    /// component that makes no mesh of its own lays one over a Mesh's as a
    /// MeshLaidOverComponent.
    virtual const Mesh3D* ProvideLaidOver(const MeshView& view, float pixelsAcross, const Material3D*& outMaterials,
                                          uint16_t& outCount)
    {
        (void)view;
        (void)pixelsAcross;
        outMaterials = nullptr;
        outCount = 0;
        return nullptr;
    }

    /// Whether the mesh is a backdrop, as a sky is: behind everything else.
    /// A backdrop is drawn after the other meshes of its batch, so a GPU
    /// skips its pixels that they hide, and it casts no shadows.
    virtual bool IsBackdrop() const { return false; }

    /// Whether the mesh is an overlay, as rain is: see-through, in front of
    /// everything, drawn after the batch's other meshes and its backdrops so
    /// it is laid over all of them. It hides nothing and casts no shadows.
    virtual bool IsOverlay() const { return false; }

    /// Whether the mesh is ground, as a terrain is: much of the screen, and
    /// hidden in much of it by what stands on it. Ground is drawn after the
    /// batch's other solid meshes and before its backdrops, so a GPU skips
    /// its pixels that they hide instead of shading them first.
    virtual bool IsGround() const { return false; }

    /// The haze a backdrop gives the scene: a sky's colour at the horizon, so
    /// far things fade into the sky behind them. False for none.
    virtual bool ProvideHaze(Haze3D& out) const
    {
        (void)out;
        return false;
    }

    /// The shade a backdrop's clouds cast on the scene: the directional
    /// lights reach the ground through it. False for none.
    virtual bool ProvideCloudShade(CloudShade3D& out) const
    {
        (void)out;
        return false;
    }

    /// How wet the scene's surfaces are and how much snow lies on them, a
    /// backdrop's weather. False for none.
    virtual bool ProvideWeather(Weather3D& out) const
    {
        (void)out;
        return false;
    }

    /// The wind a backdrop gives the scene: which way and how hard it blows
    /// now (Wind3D). False for none.
    virtual bool ProvideWind(Wind3D& out) const
    {
        (void)out;
        return false;
    }

    /// The colour grade a backdrop gives the frame: a sky's look. False for
    /// none.
    virtual bool ProvideGrade(Grade3D& out) const
    {
        (void)out;
        return false;
    }
};

}  // namespace Deki3D

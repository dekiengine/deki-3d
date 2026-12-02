#pragma once

#include "Deki3DAPI.h"
#include "Mesh3D.h"
#include "MeshSourceComponent.h"

#include <deki/Component.h>

#include <cstdint>

namespace Deki3D
{

/// A component that draws something cheaper in a Mesh's place while the mesh
/// is small on the screen: a flat picture of it, say. Derive from it and put
/// it on an object beside a MeshComponent.
///
/// The pass measures the mesh on the screen. Larger than GivesWayAt() it
/// draws the mesh; smaller, the stand-in alone. A little above that size the
/// stand-in comes in over the mesh, more of it the smaller the mesh is, so
/// one gives way to the other with nothing seen to change: that takes laying
/// one thing over another, which the GPU does. In software the mesh gives
/// way at once.
///
/// The stand-in owns what it provides and keeps it alive while it lives.
class DEKI_3D_API MeshStandInComponent : public Deki::Component
{
public:
    virtual ~MeshStandInComponent() = 0;

    /// How many pixels across the mesh is when the stand-in has taken its
    /// place. 0 for never, or while there is nothing to stand in with.
    virtual float GivesWayAt() const = 0;

    /// What to draw in the mesh's place as `view` sees it, in the object's
    /// own space, and its materials; null for nothing, and the mesh is then
    /// drawn. `shows` is how much of it shows, 0 to 1: below 1 it is laid
    /// over the mesh, which is drawn already, so its materials should have
    /// that opacity. `onGpu` is whether a GPU draws it: the software
    /// rasteriser reads Material3D::texture alone and no shader. The
    /// MeshComponent's shading goes on the materials. What it returns stays
    /// as it is until the next call.
    virtual const Mesh3D* ProvideStandIn(const MeshView& view, float shows, bool onGpu,
                                         const Material3D*& outMaterials, uint16_t& outCount) = 0;
};

}  // namespace Deki3D

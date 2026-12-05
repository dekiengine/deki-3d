#pragma once

#include "Deki3DAPI.h"
#include "Mesh3D.h"
#include "MeshSourceComponent.h"

#include <deki/Component.h>

#include <cstdint>

namespace Deki3D
{

/// A component that lays a second mesh over the one a Mesh on the same
/// object draws: the foot of what stands in a ground, drawn again as the
/// ground, say (Material3D::coat). Derive from it and put it on an object
/// beside a MeshComponent. A MeshSourceComponent lays one over the mesh it
/// makes itself with its own ProvideLaidOver, which is asked first.
///
/// The second mesh is drawn after the batch's solid meshes and its ground,
/// with the other meshes laid over what is behind them, the farthest first.
/// That takes a GPU: in software there is none.
///
/// It owns what it provides and keeps it alive while it lives.
class DEKI_3D_API MeshLaidOverComponent : public Deki::Component
{
public:
    virtual ~MeshLaidOverComponent() = 0;

    /// What to lay over the mesh as `view` sees it, in the object's own
    /// space, and its materials, drawn as they are given: the
    /// MeshComponent's tint, shading and shader are not put on them. Null
    /// for nothing. `pixelsAcross` is how many pixels the mesh's bounds
    /// cover on the screen. What it returns stays as it is until the next
    /// call.
    virtual const Mesh3D* ProvideLaidOver(const MeshView& view, float pixelsAcross, const Material3D*& outMaterials,
                                          uint16_t& outCount) = 0;
};

}  // namespace Deki3D

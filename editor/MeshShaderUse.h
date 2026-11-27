#pragma once

// The GPU meshes' shader use (editor only): see MeshShaderUse.cpp.

#ifdef DEKI_EDITOR

#include "deki-rendering/editor/ShaderUses.h"

namespace Deki3D
{

/// The "mesh" use, as registered with deki-rendering: for every material
/// that does not alpha test. It has no discard, so a tiled GPU can skip the
/// pixels it hides before shading them.
DekiRendering::ShaderUse MeshShaderUse();

/// "mesh-cutout": the same, with the alpha test, for a material that has
/// one (Material3D::alphaTest).
DekiRendering::ShaderUse MeshCutoutShaderUse();

}  // namespace Deki3D

#endif  // DEKI_EDITOR

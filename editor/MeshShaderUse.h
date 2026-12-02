#pragma once

// The GPU meshes' shader use (editor only): see MeshShaderUse.cpp.

#ifdef DEKI_EDITOR

#include "../Deki3DAPI.h"

#include "deki-rendering/editor/ShaderUses.h"

namespace Deki3D
{

/// The "mesh" use, as registered with deki-rendering: for every material
/// that does not alpha test. It has no discard, so a tiled GPU can skip the
/// pixels it hides before shading them.
DekiRendering::ShaderUse MeshShaderUse();

/// The head of the meshes' uses: the uniforms a GPU backend sets for every
/// material, the textures, and the scene's light (LightAt, LightPieces,
/// ShadowsAtUnder), weather and haze. A use of another package's, with its
/// own vertex and pixel stages (Material3D::shaderUse), starts with it, so
/// what it draws reads the same scene.
DEKI_3D_API const char* MeshShaderHead();

/// "mesh-cutout": the same, with the alpha test, for a material that has
/// one (Material3D::alphaTest).
DekiRendering::ShaderUse MeshCutoutShaderUse();

}  // namespace Deki3D

#endif  // DEKI_EDITOR

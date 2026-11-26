#pragma once

#include "Deki3DAPI.h"
#include "ImpostorAsset.h"

#include <deki/Component.h>
#include <deki/assets/AssetRef.h>
#include <deki/reflection/Property.h>

#include <cstdint>

namespace Deki3D
{

/// Draws the Mesh on the same object as a flat card, from pictures of it,
/// while it is small on the screen: one card where the mesh is hundreds or
/// thousands of triangles. The editor bakes the pictures from whatever the
/// Mesh draws (a model, a tree grown in code) and saves them in the project,
/// by itself when they are missing or the mesh changed, or when Bake in the
/// Inspector is pressed.
DEKI_CATEGORY("3D")
DEKI_DESCRIPTION("Draws the Mesh on the same object as a flat picture of it while it is small on the screen. The "
                 "editor bakes the pictures by itself.")
class DEKI_3D_API ImpostorComponent : public Deki::Component
{
public:
    DEKI_TOOLTIP("The pictures of the mesh. The editor bakes them from what the Mesh on this object draws, and "
                 "again whenever the mesh changes.")
    DEKI_EXPORT
    Deki::AssetRef<Deki3D::ImpostorAsset> pictures;

    DEKI_TOOLTIP("The mesh draws as its picture while it is fewer pixels across than this. A picture is only as "
                 "sharp as it was baked, so keep this near the baked size.")
    DEKI_RANGE(0, 4096)
    DEKI_EXPORT
    float pixels = 160.0f;

    DEKI_GROUP("Bake")
    DEKI_TOOLTIP("How many pictures to a side of the grid: 8 is 64 pictures, from all round the mesh and above it. "
                 "More turn more smoothly and take more room. 4, 8 or 16.")
    DEKI_RANGE(4, 16)
    DEKI_EXPORT
    int32_t frames = 8;

    DEKI_GROUP("Bake")
    DEKI_TOOLTIP("How many pixels across each picture is, a power of two. Eight 128-pixel pictures to a side is a "
                 "1024-pixel image, 4 MB in memory.")
    DEKI_RANGE(16, 256)
    DEKI_EXPORT
    int32_t pictureSize = 128;

    /// What the pictures were baked from: a stamp of the mesh as it was
    /// pictured and of the settings above. The editor bakes again when the
    /// mesh's own stamp is another. 0: never baked.
    DEKI_EDITOR_ONLY
    DEKI_EXPORT
    int32_t bakedFrom = 0;

    /// The pictures once they have loaded; null before that, with none
    /// assigned, or when the file is not an impostor.
    const ImpostorAsset* Pictures() const
    {
        const ImpostorAsset* loaded = pictures.HasGuid() ? pictures.Get() : nullptr;
        return loaded && loaded->Valid() ? loaded : nullptr;
    }
};

}  // namespace Deki3D

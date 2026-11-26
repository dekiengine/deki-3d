// Registers a loader for baked impostors with the engine's AssetManager.
//
// Kept apart from ImpostorAsset.cpp, as MeshAssetLoader.cpp is from
// MeshAsset.cpp: the parser is pure and its tests run in a plain test binary,
// while this file is glue that needs a running engine.

#include "Deki3DPackage.h"  // which features this build has

#ifdef DEKI_FEATURE_3D_IMPOSTORS

#include "ImpostorAsset.h"

#include <deki/assets/AssetManager.h>

namespace Deki3D
{

void Deki3DRegisterImpostorLoader()
{
    static bool s_Registered = false;
    if (s_Registered)
    {
        return;
    }
    s_Registered = true;

    auto loader = [](const char* path) -> void*
    {
        auto* impostor = new ImpostorAsset();
        if (impostor->LoadFromFile(path))
        {
            return impostor;
        }
        delete impostor;
        return nullptr;
    };
    auto memLoader = [](const uint8_t* data, size_t size) -> void*
    {
        auto* impostor = new ImpostorAsset();
        if (impostor->LoadFromMemory(data, size))
        {
            return impostor;
        }
        delete impostor;
        return nullptr;
    };
    auto unloader = [](void* asset) { delete static_cast<ImpostorAsset*>(asset); };

    Deki::AssetManager::RegisterLoader(ImpostorAsset::kAssetTypeName, loader, unloader, memLoader);
}

namespace
{
// A static registrar, as the mesh loader's is: the device build has no
// DekiPluginInit.
struct ImpostorLoaderRegistrar
{
    ImpostorLoaderRegistrar() { Deki3DRegisterImpostorLoader(); }
};
static ImpostorLoaderRegistrar s_ImpostorLoaderRegistrar;
}  // namespace

}  // namespace Deki3D

#endif  // DEKI_FEATURE_3D_IMPOSTORS

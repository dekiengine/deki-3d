// Impostors in the editor: the .impostor asset type; the bake, which pictures
// an object's mesh and saves the pictures in the project; and what starts it:
// the editor by itself whenever an Impostor's pictures are missing or its mesh
// changed, Bake in the Impostor's Inspector, and the `bake_impostor` tool.
//
// An .impostor file is already what the device reads (ImpostorAsset.h), so
// it needs no compiling: it is copied into the asset cache as it is.

#ifdef DEKI_EDITOR

#include "ImpostorBaker.h"
#include "../ImpostorComponent.h"
#include "../MeshComponent.h"
#include "../ImpostorAsset.h"
#include "../Raster3D.h"

#include "deki-rendering/Etc2.h"
#include "deki-rendering/editor/Etc2Encoder.h"

#include <deki-editor/AssetDatabase.h>
#include <deki-editor/AssetPipeline.h>
#include <deki-editor/AssetTypeRegistry.h>
#include <deki-editor/CliTool.h>
#include <deki-editor/CommandHistory.h>
#include <deki-editor/CustomEditor.h>
#include <deki-editor/EditorApplication.h>
#include <deki-editor/EditorExtension.h>
#include <deki-editor/EditorRegistry.h>
#include <deki-editor/EditorUI.h>
#include <deki-editor/build/PlatformConfig.h>
#include <deki-editor/Localization.h>
#include <deki/LogSystem.h>
#include <deki/assets/AssetManager.h>
#include <deki/Object.h>
#include <deki/Scene.h>
#include <nlohmann/json.hpp>

#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace DekiEditor
{
namespace
{
using json = nlohmann::json;
namespace fs = std::filesystem;

class ImpostorAssetType : public AssetTypeEditor
{
public:
    const char* GetTypeName() const override { return Deki3D::ImpostorAsset::kAssetTypeName; }
    const char* GetDisplayName() const override { return TrMark("Impostor"); }
    std::vector<std::string> GetExtensions() const override { return { ".impostor" }; }
};

REGISTER_EDITOR(ImpostorAssetType)

/// Multiplies two 0xAABBGGRR colours channel by channel.
uint32_t MultiplyTint(uint32_t a, uint32_t b)
{
    uint32_t out = 0;
    for (int shift = 0; shift < 32; shift += 8)
    {
        const uint32_t channel = (((a >> shift) & 0xFF) * ((b >> shift) & 0xFF) + 127) / 255;
        out |= (channel & 0xFF) << shift;
    }
    return out;
}

/// The materials `mesh` draws with, as the pass builds them, less the
/// shading: a picture is taken unlit.
std::vector<Deki3D::Material3D> MaterialsOf(const Deki3D::MeshComponent& mesh)
{
    std::vector<Deki3D::Material3D> materials;
    uint16_t sourceCount = 0;
    const Deki3D::Material3D* source = mesh.SourceMaterials(sourceCount);
    const Deki3D::MeshAsset* asset = mesh.Asset();
    if (source && sourceCount > 0)
    {
        materials.assign(source, source + sourceCount);
    }
    else if (asset && asset->MaterialCount() > 0)
    {
        materials.assign(asset->Materials(), asset->Materials() + asset->MaterialCount());
    }
    else
    {
        materials.emplace_back();
    }
    const uint32_t tint = mesh.tintColor.ToABGR8888();
    for (Deki3D::Material3D& material : materials)
    {
        material.tint = MultiplyTint(material.tint, tint);
        material.doubleSided = material.doubleSided || mesh.doubleSided;
    }
    return materials;
}

/// A file name from an object's name: its letters and digits, the rest as underscores.
std::string FileNameFor(const std::string& objectName)
{
    std::string name;
    for (const char c : objectName)
    {
        name += std::isalnum(static_cast<unsigned char>(c)) || c == '-' ? c : '_';
    }
    return name.empty() ? "impostor" : name;
}

/// One step of FNV-1a over `bytes`.
uint32_t Stamp(uint32_t stamp, const void* data, size_t bytes)
{
    const auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < bytes; ++i)
    {
        stamp = (stamp ^ p[i]) * 16777619u;
    }
    return stamp;
}

template <typename T>
uint32_t StampValue(uint32_t stamp, const T& value)
{
    return Stamp(stamp, &value, sizeof(value));
}

/// A stamp of what a bake would picture: the mesh as it draws, its
/// materials, and the picture count and size. Never 0, which means unbaked.
uint32_t StampOf(const Deki3D::Mesh3D& geometry, const std::vector<Deki3D::Material3D>& materials, int frames,
                 int pictureSize)
{
    uint32_t stamp = 2166136261u;
    stamp = Stamp(stamp, geometry.vertices, static_cast<size_t>(geometry.vertexCount) * geometry.layout.stride);
    stamp = Stamp(stamp, geometry.indices, static_cast<size_t>(geometry.indexCount) * geometry.indexBytes);
    for (uint16_t i = 0; i < geometry.submeshCount; ++i)
    {
        stamp = StampValue(stamp, geometry.submeshes[i].firstIndex);
        stamp = StampValue(stamp, geometry.submeshes[i].indexCount);
        stamp = StampValue(stamp, geometry.submeshes[i].materialIndex);
    }
    for (const Deki3D::Material3D& material : materials)
    {
        stamp = StampValue(stamp, material.tint);
        stamp = StampValue(stamp, material.doubleSided);
        stamp = StampValue(stamp, material.alphaTest);
        const uint32_t size =
            material.texture ? (uint32_t{ material.texture->width } << 16) | material.texture->height : 0;
        stamp = StampValue(stamp, size);
    }
    stamp = StampValue(stamp, frames);
    stamp = StampValue(stamp, pictureSize);
    return stamp != 0 ? stamp : 1;
}

/// The mesh an Impostor pictures: as it draws at the size it gives way to its
/// picture, so one that is cheaper when small is pictured as it is then.
const Deki3D::Mesh3D* PicturedMesh(const Deki3D::MeshComponent& mesh, const Deki3D::ImpostorComponent* impostor)
{
    return impostor ? mesh.ResolveAt(impostor->pixels) : mesh.Resolve();
}

/// Whether an Impostor's pictures are a file in the project.
bool HasPictures(const Deki3D::ImpostorComponent& impostor)
{
    return impostor.pictures.HasGuid() && !AssetDatabase::GUIDToAssetPath(impostor.pictures.guid).empty();
}

struct BakeRequest
{
    int frames = 0;       // 0: the object's Impostor's, or 8
    int pictureSize = 0;  // 0: the object's Impostor's, or 128
    std::string path;     // project-relative; empty: assets/impostors/<object name>-<stamp>.impostor
    bool software = false;
};

struct BakeOutcome
{
    std::string path;
    std::string guid;
    bool gpu = false;
    int frames = 0;
    int pictureWidth = 0;
    int pictureHeight = 0;
    size_t bytes = 0;
};

/// Pictures what `object`'s Mesh draws and saves the pictures in the
/// project; an Impostor on the object gets them, and the stamp of what they
/// show. False, with why in `error`, when it could not.
bool BakeObject(Deki::Object& object, const std::string& projectPath, const BakeRequest& request, BakeOutcome& outcome,
                std::string& error)
{
    const Deki3D::MeshComponent* mesh = object.GetComponent<Deki3D::MeshComponent>();
    if (!mesh)
    {
        error = "'" + object.GetName() + "' has no Mesh to picture";
        return false;
    }
    if (projectPath.empty())
    {
        error = "no project is open";
        return false;
    }
    Deki3D::ImpostorComponent* impostor = object.GetComponent<Deki3D::ImpostorComponent>();
    const Deki3D::Mesh3D* geometry = PicturedMesh(*mesh, impostor);
    if (!geometry)
    {
        error = "the Mesh of '" + object.GetName() + "' has nothing to draw yet";
        return false;
    }

    Deki3D::ImpostorBakeSettings settings;
    settings.frames = request.frames > 0 ? request.frames : (impostor ? impostor->frames : settings.frames);
    settings.frameSize = request.pictureSize > 0 ? request.pictureSize : (impostor ? impostor->pictureSize : 128);

    // Through the GPU's backend where there is one: its pictures are the
    // mesh as a GPU build draws it.
    Deki3D::Raster3D software;
    Deki3D::Mesh3DBackend* backend = &software;
    Deki3D::Mesh3DBackend* gpu = nullptr;
#ifdef DEKI_CAPABILITY_OPENGL
    if (!request.software)
    {
        gpu = Deki3D::CreateGpuBackend();
        backend = gpu ? gpu : backend;
    }
#endif
    const std::vector<Deki3D::Material3D> materials = MaterialsOf(*mesh);
    Deki3D::BakedImpostor baked;
    const bool pictured = Deki3D::BakeImpostor(*backend, *geometry, materials.data(),
                                               static_cast<uint16_t>(materials.size()), settings, baked, error);
#ifdef DEKI_CAPABILITY_OPENGL
    if (gpu)
    {
        Deki3D::DestroyGpuBackend(gpu);
    }
#endif
    if (!pictured)
    {
        return false;
    }

    // Named by what it shows as well as whose it is: pictures of another mesh
    // never overwrite these, which other objects, here or in other scenes,
    // may show.
    const uint32_t stamp = StampOf(*geometry, materials, settings.frames, settings.frameSize);
    char stampText[12];
    std::snprintf(stampText, sizeof(stampText), "-%08x", stamp);
    const std::string relative = request.path.empty()
                                     ? "assets/impostors/" + FileNameFor(object.GetName()) + stampText + ".impostor"
                                     : request.path;
    if (fs::path(relative).is_absolute() || fs::path(relative).extension() != ".impostor")
    {
        error = "path must be project-relative and end in .impostor";
        return false;
    }
    const fs::path absolute = fs::path(projectPath) / relative;
    std::error_code ec;
    fs::create_directories(absolute.parent_path(), ec);
    const std::vector<uint8_t> file = Deki3D::EncodeImpostorFile(baked);
    {
        std::ofstream out(absolute, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(file.data()), static_cast<std::streamsize>(file.size()));
        if (!out)
        {
            error = "could not write '" + relative + "'";
            return false;
        }
    }
    AssetDatabase::ImportAsset(relative);
    // Pictures baked over old ones are read again.
    EditorApplication::Get().RequestAssetInvalidation();
    const std::string guid = AssetDatabase::AssetPathToGUID(relative);
    if (guid.empty())
    {
        error = "'" + relative + "' was written but not imported";
        return false;
    }
    if (impostor)
    {
        impostor->pictures = Deki::AssetRef<Deki3D::ImpostorAsset>{};
        impostor->pictures.guid = guid;
        impostor->bakedFrom = static_cast<int32_t>(stamp);
    }
    // A reference that found nothing before the pictures existed looks again.
    if (auto* assets = Deki::AssetManager::Get())
    {
        assets->AdvanceEpoch();
    }
    outcome.path = relative;
    outcome.guid = guid;
    outcome.gpu = gpu != nullptr;
    outcome.frames = baked.shape.frames;
    outcome.pictureWidth = baked.frameWidth;
    outcome.pictureHeight = baked.frameHeight;
    outcome.bytes = file.size();
    return true;
}

/// Calls `visit` with every Impostor in the scene, children's too.
template <typename F>
void ForEachImpostor(Deki::Scene& scene, F&& visit)
{
    std::vector<Deki::Object*> pending(scene.GetObjects().begin(), scene.GetObjects().end());
    while (!pending.empty())
    {
        Deki::Object* object = pending.back();
        pending.pop_back();
        if (!object)
        {
            continue;
        }
        if (auto* impostor = object->GetComponent<Deki3D::ImpostorComponent>())
        {
            visit(*impostor);
        }
        for (Deki::Object* child : object->GetChildren())
        {
            pending.push_back(child);
        }
    }
}

class BakeImpostorTool : public CliTool
{
public:
    const char* GetToolName() const override { return "bake_impostor"; }
    const char* GetToolDescription() const override
    {
        return "Bake an object's impostor now: pictures of what its Mesh draws, taken from all round it and above, "
               "saved as an .impostor asset. The editor also bakes an Impostor by itself whenever its pictures are "
               "missing or its mesh changed; this bakes at once, or with other settings. An Impostor component on "
               "the object gives the picture count and size and gets the pictures assigned. Returns the asset's "
               "path and GUID.";
    }
    const char* GetInputSchema() const override
    {
        return R"json({"type":"object","required":["object_id"],"properties":{
            "object_id":{"type":"integer","description":"The object, which has a Mesh"},
            "path":{"type":"string","description":"Where to save, project-relative. Default: assets/impostors/<object name>-<stamp of what it shows>.impostor"},
            "frames":{"type":"integer","description":"Pictures to a side of the grid: 4, 8 or 16. Default: the object's Impostor, or 8"},
            "picture_size":{"type":"integer","description":"Pixels across each picture, a power of two from 16 to 256. Default: the object's Impostor, or 128"},
            "renderer":{"type":"string","enum":["gpu","software"],"description":"What draws the pictures. Default: gpu where the editor has one, the pictures a GPU build's meshes match; software gives the pictures a build without a GPU matches"}}})json";
    }

    bool Run(const CliToolContext& context, const std::string& argsJson, std::string& resultJson,
             std::string& error) override
    {
        const json args = json::parse(argsJson, nullptr, /*allow_exceptions=*/false);
        if (!args.is_object() || !args.contains("object_id") || !args["object_id"].is_number_integer())
        {
            error = "arguments must be an object with an integer object_id";
            return false;
        }
        Deki::Scene* scene = EditorApplication::Get().GetActiveScene();
        if (context.projectPath.empty() || !scene)
        {
            error = "no scene is open";
            return false;
        }
        Deki::Object* object = scene->FindDekiObject(args["object_id"].get<uint32_t>());
        if (!object)
        {
            error = "no object has that id";
            return false;
        }
        BakeRequest request;
        request.frames = args.value("frames", 0);
        request.pictureSize = args.value("picture_size", 0);
        request.path = args.value("path", std::string());
        request.software = args.value("renderer", std::string("gpu")) == "software";
        BakeOutcome outcome;
        if (!BakeObject(*object, context.projectPath, request, outcome, error))
        {
            return false;
        }
        resultJson = json{
            { "path", outcome.path },
            { "guid", outcome.guid },
            { "assigned", object->GetComponent<Deki3D::ImpostorComponent>() != nullptr },
            { "renderer", outcome.gpu ? "gpu" : "software" },
            { "frames", outcome.frames },
            { "picture_width", outcome.pictureWidth },
            { "picture_height", outcome.pictureHeight },
            { "bytes", outcome.bytes }
        }.dump();
        return true;
    }
};

REGISTER_EDITOR(BakeImpostorTool)

/// The Impostor's Inspector, with Bake, and what bakes it by itself: whenever
/// its pictures are missing or show another mesh, once the mesh has stayed
/// the same for a moment, so a tree being shaped is not baked at every step.
/// An object whose mesh another Impostor already pictured takes its pictures.
class ImpostorCustomEditor : public CustomEditor
{
public:
    const char* GetComponentName() const override { return "ImpostorComponent"; }

    void OnEditorUpdate(Deki::Component* comp) override
    {
        auto* impostor = static_cast<Deki3D::ImpostorComponent*>(comp);
        Deki::Object* object = impostor ? impostor->GetOwner() : nullptr;
        const Deki3D::MeshComponent* mesh = object ? object->GetComponent<Deki3D::MeshComponent>() : nullptr;
        const Deki3D::Mesh3D* geometry = mesh ? PicturedMesh(*mesh, impostor) : nullptr;
        if (!geometry)
        {
            m_Stamp = 0;
            return;
        }
        Look look;
        look.geometry = geometry;
        look.revision = geometry->revision;
        look.indexCount = geometry->indexCount;
        look.frames = impostor->frames;
        look.pictureSize = impostor->pictureSize;
        look.tint = mesh->tintColor.ToABGR8888();
        look.doubleSided = mesh->doubleSided;
        const Clock::time_point now = Clock::now();
        if (!(look == m_Look) || m_Stamp == 0)
        {
            m_Look = look;
            m_Stamp = StampOf(*geometry, MaterialsOf(*mesh), impostor->frames, impostor->pictureSize);
            m_ChangedAt = now;
            m_Error.clear();
        }
        if (Current(*impostor) || !m_Error.empty() || now - m_ChangedAt < std::chrono::seconds(1))
        {
            return;
        }
        Bake(*impostor, *object, /*reuse=*/true);
    }

    bool WantsInspectorOverride(Deki::Component*) override { return true; }

    void OnInspectorGUI(Deki::Component* comp) override
    {
        auto* impostor = static_cast<Deki3D::ImpostorComponent*>(comp);
        Deki::Object* object = impostor ? impostor->GetOwner() : nullptr;
        if (!object)
        {
            return;
        }
        auto& ui = EditorUI::Get();
        ui.PropertyField("pictures");
        ui.PropertyField("pixels");
        ui.PropertyField("frames");
        ui.PropertyField("pictureSize");
        ui.Spacing();
        if (ui.ActionButton(TrLabel("Bake")))
        {
            Bake(*impostor, *object, /*reuse=*/false);
        }
        if (!m_Error.empty())
        {
            ui.Hint(m_Error.c_str());
        }
        else if (!object->GetComponent<Deki3D::MeshComponent>())
        {
            ui.Hint(Tr("Needs a Mesh on the same object."));
        }
        else if (Current(*impostor))
        {
            ui.Hint(Tr("The pictures show the mesh as it is."));
        }
        else
        {
            ui.Hint(Tr("Bakes by itself once the mesh stops changing."));
        }
    }

private:
    using Clock = std::chrono::steady_clock;

    /// What is looked at every frame to see whether the mesh changed, before
    /// stamping all of it.
    struct Look
    {
        const Deki3D::Mesh3D* geometry = nullptr;
        uint32_t revision = 0;
        uint32_t indexCount = 0;
        int32_t frames = 0;
        int32_t pictureSize = 0;
        uint32_t tint = 0;
        bool doubleSided = false;

        bool operator==(const Look&) const = default;
    };

    bool Current(const Deki3D::ImpostorComponent& impostor) const
    {
        return m_Stamp != 0 && static_cast<uint32_t>(impostor.bakedFrom) == m_Stamp && HasPictures(impostor);
    }

    void Bake(Deki3D::ImpostorComponent& impostor, Deki::Object& object, bool reuse)
    {
        m_Error.clear();
        Deki::Scene* scene = EditorApplication::Get().GetActiveScene();
        if (reuse && scene && m_Stamp != 0)
        {
            // Another object with the same mesh: its pictures are these.
            const Deki3D::ImpostorComponent* same = nullptr;
            ForEachImpostor(*scene,
                            [&](const Deki3D::ImpostorComponent& other)
                            {
                                if (!same && &other != &impostor && static_cast<uint32_t>(other.bakedFrom) == m_Stamp &&
                                    HasPictures(other))
                                {
                                    same = &other;
                                }
                            });
            if (same)
            {
                impostor.pictures = same->pictures;
                impostor.bakedFrom = same->bakedFrom;
                CommandHistory::Instance().MarkDirty();
                return;
            }
        }
        BakeOutcome outcome;
        if (BakeObject(object, EditorApplication::Get().GetProjectPath(), BakeRequest{}, outcome, m_Error))
        {
            m_Error.clear();
            m_Stamp = static_cast<uint32_t>(impostor.bakedFrom);
            CommandHistory::Instance().MarkDirty();
            DEKI_LOG_INFO("Deki3D: baked the impostor of '%s' into %s", object.GetName().c_str(), outcome.path.c_str());
        }
        else
        {
            DEKI_LOG_WARNING("Deki3D: the impostor of '%s' was not baked: %s", object.GetName().c_str(),
                             m_Error.c_str());
        }
    }

    Look m_Look;
    uint32_t m_Stamp = 0;
    Clock::time_point m_ChangedAt;
    std::string m_Error;
};

REGISTER_EDITOR(ImpostorCustomEditor)

/// An impostor the way a target stores it: for one with OpenGL its pictures
/// compressed to ETC2 (a quarter the size of RGBA8888 and read as fast by its
/// GPU, deki-rendering's Etc2.h), as they are for any other. Pictures are
/// drawn without mipmaps, so the one level is enough.
bool EncodeImpostorForTarget(const AssetExportContext& ctx)
{
    std::ifstream in(ctx.absolutePath, std::ios::binary);
    std::vector<uint8_t> file((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    Deki3D::ImpostorFileHeader header{};
    const bool parsed = file.size() >= sizeof(header);
    if (parsed)
    {
        std::memcpy(&header, file.data(), sizeof(header));
    }
    const PlatformConfig* platform =
        ctx.target.platformId.empty() ? nullptr : PlatformRegistry::Instance().GetPlatform(ctx.target.platformId);
    const bool gpu = platform && platform->Capabilities().count("opengl") != 0;
    const bool rgba = parsed && static_cast<Deki3D::TexelFormat>(header.format) == Deki3D::TexelFormat::RGBA8888;
    const uint32_t width = parsed ? static_cast<uint32_t>(header.frames) * header.frameWidth *
                                        (header.surface == static_cast<uint8_t>(Deki3D::SurfaceLayer::Right) ? 2u : 1u)
                                  : 0;
    const uint32_t height = parsed ? static_cast<uint32_t>(header.frames) * header.frameHeight *
                                         (header.surface == static_cast<uint8_t>(Deki3D::SurfaceLayer::Below) ? 2u : 1u)
                                   : 0;
    const bool whole = parsed && header.pixelBytes == static_cast<uint64_t>(width) * height * 4 &&
                       file.size() >= sizeof(header) + header.pixelBytes;

    std::ofstream out(ctx.outPath, std::ios::binary | std::ios::trunc);
    if (!gpu || !rgba || !whole)
    {
        // As it is: for a target without a GPU, and for a file this does not
        // know how to compress (the loader says what is wrong with it).
        out.write(reinterpret_cast<const char*>(file.data()), static_cast<std::streamsize>(file.size()));
    }
    else
    {
        std::vector<uint8_t> blocks(DekiRendering::Etc2ImageBytes(DekiRendering::Etc2Format::RGBA8,
                                                                  static_cast<int>(width), static_cast<int>(height)));
        // The pictures weighed as the eye sees colour; the surface beside them
        // is normals and depth, every channel counting the same. Each half is
        // whole blocks (its sides are powers of two of at least 4), encoded
        // on its own and laid back where it was.
        const uint8_t* pixels = file.data() + sizeof(header);
        const bool right = header.surface == static_cast<uint8_t>(Deki3D::SurfaceLayer::Right);
        const int halfW = static_cast<int>(right ? width / 2 : width);
        const int halfH = static_cast<int>(right ? height : height / 2);
        const size_t halfBlocks = DekiRendering::Etc2ImageBytes(DekiRendering::Etc2Format::RGBA8, halfW, halfH);
        std::vector<uint8_t> half(static_cast<size_t>(halfW) * halfH * 4);
        std::vector<uint8_t> encoded[2] = { std::vector<uint8_t>(halfBlocks), std::vector<uint8_t>(halfBlocks) };
        for (int side = 0; side < 2; ++side)
        {
            for (int y = 0; y < halfH; ++y)
            {
                const int sx = right && side == 1 ? halfW : 0;
                const int sy = !right && side == 1 ? halfH + y : y;
                std::memcpy(half.data() + static_cast<size_t>(y) * halfW * 4,
                            pixels + (static_cast<size_t>(sy) * width + sx) * 4, static_cast<size_t>(halfW) * 4);
            }
            DekiRendering::EncodeEtc2Image(
                DekiRendering::Etc2Format::RGBA8, half.data(), halfW, halfH, encoded[side].data(),
                side == 0 ? DekiRendering::Etc2Weights::Eye : DekiRendering::Etc2Weights::Even);
        }
        const size_t rowBytes = static_cast<size_t>(halfW / 4) * 16;
        for (int by = 0; by < halfH / 4; ++by)
        {
            for (int side = 0; side < 2; ++side)
            {
                // Beside: each row of blocks is the pictures' then the surface's.
                // Below: all the pictures' rows, then all the surface's.
                const size_t to = right ? (static_cast<size_t>(by) * 2 + side) * rowBytes
                                        : (static_cast<size_t>(side) * (halfH / 4) + by) * rowBytes;
                std::memcpy(blocks.data() + to, encoded[side].data() + static_cast<size_t>(by) * rowBytes, rowBytes);
            }
        }
        header.format = static_cast<uint8_t>(Deki3D::TexelFormat::ETC2_RGBA8);
        header.padding[0] = 1;  // mipmap levels
        header.pixelBytes = static_cast<uint32_t>(blocks.size());
        out.write(reinterpret_cast<const char*>(&header), sizeof(header));
        out.write(reinterpret_cast<const char*>(blocks.data()), static_cast<std::streamsize>(blocks.size()));
    }
    if (!out)
    {
        *ctx.error = ctx.relativePath + ": could not be written for " + ctx.target.platformId;
        return false;
    }
    return true;
}

// A static initialiser, as the model types' is (Deki3DAssetTypes.cpp).
struct ImpostorAssetRegistrar
{
    ImpostorAssetRegistrar()
    {
        AssetTypeRegistry::Instance().RegisterCategory(".impostor", AssetCategory::Data);
        // Into the cache under its GUID, where every asset loads from and a
        // build takes it from.
        AssetPipeline::OnStarted(
            [](AssetPipeline* pipeline)
            {
                pipeline->RegisterExportEncoder(".impostor", EncodeImpostorForTarget);
                pipeline->RegisterCacheHandler(
                    ".impostor",
                    [](const AssetCacheContext& ctx)
                    {
                        if (ctx.hasCachedVersion && ctx.cacheIsFresh)
                        {
                            return AssetCacheResult::Cached;
                        }
                        std::error_code ec;
                        fs::create_directories(fs::path(ctx.cachePath).parent_path(), ec);
                        fs::copy_file(ctx.absolutePath, ctx.cachePath, fs::copy_options::overwrite_existing, ec);
                        if (ec)
                        {
                            DEKI_LOG_WARNING("Deki3D: %s could not be copied into the asset cache",
                                             ctx.relativePath.c_str());
                            return AssetCacheResult::NotCached;
                        }
                        return AssetCacheResult::Cached;
                    });
            });
    }
};
static ImpostorAssetRegistrar s_ImpostorAssetRegistrar;

}  // namespace
}  // namespace DekiEditor

#endif  // DEKI_EDITOR

#include "Mesh3DPass.h"
#include "Deki3DInit.h"

#include "Deki3DPackage.h"  // which features this build has
#include "Mesh3DSettings.h"
#include "Math3D.h"
#include "MeshComponent.h"
#include "MeshStandInComponent.h"

#include "deki-rendering/CameraComponent.h"
#include "deki-rendering/DekiRenderer.h"  // DekiRendering::RenderContext
#include "deki-rendering/DekiRenderPassRegistry.h"
#include "deki-rendering/DirtyRegion.h"
#include "deki-rendering/QuadBlit.h"  // NoteWritten
#include "deki-rendering/RenderingFeatures.h"
#ifdef DEKI_FEATURE_LIGHTS
#include "deki-rendering/Light.h"
#endif

#include <deki/Engine.h>
#include <deki/LogSystem.h>
#include <deki/Object.h>
#include <deki/Scene.h>
#include <deki/Time.h>
#include <deki/profiling/Profiler.h>
#include "deki-rendering/FrameDebug.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <string>
#include <unordered_set>
#include <vector>

namespace Deki3D
{
namespace
{

/// What a shadow map holds, as one number (FNV-1a over what makes it): 0
/// when part of it is not tracked and may change every frame.
class ShadowKey
{
public:
    void Add(const void* bytes, size_t count)
    {
        const uint8_t* b = static_cast<const uint8_t*>(bytes);
        for (size_t i = 0; i < count; ++i)
        {
            m_Hash = (m_Hash ^ b[i]) * 1099511628211ull;
        }
        m_Hash = (m_Hash ^ count) * 1099511628211ull;
    }

    /// A caster's geometry as drawn and its materials.
    void Add(const Mesh3D& mesh, const Material3D* materials, size_t materialCount)
    {
        if (mesh.revision == 0)
        {
            m_Tracked = false;
        }
        const Mesh3D* at = &mesh;
        Add(&at, sizeof(at));
        Add(&mesh.revision, sizeof(mesh.revision));
        // The pieces in any order: a depth map is the same whichever is
        // drawn first.
        uint64_t pieces = 0;
        for (uint16_t s = 0; s < mesh.submeshCount; ++s)
        {
            const Submesh3D& sub = mesh.submeshes[s];
            uint64_t piece = (static_cast<uint64_t>(sub.firstIndex) * 0x9E3779B97F4A7C15ull) ^
                             (static_cast<uint64_t>(sub.indexCount) * 0xC2B2AE3D27D4EB4Full) ^ sub.materialIndex;
            piece ^= piece >> 29;
            pieces += piece * 0xBF58476D1CE4E5B9ull;
        }
        Add(&pieces, sizeof(pieces));
        for (size_t m = 0; m < materialCount; ++m)
        {
            const Material3D& material = materials[m];
            Add(&material.shader, sizeof(material.shader));
            Add(&material.alphaTest, sizeof(material.alphaTest));
            if (material.alphaTest && material.texture)
            {
                if (material.texture->revision == 0)
                {
                    m_Tracked = false;
                }
                Add(&material.texture, sizeof(material.texture));
                Add(&material.texture->revision, sizeof(material.texture->revision));
            }
        }
    }

    uint64_t Value() const { return !m_Tracked ? 0 : (m_Hash != 0 ? m_Hash : 1); }

private:
    uint64_t m_Hash = 14695981039346656037ull;
    bool m_Tracked = true;
};

constexpr float kPi = 3.14159265358979323846f;

// How far from the camera, in metres, the sun's shadows reach in a world
// wider than this: past it nothing casts them, and nearer they stay sharp.
constexpr float kShadowReach = 150.0f;
// And how far its far map reaches past that, coarser: trees and hills far
// off cast shadows too, for one map drawn when the camera crosses a line a
// quarter of this apart and one more read for a pixel only past the first.
constexpr float kFarShadowReach = 600.0f;

// A stand-in starts to come in over its mesh while the mesh is this much
// larger than the size it gives way at.
constexpr float kStandInComesIn = 1.3f;

/// Multiplies two 0xAABBGGRR colours channel by channel. White leaves the
/// other unchanged.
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

/// The camera's world rotation as a basis. The engine stores angles, so the
/// view matrix is built from a position and a direction, not by inverting a
/// matrix.
Deki::Mat4 CameraRotation(const Deki::Object* obj)
{
#ifdef DEKI_TRANSFORM_3D
    return Mul(RotateZ(obj->GetWorldRotation()),
               Mul(RotateY(obj->GetWorldRotationY()), RotateX(obj->GetWorldRotationX())));
#else
    return RotateZ(obj->GetWorldRotation());
#endif
}

/// Depth-first search of a subtree for the first component that passes `pick`.
/// Must search below the roots: Scene::GetObjects() returns only the roots,
/// and the scaffold puts every object, the camera included, under one root.
template <typename T, typename Pick>
const T* FindInSubtree(const Deki::Object* object, Pick pick)
{
    if (!object)
    {
        return nullptr;
    }
    if (const T* found = object->GetComponent<T>(); found && pick(*found))
    {
        return found;
    }
    for (const Deki::Object* child : object->GetChildren())
    {
        if (const T* found = FindInSubtree<T>(child, pick))
        {
            return found;
        }
    }
    return nullptr;
}

template <typename T, typename Pick>
const T* FindInScene(const Deki::Scene* scene, Pick pick)
{
    if (!scene)
    {
        return nullptr;
    }
    for (const Deki::Object* root : scene->GetObjects())
    {
        if (const T* found = FindInSubtree<T>(root, pick))
        {
            return found;
        }
    }
    return nullptr;
}

template <typename T, typename Pick>
const T* FindInScene(const Deki::Object* anyObject, Pick pick)
{
    return FindInScene<T>(anyObject ? anyObject->GetOwnerScene() : nullptr, pick);
}

/// The object's world transform as a matrix.
Deki::Mat4 ModelOf(const Deki::Object* obj)
{
#ifdef DEKI_TRANSFORM_3D
    return Compose(obj->GetWorldX(), obj->GetWorldY(), obj->GetWorldZ(), obj->GetWorldRotationX(),
                   obj->GetWorldRotationY(), obj->GetWorldRotation(), obj->GetWorldScaleX(), obj->GetWorldScaleY(),
                   obj->GetWorldScaleZ());
#else
    return Compose(obj->GetWorldX(), obj->GetWorldY(), 0.0f, 0.0f, 0.0f, obj->GetWorldRotation(), obj->GetWorldScaleX(),
                   obj->GetWorldScaleY(), 1.0f);
#endif
}

/// `place`, somewhere in the world, in `obj`'s own space: unturned, unmoved
/// and unscaled by it.
Deki::Vector3 InObjectSpace(const Deki::Object* obj, const Deki::Vector3& place)
{
#ifdef DEKI_TRANSFORM_3D
    const Deki::Vector3 origin(obj->GetWorldX(), obj->GetWorldY(), obj->GetWorldZ());
    const Deki::Vector3 size(obj->GetWorldScaleX(), obj->GetWorldScaleY(), obj->GetWorldScaleZ());
    const Deki::Mat4 rotation = Mul(RotateZ(obj->GetWorldRotation()),
                                    Mul(RotateY(obj->GetWorldRotationY()), RotateX(obj->GetWorldRotationX())));
#else
    const Deki::Vector3 origin(obj->GetWorldX(), obj->GetWorldY(), 0.0f);
    const Deki::Vector3 size(obj->GetWorldScaleX(), obj->GetWorldScaleY(), 1.0f);
    const Deki::Mat4 rotation = RotateZ(obj->GetWorldRotation());
#endif
    const Deki::Vector3 offset = place - origin;
    const auto along = [&](const Deki::Vector3& axis, float scale)
    {
        const float length = offset.Dot(TransformDirection(rotation, axis));
        return std::fabs(scale) > 1e-6f ? length / scale : length;
    };
    return Deki::Vector3(along(Deki::Vector3(1.0f, 0.0f, 0.0f), size.x), along(Deki::Vector3(0.0f, 1.0f, 0.0f), size.y),
                         along(Deki::Vector3(0.0f, 0.0f, 1.0f), size.z));
}

/// Every active object below `object`, itself included, in depth-first order.
template <typename Visit>
void VisitActive(const Deki::Object* object, Visit visit)
{
    if (!object || !object->IsActive())
    {
        return;
    }
    visit(object);
    for (const Deki::Object* child : object->GetChildren())
    {
        VisitActive(child, visit);
    }
}

bool IsPerspective(const DekiRendering::CameraComponent& c)
{
    return c.projection == Deki::ProjectionMode::Perspective;
}

}  // namespace

Mesh3DPass::~Mesh3DPass()
{
#ifdef DEKI_CAPABILITY_OPENGL
    if (m_Gpu)
    {
        DestroyGpuBackend(m_Gpu);
    }
#endif
}

Mesh3DBackend* Mesh3DPass::Gpu()
{
#ifdef DEKI_CAPABILITY_OPENGL
    if (!m_GpuTried)
    {
        m_GpuTried = true;
        m_Gpu = CreateGpuBackend();
        if (m_Gpu)
        {
            DEKI_LOG_INFO("Mesh3DPass: drawing meshes with %s", GpuBackendName());
        }
    }
#endif
    return m_Gpu;
}

bool Mesh3DPass::InSoftware([[maybe_unused]] const Deki::Scene* scene) const
{
#ifdef DEKI_CAPABILITY_OPENGL
    if (m_GpuTried && !m_Gpu)
    {
        return true;
    }
    const Mesh3DSettings* settings =
        FindInScene<Mesh3DSettings>(scene, [](const Mesh3DSettings&) { return true; });
    return settings && settings->renderer == Mesh3DRenderer::Software;
#else
    return true;
#endif
}

bool Mesh3DPass::DrawsInStrips(Deki::Scene* scene) const
{
    const uint32_t serial = Deki::Engine::GetInstance().GetSceneSystem().GetRootSceneSerial();
    // With nothing 3D in the scene there is nothing it draws.
    return ((m_WholeSceneSerial == 0 || serial != m_WholeSceneSerial) && InSoftware(scene)) || DrawsOnlyInBlits(scene);
}

bool Mesh3DPass::DrawsInBlits(Deki::Scene* scene) const
{
    // With nothing 3D in the scene there is nothing it writes.
    return !InSoftware(scene) || DrawsOnlyInBlits(scene);
}

bool Mesh3DPass::DrawsOnlyInBlits(Deki::Scene* scene) const
{
    return !FindInScene<MeshComponent>(scene, [](const MeshComponent&) { return true; });
}

void Mesh3DPass::NoStrips(const char* why)
{
    if (m_WholeSceneSerial != m_SceneSerial)
    {
        m_WholeSceneSerial = m_SceneSerial;
        DEKI_LOG_WARNING("Mesh3DPass: %s, so the scene is drawn in whole frames, not strips, which is slower", why);
    }
}

namespace
{
/// Adds `values` to `hash`, one number for all of them.
void Mix(uint64_t& hash, std::initializer_list<float> values)
{
    for (const float value : values)
    {
        uint32_t bits = 0;
        std::memcpy(&bits, &value, sizeof(bits));
        hash = (hash ^ bits) * 1099511628211ull;
        hash ^= hash >> 32;
    }
}

void Mix(uint64_t& hash, const void* what, uint32_t revision)
{
    hash = (hash ^ reinterpret_cast<uintptr_t>(what)) * 1099511628211ull;
    hash = (hash ^ revision) * 1099511628211ull;
    hash ^= hash >> 32;
}

/// What a perspective camera shows, to clip space: where it looks from and
/// along, and how wide.
struct Eyepiece
{
    Deki::Vector3 at;
    Deki::Mat4 view;
    Deki::Mat4 projection;
};
Eyepiece EyepieceOf(const DekiRendering::CameraComponent& lens, const Deki::Vector3& at, const Deki::Mat4& basis,
                    int32_t width, int32_t height)
{
    const Deki::Vector3 forward = TransformDirection(basis, Deki::Vector3(0.0f, 0.0f, -1.0f));
    const Deki::Vector3 up = TransformDirection(basis, Deki::Vector3(0.0f, 1.0f, 0.0f));
    const float aspect = static_cast<float>(width) / static_cast<float>(height);
    // The field of view is vertical on every screen; a wider one sees more at
    // the sides.
    return { at, LookAt(at, at + forward, up),
             Perspective(lens.fieldOfView * kPi / 180.0f, aspect, lens.nearPlane, lens.farPlane) };
}

/// Where an object is.
void Mix(uint64_t& hash, const Deki::Object* obj)
{
    const Deki::Mat4 model = ModelOf(obj);
    for (int column = 0; column < 4; ++column)
    {
        Mix(hash, { model.m[column][0], model.m[column][1], model.m[column][2] });
    }
}
}  // namespace

void Mesh3DPass::AddChanges(Deki::Object* obj, const DekiRendering::RenderContext& ctx,
                            [[maybe_unused]] DekiRendering::DirtyRegion& changed)
{
    if (!obj || !ctx.camera || !ctx.camera->GetOwner())
    {
        return;
    }
    if (m_MeasuredFrame != ctx.contentFrame)
    {
        // The frame's first: the eye, the settings and the lights.
        m_MeasuredFrame = ctx.contentFrame;
        const DekiRendering::CameraComponent& camera = *ctx.camera;
        m_Measured = 14695981039346656037ull;
        Mix(m_Measured, camera.GetOwner());
        Mix(m_Measured, { static_cast<float>(ctx.width), static_cast<float>(ctx.height), camera.fieldOfView,
                          camera.nearPlane, camera.farPlane });
        const Mesh3DSettings* const settings =
            FindInScene<Mesh3DSettings>(obj, [](const Mesh3DSettings&) { return true; });
        if (settings)
        {
            Mix(m_Measured,
                { static_cast<float>(settings->softwareAntialiasing), static_cast<float>(settings->TileSize()),
                  settings->perspectiveCorrect ? 1.0f : 0.0f, settings->linearError,
                  static_cast<float>(settings->pixels), settings->smoothEdges ? 1.0f : 0.0f,
                  settings->vertexSnap ? 1.0f : 0.0f });
        }
#ifdef DEKI_FEATURE_LIGHTS
        static std::vector<const DekiRendering::Light*> s_Lights;
        DekiRendering::Light::InScene(obj->GetOwnerScene(), s_Lights);
        for (const DekiRendering::Light* light : s_Lights)
        {
            Mix(m_Measured, light->GetOwner());
            Mix(m_Measured, { static_cast<float>(light->type), static_cast<float>(light->color.r),
                              static_cast<float>(light->color.g), static_cast<float>(light->color.b),
                              light->intensity, light->skyAndGround ? 1.0f : 0.0f,
                              static_cast<float>(light->groundColor.r), static_cast<float>(light->groundColor.g),
                              static_cast<float>(light->groundColor.b), light->range, light->spotAngle,
                              light->spotSoftness, light->yaw, light->pitch, static_cast<float>(light->bands) });
        }
#endif
        if (!IsPerspective(camera) || m_Measured == 0)
        {
            m_Measured = 0;
        }
        else
        {
            const Deki::Object* const eye = camera.GetOwner();
#ifdef DEKI_TRANSFORM_3D
            const float eyeZ = eye->GetWorldZ();
#else
            const float eyeZ = 0.0f;
#endif
            const Eyepiece eyepiece =
                EyepieceOf(camera, Deki::Vector3(eye->GetWorldX(), eye->GetWorldY(), eyeZ), CameraRotation(eye),
                           ctx.width, ctx.height);
            m_MeasuredToClip = Mul(eyepiece.projection, eyepiece.view);
            m_Spans.assign(static_cast<size_t>((ctx.height + kSpanRows - 1) / kSpanRows), Span{ ctx.width, 0 });
        }
    }
    const MeshComponent* const mesh = obj->GetComponent<MeshComponent>();
    if (m_Measured == 0 || !mesh)
    {
        return;
    }
    const Mesh3D* const geometry = mesh->Resolve();
    bool known = !mesh->IsBackdrop() && !mesh->IsOverlay() && !obj->GetComponent<MeshStandInComponent>() &&
                 (!geometry || geometry->revision != 0);
    if (geometry && known)
    {
        Mix(m_Measured, obj);
        Mix(m_Measured, geometry, geometry->revision);
        AddSpans(geometry->boundsMin, geometry->boundsMax, Mul(m_MeasuredToClip, ModelOf(obj)), ctx.width, ctx.height);
        BuildMaterials(*mesh, mesh->shading);
        for (const Material3D& material : m_Materials)
        {
            known = known && (!material.texture || material.texture->revision != 0);
            Mix(m_Measured, material.texture, material.texture ? material.texture->revision : 0);
            Mix(m_Measured, nullptr, material.tint);
            Mix(m_Measured, { static_cast<float>(material.shading), material.doubleSided ? 1.0f : 0.0f,
                              material.alphaTest ? 1.0f : 0.0f, material.opacity });
        }
    }
    if (!known)
    {
        m_Measured = 0;
    }
}

void Mesh3DPass::FinishChanges(const DekiRendering::RenderContext& ctx, DekiRendering::DirtyRegion& changed)
{
    if (m_MeasuredFrame != ctx.contentFrame)
    {
        // No mesh this frame. Gone since the last, they leave their place.
        m_MeasuredFrame = ctx.contentFrame;
        m_Measured = 0;
        if (m_KeptActive)
        {
            m_KeptActive = false;
            m_Kept = 0;
            changed.SetFull();
        }
        m_LastSpans.clear();
        return;
    }
    if (m_Measured == 0)
    {
        m_Spans.clear();
    }
    if (m_Measured == 0 || m_Measured != m_Kept)
    {
        if (m_Spans.empty() || m_Spans.size() != m_LastSpans.size() || !m_KeptActive)
        {
            changed.SetFull();
        }
        else
        {
            // Where they were and where they are. Rows are taken together as
            // the strips are, which draw and send one part each.
            const size_t step = static_cast<size_t>(std::max<int32_t>(1, m_StripRows / kSpanRows));
            for (size_t row = 0; row < m_Spans.size(); row += step)
            {
                Span both{ ctx.width, 0 };
                for (size_t i = row; i < std::min(row + step, m_Spans.size()); ++i)
                {
                    both.left = std::min({ both.left, m_Spans[i].left, m_LastSpans[i].left });
                    both.right = std::max({ both.right, m_Spans[i].right, m_LastSpans[i].right });
                }
                if (both.left < both.right)
                {
                    changed.Add(both.left, static_cast<int32_t>(row) * kSpanRows, both.right,
                                static_cast<int32_t>(row + step) * kSpanRows);
                }
            }
        }
    }
    m_LastSpans = m_Spans;
}

void Mesh3DPass::AddSpans(const Deki::Vector3& boxMin, const Deki::Vector3& boxMax, const Deki::Mat4& toClip,
                          int32_t width, int32_t height)
{
    if (m_Spans.empty())
    {
        return;
    }
    float x[8], y[8];
    for (int i = 0; i < 8; ++i)
    {
        float w = 1.0f;
        const Deki::Vector3 at = TransformPoint(toClip,
                                                Deki::Vector3((i & 1) ? boxMax.x : boxMin.x,
                                                              (i & 2) ? boxMax.y : boxMin.y,
                                                              (i & 4) ? boxMax.z : boxMin.z),
                                                w);
        if (!(at.z + w > 0.0f) || !(w > 0.0f))
        {
            m_Spans.clear();
            return;
        }
        x[i] = (at.x / w * 0.5f + 0.5f) * static_cast<float>(width);
        y[i] = (0.5f - at.y / w * 0.5f) * static_cast<float>(height);
    }
    // What the corners enclose: in a row, from the leftmost to the rightmost
    // of the box's edges, which are all its outline is made of. A little wider, for what is rounded on
    // the way and pixels made from their neighbours.
    constexpr float kAround = 3.0f;
    const float rows = static_cast<float>(kSpanRows);
    for (int a = 0; a < 8; ++a)
    {
        for (int b : { a | 1, a | 2, a | 4 })
        {
            if (b == a)
            {
                continue;
            }
            const float top = std::min(y[a], y[b]), bottom = std::max(y[a], y[b]);
            const float slope = bottom - top > 1.0e-3f ? (x[b] - x[a]) / (y[b] - y[a]) : 0.0f;
            const float past = static_cast<float>(m_Spans.size());
            const int first = static_cast<int>(std::max(0.0f, std::min(past, std::floor((top - kAround) / rows))));
            const int last = static_cast<int>(std::max(-1.0f, std::min(past - 1.0f, std::floor((bottom + kAround) / rows))));
            for (int row = first; row <= last; ++row)
            {
                float left = std::min(x[a], x[b]), right = std::max(x[a], x[b]);
                if (slope != 0.0f)
                {
                    const float upper = static_cast<float>(row) * rows - kAround, lower = upper + rows + 2.0f * kAround;
                    const float atUpper = x[a] + (upper - y[a]) * slope, atLower = x[a] + (lower - y[a]) * slope;
                    left = std::max(left, std::min(atUpper, atLower));
                    right = std::min(right, std::max(atUpper, atLower));
                }
                Span& span = m_Spans[static_cast<size_t>(row)];
                const float most = static_cast<float>(width);
                span.left = std::min(span.left, static_cast<int32_t>(std::max(0.0f, std::min(most, left - kAround))));
                span.right = std::max(span.right, static_cast<int32_t>(std::max(0.0f, std::min(most, right + kAround + 1.0f))));
            }
        }
    }
}

void Mesh3DPass::BeginFrame(DekiRendering::RenderContext& ctx)
{
    DEKI_PROFILE_SCOPE_C("rendering", "3D begin frame");
    m_Strips = ctx.contentFrame != 0 && ctx.viewHeight > 0;
    m_HadMesh = false;
    m_StripFilled = false;
    m_TookClear = false;
    m_LaterStrip = m_Strips && ctx.contentFrame == m_StripFrame;
    m_StripTop = ctx.viewTop;
    m_StripRows = ctx.height;
    m_StripPart = ctx.redraw;
    if (m_Strips && !m_LaterStrip && m_MeasuredFrame == ctx.contentFrame && m_Measured != 0 && m_Measured == m_Kept)
    {
        // Nothing of the meshes changed since the last frame, so its
        // triangles are this one's too.
        m_StripFrame = ctx.contentFrame;
        m_LaterStrip = true;
    }
    if (m_LaterStrip)
    {
        // The frame's triangles are kept from its first strip.
        m_Buffer = ctx.buffer;
        m_Started = true;
        m_Active = m_StripFrameActive;
        m_Pending = false;
        return;
    }
    m_StripFrame = m_Strips ? ctx.contentFrame : 0;
    m_StripFrameActive = false;
    m_Kept = 0;
    m_KeptActive = false;
    // The frame before this one, as the backend counted it.
    if (m_Started && m_Backend)
    {
        MeshFrameStats stats = m_Backend->TakeStats();
        stats.width = m_Width;
        stats.height = m_Height;
        if (stats.draws + stats.mirrorDraws + stats.shadowDraws > 0)
        {
            NoteMeshStats(stats);
        }
    }
    m_Active = false;
    m_Started = false;
    m_Pending = false;
    m_BackdropCount = 0;
    m_GroundCount = 0;
    m_OverlayCount = 0;
    m_LaidOverCount = 0;

    if (!ctx.camera || !ctx.buffer || ctx.width <= 0 || ctx.height <= 0)
    {
        return;
    }

    m_Camera = ctx.camera;
    m_Buffer = ctx.buffer;
    m_Width = ctx.viewWidth > 0 ? ctx.viewWidth : ctx.width;
    m_Height = ctx.viewHeight > 0 ? ctx.viewHeight : ctx.height;
    m_Format = ctx.format;
    m_SceneSerial = Deki::Engine::GetInstance().GetSceneSystem().GetRootSceneSerial();
    if (m_Strips && ctx.width < m_Width)
    {
        NoStrips("strips of columns hold no rows of 3D tiles");
        // Not started, so nothing of this frame draws.
        m_Started = true;
    }
}

/// Sets up the projection when the first object comes past. Not done in
/// BeginFrame: finding the scene's 3D camera needs an object in the scene, and
/// the renderer's camera may not be one (in the editor the viewport owns it).
void Mesh3DPass::Start(const Deki::Object* sceneObject)
{
    DEKI_PROFILE_SCOPE_C("rendering", "3D start");
    m_Started = true;
    m_Active = false;

    Deki::Object* cameraObject = m_Camera ? m_Camera->GetOwner() : nullptr;
    if (!cameraObject)
    {
        return;
    }

    // A perspective camera draws the meshes through its own view. The editor's
    // viewport camera is orthographic and not in the scene, so it borrows the
    // lens of the scene's perspective camera. A scene with no perspective
    // camera draws no meshes.
    const bool throughSceneCamera = IsPerspective(*m_Camera);
    const DekiRendering::CameraComponent* lens =
        throughSceneCamera ? m_Camera : FindInScene<DekiRendering::CameraComponent>(sceneObject, IsPerspective);
    if (!lens)
    {
        return;
    }

    const float fovY = lens->fieldOfView * kPi / 180.0f;

#ifdef DEKI_TRANSFORM_3D
    float camZ = cameraObject->GetWorldZ();
#else
    float camZ = 0.0f;
#endif

    if (!throughSceneCamera)
    {
        // Previewing through the editor's camera. Pull back until the plane
        // z = 0 covers exactly what the editor shows in 2D, so zooming the
        // viewport scales the 3D with it.
        const float visibleHeight = m_Camera->GetVisibleHeight(m_Width, m_Height);
        const float halfAngle = std::tan(fovY * 0.5f);
        if (visibleHeight > 0.0f && halfAngle > 0.0f)
        {
            camZ += (visibleHeight * 0.5f) / halfAngle;
        }
    }

    const Deki::Vector3 eye(cameraObject->GetWorldX(), cameraObject->GetWorldY(), camZ);

    // The editor's camera is a 2D pan and zoom, so the preview looks straight
    // down -Z instead of using its rotation.
    const Deki::Mat4 basis = throughSceneCamera ? CameraRotation(cameraObject) : Deki::Mat4::Identity();
    const Eyepiece eyepiece = EyepieceOf(*lens, eye, basis, m_Width, m_Height);
    m_ViewProjection = Mul(eyepiece.projection, eyepiece.view);
    m_View = eyepiece.view;
    m_Projection = eyepiece.projection;
    m_PixelsAtOne = static_cast<float>(m_Height) * 0.5f / std::max(std::tan(fovY * 0.5f), 1e-4f);
    m_Eye = eye;

    // How to draw: the scene's Mesh3DSettings, or its defaults when the scene
    // has none.
    static const Mesh3DSettings kDeclared{};
    const Mesh3DSettings* settings =
        FindInScene<Mesh3DSettings>(sceneObject, [](const Mesh3DSettings&) { return true; });
    const Mesh3DSettings& cam3d = settings ? *settings : kDeclared;

    m_Config = RasterConfig{};
    m_Config.tileSize = cam3d.TileSize();
    // A strip is in fast memory whole, so its tiles are there for the depth
    // and to share the work out, not to stay in a cache.
    // A multiple of 64 wide, so that a tile's rows begin where wide loads and
    // stores can whatever the bytes a pixel.
    constexpr int kStripTiles = 5;
    m_Config.tileWidth = m_Strips ? (m_Config.tileSize * kStripTiles + 63) / 64 * 64 : 0;
    m_Config.linearError = cam3d.linearError;
    m_Config.pixels = cam3d.pixels;
    m_Config.smoothEdges = cam3d.smoothEdges;
    m_Config.perspectiveCorrect = cam3d.perspectiveCorrect;
    m_Config.vertexSnap = cam3d.vertexSnap;

    GatherLights(sceneObject);
    // The haze a backdrop gives the scene: a sky's horizon colour.
    m_Config.haze = Haze3D{};
    m_Config.eye = eye;
    m_Config.toClip = m_ViewProjection;
    if (const MeshComponent* backdrop =
            FindInScene<MeshComponent>(sceneObject, [](const MeshComponent& mesh) { return mesh.IsBackdrop(); }))
    {
        if (!backdrop->ProvideHaze(m_Config.haze))
        {
            m_Config.haze = Haze3D{};
        }
        if (!backdrop->ProvideCloudShade(m_Config.clouds))
        {
            m_Config.clouds = CloudShade3D{};
        }
        if (!backdrop->ProvideWeather(m_Config.weather))
        {
            m_Config.weather = Weather3D{};
        }
        if (!backdrop->ProvideGrade(m_Config.grade))
        {
            m_Config.grade = Grade3D{};
        }
    }
    // The scene's wind, a sky's; else a steady one, whose air has moved as
    // far as the time says.
    if (!SceneWind(sceneObject, m_Config.wind))
    {
        const double moved = static_cast<double>(Deki::Time::GetTimeUs()) * 1e-6 * Wind3D::kGustSpeed;
        const auto repeat = [](double v)
        { return static_cast<float>(v - std::floor(v / Wind3D::kRepeat) * Wind3D::kRepeat); };
        m_Config.wind.movedX = repeat(moved * m_Config.wind.towardX);
        m_Config.wind.movedZ = repeat(moved * m_Config.wind.towardZ);
    }
    if (const MeshComponent* water =
            FindInScene<MeshComponent>(sceneObject, [](const MeshComponent& mesh) { return mesh.levelWater; }))
    {
        m_Config.waterLevel = water->GetOwner() ? water->GetOwner()->GetWorldY() : m_Config.waterLevel;
    }
    PlanShadows(sceneObject);
    // Only when each frame starts from a clear: a frame kept from the last
    // one must be whole in the buffer, not partly on the GPU.
    m_Config.composeOnGpu = cam3d.composeOnGpu && m_Camera->clearEveryFrame;
    m_Config.samples = static_cast<int>(cam3d.antialiasing);
    m_Config.softwareSamples = static_cast<int>(cam3d.softwareAntialiasing);
#ifdef DEKI_EDITOR
    // Must stay one thread inside the editor, whatever the scene asks for.
    // The editor unloads package DLLs for hot reload, and joining a thread
    // while a DLL unloads deadlocks on the Windows loader lock; the process
    // then cannot be killed, not even forcibly.
    //
    // A device or desktop build links its packages, so nothing is unloaded
    // and the workers are safe. The output is identical either way (the
    // rasteriser's tests assert it); only the speed differs.
    m_Config.threadCount = 1;
#else
    m_Config.threadCount = cam3d.fillThreads;
#endif

    // The GPU unless the scene asks for software or there is none. A scene
    // that insists on the GPU where there is none still draws, in software,
    // and says why once.
    m_Backend = &m_Raster;
    if (cam3d.renderer != Mesh3DRenderer::Software)
    {
        if (Mesh3DBackend* gpu = Gpu())
        {
            m_Backend = gpu;
        }
        else if (cam3d.renderer == Mesh3DRenderer::GPU)
        {
            static bool s_Warned = false;
            if (!s_Warned)
            {
                s_Warned = true;
                DEKI_LOG_WARNING("Mesh3DPass: the scene asks for the GPU, but this platform has no OpenGL; drawing "
                                 "in software");
            }
        }
    }

    // A frame the Frame Debugger takes apart is timed draw by draw.
    if (DekiRendering::FrameDebug::Capturing() && m_Backend == m_Gpu)
    {
        RequestDrawTimes();
    }
    m_TimedSeen = 0;
    if (m_Strips && m_Backend != &m_Raster)
    {
        NoStrips("a GPU draws its meshes");
        return;
    }
    // Nowhere to draw yet when it is drawn in strips: each is given as it is
    // filled.
    m_Backend->BeginFrame(m_Strips ? nullptr : m_Buffer, m_Width, m_Height, m_Format, m_Config);
    m_Active = true;
    m_StripFrameActive = m_Strips;
    if (m_Strips)
    {
        m_Kept = m_MeasuredFrame == m_StripFrame ? m_Measured : 0;
        m_KeptActive = true;
    }
    m_Pending = false;
    DrawShadows();
    DrawMirror(sceneObject);
    DrawProbe(sceneObject);
}

void Mesh3DPass::DrawMirror(const Deki::Object* sceneObject)
{
    DEKI_PROFILE_SCOPE_C("rendering", "3D mirror");
    if (!m_Backend->DrawsMirror())
    {
        return;
    }
    const MeshComponent* mirror =
        FindInScene<MeshComponent>(sceneObject, [](const MeshComponent& mesh) { return mesh.mirrorsScene; });
    const Deki::Object* surface = mirror ? mirror->GetOwner() : nullptr;
    const Deki::Scene* scene = sceneObject->GetOwnerScene();
    if (!surface || !surface->IsActive() || !scene)
    {
        return;
    }
    // Nothing is mirrored for an eye under the mirror.
    const float level = surface->GetWorldY();
    if (m_Eye.y <= level)
    {
        return;
    }
    // Nor for a mirror out of sight: its bounds' corners all off one side
    // of the screen, or behind the eye.
    if (const Mesh3D* sheet = mirror->Resolve())
    {
        const Deki::Mat4 toClip = Mul(m_ViewProjection, ModelOf(surface));
        int off[5] = {};
        for (int corner = 0; corner < 8; ++corner)
        {
            const Deki::Vector3 p((corner & 1) ? sheet->boundsMax.x : sheet->boundsMin.x,
                                  (corner & 2) ? sheet->boundsMax.y : sheet->boundsMin.y,
                                  (corner & 4) ? sheet->boundsMax.z : sheet->boundsMin.z);
            float w = 1.0f;
            const Deki::Vector3 at = TransformPoint(toClip, p, w);
            off[0] += at.x < -w;
            off[1] += at.x > w;
            off[2] += at.y < -w;
            off[3] += at.y > w;
            off[4] += w <= 0.0f;
        }
        for (const int count : off)
        {
            if (count == 8)
            {
                return;
            }
        }
    }
    else
    {
        return;
    }

    // The world turned over in the mirror's plane, then the camera's view:
    // the image lands on the screen where the mirror shows it.
    Deki::Mat4 turnedOver = Deki::Mat4::Identity();
    turnedOver.m[1][1] = -1.0f;
    turnedOver.m[3][1] = 2.0f * level;
    const Deki::Mat4 view = Mul(m_View, turnedOver);
    const Deki::Vector3 eye(m_Eye.x, 2.0f * level - m_Eye.y, m_Eye.z);

    // Only what stands above the mirror is in it: the projection's near
    // plane is laid along the mirror (Lengyel, "Oblique View Frustum Depth
    // Projection and Clipping"), a little under it so the shore has no gap.
    constexpr float kUnder = 0.1f;
    const Deki::Vector3 normal = TransformDirection(view, Deki::Vector3(0.0f, 1.0f, 0.0f));
    float w = 1.0f;
    const Deki::Vector3 on = TransformPoint(view, Deki::Vector3(0.0f, level - kUnder, 0.0f), w);
    const float plane[4] = { normal.x, normal.y, normal.z, -normal.Dot(on) };
    Deki::Mat4 projection = m_Projection;
    const auto sign = [](float v) { return v > 0.0f ? 1.0f : (v < 0.0f ? -1.0f : 0.0f); };
    const float corner[4] = { (sign(plane[0]) + projection.m[2][0]) / projection.m[0][0],
                              (sign(plane[1]) + projection.m[2][1]) / projection.m[1][1], -1.0f,
                              (1.0f + projection.m[2][2]) / projection.m[3][2] };
    const float along = plane[0] * corner[0] + plane[1] * corner[1] + plane[2] * corner[2] + plane[3] * corner[3];
    if (along == 0.0f)
    {
        return;
    }
    const float fit = 2.0f / along;
    projection.m[0][2] = plane[0] * fit;
    projection.m[1][2] = plane[1] * fit;
    projection.m[2][2] = plane[2] * fit + 1.0f;
    projection.m[3][2] = plane[3] * fit;
    const Deki::Mat4 viewProjection = Mul(projection, view);

    // Half the frame's size, so half the detail does.
    const float pixelsAtOne = m_PixelsAtOne * 0.5f;
    const auto draw = [&](const Deki::Object* obj, const MeshComponent& mesh)
    {
        const Mesh3D* geometry = mesh.Resolve();
        if (!geometry)
        {
            return;
        }
        const Deki::Mat4 model = ModelOf(obj);
#ifdef DEKI_TRANSFORM_3D
        const float scale = std::max(
            { std::fabs(obj->GetWorldScaleX()), std::fabs(obj->GetWorldScaleY()), std::fabs(obj->GetWorldScaleZ()) });
        const Deki::Mat4 normalMatrix = Mul(RotateZ(obj->GetWorldRotation()),
                                            Mul(RotateY(obj->GetWorldRotationY()), RotateX(obj->GetWorldRotationX())));
#else
        const float scale = std::max(std::fabs(obj->GetWorldScaleX()), std::fabs(obj->GetWorldScaleY()));
        const Deki::Mat4 normalMatrix = RotateZ(obj->GetWorldRotation());
#endif
        MeshView seen;
        seen.toClip = Mul(viewProjection, model);
        seen.eye = InObjectSpace(obj, eye);
        seen.pixelsAtOne = pixelsAtOne;
        seen.mirror = true;
        geometry = mesh.ResolveSeen(seen, PixelsAcross(*geometry, model, scale) * 0.5f);
        if (!geometry)
        {
            return;
        }
        BuildMaterials(mesh, m_Lit ? mesh.shading : ShadingModel::Unlit);
        // Nothing laid over what is behind it: rain, a pane, the mirror's own edge.
        for (const Material3D& material : m_Materials)
        {
            if (material.opacity < 1.0f)
            {
                return;
            }
        }
        NameDraws(obj);
        m_Backend->DrawMesh(*geometry, m_Materials.data(), static_cast<uint16_t>(m_Materials.size()), seen.toClip,
                            normalMatrix, model);
    };
    m_Backend->BeginMirror(eye);
    // The solid meshes, then the backdrops, which they hide parts of.
    for (const bool backdrops : { false, true })
    {
        for (const Deki::Object* root : scene->GetObjects())
        {
            VisitActive(root,
                        [&](const Deki::Object* obj)
                        {
                            const MeshComponent* mesh = obj->GetComponent<MeshComponent>();
                            if (mesh && mesh->inMirror && !mesh->mirrorsScene && !mesh->IsOverlay() &&
                                mesh->IsBackdrop() == backdrops)
                            {
                                draw(obj, *mesh);
                            }
                        });
        }
    }
    m_Backend->EndMirror();
    // The mirror image's draws, timed, as a step of their own.
    if (DekiRendering::FrameDebug::Capturing())
    {
        std::vector<DekiRendering::FrameDebug::Detail> details;
        const float ms = TimedDraws(details);
        if (ms >= 0.0f && m_Buffer)
        {
            DekiRendering::FrameDebug::AddStep("Frame", m_Buffer, m_Width, m_Height, m_Format, "3D mirror image",
                                               nullptr, std::move(details), true);
            TimeStep(ms, true);
        }
    }
}

void Mesh3DPass::DrawProbe(const Deki::Object* sceneObject)
{
    DEKI_PROFILE_SCOPE_C("rendering", "3D probe");
    if (!m_Backend->DrawsProbe())
    {
        return;
    }
    const MeshComponent* wants =
        FindInScene<MeshComponent>(sceneObject, [](const MeshComponent& mesh) { return mesh.wantsProbe; });
    const Deki::Object* surface = wants ? wants->GetOwner() : nullptr;
    const Deki::Scene* scene = sceneObject->GetOwnerScene();
    const Mesh3D* sheet = wants ? wants->Resolve() : nullptr;
    if (!surface || !surface->IsActive() || !scene || !sheet)
    {
        m_ProbeWhole = false;
        m_ProbeFacesLeft = 0;
        return;
    }
    // From just above the middle of the surface.
    constexpr float kAbove = 2.0f;
    float w = 1.0f;
    const Deki::Vector3 middle = TransformPoint(ModelOf(surface), (sheet->boundsMin + sheet->boundsMax) * 0.5f, w);
    const Deki::Vector3 at(middle.x, surface->GetWorldY() + kAbove, middle.z);
    // Drawn again when it moved, when the sun turned (the time of day), and
    // now and then for the clouds: a face a frame, so each frame pays for
    // one small view of the scene at most.
    Deki::Vector3 sun(0.0f, -1.0f, 0.0f);
    for (int l = 0; l < m_Config.lightCount; ++l)
    {
        if (m_Config.lights[l].kind == Light3D::Kind::Directional)
        {
            sun = m_Config.lights[l].direction.Normalized();
            break;
        }
    }
    constexpr float kMoved = 1.0f;          // metres
    constexpr float kTurned = 0.9997f;      // cos(1.4 degrees)
    constexpr uint32_t kRefreshMs = 60000;  // the clouds' drift
    const uint32_t now = Deki::Time::GetTime();
    if (m_ProbeFacesLeft == 0 && (!m_ProbeWhole || (at - m_ProbeAt).Length() > kMoved ||
                                  sun.Dot(m_ProbeSun) < kTurned || now - m_ProbeBegun > kRefreshMs))
    {
        m_ProbeFacesLeft = Mesh3DBackend::kProbeFaces;
        m_ProbeBegun = now;
        m_ProbeSun = sun;
        if ((at - m_ProbeAt).Length() > kMoved)
        {
            m_ProbeWhole = false;  // a probe from elsewhere is no use meanwhile
        }
        m_ProbeAt = at;
    }
    m_Backend->SetProbePlace(m_ProbeAt, m_ProbeWhole);
    if (m_ProbeFacesLeft == 0)
    {
        return;
    }
    const int face = Mesh3DBackend::kProbeFaces - m_ProbeFacesLeft;
    --m_ProbeFacesLeft;

    static const Deki::Vector3 kAhead[] = {
        { 1.0f, 0.0f, 0.0f }, { -1.0f, 0.0f, 0.0f }, { 0.0f, 0.0f, 1.0f }, { 0.0f, 0.0f, -1.0f }, { 0.0f, 1.0f, 0.0f }
    };
    const Deki::Vector3 up = face == 4 ? Deki::Vector3(0.0f, 0.0f, 1.0f) : Deki::Vector3(0.0f, 1.0f, 0.0f);
    const Deki::Mat4 viewProjection =
        Mul(Perspective(kPi * 0.5f, 1.0f, 0.5f, 4000.0f), LookAt(m_ProbeAt, m_ProbeAt + kAhead[face], up));
    // A face is small: its detail is as much as fits it.
    const float pixelsAtOne = Mesh3DBackend::kProbeFace * 0.5f;
    m_Backend->BeginProbeFace(face, m_ProbeAt);
    for (const bool backdrops : { false, true })
    {
        for (const Deki::Object* root : scene->GetObjects())
        {
            VisitActive(
                root,
                [&](const Deki::Object* obj)
                {
                    const MeshComponent* mesh = obj->GetComponent<MeshComponent>();
                    if (!mesh || !mesh->inMirror || mesh->mirrorsScene || mesh->wantsProbe || mesh->IsOverlay() ||
                        mesh->IsBackdrop() != backdrops)
                    {
                        return;
                    }
                    const Mesh3D* geometry = mesh->Resolve();
                    if (!geometry)
                    {
                        return;
                    }
                    const Deki::Mat4 model = ModelOf(obj);
#ifdef DEKI_TRANSFORM_3D
                    const float scale = std::max({ std::fabs(obj->GetWorldScaleX()), std::fabs(obj->GetWorldScaleY()),
                                                   std::fabs(obj->GetWorldScaleZ()) });
                    const Deki::Mat4 normalMatrix =
                        Mul(RotateZ(obj->GetWorldRotation()),
                            Mul(RotateY(obj->GetWorldRotationY()), RotateX(obj->GetWorldRotationX())));
#else
                    const float scale = std::max(std::fabs(obj->GetWorldScaleX()), std::fabs(obj->GetWorldScaleY()));
                    const Deki::Mat4 normalMatrix = RotateZ(obj->GetWorldRotation());
#endif
                    MeshView seen;
                    seen.toClip = Mul(viewProjection, model);
                    seen.eye = InObjectSpace(obj, m_ProbeAt);
                    seen.pixelsAtOne = pixelsAtOne;
                    seen.mirror = true;
                    geometry = mesh->ResolveSeen(seen, PixelsAcross(*geometry, model, scale) * 0.25f);
                    if (!geometry)
                    {
                        return;
                    }
                    BuildMaterials(*mesh, m_Lit ? mesh->shading : ShadingModel::Unlit);
                    for (const Material3D& material : m_Materials)
                    {
                        if (material.opacity < 1.0f)
                        {
                            return;
                        }
                    }
                    NameDraws(obj);
                    m_Backend->DrawMesh(*geometry, m_Materials.data(), static_cast<uint16_t>(m_Materials.size()),
                                        seen.toClip, normalMatrix, model);
                });
        }
    }
    m_Backend->EndProbeFace();
    if (m_ProbeFacesLeft == 0)
    {
        m_ProbeWhole = true;
        m_Backend->SetProbePlace(m_ProbeAt, true);
    }
}

void Mesh3DPass::PlanShadows(const Deki::Object* sceneObject)
{
    DEKI_PROFILE_SCOPE_C("rendering", "3D plan shadows");
    m_Config.shadowCount = 0;
    m_Casters.clear();
    if (m_ShadowLights.empty())
    {
        return;
    }

    // The casters, and the box round them all in the world.
    Deki::Vector3 lo(1e30f, 1e30f, 1e30f), hi(-1e30f, -1e30f, -1e30f);
    auto take = [&](const Deki::Object* obj)
    {
        const MeshComponent* mesh = obj->GetComponent<MeshComponent>();
        const Mesh3D* geometry =
            mesh && mesh->castShadows && !mesh->IsBackdrop() && !mesh->IsOverlay() ? mesh->Resolve() : nullptr;
        if (!geometry)
        {
            return;
        }
        const Deki::Mat4 model = ModelOf(obj);
        m_Casters.push_back({ obj, mesh, model });
        for (int corner = 0; corner < 8; ++corner)
        {
            const Deki::Vector3 p((corner & 1) ? geometry->boundsMax.x : geometry->boundsMin.x,
                                  (corner & 2) ? geometry->boundsMax.y : geometry->boundsMin.y,
                                  (corner & 4) ? geometry->boundsMax.z : geometry->boundsMin.z);
            float w = 1.0f;
            const Deki::Vector3 at = TransformPoint(model, p, w);
            lo = Deki::Vector3(std::min(lo.x, at.x), std::min(lo.y, at.y), std::min(lo.z, at.z));
            hi = Deki::Vector3(std::max(hi.x, at.x), std::max(hi.y, at.y), std::max(hi.z, at.z));
        }
    };
    if (const Deki::Scene* scene = sceneObject->GetOwnerScene())
    {
        for (const Deki::Object* root : scene->GetObjects())
        {
            VisitActive(root, take);
        }
    }
    if (m_Casters.empty())
    {
        return;
    }
    const Deki::Vector3 centre = (lo + hi) * 0.5f;
    const float radius = std::max((hi - lo).Length() * 0.5f, 0.01f);

    // A wide world's sun has two maps, near and far (below). While it turns
    // each follows it one frame in four, never both in one: with the day
    // sped up, drawing both again every frame cost more than a frame has.
    const bool twoMaps = m_ShadowLights.size() == 1 && radius > kShadowReach &&
                         m_Config.lights[m_ShadowLights.front().light].kind == Light3D::Kind::Directional;
    ++m_SunTurns;
    const bool nearTurns = !twoMaps || m_SunTurns % 4 == 0;
    const bool farTurns = m_SunTurns % 4 == 2;

    for (const ShadowLight& shadowLight : m_ShadowLights)
    {
        Light3D& light = m_Config.lights[shadowLight.light];
        ShadowMap& map = m_Config.shadows[m_Config.shadowCount];
        const Deki::Vector3 dir = light.direction.Normalized();
        const Deki::Vector3 up =
            std::fabs(dir.y) > 0.99f ? Deki::Vector3(0.0f, 0.0f, 1.0f) : Deki::Vector3(0.0f, 1.0f, 0.0f);
        ShadowView& last = m_ShadowViews[m_Config.shadowCount];
        // The bias as a share of the map's depth: as far, in the world, as
        // it pushed a map holding every caster as wide as this one.
        float biasScale = 1.0f;
        if (light.kind == Light3D::Kind::Directional && radius > kShadowReach)
        {
            // A world wider than kShadowReach: the map covers the ground
            // round the camera, so its shadows stay sharp.
            biasScale = PlaceSunMap(kShadowReach, dir, up, lo, hi, nearTurns, last, map);
        }
        else if (light.kind == Light3D::Kind::Directional)
        {
            // The sun's view of a box holding every caster, from beyond it.
            // As it was while the sun has turned less than a quarter of a
            // degree and the box is the same: the map then need not be drawn
            // again (DrawShadows).
            constexpr float kTurn = 0.99999f;  // cos(0.256 degrees)
            const float moved = (centre - last.centre).Length() + std::fabs(radius - last.radius) +
                                std::fabs(last.nearest) + std::fabs(last.farthest);
            if (last.valid && dir.Dot(last.direction) > kTurn && moved <= radius * 1e-4f)
            {
                map.viewProjection = last.viewProjection;
            }
            else
            {
                const Deki::Vector3 eye = centre - dir * (radius * 2.0f);
                map.viewProjection =
                    Mul(Ortho(-radius, radius, -radius, radius, radius * 0.5f, radius * 3.5f), LookAt(eye, centre, up));
                last.valid = true;
                last.direction = dir;
                last.centre = centre;
                last.radius = radius;
                last.nearest = 0.0f;
                last.farthest = 0.0f;
                last.viewProjection = map.viewProjection;
            }
        }
        else
        {
            last.valid = false;
            // The spot's own view, as wide as its cone, out to its range.
            const float cone = 2.0f * std::acos(std::min(std::max(light.cosOuter, -1.0f), 1.0f)) + 0.05f;
            map.viewProjection =
                Mul(Perspective(std::min(cone, 3.0f), 1.0f, std::max(light.range * 0.01f, 0.05f), light.range),
                    LookAt(light.position, light.position + dir, up));
        }
        map.resolution = static_cast<int>(shadowLight.resolution);
        map.bias = shadowLight.bias * biasScale;
        map.lift = 0.0f;
        light.shadow = m_Config.shadowCount++;
    }

    // A wide world's sun alone: its far map in the slot left over, so trees
    // and hills past kShadowReach cast shadows too, a blur of a metre or
    // two a texel. Drawn again only when the camera crosses a line a
    // quarter of its reach apart, or the sun turns.
    m_Config.farShadow = false;
    const ShadowLight& sun = m_ShadowLights.front();
    if (m_Config.shadowCount == 1 && radius > kShadowReach &&
        m_Config.lights[sun.light].kind == Light3D::Kind::Directional)
    {
        const Deki::Vector3 dir = m_Config.lights[sun.light].direction.Normalized();
        const Deki::Vector3 up =
            std::fabs(dir.y) > 0.99f ? Deki::Vector3(0.0f, 0.0f, 1.0f) : Deki::Vector3(0.0f, 1.0f, 0.0f);
        ShadowMap& far = m_Config.shadows[1];
        const float biasScale = PlaceSunMap(kFarShadowReach, dir, up, lo, hi, farTurns, m_ShadowViews[1], far);
        far.resolution = static_cast<int>(sun.resolution);
        far.bias = sun.bias * biasScale;
        // The bias grows with the reach: what is past the near map's, things
        // on the ground cast from nearer the sun.
        far.lift = far.bias * (1.0f - kShadowReach / kFarShadowReach);
        m_Config.shadowCount = 2;
        m_Config.farShadow = true;
    }
}

float Mesh3DPass::PlaceSunMap(float reach, const Deki::Vector3& dir, const Deki::Vector3& up, const Deki::Vector3& lo,
                              const Deki::Vector3& hi, bool turns, ShadowView& last, ShadowMap& map)
{
    // Centred on a grid so it is drawn again only when the camera crosses a
    // line. It goes as deep as the casters that can shade that ground: none
    // higher than the highest, none further than it reaches.
    const float step = reach * 0.25f;
    const Deki::Vector3 middle(std::round(m_Eye.x / step) * step, std::round(m_Eye.y / step) * step,
                               std::round(m_Eye.z / step) * step);
    float nearest = 1e30f, farthest = -1e30f;
    for (int corner = 0; corner < 8; ++corner)
    {
        const Deki::Vector3 p((corner & 1) ? hi.x : lo.x, (corner & 2) ? hi.y : lo.y, (corner & 4) ? hi.z : lo.z);
        const float along = (p - middle).Dot(dir);
        nearest = std::min(nearest, along);
        farthest = std::max(farthest, along);
    }
    const float rise = std::max(-dir.y, 0.05f);
    nearest = std::max(nearest, -(hi.y - middle.y + reach) / rise) - 1.0f;
    farthest = std::min(farthest, reach) + 1.0f;
    const float shifted = (middle - last.centre).Length() + std::fabs(reach - last.radius);
    const float deepened = std::fabs(nearest - last.nearest) + std::fabs(farthest - last.farthest);
    const float facing = dir.Dot(last.direction);
    // Not its turn (`turns`), it keeps the sun where it was while the sun is
    // within a few degrees of it.
    constexpr float kWaits = 0.9986f;  // cos(3 degrees)
    const bool same = facing > 0.99999f && deepened <= 1e-3f;
    if (last.valid && shifted <= 1e-3f && (same || (!turns && facing > kWaits)))
    {
        map.viewProjection = last.viewProjection;
    }
    else
    {
        const Deki::Vector3 eye = middle + dir * (nearest - 0.5f);
        map.viewProjection =
            Mul(Ortho(-reach, reach, -reach, reach, 0.5f, farthest - nearest + 0.5f), LookAt(eye, middle, up));
        last.valid = true;
        last.direction = dir;
        last.centre = middle;
        last.radius = reach;
        last.nearest = nearest;
        last.farthest = farthest;
        last.viewProjection = map.viewProjection;
    }
    // The bias as a share of the map's depth: as far, in the world, as it
    // pushed a map holding every caster as wide as this one: the one kept.
    return 3.0f * reach / (last.farthest - last.nearest);
}

void Mesh3DPass::DrawShadows()
{
    DEKI_PROFILE_SCOPE_C("rendering", "3D shadows");
    if (m_Config.shadowCount == 0)
    {
        return;
    }
    if (!m_Backend->DrawsShadows())
    {
        static bool s_Told = false;
        if (!s_Told)
        {
            s_Told = true;
            DEKI_LOG_WARNING("Lights: the scene has lights that cast shadows, which only the GPU draws; the software "
                             "rasteriser draws them without");
        }
        return;
    }
    for (int slot = 0; slot < m_Config.shadowCount; ++slot)
    {
        // Left out where outside the light's view; as detailed as the camera
        // sees it, so shadows follow what is seen. Without parts, the whole
        // mesh, as fine as it comes.
        const auto seen = [&](const Caster& caster)
        {
            MeshView view;
            view.toClip = Mul(m_Config.shadows[slot].viewProjection, caster.model);
            view.eye = InObjectSpace(caster.object, m_Eye);
            view.pixelsAtOne = m_PixelsAtOne;
            view.shadow = true;
            view.farShadow = m_Config.farShadow && slot == 1;
            constexpr float kFinest = 1e6f;
            return caster.mesh->ResolveSeen(view, kFinest);
        };
        // What the map would hold: the light's view, and each caster as it
        // is drawn into it. The same as a frame before, and the backend still
        // has that map, nothing is drawn: a still scene's shadows cost
        // nothing after the first frame.
        ShadowKey key;
        key.Add(&m_Config.shadows[slot].viewProjection, sizeof(Deki::Mat4));
        key.Add(&m_Config.shadows[slot].resolution, sizeof(int));
        for (const Caster& caster : m_Casters)
        {
            key.Add(&caster.object, sizeof(caster.object));
            key.Add(&caster.model, sizeof(Deki::Mat4));
            const Mesh3D* geometry = seen(caster);
            if (!geometry)
            {
                key.Add(nullptr, 0);
                continue;
            }
            BuildMaterials(*caster.mesh, ShadingModel::Unlit);
            StillShadow(*caster.mesh);
            key.Add(*geometry, m_Materials.data(), m_Materials.size());
        }
        if (m_Backend->KeepsShadowMap(slot, key.Value()))
        {
            continue;
        }
        for (const Caster& caster : m_Casters)
        {
            const Mesh3D* geometry = seen(caster);
            if (!geometry)
            {
                continue;
            }
            BuildMaterials(*caster.mesh, ShadingModel::Unlit);
            StillShadow(*caster.mesh);
            m_Backend->DrawShadowCaster(slot, *geometry, m_Materials.data(), static_cast<uint16_t>(m_Materials.size()),
                                        caster.model);
        }
    }
}

void Mesh3DPass::GatherLights([[maybe_unused]] const Deki::Object* sceneObject)
{
    DEKI_PROFILE_SCOPE_C("rendering", "3D lights");
    m_Config.ambient = Deki::Vector3(0.0f, 0.0f, 0.0f);
    m_Config.ambientGround = Deki::Vector3(0.0f, 0.0f, 0.0f);
    m_Config.lightCount = 0;
    m_ShadowLights.clear();
#ifndef DEKI_FEATURE_LIGHTS
    // No scene of this build has a Light (deki-rendering's RenderingFeatures.h).
    m_Lit = false;
#else
    static std::vector<const DekiRendering::Light*> s_Found;
    DekiRendering::Light::InScene(sceneObject->GetOwnerScene(), s_Found);
    m_Lit = !s_Found.empty();

    // The ambient adds up; the rest are lights of their own, the strongest
    // kMaxLights of them if there are more.
    static std::vector<std::pair<float, const DekiRendering::Light*>> s_Lights;
    s_Lights.clear();
    for (const DekiRendering::Light* light : s_Found)
    {
        if (!light->Shines())
        {
            continue;
        }
        const Deki::Vector3 color(light->color.r / 255.0f * light->intensity,
                                  light->color.g / 255.0f * light->intensity,
                                  light->color.b / 255.0f * light->intensity);
        if (light->type == DekiRendering::LightType::Ambient)
        {
            const Deki::Color below = light->FromBelow();
            m_Config.ambient = m_Config.ambient + color;
            m_Config.ambientGround = m_Config.ambientGround + Deki::Vector3(below.r / 255.0f * light->intensity,
                                                                            below.g / 255.0f * light->intensity,
                                                                            below.b / 255.0f * light->intensity);
        }
        else
        {
            s_Lights.emplace_back(color.x + color.y + color.z, light);
        }
    }
    std::stable_sort(s_Lights.begin(), s_Lights.end(), [](const auto& a, const auto& b) { return a.first > b.first; });

    for (size_t i = 0; i < s_Lights.size(); ++i)
    {
        const DekiRendering::Light& light = *s_Lights[i].second;
        if (i >= static_cast<size_t>(RasterConfig::kMaxLights))
        {
            static std::unordered_set<std::string> s_Told;
            const std::string& name = light.GetOwner()->GetName();
            if (s_Told.insert(name).second)
            {
                DEKI_LOG_WARNING("Lights: '%s' does not light the meshes: they take the %d strongest lights, and it is "
                                 "not one of them",
                                 name.c_str(), RasterConfig::kMaxLights);
            }
            continue;
        }
        const Deki::Object* owner = light.GetOwner();
        // Shadows: the sun's and a spot's, the first two of them.
        if (light.castShadows)
        {
            if (light.type == DekiRendering::LightType::Point)
            {
                static std::unordered_set<std::string> s_ToldPoint;
                if (s_ToldPoint.insert(owner->GetName()).second)
                {
                    DEKI_LOG_WARNING("Lights: '%s' is a point light, which casts no shadows yet",
                                     owner->GetName().c_str());
                }
            }
            else if (m_ShadowLights.size() < static_cast<size_t>(RasterConfig::kMaxShadows))
            {
                m_ShadowLights.push_back(
                    { m_Config.lightCount, static_cast<float>(light.shadowResolution), light.shadowBias });
            }
            else
            {
                static std::unordered_set<std::string> s_ToldMany;
                if (s_ToldMany.insert(owner->GetName()).second)
                {
                    DEKI_LOG_WARNING("Lights: '%s' casts no shadows: at most %d lights cast them in a frame",
                                     owner->GetName().c_str(), RasterConfig::kMaxShadows);
                }
            }
        }
        Light3D& l = m_Config.lights[m_Config.lightCount++];
        l = Light3D{};
        l.color = Deki::Vector3(light.color.r / 255.0f * light.intensity, light.color.g / 255.0f * light.intensity,
                                light.color.b / 255.0f * light.intensity);
        if (light.type == DekiRendering::LightType::Directional)
        {
            // Yaw and pitch rather than a vector, so an author can swing the
            // light around without normalising by hand. Yaw 0 puts it behind
            // the viewer.
            const float yaw = light.yaw * kPi / 180.0f;
            const float pitch = light.pitch * kPi / 180.0f;
            l.kind = Light3D::Kind::Directional;
            l.direction =
                Deki::Vector3(std::sin(yaw) * std::cos(pitch), -std::sin(pitch), -std::cos(yaw) * std::cos(pitch));
            continue;
        }
#ifdef DEKI_TRANSFORM_3D
        l.position = Deki::Vector3(owner->GetWorldX(), owner->GetWorldY(), owner->GetWorldZ());
#else
        l.position = Deki::Vector3(owner->GetWorldX(), owner->GetWorldY(), 0.0f);
#endif
        l.range = light.range;
        if (light.type == DekiRendering::LightType::Point)
        {
            l.kind = Light3D::Kind::Point;
            continue;
        }
        // A spot faces along its object's X axis, as in 2D, where that is
        // the way its rotation turns it.
        l.kind = Light3D::Kind::Spot;
        l.direction = TransformDirection(CameraRotation(owner), Deki::Vector3(1.0f, 0.0f, 0.0f));
        const float half = std::min(std::max(light.spotAngle, 1.0f), 179.0f) * 0.5f * kPi / 180.0f;
        const float soft = std::min(std::max(light.spotSoftness, 0.0f), 1.0f);
        l.cosOuter = std::cos(half);
        l.cosInner = std::max(std::cos(half * (1.0f - soft)), l.cosOuter + 1e-4f);
    }
#endif
}

void Mesh3DPass::DrawGround()
{
    for (size_t i = 0; i < m_GroundCount; ++i)
    {
        const Backdrop& ground = m_Ground[i];
        NameDraws(ground.object);
        m_Backend->DrawMesh(*ground.geometry, ground.materials.data(), static_cast<uint16_t>(ground.materials.size()),
                            ground.mvp, ground.normalMatrix, ground.model);
        DebugStep("3D ground", ground.object, *ground.geometry, ground.materials.size(), nullptr, 0.0f);
    }
    m_GroundCount = 0;
}

void Mesh3DPass::DrawBackdrops()
{
    for (size_t i = 0; i < m_BackdropCount; ++i)
    {
        const Backdrop& backdrop = m_Backdrops[i];
        NameDraws(backdrop.object);
        m_Backend->DrawMesh(*backdrop.geometry, backdrop.materials.data(),
                            static_cast<uint16_t>(backdrop.materials.size()), backdrop.mvp, backdrop.normalMatrix,
                            backdrop.model);
        DebugStep("3D backdrop", nullptr, *backdrop.geometry, backdrop.materials.size(), nullptr, 0.0f);
    }
    m_BackdropCount = 0;
}

void Mesh3DPass::DrawOverlays()
{
    for (size_t i = 0; i < m_OverlayCount; ++i)
    {
        const Backdrop& overlay = m_Overlays[i];
        NameDraws(overlay.object);
        m_Backend->DrawMesh(*overlay.geometry, overlay.materials.data(),
                            static_cast<uint16_t>(overlay.materials.size()), overlay.mvp, overlay.normalMatrix,
                            overlay.model);
        DebugStep("3D overlay", nullptr, *overlay.geometry, overlay.materials.size(), nullptr, 0.0f);
    }
    m_OverlayCount = 0;
}

void Mesh3DPass::DrawLaidOver()
{
    // The farthest first: each is laid over the ones behind it.
    std::sort(m_LaidOver.begin(), m_LaidOver.begin() + static_cast<std::ptrdiff_t>(m_LaidOverCount),
              [](const Backdrop& a, const Backdrop& b) { return a.distance > b.distance; });
    for (size_t i = 0; i < m_LaidOverCount; ++i)
    {
        const Backdrop& laid = m_LaidOver[i];
        Mesh3D geometry = *laid.geometry;
        if (!laid.parts.empty())
        {
            geometry.submeshes = laid.parts.data();
            geometry.submeshCount = static_cast<uint16_t>(laid.parts.size());
        }
        NameDraws(laid.object);
        m_Backend->DrawMesh(geometry, laid.materials.data(), static_cast<uint16_t>(laid.materials.size()), laid.mvp,
                            laid.normalMatrix, laid.model);
        DebugStep("3D laid over", nullptr, geometry, laid.materials.size(), nullptr, 0.0f);
    }
    m_LaidOverCount = 0;
}

void Mesh3DPass::EndBatch(const DekiRendering::NextStrip* next)
{
    if (!m_LaterStrip)
    {
        DrawGround();
        DrawBackdrops();
        DrawLaidOver();
        DrawOverlays();
    }
    if (m_Strips)
    {
        if (m_Pending && !m_StripFilled)
        {
            m_StripFilled = true;
            // The strip after this one, begun while this one is finished:
            // over the clear alone, as this one is.
            Raster3D::StripAhead ahead{ nullptr, nullptr };
            const bool begins = next && next->pass == this && m_TookClear;
            if (begins)
            {
                ahead.take = [](void* user, Raster3D::Strip& strip)
                {
                    const auto* const from = static_cast<const DekiRendering::NextStrip*>(user);
                    return from->take(from->user, strip.buffer, strip.top, strip.rows, strip.part);
                };
                ahead.user = const_cast<DekiRendering::NextStrip*>(next);
            }
            m_Raster.FillStrip(m_Buffer, m_StripTop, m_StripRows, m_StripPart, begins ? &ahead : nullptr);
            if (m_Raster.Overflowed())
            {
                NoStrips("a frame has more triangles than one batch");
            }
        }
    }
    else
    {
        m_Backend->EndFrame();
    }
    // Where the 2D is drawn on the GPU, what the batch wrote into the buffer
    // goes over the 2D before it and under the 2D after.
    if (m_Pending && m_Backend->WritesBuffer())
    {
        QuadBlit::NoteWritten(m_Buffer);
    }
    m_Pending = false;
}

void Mesh3DPass::Flush(const DekiRendering::NextStrip* next)
{
    if (!m_Pending)
    {
        return;
    }
    EndBatch(next);
    if (m_Strips)
    {
        return;
    }
    m_TimedSeen = 0;
    m_Backend->BeginFrame(m_Buffer, m_Width, m_Height, m_Format, m_Config);
}

void Mesh3DPass::TakeClear()
{
    // The frame's clear before anything of the mesh is written: a frame of
    // more than one batch fills while its meshes are drawn. The software
    // rasteriser takes it as one pixel and draws it under each tile as it
    // fills it, which saves the clear's own pass over the screen.
    if (m_Backend->WritesBuffer() && QuadBlit::PendingClear())
    {
        uint8_t pixel[4];
        if (m_Backend == &m_Raster && QuadBlit::TakePendingClear(m_Buffer, pixel))
        {
            m_Raster.SetBackground(pixel);
            m_TookClear = true;
        }
        else
        {
            QuadBlit::BeforeWriting(m_Buffer);
        }
    }
}

bool Mesh3DPass::WantsObject(Deki::Object* obj) const
{
    return obj && obj->GetComponent<MeshComponent>() != nullptr;
}

void Mesh3DPass::PreExecute(Deki::Object* obj, DekiRendering::RenderContext& ctx)
{
    if (!m_Started && obj)
    {
        Start(obj);
    }
    // A 2D object is about to draw. Anything binned so far sorts before it,
    // so it must reach the framebuffer first.
    if (!m_Active || !m_Pending || !obj)
    {
        return;
    }
    if (obj->GetComponent<MeshComponent>())
    {
        return;  // still in a run of meshes: keep batching
    }
    Flush(ctx.next);
}

void Mesh3DPass::Execute(Deki::Object* obj, [[maybe_unused]] DekiRendering::RenderContext& ctx)
{
    m_HadMesh = m_HadMesh || WantsObject(obj);
    DEKI_PROFILE_SCOPE_C("rendering", "3D mesh");
    if (!m_Started && obj)
    {
        Start(obj);
    }
    if (!m_Active || !obj)
    {
        return;
    }

    MeshComponent* mesh = obj->GetComponent<MeshComponent>();
    // A tint with no alpha left shows nothing, so nothing is drawn.
    if (!mesh || mesh->tintColor.a == 0)
    {
        return;
    }

    if (m_Strips && m_StripFilled)
    {
        NoStrips("something 2D is drawn between its meshes");
        return;
    }
    if (m_LaterStrip)
    {
        TakeClear();
        m_Pending = true;
        return;
    }

    const Mesh3D* geometry = mesh->Resolve();
    if (!geometry)
    {
        return;
    }

    const Deki::Mat4 model = ModelOf(obj);

    // A mesh made in code may have a cheaper one for its size on the screen.
#ifdef DEKI_TRANSFORM_3D
    const float scale = std::max(
        { std::fabs(obj->GetWorldScaleX()), std::fabs(obj->GetWorldScaleY()), std::fabs(obj->GetWorldScaleZ()) });
#else
    const float scale = std::max(std::fabs(obj->GetWorldScaleX()), std::fabs(obj->GetWorldScaleY()));
#endif
    const float pixelsAcross = PixelsAcross(*geometry, model, scale);
    // Small enough on the screen, an object with a stand-in draws as that. A
    // little larger the stand-in comes in over the mesh, more of it the
    // smaller the mesh is, so the one gives way to the other with nothing
    // seen to change. That takes laying one thing over another, which the
    // GPU does; in software the mesh gives way at once.
    const bool onGpu = m_Backend != &m_Raster;
    MeshStandInComponent* standIn = const_cast<MeshStandInComponent*>(obj->GetComponent<MeshStandInComponent>());
    const float givesWay = standIn ? standIn->GivesWayAt() : 0.0f;
    const float comesIn = givesWay * (onGpu ? kStandInComesIn : 1.0f);
    if (pixelsAcross >= comesIn)
    {
        standIn = nullptr;
    }
    float shows = 1.0f;
    if (standIn && pixelsAcross > givesWay)
    {
        const float t = (comesIn - pixelsAcross) / (comesIn - givesWay);
        shows = t * t * (3.0f - 2.0f * t);
    }
    MeshView view;
    view.toClip = Mul(m_ViewProjection, model);
    view.eye = InObjectSpace(obj, m_Eye);
    view.pixelsAtOne = m_PixelsAtOne;
    const Mesh3D* standsIn = nullptr;
    const Material3D* standInMaterials = nullptr;
    uint16_t standInCount = 0;
    if (standIn)
    {
        standsIn = standIn->ProvideStandIn(view, shows, onGpu, standInMaterials, standInCount);
    }
    const bool drawsMesh = !standsIn || shows < 1.0f;
    if (drawsMesh)
    {
        geometry = mesh->ResolveSeen(view, pixelsAcross);
        if (!geometry)
        {
            return;
        }
    }

    // A scene without a Light is not lit: a lit mesh draws in its own
    // colours, and says why once.
    ShadingModel shading = mesh->shading;
    if (!m_Lit && shading != ShadingModel::Unlit)
    {
        shading = ShadingModel::Unlit;
        static std::unordered_set<std::string> s_Told;
        if (s_Told.insert(obj->GetName()).second)
        {
            DEKI_LOG_WARNING("Lights: '%s' is lit, but the scene has no Light; it draws unlit until one is added",
                             obj->GetName().c_str());
        }
    }
    if (drawsMesh)
    {
        BuildMaterials(*mesh, shading);
    }
    const DekiRendering::ShaderAsset* shader = drawsMesh && mesh->shader.HasGuid() ? mesh->shader.Get() : nullptr;
    if (shader && m_Backend == &m_Raster)
    {
        static bool s_Warned = false;
        if (!s_Warned)
        {
            s_Warned = true;
            DEKI_LOG_WARNING("Mesh3DPass: '%s' has a shader, which only a GPU draws; drawing its shading model",
                             obj->GetName().c_str());
        }
    }

    // Rotation only for normals: uniform scale leaves them pointing the right
    // way, and the shading models here are not worth an inverse transpose.
#ifdef DEKI_TRANSFORM_3D
    const Deki::Mat4 normalMatrix = Mul(RotateZ(obj->GetWorldRotation()),
                                        Mul(RotateY(obj->GetWorldRotationY()), RotateX(obj->GetWorldRotationX())));
#else
    const Deki::Mat4 normalMatrix = RotateZ(obj->GetWorldRotation());
#endif

    TakeClear();

    // A backdrop waits for the batch's other meshes, which hide parts of it,
    // and so does ground for the solid ones that stand on it, wherever it is
    // in the hierarchy (a terrain is often their parent, so it would be
    // drawn, and its pixels shaded, first). An overlay waits for the
    // backdrops too, which it is laid over. So does a mesh with a material
    // laid over what is behind it, as water is: what shows through it must
    // be drawn first, and where it is in the hierarchy should not decide
    // that. Its solid parts do not wait: drawn in their turn, a GPU skips
    // what they hide, which it cannot once that is drawn.
    const bool overlay = drawsMesh && mesh->IsOverlay();
    const bool backdropped = drawsMesh && mesh->IsBackdrop();
    // A second mesh its source lays over it (ProvideLaidOver: the feet of
    // what stands in a ground, drawn again as the ground) waits with the
    // others laid over, its materials as the source gives them. A GPU's to
    // draw.
    if (drawsMesh && onGpu && !overlay && !backdropped)
    {
        const Material3D* overMaterials = nullptr;
        uint16_t overCount = 0;
        const Mesh3D* over = mesh->ResolveLaidOver(view, pixelsAcross, overMaterials, overCount);
        if (over && over->submeshCount > 0 && overMaterials && overCount > 0)
        {
            if (m_LaidOverCount == m_LaidOver.size())
            {
                m_LaidOver.emplace_back();
            }
            Backdrop& laid = m_LaidOver[m_LaidOverCount++];
            laid.geometry = over;
            laid.object = obj;
            laid.parts.clear();
            laid.materials.assign(overMaterials, overMaterials + overCount);
            for (Material3D& material : laid.materials)
            {
                // Unlit where the mesh under it is, as in a scene without a Light.
                material.shading = shading == ShadingModel::Unlit ? shading : material.shading;
            }
            laid.mvp = Mul(m_ViewProjection, model);
            laid.normalMatrix = normalMatrix;
            laid.model = model;
            float w = 1.0f;
            TransformPoint(laid.mvp, (over->boundsMin + over->boundsMax) * 0.5f, w);
            laid.distance = w;
            m_Pending = true;
        }
    }
    bool laidOver = false;
    for (size_t i = 0; drawsMesh && !overlay && !backdropped && i < m_Materials.size(); ++i)
    {
        laidOver = laidOver || m_Materials[i].opacity < 1.0f;
    }
    const bool ground = drawsMesh && !overlay && !backdropped && !laidOver && mesh->IsGround();
    if (drawsMesh && (backdropped || overlay || laidOver || ground))
    {
        std::vector<Backdrop>& list = overlay ? m_Overlays : laidOver ? m_LaidOver : ground ? m_Ground : m_Backdrops;
        size_t& count = overlay    ? m_OverlayCount
                        : laidOver ? m_LaidOverCount
                        : ground   ? m_GroundCount
                                   : m_BackdropCount;
        if (count == list.size())
        {
            list.emplace_back();
        }
        Backdrop& backdrop = list[count++];
        backdrop.geometry = geometry;
        backdrop.object = obj;
        backdrop.parts.clear();
        if (laidOver)
        {
            m_SolidParts.clear();
            for (uint16_t i = 0; i < geometry->submeshCount; ++i)
            {
                const Submesh3D& part = geometry->submeshes[i];
                const bool over =
                    part.materialIndex < m_Materials.size() && m_Materials[part.materialIndex].opacity < 1.0f;
                (over ? backdrop.parts : m_SolidParts).push_back(part);
            }
            if (m_SolidParts.empty())
            {
                backdrop.parts.clear();  // all of it waits, as it is
            }
            else
            {
                Mesh3D solid = *geometry;
                solid.submeshes = m_SolidParts.data();
                solid.submeshCount = static_cast<uint16_t>(m_SolidParts.size());
                NameDraws(obj);
                m_Backend->DrawMesh(solid, m_Materials.data(), static_cast<uint16_t>(m_Materials.size()),
                                    Mul(m_ViewProjection, model), normalMatrix, model);
                DebugStep("3D mesh", obj, solid, m_Materials.size(), shader, pixelsAcross);
            }
        }
        backdrop.materials.assign(m_Materials.begin(), m_Materials.end());
        backdrop.mvp = Mul(m_ViewProjection, model);
        backdrop.normalMatrix = normalMatrix;
        backdrop.model = model;
        float w = 1.0f;
        TransformPoint(backdrop.mvp, (geometry->boundsMin + geometry->boundsMax) * 0.5f, w);
        backdrop.distance = w;
        m_Pending = true;
        return;
    }
    // The mesh first: a picture coming in is laid over it.
    if (drawsMesh)
    {
        NameDraws(obj);
        m_Backend->DrawMesh(*geometry, m_Materials.data(), static_cast<uint16_t>(m_Materials.size()),
                            Mul(m_ViewProjection, model), normalMatrix, model);
        DebugStep("3D mesh", obj, *geometry, m_Materials.size(), shader, pixelsAcross);
    }
    if (standsIn)
    {
        DEKI_PROFILE_SCOPE_C("rendering", "3D stand-in");
        // In the Mesh's shading, as the mesh it stands in for.
        m_StandInMaterials.assign(standInMaterials, standInMaterials + standInCount);
        for (Material3D& material : m_StandInMaterials)
        {
            material.shading = shading;
        }
        NameDraws(obj);
        m_Backend->DrawMesh(*standsIn, m_StandInMaterials.data(), static_cast<uint16_t>(m_StandInMaterials.size()),
                            Mul(m_ViewProjection, model), normalMatrix, model);
        DebugStep("3D stand-in", obj, *standsIn, m_StandInMaterials.size(), nullptr, pixelsAcross);
    }
    m_Pending = true;
}

void Mesh3DPass::NameDraws(const Deki::Object* obj)
{
    if (m_Backend && m_Backend->TimesDraws())
    {
        m_Backend->NameDraws(obj ? obj->GetName().c_str() : "");
    }
}

void Mesh3DPass::DebugStep(const char* name, const Deki::Object* obj, const Mesh3D& geometry, size_t materials,
                           const DekiRendering::ShaderAsset* shader, float pixelsAcross)
{
    if (!DekiRendering::FrameDebug::Capturing())
    {
        return;
    }
    // What it drew: its pieces, or all of it.
    uint32_t indices = geometry.submeshCount == 0 ? geometry.indexCount : 0;
    uint32_t draws = geometry.submeshCount == 0 ? 1 : 0;
    for (uint16_t i = 0; i < geometry.submeshCount; ++i)
    {
        indices += geometry.submeshes[i].indexCount;
        draws += geometry.submeshes[i].indexCount > 0 ? 1 : 0;
    }
    std::vector<DekiRendering::FrameDebug::Detail> details = {
        { "Triangles", std::to_string(indices / 3) },
        { "Draw calls", std::to_string(draws) },
        { "Vertices", std::to_string(geometry.vertexCount) },
        { "Materials", std::to_string(materials) },
    };
    if (shader)
    {
        details.push_back({ "Shader", "its own" });
    }
    if (pixelsAcross > 0.0f)
    {
        details.push_back({ "Size on screen", std::to_string(static_cast<int>(pixelsAcross)) + " px" });
    }
    const float ms = TimedDraws(details);
    // The GPU's picture, before it is laid over the frame; the software
    // rasteriser draws straight into the frame. Kept when timed, changed or not.
    if (m_Backend->ReadTarget(m_DebugPixels, m_DebugWidth, m_DebugHeight))
    {
        DekiRendering::FrameDebug::AddStepRgba("3D", m_DebugPixels.data(), m_DebugWidth, m_DebugHeight, name, obj,
                                               std::move(details), ms >= 0.0f);
    }
    else if (m_Buffer)
    {
        DekiRendering::FrameDebug::AddStep("Frame", m_Buffer, m_Width, m_Height, m_Format, name, obj,
                                           std::move(details), ms >= 0.0f);
    }
    if (ms >= 0.0f)
    {
        TimeStep(ms, false);
    }
}

float Mesh3DPass::TimedDraws(std::vector<std::pair<std::string, std::string>>& details) const
{
    const std::vector<DrawTime>* timed = m_Backend->DrawTimesSoFar();
    if (!timed || m_TimedSeen >= timed->size())
    {
        return -1.0f;
    }
    float ms = 0.0f;
    for (size_t i = m_TimedSeen; i < timed->size(); ++i)
    {
        ms += (*timed)[i].ms;
    }
    char text[64];
    std::snprintf(text, sizeof(text), "%.2f ms in %u draws", static_cast<double>(ms),
                  static_cast<unsigned>(timed->size() - m_TimedSeen));
    details.insert(details.begin(), { "GPU, drawn alone", text });
    return ms;
}

void Mesh3DPass::TimeStep(float ms, bool objects)
{
    const std::vector<DrawTime>* timed = m_Backend->DrawTimesSoFar();
    if (!timed)
    {
        return;
    }
    std::vector<DekiRendering::FrameDebug::DrawCall> calls;
    for (size_t i = m_TimedSeen; i < timed->size(); ++i)
    {
        const DrawTime& draw = (*timed)[i];
        DekiRendering::FrameDebug::DrawCall& call = calls.emplace_back();
        call.name = "part " + std::to_string(draw.part) + (draw.ownShader ? ", own shader" : "");
        call.object = objects ? draw.object : std::string();
        call.triangles = draw.triangles;
        call.gpuMs = draw.ms;
    }
    m_TimedSeen = timed->size();
    DekiRendering::FrameDebug::TimeLastStep(ms, std::move(calls));
}

float Mesh3DPass::PixelsAcross(const Mesh3D& mesh, const Deki::Mat4& model, float scale) const
{
    // The ball round its bounds, as far away as the ball's middle is.
    float w = 1.0f;
    TransformPoint(Mul(m_ViewProjection, model), (mesh.boundsMin + mesh.boundsMax) * 0.5f, w);
    const float across = (mesh.boundsMax - mesh.boundsMin).Length() * scale;
    // With the camera inside the ball it fills the screen and more.
    constexpr float kFillsTheScreen = 1e6f;
    return w > across * 0.5f ? across * m_PixelsAtOne / w : kFillsTheScreen;
}

void Mesh3DPass::StillShadow(const MeshComponent& mesh)
{
    // Its still shape: without the shader that moves it, the shadow map's key
    // stays the same frame to frame and the map is kept. A program of a
    // shader's own (shaderUse) is kept: it lays the shape out, as an
    // impostor's cards, every corner of which arrives at its object's
    // middle, and without it there is nothing to cast.
    if (mesh.stillShadow)
    {
        for (Material3D& material : m_Materials)
        {
            if (!material.shaderUse)
            {
                material.shader = nullptr;
            }
        }
    }
}

void Mesh3DPass::BuildMaterials(const MeshComponent& mesh, ShadingModel shading)
{
    // Materials come from the mesh, one per `usemtl` group with its own
    // texture. The component's settings go on top: its tint multiplies each
    // material's, its shading model replaces theirs (shading is how you want
    // the object drawn, not part of the model file), and its double-sided
    // switch can only turn double-sided on.
    const Deki3D::MeshAsset* asset = mesh.Asset();
    // 0xAABBGGRR, the order Material3D keeps colours in.
    const uint32_t componentTint = mesh.tintColor.ToABGR8888();

    m_Materials.clear();
    uint16_t sourceCount = 0;
    const Material3D* sourceMaterials = mesh.SourceMaterials(sourceCount);
    if (sourceMaterials && sourceCount > 0)
    {
        m_Materials.assign(sourceMaterials, sourceMaterials + sourceCount);
    }
    else if (asset && asset->MaterialCount() > 0)
    {
        m_Materials.assign(asset->Materials(), asset->Materials() + asset->MaterialCount());
    }
    else
    {
        m_Materials.emplace_back();
    }

    // The component's shader draws every material, where a GPU draws them;
    // without one, a material a mesh source gave a shader of its own keeps it.
    // One drawn as a package's own program (shaderUse: an impostor's cards)
    // keeps its own values too: they are the program's, not the component's.
    const DekiRendering::ShaderAsset* shader = mesh.shader.HasGuid() ? mesh.shader.Get() : nullptr;
    const uint32_t shaderColor = mesh.shaderColor.ToABGR8888();
    // A tint that is part clear lays the mesh over what is drawn already,
    // that much of it showing: its alpha goes to each material's opacity
    // and the tint keeps the colour alone.
    const float shows = static_cast<float>(componentTint >> 24) / 255.0f;
    for (Material3D& material : m_Materials)
    {
        material.tint = MultiplyTint(material.tint, componentTint | 0xFF000000u);
        material.opacity *= shows;
        material.shading = shading;
        material.doubleSided = material.doubleSided || mesh.doubleSided;
        if (shader || !material.shaderUse)
        {
            material.shader = shader ? shader : material.shader;
            material.shaderParams = mesh.shaderParams;
            material.shaderColor = shaderColor;
        }
    }
}

void Mesh3DPass::EndFrame(DekiRendering::RenderContext& ctx)
{
    DEKI_PROFILE_SCOPE_C("rendering", "3D end frame");
    if (!m_Active)
    {
        return;
    }
    // Whatever the last run of meshes left binned
    EndBatch(ctx.next);
    if (m_Strips && !m_StripFilled)
    {
        m_Raster.EndAhead();
    }
    m_Active = false;
}

}  // namespace Deki3D

// Registers itself with autoAttach, so a project that installs deki-3d gets
// the pass without naming it in its render pipeline. Unregistering on unload
// keeps the factory, which points into this package's code, from outliving
// the DLL.
namespace
{
struct Mesh3DPassRegistrar
{
    Mesh3DPassRegistrar()
    {
        DekiRendering::RenderPassInfo info;
        info.factory = []() -> DekiRendering::RenderPass* { return new Deki3D::Mesh3DPass(); };
        info.autoAttach = true;
        DekiRendering::DekiRenderPassRegistry::Register(Deki3D::Mesh3DPass::kRegistryName, info);
    }
    ~Mesh3DPassRegistrar() { DekiRendering::DekiRenderPassRegistry::Unregister(Deki3D::Mesh3DPass::kRegistryName); }
};
static Mesh3DPassRegistrar s_Mesh3dPassRegistrar;
}  // namespace

// Called from Deki3DInitSystem so a static link keeps this file and the
// registrar above; a firmware link drops a file nothing references.
// Registration itself stays in the static initialiser, which runs before
// deki-rendering attaches the autoAttach passes at startup.
void Deki3DKeepMesh3DPass()
{
}

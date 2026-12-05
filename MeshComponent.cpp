#include "MeshComponent.h"

#include <deki/LogSystem.h>

#include "Mesh3DBackend.h"  // NextRevision
#include "MeshSourceComponent.h"
#include "MeshLaidOverComponent.h"
#include "MeshStandInComponent.h"

#include <deki/Object.h>
#include <deki/Scene.h>

#include <vector>

namespace Deki3D
{

namespace
{

using Deki3D::Submesh3D;
using Deki3D::VertexPNTC;

/// The arrays a built primitive owns. The component holds it behind a void*
/// so the header does not have to name it.
struct PrimitiveStorage
{
    std::vector<VertexPNTC> vertices;
    std::vector<uint16_t> indices;
    std::vector<Submesh3D> submeshes;
};

void AddQuad(PrimitiveStorage& s, const Deki::Vector3& origin, const Deki::Vector3& du, const Deki::Vector3& dv,
             const Deki::Vector3& normal)
{
    const uint16_t base = static_cast<uint16_t>(s.vertices.size());
    const Deki::Vector3 corners[4] = { origin, origin + du, origin + du + dv, origin + dv };
    const float uvs[4][2] = { { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, 1 } };
    for (int i = 0; i < 4; ++i)
    {
        VertexPNTC v;
        v.position = corners[i];
        v.normal = normal;
        v.u = uvs[i][0];
        v.v = uvs[i][1];
        v.color = 0xFFFFFFFFu;
        s.vertices.push_back(v);
    }
    // Counter-clockwise seen from the side the normal points at, which the
    // rasteriser treats as front-facing.
    const uint16_t quad[6] = { base, static_cast<uint16_t>(base + 1), static_cast<uint16_t>(base + 2),
                               base, static_cast<uint16_t>(base + 2), static_cast<uint16_t>(base + 3) };
    s.indices.insert(s.indices.end(), quad, quad + 6);
}

void BuildCube(PrimitiveStorage& s)
{
    using V = Deki::Vector3;
    // Each face starts at its lower-left corner and spans with du, dv.
    AddQuad(s, V(-1, -1, 1), V(2, 0, 0), V(0, 2, 0), V(0, 0, 1));    // front
    AddQuad(s, V(1, -1, -1), V(-2, 0, 0), V(0, 2, 0), V(0, 0, -1));  // back
    AddQuad(s, V(1, -1, 1), V(0, 0, -2), V(0, 2, 0), V(1, 0, 0));    // right
    AddQuad(s, V(-1, -1, -1), V(0, 0, 2), V(0, 2, 0), V(-1, 0, 0));  // left
    AddQuad(s, V(-1, 1, 1), V(2, 0, 0), V(0, 0, -2), V(0, 1, 0));    // top
    AddQuad(s, V(-1, -1, -1), V(2, 0, 0), V(0, 0, 2), V(0, -1, 0));  // bottom
}

void BuildQuad(PrimitiveStorage& s)
{
    AddQuad(s, Deki::Vector3(-1, -1, 0), Deki::Vector3(2, 0, 0), Deki::Vector3(0, 2, 0), Deki::Vector3(0, 0, 1));
}

void BuildPyramid(PrimitiveStorage& s)
{
    using V = Deki::Vector3;
    AddQuad(s, V(-1, -1, -1), V(2, 0, 0), V(0, 0, 2), V(0, -1, 0));  // base

    const V apex(0, 1, 0);
    const V corners[4] = { V(-1, -1, 1), V(1, -1, 1), V(1, -1, -1), V(-1, -1, -1) };
    for (int i = 0; i < 4; ++i)
    {
        const V& a = corners[i];
        const V& b = corners[(i + 1) % 4];
        V n = (b - a).Cross(apex - a);
        if (n.LengthSquared() > 0.0f)
        {
            n.Normalize();
        }

        const uint16_t base = static_cast<uint16_t>(s.vertices.size());
        const V tri[3] = { a, b, apex };
        const float uvs[3][2] = { { 0, 0 }, { 1, 0 }, { 0.5f, 1 } };
        for (int k = 0; k < 3; ++k)
        {
            VertexPNTC v;
            v.position = tri[k];
            v.normal = n;
            v.u = uvs[k][0];
            v.v = uvs[k][1];
            v.color = 0xFFFFFFFFu;
            s.vertices.push_back(v);
        }
        s.indices.insert(s.indices.end(), { base, static_cast<uint16_t>(base + 1), static_cast<uint16_t>(base + 2) });
    }
}

}  // namespace

MeshSourceComponent::~MeshSourceComponent() = default;
MeshStandInComponent::~MeshStandInComponent() = default;
MeshLaidOverComponent::~MeshLaidOverComponent() = default;

MeshComponent::MeshComponent() = default;

MeshComponent::~MeshComponent()
{
    delete static_cast<PrimitiveStorage*>(m_Storage);
}

const Deki3D::Mesh3D* MeshComponent::Resolve() const
{
    // A mesh made in code wins over the asset and the primitive.
    if (const Deki::Object* owner = GetOwner())
    {
        if (const MeshSourceComponent* source = owner->GetComponent<MeshSourceComponent>())
        {
            // Providing may build the mesh, which is the source's own business.
            return const_cast<MeshSourceComponent*>(source)->ProvideMesh();
        }
    }

    // An assigned asset wins. AssetRef loads lazily, so this returns null
    // until the asset arrives, and the pass draws nothing until then.
    if (mesh.HasGuid())
    {
        const Deki3D::MeshAsset* asset = mesh.Get();
        if (!asset)
        {
            // Logged once, so a mesh that never arrives is not silently
            // missing, without flooding the log every frame.
            static bool s_Reported = false;
            if (!s_Reported)
            {
                s_Reported = true;
                DEKI_LOG_WARNING("MeshComponent: the mesh asset '%s' did not load; drawing nothing", mesh.guid.c_str());
            }
        }
        return (asset && asset->Valid()) ? &asset->View() : nullptr;
    }

    if (m_Storage && m_BuiltPrimitive == primitive)
    {
        return &m_Mesh;
    }

    PrimitiveStorage* storage = static_cast<PrimitiveStorage*>(m_Storage);
    if (!storage)
    {
        storage = new PrimitiveStorage();
        m_Storage = storage;
    }
    storage->vertices.clear();
    storage->indices.clear();
    storage->submeshes.clear();

    switch (primitive)
    {
        case MeshPrimitive::Quad: BuildQuad(*storage); break;
        case MeshPrimitive::Pyramid: BuildPyramid(*storage); break;
        case MeshPrimitive::Cube:
        default: BuildCube(*storage); break;
    }

    Submesh3D sub;
    sub.firstIndex = 0;
    sub.indexCount = static_cast<uint32_t>(storage->indices.size());
    sub.materialIndex = 0;
    storage->submeshes.push_back(sub);

    m_Mesh.vertices = storage->vertices.data();
    m_Mesh.vertexCount = static_cast<uint32_t>(storage->vertices.size());
    m_Mesh.layout = Deki3D::LayoutPNTC();
    m_Mesh.indices = storage->indices.data();
    m_Mesh.indexCount = static_cast<uint32_t>(storage->indices.size());
    m_Mesh.submeshes = storage->submeshes.data();
    m_Mesh.submeshCount = static_cast<uint16_t>(storage->submeshes.size());
    m_Mesh.boundsMin = Deki::Vector3(-1, -1, -1);
    m_Mesh.boundsMax = Deki::Vector3(1, 1, 1);
    m_Mesh.revision = NextRevision();

    m_BuiltPrimitive = primitive;
    return &m_Mesh;
}

const Deki3D::Mesh3D* MeshComponent::ResolveAt(float pixelsAcross) const
{
    const Deki::Object* owner = GetOwner();
    const MeshSourceComponent* source = owner ? owner->GetComponent<MeshSourceComponent>() : nullptr;
    return source ? const_cast<MeshSourceComponent*>(source)->ProvideMeshAt(pixelsAcross) : Resolve();
}

const Deki3D::Mesh3D* MeshComponent::ResolveSeen(const Deki3D::MeshView& view, float pixelsAcross) const
{
    const Deki::Object* owner = GetOwner();
    const MeshSourceComponent* source = owner ? owner->GetComponent<MeshSourceComponent>() : nullptr;
    return source ? const_cast<MeshSourceComponent*>(source)->ProvideMeshSeen(view, pixelsAcross) : Resolve();
}

const Deki3D::Mesh3D* MeshComponent::ResolveLaidOver(const Deki3D::MeshView& view, float pixelsAcross,
                                                     const Deki3D::Material3D*& outMaterials, uint16_t& outCount) const
{
    outMaterials = nullptr;
    outCount = 0;
    const Deki::Object* owner = GetOwner();
    if (!owner)
    {
        return nullptr;
    }
    // The source's own first, then a component's that lays one over any mesh.
    if (const MeshSourceComponent* source = owner->GetComponent<MeshSourceComponent>())
    {
        const Mesh3D* over =
            const_cast<MeshSourceComponent*>(source)->ProvideLaidOver(view, pixelsAcross, outMaterials, outCount);
        if (over)
        {
            return over;
        }
    }
    if (const MeshLaidOverComponent* lays = owner->GetComponent<MeshLaidOverComponent>())
    {
        return const_cast<MeshLaidOverComponent*>(lays)->ProvideLaidOver(view, pixelsAcross, outMaterials, outCount);
    }
    return nullptr;
}

const Deki3D::Material3D* MeshComponent::SourceMaterials(uint16_t& outCount) const
{
    outCount = 0;
    const Deki::Object* owner = GetOwner();
    const MeshSourceComponent* source = owner ? owner->GetComponent<MeshSourceComponent>() : nullptr;
    return source ? const_cast<MeshSourceComponent*>(source)->ProvideMaterials(outCount) : nullptr;
}

bool MeshComponent::IsBackdrop() const
{
    const Deki::Object* owner = GetOwner();
    const MeshSourceComponent* source = owner ? owner->GetComponent<MeshSourceComponent>() : nullptr;
    return source && source->IsBackdrop();
}

bool MeshComponent::IsOverlay() const
{
    const Deki::Object* owner = GetOwner();
    const MeshSourceComponent* source = owner ? owner->GetComponent<MeshSourceComponent>() : nullptr;
    return source && source->IsOverlay();
}

bool MeshComponent::IsGround() const
{
    const Deki::Object* owner = GetOwner();
    const MeshSourceComponent* source = owner ? owner->GetComponent<MeshSourceComponent>() : nullptr;
    return source && source->IsGround();
}

bool MeshComponent::ProvideHaze(Deki3D::Haze3D& out) const
{
    const Deki::Object* owner = GetOwner();
    const MeshSourceComponent* source = owner ? owner->GetComponent<MeshSourceComponent>() : nullptr;
    return source && source->ProvideHaze(out);
}

namespace
{

bool WindIn(const Deki::Object* object, Deki3D::Wind3D& out)
{
    if (!object || !object->IsActive())
    {
        return false;
    }
    if (const Deki3D::MeshSourceComponent* source = object->GetComponent<Deki3D::MeshSourceComponent>())
    {
        if (source->IsBackdrop() && source->ProvideWind(out))
        {
            return true;
        }
    }
    for (const Deki::Object* child : object->GetChildren())
    {
        if (WindIn(child, out))
        {
            return true;
        }
    }
    return false;
}

}  // namespace

bool SceneWind(const Deki::Object* anyObject, Wind3D& out)
{
    const Deki::Scene* scene = anyObject ? anyObject->GetOwnerScene() : nullptr;
    if (!scene)
    {
        return false;
    }
    for (const Deki::Object* root : scene->GetObjects())
    {
        if (WindIn(root, out))
        {
            return true;
        }
    }
    return false;
}

bool MeshComponent::ProvideWeather(Deki3D::Weather3D& out) const
{
    const Deki::Object* owner = GetOwner();
    const MeshSourceComponent* source = owner ? owner->GetComponent<MeshSourceComponent>() : nullptr;
    return source && source->ProvideWeather(out);
}

bool MeshComponent::ProvideGrade(Deki3D::Grade3D& out) const
{
    const Deki::Object* owner = GetOwner();
    const MeshSourceComponent* source = owner ? owner->GetComponent<MeshSourceComponent>() : nullptr;
    return source && source->ProvideGrade(out);
}

bool MeshComponent::ProvideCloudShade(Deki3D::CloudShade3D& out) const
{
    const Deki::Object* owner = GetOwner();
    const MeshSourceComponent* source = owner ? owner->GetComponent<MeshSourceComponent>() : nullptr;
    return source && source->ProvideCloudShade(out);
}

const Deki3D::MeshAsset* MeshComponent::Asset() const
{
    if (!mesh.HasGuid())
    {
        return nullptr;
    }
    const Deki3D::MeshAsset* asset = mesh.Get();
    return (asset && asset->Valid()) ? asset : nullptr;
}

bool MeshComponent::RenderContent(const Deki::Object*, QuadBlit::Source&, float&, float&, uint8_t&, uint8_t&, uint8_t&,
                                  uint8_t&)
{
    return false;  // Mesh3DPass draws this; see the note in the header.
}

}  // namespace Deki3D

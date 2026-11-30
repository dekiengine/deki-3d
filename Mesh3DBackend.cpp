#include "Mesh3DBackend.h"

#include <cmath>

#include <algorithm>
#include <atomic>

namespace Deki3D
{
namespace
{
std::atomic<uint32_t> s_Revision{ 0 };
}  // namespace

Deki::Vector3 AmbientAt(const Deki::Vector3& sky, const Deki::Vector3& ground, const Deki::Vector3& normal)
{
    const float up = normal.y * 0.5f + 0.5f;
    return ground + (sky - ground) * up;
}

float CloudShadeAt(const CloudShade3D& shade, const Deki::Vector3& position)
{
    const Texture3D* map = shade.map;
    if (!map || !map->Valid() || map->format != TexelFormat::ALPHA8 || map->palette || shade.perMetre <= 0.0f)
    {
        return 1.0f;
    }
    // Bilinear, repeating, as the GPU reads it: texel i's middle at (i + 0.5) / size.
    const float u = (position.x * shade.perMetre + shade.offsetX) * map->width - 0.5f;
    const float v = (position.z * shade.perMetre + shade.offsetZ) * map->height - 0.5f;
    const float fu = std::floor(u);
    const float fv = std::floor(v);
    const float tu = u - fu;
    const float tv = v - fv;
    const auto at = [&](int x, int y)
    {
        const int w = map->width;
        const int h = map->height;
        x = ((x % w) + w) % w;
        y = ((y % h) + h) % h;
        return map->pixels[y * w + x] / 255.0f;
    };
    const int x = static_cast<int>(fu);
    const int y = static_cast<int>(fv);
    const float top = at(x, y) + (at(x + 1, y) - at(x, y)) * tu;
    const float bottom = at(x, y + 1) + (at(x + 1, y + 1) - at(x, y + 1)) * tu;
    return top + (bottom - top) * tv;
}

Deki::Vector3 LightAt(const Deki::Vector3& ambient, const Light3D* lights, int count, const Deki::Vector3& position,
                      const Deki::Vector3& normal, float clouds)
{
    Deki::Vector3 sum = ambient;
    for (int i = 0; i < count; ++i)
    {
        const Light3D& l = lights[i];
        Deki::Vector3 toward;  // from the surface to the light, unit
        float share = 1.0f;
        if (l.kind == Light3D::Kind::Directional)
        {
            toward = Deki::Vector3(-l.direction.x, -l.direction.y, -l.direction.z);
            share = clouds;
        }
        else
        {
            toward = l.position - position;
            const float d2 = toward.LengthSquared();
            const float t = 1.0f - d2 / (l.range * l.range);
            if (t <= 0.0f)
            {
                continue;
            }
            share = t * t;
            if (d2 > 0.0f)
            {
                toward = toward * (1.0f / std::sqrt(d2));
            }
            if (l.kind == Light3D::Kind::Spot)
            {
                // How far off its facing the surface is, seen from the light.
                const float c = -toward.Dot(l.direction);
                const float s = std::min(std::max((c - l.cosOuter) / (l.cosInner - l.cosOuter), 0.0f), 1.0f);
                share *= s * s * (3.0f - 2.0f * s);
            }
        }
        const float facing = normal.Dot(toward);
        if (facing > 0.0f && share > 0.0f)
        {
            sum = sum + l.color * (facing * share);
        }
    }
    sum.x = std::min(sum.x, 2.0f);
    sum.y = std::min(sum.y, 2.0f);
    sum.z = std::min(sum.z, 2.0f);
    return sum;
}

namespace
{
constexpr int kStatPictures = 4;
MeshFrameStats s_Stats[kStatPictures];
uint32_t s_StatsAge[kStatPictures] = {};
uint32_t s_StatsClock = 0;
}  // namespace

void NoteMeshStats(const MeshFrameStats& stats)
{
    // The picture's own place, or the oldest's.
    int at = 0;
    for (int i = 0; i < kStatPictures; ++i)
    {
        if (s_Stats[i].width == stats.width && s_Stats[i].height == stats.height)
        {
            at = i;
            break;
        }
        if (s_StatsAge[i] < s_StatsAge[at])
        {
            at = i;
        }
    }
    s_Stats[at] = stats;
    s_StatsAge[at] = ++s_StatsClock;
}

int LastMeshStats(MeshFrameStats* out, int room)
{
    int count = 0;
    for (uint32_t age = s_StatsClock; age > 0 && count < room && s_StatsClock - age < 4096; --age)
    {
        for (int i = 0; i < kStatPictures; ++i)
        {
            if (s_StatsAge[i] == age)
            {
                out[count++] = s_Stats[i];
            }
        }
    }
    return count;
}

uint32_t NextRevision()
{
    uint32_t revision = s_Revision.fetch_add(1) + 1;
    // Zero means untracked. A wrap after four billion loads is far away, but
    // skip it rather than hand out the one value that disables caching.
    if (revision == 0)
    {
        revision = s_Revision.fetch_add(1) + 1;
    }
    return revision;
}

}  // namespace Deki3D

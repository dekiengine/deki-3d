#include "Mesh3DBackend.h"

#include <deki/LogSystem.h>

#include <cmath>

#include <algorithm>
#include <atomic>
#include <map>
#include <mutex>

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

namespace
{
std::atomic<bool> s_DrawTimesWanted{ false };
std::mutex s_DrawTimesLock;
DrawTimes s_DrawTimes;
uint32_t s_DrawTimesSerial = 0;
}  // namespace

void RequestDrawTimes()
{
    s_DrawTimesWanted = true;
}

bool TakeDrawTimesRequest()
{
    return s_DrawTimesWanted.exchange(false);
}

void NoteDrawTimes(DrawTimes&& times)
{
    // Each object's draws together, and the costliest draws on their own.
    float total = 0.0f;
    struct Sum
    {
        float ms = 0.0f;
        uint32_t draws = 0;
        uint32_t triangles = 0;
    };
    std::map<std::string, Sum> objects;
    for (const DrawTime& draw : times.draws)
    {
        total += draw.ms;
        Sum& sum = objects[draw.mirror ? draw.object + " (mirror)" : draw.object];
        sum.ms += draw.ms;
        ++sum.draws;
        sum.triangles += draw.triangles;
    }
    std::vector<std::pair<std::string, Sum>> byObject(objects.begin(), objects.end());
    std::sort(byObject.begin(), byObject.end(), [](const auto& a, const auto& b) { return a.second.ms > b.second.ms; });
    std::vector<const DrawTime*> costliest;
    for (const DrawTime& draw : times.draws)
    {
        costliest.push_back(&draw);
    }
    std::sort(costliest.begin(), costliest.end(), [](const DrawTime* a, const DrawTime* b) { return a->ms > b->ms; });
    const auto share = [total](float ms) { return total > 0.0f ? ms * 100.0f / total : 0.0f; };

    DEKI_LOG_INFO("deki-3d: draw times, %dx%d, each draw alone (the middle of %d): %u draws, %.2f ms together",
                  static_cast<int>(times.width), static_cast<int>(times.height), times.repeats,
                  static_cast<unsigned>(times.draws.size()), static_cast<double>(total));
    for (const auto& [name, sum] : byObject)
    {
        DEKI_LOG_INFO("deki-3d:   object %7.2f ms %5.1f%%  %s: %u draws, %u triangles", static_cast<double>(sum.ms),
                      static_cast<double>(share(sum.ms)), name.c_str(), static_cast<unsigned>(sum.draws),
                      static_cast<unsigned>(sum.triangles));
    }
    constexpr size_t kLogged = 30;
    for (size_t i = 0; i < costliest.size() && i < kLogged; ++i)
    {
        const DrawTime& draw = *costliest[i];
        DEKI_LOG_INFO("deki-3d:   draw %7.2f ms %5.1f%%  %s%s part %u: %u triangles%s", static_cast<double>(draw.ms),
                      static_cast<double>(share(draw.ms)), draw.object.c_str(), draw.mirror ? " (mirror)" : "",
                      static_cast<unsigned>(draw.part), static_cast<unsigned>(draw.triangles),
                      draw.ownShader ? ", own shader" : "");
    }

    std::lock_guard<std::mutex> lock(s_DrawTimesLock);
    s_DrawTimes = std::move(times);
    s_DrawTimes.serial = ++s_DrawTimesSerial;
}

bool LastDrawTimes(DrawTimes& out)
{
    std::lock_guard<std::mutex> lock(s_DrawTimesLock);
    if (s_DrawTimes.serial == 0)
    {
        return false;
    }
    out = s_DrawTimes;
    return true;
}

}  // namespace Deki3D

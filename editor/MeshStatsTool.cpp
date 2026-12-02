// Editor-only translation unit (a firmware build compiles nothing from it).
#ifdef DEKI_EDITOR

// mesh_stats: what the 3D meshes cost a GPU to draw, read from the last
// frames the editor drew. A desktop's frame time says nothing of a small
// GPU's; how many triangles and draws a frame takes, and where they go, does.

#include "../Mesh3DBackend.h"

#include <deki-editor/CliTool.h>
#include <deki-editor/EditorRegistry.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <map>
#include <string>
#include <vector>

namespace DekiEditor
{
namespace
{

using json = nlohmann::json;

class MeshStatsTool : public CliTool
{
public:
    const char* GetToolName() const override { return "mesh_stats"; }
    const char* GetToolDescription() const override
    {
        return "What the scene's 3D meshes took to draw in the last frame of each picture the editor draws (the Play "
               "view while playing, the Scene view): draw calls and triangles into the frame, into the mirror image "
               "water reads, and into the shadow maps, and how many times the program changed. On the GPU only. "
               "Triangles and draws are what a small GPU's vertex work goes by, which a desktop's frame time does "
               "not show; a shadow map kept from the frame before counts nothing.";
    }
    const char* GetInputSchema() const override { return R"json({"type":"object","properties":{}})json"; }

    bool Run(const CliToolContext& context, const std::string& argsJson, std::string& resultJson,
             std::string& error) override
    {
        (void)context;
        (void)argsJson;
        (void)error;
        Deki3D::MeshFrameStats stats[4];
        const int count = Deki3D::LastMeshStats(stats, 4);
        json pictures = json::array();
        for (int i = 0; i < count; ++i)
        {
            const Deki3D::MeshFrameStats& s = stats[i];
            pictures.push_back({ { "width", s.width },
                                 { "height", s.height },
                                 { "draws", s.draws },
                                 { "triangles", s.triangles },
                                 { "mirrorDraws", s.mirrorDraws },
                                 { "mirrorTriangles", s.mirrorTriangles },
                                 { "shadowDraws", s.shadowDraws },
                                 { "shadowTriangles", s.shadowTriangles },
                                 { "programChanges", s.programs } });
        }
        resultJson = json{ { "pictures", pictures } }.dump();
        return true;
    }
};

REGISTER_EDITOR(MeshStatsTool)

class TimeDrawsTool : public CliTool
{
public:
    const char* GetToolName() const override { return "time_draws"; }
    const char* GetToolDescription() const override
    {
        return "What each 3D draw of a frame costs the GPU, drawn alone (Deki3D::DrawTime): returns the last frame "
               "timed, the costliest draws first with each object's together, and has the next frame drawn timed "
               "(call again after it to read it). Alone nothing hides a draw's pixels, so read the order more than "
               "the sum. A device being profiled (the RG40XX H's profile file) times a frame by itself and writes it "
               "to its log.";
    }
    const char* GetInputSchema() const override
    {
        return R"json({"type":"object","properties":{"limit":{"type":"integer","description":"Draws to list, the costliest first (default 40)."}}})json";
    }

    bool Run(const CliToolContext& context, const std::string& argsJson, std::string& resultJson,
             std::string& error) override
    {
        (void)context;
        (void)error;
        const json args = json::parse(argsJson.empty() ? "{}" : argsJson, nullptr, false);
        const size_t limit = args.is_object() && args.contains("limit") && args["limit"].is_number_integer()
                                 ? static_cast<size_t>(std::max(args["limit"].get<int>(), 0))
                                 : 40;
        Deki3D::RequestDrawTimes();
        Deki3D::DrawTimes times;
        if (!Deki3D::LastDrawTimes(times))
        {
            resultJson =
                json{ { "timed", false }, { "note", "No frame timed yet: one is asked for; call again." } }.dump();
            return true;
        }
        float total = 0.0f;
        std::map<std::string, std::pair<float, uint32_t>> objects;
        for (const Deki3D::DrawTime& draw : times.draws)
        {
            total += draw.ms;
            auto& sum = objects[draw.mirror ? draw.object + " (mirror)" : draw.object];
            sum.first += draw.ms;
            sum.second += draw.triangles;
        }
        json byObject = json::array();
        for (const auto& [name, sum] : objects)
        {
            byObject.push_back({ { "object", name }, { "ms", sum.first }, { "triangles", sum.second } });
        }
        std::sort(byObject.begin(), byObject.end(),
                  [](const json& a, const json& b) { return a["ms"].get<float>() > b["ms"].get<float>(); });
        std::vector<const Deki3D::DrawTime*> order;
        for (const Deki3D::DrawTime& draw : times.draws)
        {
            order.push_back(&draw);
        }
        std::sort(order.begin(), order.end(),
                  [](const Deki3D::DrawTime* a, const Deki3D::DrawTime* b) { return a->ms > b->ms; });
        json draws = json::array();
        for (size_t i = 0; i < order.size() && i < limit; ++i)
        {
            const Deki3D::DrawTime& draw = *order[i];
            draws.push_back({ { "object", draw.object },
                              { "part", draw.part },
                              { "triangles", draw.triangles },
                              { "ms", draw.ms },
                              { "mirror", draw.mirror },
                              { "ownShader", draw.ownShader } });
        }
        resultJson = json{
            { "timed", true },          { "serial", times.serial },   { "width", times.width },
            { "height", times.height }, { "repeats", times.repeats }, { "drawCount", times.draws.size() },
            { "totalMs", total },       { "byObject", byObject },     { "draws", draws }
        }.dump();
        return true;
    }
};

REGISTER_EDITOR(TimeDrawsTool)

}  // namespace
}  // namespace DekiEditor

#endif  // DEKI_EDITOR

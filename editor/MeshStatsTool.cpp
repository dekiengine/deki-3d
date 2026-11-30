// Editor-only translation unit (a firmware build compiles nothing from it).
#ifdef DEKI_EDITOR

// mesh_stats: what the 3D meshes cost a GPU to draw, read from the last
// frames the editor drew. A desktop's frame time says nothing of a small
// GPU's; how many triangles and draws a frame takes, and where they go, does.

#include "../Mesh3DBackend.h"

#include <deki-editor/CliTool.h>
#include <deki-editor/EditorRegistry.h>

#include <nlohmann/json.hpp>

#include <string>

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

}  // namespace
}  // namespace DekiEditor

#endif  // DEKI_EDITOR

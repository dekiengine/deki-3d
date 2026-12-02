#pragma once

// Only where the platform has OpenGL: the build defines DEKI_CAPABILITY_OPENGL
// for one whose platform provides "opengl" (the desktop, a Linux handheld) and
// never for a microcontroller, where this file compiles to nothing.
#ifdef DEKI_CAPABILITY_OPENGL

// deki-3d's meshes on the GPU, through OpenGL ES 3.0 or desktop OpenGL 3.3.
//
// A Mesh3DBackend like the software rasteriser, drawing the same frame into
// the same CPU framebuffer: the batch draws into a framebuffer object of its
// own, cleared to transparent, and EndFrame reads back the part the meshes
// could have touched and writes the pixels they did over the 2D content
// below. The 2D path, the pass's sorting and the display stay as they are.
//
// Where the display presents through deki-rendering's GLPresenter, it does
// better: at a batch's first mesh, the 2D drawn so far goes to the presenter
// as a layer, the meshes draw straight into the frame it is building, and the
// CPU buffer is cleared to transparent for the 2D that sorts after them.
// Nothing is read back.
//
// What it draws is what the software rasteriser draws: the three shading
// models against the one light, textures in every Texture3D format with the
// same holes, affine texturing and vertex snapping when the scene asks for
// them. Where the GPU does better for nothing it does: lighting and vertex
// colours are interpolated across a triangle, where the software rasteriser
// takes its first vertex's, and the light is not cut to 32 levels.

#include "Mesh3DBackend.h"

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

namespace DekiGL
{
class GLPresenter;
}

namespace Deki3D
{

class GLDevice;

class GLMesh3DBackend : public Mesh3DBackend
{
public:
    explicit GLMesh3DBackend(GLDevice& device);
    ~GLMesh3DBackend() override;

    GLMesh3DBackend(const GLMesh3DBackend&) = delete;
    GLMesh3DBackend& operator=(const GLMesh3DBackend&) = delete;

    void BeginFrame(uint8_t* buffer, int32_t width, int32_t height, Deki::ColorFormat format,
                    const RasterConfig& config) override;
    void DrawMesh(const Mesh3D& mesh, const Material3D* materials, uint16_t materialCount, const Deki::Mat4& mvp,
                  const Deki::Mat4& normalMatrix, const Deki::Mat4& model = Deki::Mat4::Identity()) override;
    void EndFrame() override;
    bool ReadTarget(std::vector<uint8_t>& rgba, int32_t& width, int32_t& height) override;
    /// Only when it reads back: into the presenter's frame, nothing.
    bool WritesBuffer() const override { return m_Presenter == nullptr; }
    bool DrawsShadows() const override { return true; }
    bool KeepsShadowMap(int slot, uint64_t key) override;
    void DrawShadowCaster(int slot, const Mesh3D& mesh, const Material3D* materials, uint16_t materialCount,
                          const Deki::Mat4& model) override;
    bool DrawsMirror() const override { return true; }
    bool TimesDraws() const override { return m_TimeDraws; }
    void NameDraws(const char* object) override { m_DrawName = object ? object : ""; }
    const std::vector<DrawTime>* DrawTimesSoFar() const override { return m_TimeDraws ? &m_DrawTimes.draws : nullptr; }
    MeshFrameStats TakeStats() override
    {
        const MeshFrameStats stats = m_Stats;
        m_Stats = MeshFrameStats{};
        return stats;
    }
    void BeginMirror(const Deki::Vector3& eye) override;
    void EndMirror() override;
    bool DrawsProbe() const override { return true; }
    void BeginProbeFace(int face, const Deki::Vector3& eye) override;
    void EndProbeFace() override;
    void SetProbePlace(const Deki::Vector3& place, bool ready) override
    {
        m_ProbePlace = place;
        m_ProbeReady = ready;
    }

private:
    /// Sets the GPU up for the batch, at its first mesh: pushes the 2D drawn
    /// so far to the presenter and binds its frame, or clears this backend's
    /// own framebuffer. False when there is nowhere to draw.
    bool Start();
    /// Makes the framebuffer object `width` x `height`, if it is not already.
    bool Resize(int32_t width, int32_t height);
    /// Widens the readback rectangle by where `mesh` can land on screen.
    void Cover(const Mesh3D& mesh, const Deki::Mat4& mvp);
    void ReleaseTargets();
    /// Times the GPU's work from here as `stage`, ending the one before.
    void Stage(const char* stage);
    /// Makes shadow map `slot` a depth texture `size` pixels square with its
    /// framebuffer, if it is not already. False when the GPU cannot.
    bool EnsureShadowMap(int slot, int size);
    void ReleaseShadowMaps();
    /// Binds the shadow maps to texture units 1 and 2 for the frame's meshes
    /// (a map the frame does not use as a 1x1 one, never sampled).
    void BindShadowMaps();
    /// Copies the frame as it stands into the one kept for the next (uLastFrame).
    void KeepLastFrame();
    /// Makes the frame before's depth texture the frame's size, with its
    /// framebuffer, if it is not already. False when the GPU cannot.
    bool EnsureLastDepth();
    /// Makes the mirror image's texture and framebuffer of this size, if
    /// they are not already. False when the GPU cannot.
    bool EnsureMirror(int32_t width, int32_t height);
    /// Makes the reflection probe's texture and framebuffer, if they are not
    /// already. False when the GPU cannot.
    bool EnsureProbe();
    /// What both the mirror image and the frame need of the config before
    /// anything is drawn: its lights' ways a unit long, and the time.
    void Prepare();
    /// Draws the draw just made again, alone, into the timing picture, and
    /// keeps what it cost (DrawTime). Everything it needs is bound.
    void TimeDraw(int count, unsigned int indexType, const void* offset, uint16_t part, bool writesDepth,
                  bool ownShader);
    /// Makes the timing picture `width` x `height`, if it is not already.
    bool EnsureTimingTarget(int32_t width, int32_t height);
    void ReleaseTimingTarget();

    GLDevice& m_Device;

    unsigned int m_Framebuffer = 0;
    unsigned int m_ColorBuffer = 0;
    unsigned int m_DepthBuffer = 0;
    unsigned int m_ShadowFramebuffer[RasterConfig::kMaxShadows] = {};
    unsigned int m_ShadowTexture[RasterConfig::kMaxShadows] = {};
    int m_ShadowSize[RasterConfig::kMaxShadows] = {};
    bool m_ShadowCleared[RasterConfig::kMaxShadows] = {};  // in this batch's frame
    // What each map holds (KeepsShadowMap's key): 0 for nothing that lasts,
    // such as casters a shader moves with the time.
    uint64_t m_ShadowKey[RasterConfig::kMaxShadows] = {};
    int32_t m_TargetWidth = 0;
    int32_t m_TargetHeight = 0;
    // The frame kept for the next one's shaders (uLastFrame), at half the
    // size: only while a program that reads it is drawn.
    unsigned int m_LastFrameFramebuffer = 0;
    unsigned int m_LastFrameTexture = 0;
    int32_t m_LastFrameWidth = 0;
    int32_t m_LastFrameHeight = 0;
    Deki::Mat4 m_LastFrameAt;      // the world to its clip space
    bool m_LastFrameKept = false;  // there is one: the frame before was kept
    bool m_WantLastFrame = false;  // a program drawn this frame reads it
    // Its depth, at the frame's own size, for a program that reads it
    // (uLastFrameDepth).
    unsigned int m_LastDepthFramebuffer = 0;
    unsigned int m_LastDepthTexture = 0;
    int32_t m_LastDepthWidth = 0;
    int32_t m_LastDepthHeight = 0;
    bool m_LastDepthKept = false;  // kept with the frame before
    bool m_WantLastDepth = false;  // a program drawn this frame reads it
    // The mirror image (uMirror), at half the size: only for a frame with a
    // mesh that mirrors.
    unsigned int m_MirrorFramebuffer = 0;
    unsigned int m_MirrorTexture = 0;
    unsigned int m_MirrorDepth = 0;
    int32_t m_MirrorWidth = 0;
    int32_t m_MirrorHeight = 0;
    bool m_Mirror = false;  // between BeginMirror and EndMirror: DrawMesh draws into it
    // The reflection probe (uProbe): its faces side by side, three across and
    // two up, with a depth buffer as large; where it was taken from, and
    // whether all of it is drawn. m_Mirror is set while a face is drawn too.
    unsigned int m_ProbeFramebuffer = 0;
    unsigned int m_ProbeTexture = 0;
    unsigned int m_ProbeDepth = 0;
    Deki::Vector3 m_ProbePlace;
    bool m_ProbeReady = false;
    bool m_InProbe = false;    // between BeginProbeFace and EndProbeFace
    Deki::Vector3 m_FrameEye;  // the config's eye, while the mirrored camera's stands in for it
    bool m_Prepared = false;   // Prepare() has run for this batch
    MeshFrameStats m_Stats;    // what was drawn since TakeStats

    // The frame.
    uint8_t* m_Buffer = nullptr;
    int32_t m_Width = 0;
    int32_t m_Height = 0;
    Deki::ColorFormat m_Format = Deki::ColorFormat::RGB565;
    RasterConfig m_Config;
    bool m_Ready = false;    // the batch can draw
    bool m_Started = false;  // Start() has run for this batch
    bool m_Drawn = false;    // a mesh drew since
    // The GPU stage being timed (DekiGL::GpuTimer): the shadow maps, then
    // the meshes; null between batches.
    const char* m_Stage = nullptr;
    // The presenter the batch draws into, or null to read back.
    DekiGL::GLPresenter* m_Presenter = nullptr;
    int m_LoggedMode = 0;  // the path last logged: 1 into the presenter, 2 read back
    // Screen rectangle the batch can have touched, top-down like the
    // framebuffer, inclusive.
    int32_t m_MinX = 0;
    int32_t m_MinY = 0;
    int32_t m_MaxX = -1;
    int32_t m_MaxY = -1;

    // Uniform values for the batch and for the mesh being drawn, set on each
    // program as the draw switches to it: a mesh with a shader of its own
    // draws with another program than one without.
    float m_Time = 0.0f;
    const void* m_Program = nullptr;         // the GLDevice::Program bound
    const void* m_MeshUniformsOn = nullptr;  // the program the mesh's are set on
    const Deki::Mat4* m_Mvp = nullptr;
    const Deki::Mat4* m_NormalMatrix = nullptr;
    const Deki::Mat4* m_Model = nullptr;
    bool m_HasNormals = false;
    bool m_HasData = false;

    std::vector<uint8_t> m_Readback;

    // Timing each draw on its own (RequestDrawTimes): this frame does, the
    // object drawn, what each draw cost, and the picture they are timed in,
    // the size of the one drawn into.
    bool m_TimeDraws = false;
    std::string m_DrawName;
    DrawTimes m_DrawTimes;
    unsigned int m_TimingFramebuffer = 0;
    unsigned int m_TimingColor = 0;
    unsigned int m_TimingDepth = 0;
    int32_t m_TimingWidth = 0;
    int32_t m_TimingHeight = 0;
    // Frames drawn soon after the one before while the profiler is on,
    // until the one it times by itself.
    uint32_t m_SettledFrames = 0;
    std::chrono::steady_clock::time_point m_LastBegun;
    bool m_AutoTimed = false;
    bool m_AutoTiming = false;  // the settled frame's timing asked for and not noted yet
};

}  // namespace Deki3D

#endif  // DEKI_CAPABILITY_OPENGL

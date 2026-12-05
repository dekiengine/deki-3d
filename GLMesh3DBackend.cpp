// Only where the platform has OpenGL: the build defines DEKI_CAPABILITY_OPENGL
// for one whose platform provides "opengl" (the desktop, a Linux handheld) and
// never for a microcontroller, where this file compiles to nothing.
#ifdef DEKI_CAPABILITY_OPENGL

#include "GLMesh3DBackend.h"

#include "deki-rendering/Etc2.h"
#include "deki-rendering/FrameDebug.h"
#include "deki-rendering/GLApi.h"
#include "deki-rendering/GLGpuTimer.h"
#include "deki-rendering/GLPresenter.h"

#include "Math3D.h"
#include "deki-rendering/ShaderAsset.h"
#include "deki-rendering/PixelFormat.h"
#include "deki-rendering/RenderProfiler.h"

#include <deki/LogSystem.h>
#include <deki/providers/FileSystem.h>
#include <deki/Time.h>

#include <algorithm>
#include <cctype>
#include <condition_variable>
#include <cstdio>
#include <chrono>
#include <deque>
#include <mutex>
#include <thread>
#include <cmath>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_map>

namespace Deki3D
{
using namespace DekiGL;

namespace
{

// ---------------------------------------------------------------------------
// Shaders. Written in HLSL (editor/MeshShaderUse.cpp) and compiled by the
// editor to GLSL ES 3.00 and GLSL 3.30. The built-in program draws every
// material without a shader of its own. It is that use with no hooks,
// generated into the .inl below; a material with a .shader draws with the
// asset's "mesh" program, the same stages with the file's hooks called.
//
// The shading model, whether the mesh has normals and the texture's kind are
// uniforms in the text, so one text serves every material. Each program is
// made for the values a material has, written into its text (FixUniform),
// so the GPU's compiler leaves out the code for the others: the branches it
// would otherwise carry cost registers and time, a quarter of the Terrain
// package's ground on a Mali-G31. So is how many shadow maps the frame has:
// with none, no program carries the shadow reads, which hold registers and
// time on a small GPU even where they are never taken.
// ---------------------------------------------------------------------------

#include "GLMesh3DBuiltinShader.inl"

/// `text` with every read of uniform `name` replaced by `value`. The
/// compiler keeps the uniforms in one struct, `u` (deki-editor's
/// ShaderCompiler.h), so a read is "u.<name>"; the struct still declares it.
void FixUniform(std::string& text, const char* name, int value)
{
    const std::string read = std::string("u.") + name;
    const std::string number = "(" + std::to_string(value) + ")";
    const auto partOfName = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; };
    size_t at = 0;
    while ((at = text.find(read, at)) != std::string::npos)
    {
        const size_t end = at + read.size();
        const bool whole = (end == text.size() || !partOfName(text[end])) &&
                           (at == 0 || (!partOfName(text[at - 1]) && text[at - 1] != '.'));
        if (whole)
        {
            text.replace(at, read.size(), number);
            at += number.size();
        }
        else
        {
            at = end;
        }
    }
}

/// The texture mode the shaders read (uTexMode): 0 none, 1 its colour, 2 its
/// coverage alone.
int TexModeOf(const Material3D& material)
{
    const Texture3D* tex = material.texture;
    if (!tex || !tex->Valid())
    {
        return 0;
    }
    if (!tex->palette && tex->format == TexelFormat::ALPHA8)
    {
        return 2;
    }
    return 1;
}

enum Attribute : GLuint
{
    kPosition = 0,
    kNormal = 1,
    kUV = 2,
    kColor = 3,
    kData0 = 4,  // VertexLayout::dataOffset's first four bytes
    kData1 = 5,  // and the next four
};

/// The texels of `tex` as RGBA8, which every GL takes. Holes get alpha 0, as
/// the software rasteriser reads them: palette index 0, RGB565 magenta, and
/// alpha below half in the formats that carry it.
std::vector<uint8_t> ToRGBA(const Texture3D& tex)
{
    // An array's layers one below the other: all of them.
    const size_t count = static_cast<size_t>(tex.width) * tex.height * std::max<uint16_t>(tex.layers, 1);
    std::vector<uint8_t> out(count * 4);
    if (IsCompressed(tex.format))
    {
        // The first level, unpacked.
        DekiRendering::DecodeEtc2Image(tex.format == TexelFormat::ETC2_RGBA8 ? DekiRendering::Etc2Format::RGBA8
                                                                             : DekiRendering::Etc2Format::RGB8,
                                       tex.pixels, tex.width, tex.height, out.data());
        return out;
    }
    const int texel = TexelBytes(tex.format);
    for (size_t i = 0; i < count; ++i)
    {
        uint8_t* o = &out[i * 4];
        uint8_t r = 255, g = 255, b = 255, a = 255;
        if (tex.palette)
        {
            // Palette entries are 565 values, not memory bytes.
            const uint8_t index = tex.pixels[i];
            DekiPixel::UnpackRGB565(tex.palette[index], r, g, b);
            a = index == 0 ? 0 : 255;
        }
        else
        {
            const uint8_t* p = tex.pixels + i * texel;
            switch (tex.format)
            {
                case TexelFormat::RGB565:
                {
                    const uint16_t v = DekiPixel::Load565(p);
                    DekiPixel::UnpackRGB565(v, r, g, b);
                    a = v == 0xF81F ? 0 : 255;
                    break;
                }
                case TexelFormat::RGB565A8:
                    DekiPixel::ReadSrcPixel<DekiPixel::SrcKind::RGB565A8>(p, true, r, g, b, a);
                    break;
                case TexelFormat::RGB888:
                    DekiPixel::ReadSrcPixel<DekiPixel::SrcKind::RGB888>(p, false, r, g, b, a);
                    break;
                case TexelFormat::RGBA8888:
                    DekiPixel::ReadSrcPixel<DekiPixel::SrcKind::RGBA8888>(p, true, r, g, b, a);
                    break;
                case TexelFormat::ALPHA8: a = p[0]; break;
            }
        }
        o[0] = r;
        o[1] = g;
        o[2] = b;
        o[3] = a;
    }
    return out;
}

void SetTint(const GL& gl, GLint location, uint32_t abgr)
{
    gl.Uniform4f(location, static_cast<float>(abgr & 0xFF) / 255.0f, static_cast<float>((abgr >> 8) & 0xFF) / 255.0f,
                 static_cast<float>((abgr >> 16) & 0xFF) / 255.0f, static_cast<float>((abgr >> 24) & 0xFF) / 255.0f);
}

}  // namespace

// ---------------------------------------------------------------------------
// The device: the context, the program and the uploads, shared by every
// backend this package makes. Meshes and textures are kept by revision and
// dropped once unused for a while, which is how an unloaded asset's upload
// goes away; an untracked one (revision 0) goes through scratch objects
// every draw.
// ---------------------------------------------------------------------------

class GLDevice
{
public:
    static std::unique_ptr<GLDevice> Create()
    {
        // The program's one context: the presenting window's when there is
        // one, so meshes can draw into its frames.
        std::shared_ptr<GLContext> context = SharedContext();
        if (!context)
        {
            return nullptr;
        }
        std::unique_ptr<GLDevice> device(new GLDevice(std::move(context)));
        if (!device->Build())
        {
            return nullptr;
        }
        return device;
    }

    ~GLDevice()
    {
        const bool current = m_Context->MakeCurrent();
        StopLinker(current);
        if (!current)
        {
            return;  // the context goes with its objects
        }
        for (auto& entry : m_Meshes)
        {
            m_GL.DeleteBuffers(2, entry.second.buffers);
        }
        for (auto& entry : m_Textures)
        {
            m_GL.DeleteTextures(1, &entry.second.texture);
        }
        m_GL.DeleteBuffers(2, m_ScratchBuffers);
        m_GL.DeleteTextures(kScratchTextures, m_ScratchTexture);
        m_GL.DeleteVertexArrays(1, &m_VertexArray);
        m_GL.DeleteProgram(m_Builtin.id);
        m_GL.DeleteProgram(m_BuiltinCutout.id);
        for (auto& entry : m_BuiltinVariants)
        {
            m_GL.DeleteProgram(entry.second.id);
        }
        for (auto& entry : m_Custom)
        {
            m_GL.DeleteProgram(entry.second.id);
        }
    }

    const GL& gl() const { return m_GL; }
    bool MakeCurrent() { return m_Context->MakeCurrent(); }
    const GLContext* Context() const { return m_Context.get(); }
    GLContext* Context() { return m_Context.get(); }

    struct Uniforms
    {
        GLint mvp, model, normalMatrix, ambient, ambientGround, lightCount, shading, hasNormals, hasData, affine, snap,
            viewport;
        GLint texture, texMode, alphaTest, tint, opacity, time, params, color;
        GLint shadowMatrix0, shadowMatrix1, shadowBias, shadowMap0, shadowMap1, shadowMaps;
        GLint lightPosition[RasterConfig::kMaxLights], lightDirection[RasterConfig::kMaxLights];
        GLint lightColor[RasterConfig::kMaxLights], lightCone[RasterConfig::kMaxLights];
        GLint textures, shaderTexture[Material3D::kShaderTextures], shaderArray;
        GLint haze, hazeSun, hazeToward, fog, eye, hazed;
        GLint cloudShade, inMirror, cloudPlace, cloudMap, shadowClouded, cloudThrough;
        GLint weathered, weather, snowWhite, laidOver, casting;
        GLint lastFrame, lastFrameAt, lastFrameDepth, mirror, waterLevel, wind;
        GLint graded, grade, gradeLift, gradeYellow, lightStep;
        GLint probe, probePlace;
    };
    struct Program
    {
        GLuint id = 0;
        Uniforms u{};
        // Whether its text reads uTime. Not from the uniform's location: the
        // uniforms are one struct, and some drivers (Mesa) keep every member
        // of a struct that is used at all.
        bool readsTime = false;
        // Whether it reads the frame before (uLastFrame), which is kept only for those that do.
        bool readsLastFrame = false;
        // Whether it reads the mirror image (uMirror).
        bool readsMirror = false;
        // Whether it reads the frame before's depth (uLastFrameDepth), kept
        // with the frame for those that do.
        bool readsLastDepth = false;
        // Whether it reads the reflection probe (uProbe).
        bool readsProbe = false;
        // Being linked on the linker's thread (QueueLink): id 0 until it is.
        bool linking = false;
    };

    /// What a program is made for: the values a material fixes, written
    /// into its text (FixUniform).
    struct Variant
    {
        bool cutout = false;  // the alpha test (MeshShaderUse.h): the version with the discard
        uint8_t shading = 0;  // ShadingModel
        bool hasNormals = false;
        uint8_t texMode = 0;      // TexModeOf
        uint8_t shadowMaps = 0;   // the frame's shadow maps (RasterConfig::shadowCount)
        bool cloudShade = false;  // the frame has the clouds' shade (RasterConfig::clouds)
        uint8_t weathered = 0;    // the surfaces' weather (RasterConfig::weather): 0 none, 1 wet, 2 with snow
        bool laidOver = false;    // the material is laid over what is drawn already (Material3D::opacity)
        uint8_t own = 0;          // the shader's own switch (Material3D::shaderVariant)
        bool affine = false;      // texturing without perspective correction (RasterConfig::perspectiveCorrect)
        bool mirror = false;      // drawn into the mirror image (BeginMirror)
        bool graded = false;      // the frame has a colour grade (RasterConfig::grade)
        bool casting = false;     // drawn into a shadow map (DrawShadowCaster)
        bool hasData = false;     // the mesh has bytes of its own (VertexLayout::dataOffset)
        // Which of the shader's programs (Material3D::shaderUse); empty for
        // the meshes' own.
        char use[24] = {};

        void SetUse(const char* name)
        {
            use[0] = 0;
            if (name)
            {
                std::snprintf(use, sizeof(use), "%s", name);
            }
        }

        uint32_t Key() const
        {
            return (cutout ? 1u : 0u) | static_cast<uint32_t>(shading & 3u) << 1 | (hasNormals ? 1u : 0u) << 3 |
                   static_cast<uint32_t>(texMode & 7u) << 4 | static_cast<uint32_t>(shadowMaps & 3u) << 7 |
                   (cloudShade ? 1u : 0u) << 9 | static_cast<uint32_t>(weathered & 3u) << 10 |
                   (laidOver ? 1u : 0u) << 12 | static_cast<uint32_t>(own & 3u) << 13 | (affine ? 1u : 0u) << 15 |
                   (mirror ? 1u : 0u) << 16 | (graded ? 1u : 0u) << 17 | (casting ? 1u : 0u) << 18 |
                   (hasData ? 1u : 0u) << 19 | static_cast<uint32_t>(own >> 2 & 3u) << 20 | UseBits() << 22;
        }

        /// 10 bits of the use's name, 0 for the meshes' own: a shader has
        /// one or two uses, so two of them never share these.
        uint32_t UseBits() const
        {
            uint32_t hash = 0;
            for (const char* c = use; *c; ++c)
            {
                hash = hash * 31u + static_cast<uint8_t>(*c);
            }
            return use[0] ? (hash % 1023u) + 1u : 0u;
        }
    };

    /// The program that draws `shader` for `variant`: its own, compiled the
    /// first time, or the built-in one for none, or for one that does not
    /// compile. A variant that does not build either draws with the
    /// built-in program as it was made for every material.
    const Program& ProgramFor(const DekiRendering::ShaderAsset* shader, const Variant& variant)
    {
        if (shader)
        {
            // The revision past all of the variant's 32 bits: shifted less, a
            // variant's high bits fell on the revision's and one shader drew
            // with another's program.
            const uint64_t key = static_cast<uint64_t>(shader->Revision()) << 32 | variant.Key();
            m_ShadersSeen.push_back(shader);
            auto [it, fresh] = m_Custom.try_emplace(key);
            const Program* made =
                Make(it->second, fresh, true, key, shader, variant);  // id 0 when it failed: said once
            if (!made)
            {
                return m_NotYet;
            }
            if (made->id)
            {
                return *made;
            }
        }
        auto [it, fresh] = m_BuiltinVariants.try_emplace(variant.Key());
        const Program* made = Make(it->second, fresh, false, variant.Key(), nullptr, variant);
        if (!made)
        {
            return m_NotYet;
        }
        return made->id ? *made : Fallback(variant.cutout);
    }

    /// `slot`'s program, made first if it is `fresh`. Where the linker runs
    /// it is linked there, ahead of those made for later: null until it is,
    /// and the draw is left out for the frames it takes (a fifth of a second
    /// and more on a small GPU), rather than the game stopping for it. While
    /// the game starts those frames are not shown (SkippedThisFrame), so the
    /// first frame's programs are all made side by side and nothing pops in.
    /// Without the linker, made on the spot.
    const Program* Make(Program& slot, bool fresh, bool custom, uint64_t key, const DekiRendering::ShaderAsset* shader,
                        const Variant& variant)
    {
        const bool away = LinkerUp();
        if (fresh)
        {
            if (away)
            {
                QueueLink(slot, custom, key, shader, variant, true);
            }
            else
            {
                slot = Link(shader, variant.cutout, &variant);
            }
            WarmLater(shader, variant);
        }
        if (slot.linking)
        {
            TakeLinked();
            if (slot.linking)
            {
                Hurry(custom, key);
                m_Skipped = m_Skipped || m_Starting;
                return nullptr;
            }
        }
        return &slot;
    }

    /// The program for every material, with or without the alpha test:
    /// made the first time it is needed where Build did not make it.
    const Program& Fallback(bool cutout)
    {
        Program& program = cutout ? m_BuiltinCutout : m_Builtin;
        bool& tried = m_FallbackTried[cutout ? 1 : 0];
        if (!program.id && !tried)
        {
            tried = true;
            program = Link(nullptr, cutout, nullptr);
        }
        return program;
    }

    /// Whether a draw this frame waited for its program (Make), which the
    /// frame then does not show; cleared by asking.
    bool TakeSkipped()
    {
        const bool skipped = m_Skipped;
        m_Skipped = false;
        return skipped;
    }

    /// A frame that drew meshes ended: the start is over once one drew them
    /// all.
    void FrameDrawn(bool skipped)
    {
        if (!skipped)
        {
#ifdef DEKI_DEVELOPMENT
            if (m_Starting && m_LinkerState > 0)
            {
                DEKI_LOG_INFO("deki-3d: the first whole frame at %.2f s, its programs linked on %d threads",
                              static_cast<double>(Deki::Time::GetTimeUs()) / 1e6, m_LinkersRunning);
            }
#endif
            m_Starting = false;
        }
    }

    /// Makes the programs waiting to be made ahead of their use
    /// (WarmLater): where the platform gives a context to compile in on
    /// another thread, hands them all to it (QueueLink), and takes in what
    /// it has linked; else makes one, in a frame that made none for a mesh,
    /// as each takes a small GPU's driver a fifth of a second and more.
    /// Called once a frame, with the context current.
    void WarmOne()
    {
        TakeLinked();
        const bool busy = m_LinkedThisFrame;
        m_LinkedThisFrame = false;
        const bool away = LinkerUp();
        if (away && m_Starting)
        {
            // The first frame's programs first.
            m_ShadersSeen.clear();
            return;
        }
        for (size_t i = 0; (away || !busy) && i < m_Warm.size();)
        {
            const Warm warm = m_Warm[i];
            // Only a shader a mesh drew with this frame: it is still loaded.
            if (warm.shader &&
                std::find(m_ShadersSeen.begin(), m_ShadersSeen.end(), warm.shader) == m_ShadersSeen.end())
            {
                ++i;
                continue;
            }
            m_Warm.erase(m_Warm.begin() + static_cast<std::ptrdiff_t>(i));
            const uint64_t key = warm.shader ? static_cast<uint64_t>(warm.shader->Revision()) << 32 | warm.variant.Key()
                                             : warm.variant.Key();
            bool fresh = false;
            Program* slot = nullptr;
            if (warm.shader)
            {
                auto made = m_Custom.try_emplace(key);
                fresh = made.second;
                slot = &made.first->second;
            }
            else
            {
                auto made = m_BuiltinVariants.try_emplace(static_cast<uint32_t>(key));
                fresh = made.second;
                slot = &made.first->second;
            }
            if (!fresh)
            {
                continue;
            }
            if (away)
            {
                QueueLink(*slot, warm.shader != nullptr, key, warm.shader, warm.variant, false);
                continue;
            }
            *slot = Link(warm.shader, warm.variant.cutout, &warm.variant);
            break;
        }
        m_ShadersSeen.clear();
    }

    /// Everything a batch needs bound, once per batch.
    void Use()
    {
        m_GL.BindVertexArray(m_VertexArray);
        m_GL.ActiveTexture(gl::TEXTURE0);

        // Old uploads go every so often, not every frame.
        if (++m_Frame % 64 == 0)
        {
            Evict();
        }
    }

    /// Binds `mesh`'s buffers and points the attributes at them.
    void BindMesh(const Mesh3D& mesh)
    {
        const size_t vertexBytes = static_cast<size_t>(mesh.vertexCount) * mesh.layout.stride;
        const size_t indexBytes = static_cast<size_t>(mesh.indexCount) * mesh.indexBytes;
        const GLuint* buffers = m_ScratchBuffers;
        bool upload = true;
        if (mesh.revision != 0)
        {
            auto [it, fresh] = m_Meshes.try_emplace(mesh.revision);
            if (fresh)
            {
                m_GL.GenBuffers(2, it->second.buffers);
            }
            it->second.lastUsed = m_Frame;
            buffers = it->second.buffers;
            upload = fresh;
        }
        m_GL.BindBuffer(gl::ARRAY_BUFFER, buffers[0]);
        m_GL.BindBuffer(gl::ELEMENT_ARRAY_BUFFER, buffers[1]);
        if (upload)
        {
            const GLenum usage = mesh.revision != 0 ? gl::STATIC_DRAW : gl::STREAM_DRAW;
            m_GL.BufferData(gl::ARRAY_BUFFER, static_cast<GLsizeiptr>(vertexBytes), mesh.vertices, usage);
            m_GL.BufferData(gl::ELEMENT_ARRAY_BUFFER, static_cast<GLsizeiptr>(indexBytes), mesh.indices, usage);
        }

        const VertexLayout& l = mesh.layout;
        Point(kPosition, 3, gl::FLOAT, false, l.stride, l.positionOffset, 0.0f, 0.0f, 0.0f, 1.0f);
        // What the layout leaves out is the mesh's shared value at every vertex.
        const Deki::Vector3& n = mesh.sharedNormal;
        const uint32_t c = mesh.sharedColor;
        Point(kNormal, 3, gl::FLOAT, false, l.stride, l.normalOffset, n.x, n.y, n.z, 0.0f);
        Point(kUV, 2, gl::FLOAT, false, l.stride, l.uvOffset, mesh.sharedU, mesh.sharedV, 0.0f, 1.0f);
        // 0xAABBGGRR, which is R, G, B, A in memory.
        Point(kColor, 4, gl::UNSIGNED_BYTE, true, l.stride, l.colorOffset, static_cast<float>(c & 255u) / 255.0f,
              static_cast<float>((c >> 8) & 255u) / 255.0f, static_cast<float>((c >> 16) & 255u) / 255.0f,
              static_cast<float>(c >> 24) / 255.0f);
        Point(kData0, 4, gl::UNSIGNED_BYTE, true, l.stride, l.dataOffset, 0.0f, 0.0f, 0.0f, 0.0f);
        Point(kData1, 4, gl::UNSIGNED_BYTE, true, l.stride, l.HasData() ? static_cast<int16_t>(l.dataOffset + 4) : -1,
              0.0f, 0.0f, 0.0f, 0.0f);
    }

    /// Binds `tex`'s upload to texture unit `unit`: 0 a material's own, from
    /// kFirstShaderTextureUnit its shader's. The active unit is 0 after.
    void BindTexture(const Texture3D& tex, int unit = 0)
    {
        m_GL.ActiveTexture(gl::TEXTURE0 + static_cast<GLenum>(unit));
        BindOnActiveUnit(tex, unit == 0 ? 0 : unit - kFirstShaderTextureUnit + 1);
        if (unit != 0)
        {
            m_GL.ActiveTexture(gl::TEXTURE0);
        }
    }

    /// The texture units of a material's shader textures (Material3D's
    /// shaderTextures): after the material's own and the two shadow maps.
    static constexpr int kFirstShaderTextureUnit = 3;

    /// BindTexture's work on the active unit. A texture with no revision is
    /// uploaded again each time, to scratch texture `scratch`, one for each
    /// unit so a material's textures do not take each other's place.
    void BindOnActiveUnit(const Texture3D& tex, int scratch)
    {
        GLuint id = m_ScratchTexture[scratch];
        bool upload = true;
        if (tex.revision != 0)
        {
            auto [it, fresh] = m_Textures.try_emplace(tex.revision);
            if (fresh)
            {
                m_GL.GenTextures(1, &it->second.texture);
            }
            it->second.lastUsed = m_Frame;
            id = it->second.texture;
            upload = fresh;
        }
        m_GL.BindTexture(gl::TEXTURE_2D, id);
        if (upload && IsCompressed(tex.format))
        {
            UploadCompressed(tex);
            return;
        }
        if (upload)
        {
            const std::vector<uint8_t> rgba = ToRGBA(tex);
            m_GL.PixelStorei(gl::UNPACK_ALIGNMENT, 4);
            if (tex.width > MaxTextureSize() || tex.height > MaxTextureSize())
            {
                // Said at each upload, once for an asset's texture. OpenGL
                // refuses it, and the material samples black.
                DEKI_LOG_ERROR("deki-3d: a %ux%u texture is over this GPU's largest, %d. Set a Max Size for this "
                               "platform in the model's settings.",
                               static_cast<unsigned>(tex.width), static_cast<unsigned>(tex.height), MaxTextureSize());
            }
            m_GL.TexImage2D(gl::TEXTURE_2D, 0, static_cast<GLint>(gl::RGBA8), tex.width, tex.height, 0, gl::RGBA,
                            gl::UNSIGNED_BYTE, rgba.data());
            // The image's filter (TextureFilter.h). Trilinear reads mipmaps:
            // a big texture seen from afar would otherwise shimmer.
            GLenum minFilter = gl::NEAREST, magFilter = gl::NEAREST;  // Point, as the software sampler draws
            if (tex.filter == Deki::TextureFilter::Bilinear)
            {
                minFilter = magFilter = gl::LINEAR;
            }
            else if (tex.filter == Deki::TextureFilter::Trilinear)
            {
                m_GL.GenerateMipmap(gl::TEXTURE_2D);
                minFilter = gl::LINEAR_MIPMAP_LINEAR;
                magFilter = gl::LINEAR;
            }
            m_GL.TexParameteri(gl::TEXTURE_2D, gl::TEXTURE_MIN_FILTER, static_cast<GLint>(minFilter));
            m_GL.TexParameteri(gl::TEXTURE_2D, gl::TEXTURE_MAG_FILTER, static_cast<GLint>(magFilter));
            // Wrapping, as the software sampler masks.
            m_GL.TexParameteri(gl::TEXTURE_2D, gl::TEXTURE_WRAP_S, static_cast<GLint>(gl::REPEAT));
            m_GL.TexParameteri(gl::TEXTURE_2D, gl::TEXTURE_WRAP_T, static_cast<GLint>(gl::REPEAT));
        }
    }

    /// The array texture unit: after the shader textures'.
    static constexpr int kArrayUnit = kFirstShaderTextureUnit + Material3D::kShaderTextures;
    /// The clouds' shade (RasterConfig::clouds): after the array.
    static constexpr int kCloudUnit = kArrayUnit + 1;
    /// The frame before (uLastFrame): after the clouds' shade.
    static constexpr int kLastFrameUnit = kCloudUnit + 1;
    /// The mirror image (uMirror): after the frame before.
    static constexpr int kMirrorUnit = kLastFrameUnit + 1;
    /// The frame before's depth (uLastFrameDepth): after the mirror image.
    static constexpr int kLastDepthUnit = kMirrorUnit + 1;
    /// The reflection probe (uProbe): after the frame before's depth.
    static constexpr int kProbeUnit = kLastDepthUnit + 1;

    /// Binds array texture `tex` (Texture3D::layers) to kArrayUnit, uploading
    /// it the first time; the active unit is 0 after. False when it cannot
    /// be: no revision, or a GPU without array textures.
    bool BindArray(const Texture3D& tex)
    {
        if (tex.revision == 0 || tex.layers < 1 || !m_GL.TexImage3D || IsCompressed(tex.format))
        {
            return false;
        }
        auto [it, fresh] = m_Textures.try_emplace(tex.revision);
        if (fresh)
        {
            m_GL.GenTextures(1, &it->second.texture);
        }
        it->second.lastUsed = m_Frame;
        m_GL.ActiveTexture(gl::TEXTURE0 + static_cast<GLenum>(kArrayUnit));
        m_GL.BindTexture(gl::TEXTURE_2D_ARRAY, it->second.texture);
        if (fresh)
        {
            const std::vector<uint8_t> rgba = ToRGBA(tex);
            m_GL.PixelStorei(gl::UNPACK_ALIGNMENT, 4);
            m_GL.TexImage3D(gl::TEXTURE_2D_ARRAY, 0, static_cast<GLint>(gl::RGBA8), tex.width, tex.height, tex.layers,
                            0, gl::RGBA, gl::UNSIGNED_BYTE, rgba.data());
            GLenum minFilter = gl::NEAREST, magFilter = gl::NEAREST;
            if (tex.filter == Deki::TextureFilter::Bilinear)
            {
                minFilter = magFilter = gl::LINEAR;
            }
            else if (tex.filter == Deki::TextureFilter::Trilinear)
            {
                m_GL.GenerateMipmap(gl::TEXTURE_2D_ARRAY);
                minFilter = gl::LINEAR_MIPMAP_LINEAR;
                magFilter = gl::LINEAR;
            }
            m_GL.TexParameteri(gl::TEXTURE_2D_ARRAY, gl::TEXTURE_MIN_FILTER, static_cast<GLint>(minFilter));
            m_GL.TexParameteri(gl::TEXTURE_2D_ARRAY, gl::TEXTURE_MAG_FILTER, static_cast<GLint>(magFilter));
            m_GL.TexParameteri(gl::TEXTURE_2D_ARRAY, gl::TEXTURE_WRAP_S, static_cast<GLint>(gl::REPEAT));
            m_GL.TexParameteri(gl::TEXTURE_2D_ARRAY, gl::TEXTURE_WRAP_T, static_cast<GLint>(gl::REPEAT));
        }
        m_GL.ActiveTexture(gl::TEXTURE0);
        return true;
    }

    /// A compressed texture into the bound texture object: each of its levels
    /// as it is where the GPU reads ETC2, else each unpacked to RGBA. Which it
    /// is is found at the first one and kept.
    void UploadCompressed(const Texture3D& tex)
    {
        constexpr GLenum kMaxLevel = 0x813D;  // GL_TEXTURE_MAX_LEVEL
        const bool alpha = tex.format == TexelFormat::ETC2_RGBA8;
        const DekiRendering::Etc2Format etc2 =
            alpha ? DekiRendering::Etc2Format::RGBA8 : DekiRendering::Etc2Format::RGB8;
        const int levels = std::max<int>(1, tex.mipLevels);
        const uint8_t* level = tex.pixels;
        for (int l = 0; l < levels; ++l)
        {
            const int w = std::max(1, tex.width >> l);
            const int h = std::max(1, tex.height >> l);
            const size_t bytes = CompressedLevelBytes(tex.format, w, h);
            bool uploaded = false;
            if (m_ReadsEtc2 != 0)
            {
                while (m_GL.GetError() != 0)
                {
                }
                m_GL.CompressedTexImage2D(gl::TEXTURE_2D, l,
                                          alpha ? gl::COMPRESSED_RGBA8_ETC2_EAC : gl::COMPRESSED_RGB8_ETC2, w, h, 0,
                                          static_cast<GLsizei>(bytes), level);
                uploaded = m_GL.GetError() == 0;
                if (m_ReadsEtc2 < 0)
                {
                    m_ReadsEtc2 = uploaded ? 1 : 0;
                    if (!uploaded)
                    {
                        DEKI_LOG_INFO("deki-3d: this GPU does not read ETC2; compressed textures are unpacked as they "
                                      "are uploaded");
                    }
                }
            }
            if (!uploaded)
            {
                std::vector<uint8_t> rgba(static_cast<size_t>(w) * h * 4);
                DekiRendering::DecodeEtc2Image(etc2, level, w, h, rgba.data());
                m_GL.PixelStorei(gl::UNPACK_ALIGNMENT, 4);
                m_GL.TexImage2D(gl::TEXTURE_2D, l, static_cast<GLint>(gl::RGBA8), w, h, 0, gl::RGBA, gl::UNSIGNED_BYTE,
                                rgba.data());
            }
            level += bytes;
        }
        m_GL.TexParameteri(gl::TEXTURE_2D, kMaxLevel, levels - 1);
        // The image's filter, from the levels it brought: a compressed texture
        // has no others.
        GLenum minFilter = gl::NEAREST;
        GLenum magFilter = gl::NEAREST;
        if (tex.filter == Deki::TextureFilter::Bilinear)
        {
            minFilter = magFilter = gl::LINEAR;
        }
        else if (tex.filter == Deki::TextureFilter::Trilinear)
        {
            minFilter = levels > 1 ? gl::LINEAR_MIPMAP_LINEAR : gl::LINEAR;
            magFilter = gl::LINEAR;
        }
        m_GL.TexParameteri(gl::TEXTURE_2D, gl::TEXTURE_MIN_FILTER, static_cast<GLint>(minFilter));
        m_GL.TexParameteri(gl::TEXTURE_2D, gl::TEXTURE_MAG_FILTER, static_cast<GLint>(magFilter));
        m_GL.TexParameteri(gl::TEXTURE_2D, gl::TEXTURE_WRAP_S, static_cast<GLint>(gl::REPEAT));
        m_GL.TexParameteri(gl::TEXTURE_2D, gl::TEXTURE_WRAP_T, static_cast<GLint>(gl::REPEAT));
    }

    /// Logs the first GL error seen, once, so a broken driver is visible
    /// without flooding the log every frame.
    void CheckErrors(const char* where)
    {
        const GLenum error = m_GL.GetError();
        if (error != 0 && !m_ErrorReported)
        {
            m_ErrorReported = true;
            DEKI_LOG_WARNING("deki-3d: OpenGL error 0x%04X %s", error, where);
        }
    }

    /// The largest texture side this GPU takes.
    int MaxTextureSize()
    {
        if (m_MaxTextureSize == 0)
        {
            GLint size = 0;
            m_GL.GetIntegerv(gl::MAX_TEXTURE_SIZE, &size);
            m_MaxTextureSize = size > 0 ? size : 2048;  // what OpenGL ES 3.0 promises at least
        }
        return m_MaxTextureSize;
    }

private:
    explicit GLDevice(std::shared_ptr<GLContext> context)
        : m_Context(std::move(context)),
          m_GL(m_Context->Functions())
    {
    }

    bool Build()
    {
        // The programs for every material, which a variant that does not
        // build falls back to: made now, which also tells whether this GPU
        // builds programs at all. Not where the linker runs (a small GPU, on
        // which the two took 0.8 s before the first frame could start):
        // there only if one is needed (Fallback).
        if (!LinkerUp())
        {
            m_Builtin = Link(nullptr, false, nullptr);
            m_BuiltinCutout = Link(nullptr, true, nullptr);
            if (!m_Builtin.id || !m_BuiltinCutout.id)
            {
                return false;
            }
        }

        m_GL.GenVertexArrays(1, &m_VertexArray);
        m_GL.GenBuffers(2, m_ScratchBuffers);
        m_GL.GenTextures(kScratchTextures, m_ScratchTexture);

        const char* renderer = reinterpret_cast<const char*>(m_GL.GetString(gl::RENDERER));
        const char* glVersion = reinterpret_cast<const char*>(m_GL.GetString(gl::VERSION));
        DEKI_LOG_INFO("deki-3d: %s, %s", renderer ? renderer : "?", glVersion ? glVersion : "?");
        CheckErrors("setting up");
        return true;
    }

    /// The built-in program for `shader` null, otherwise the shader's "mesh"
    /// program, or with `cutout` its "mesh-cutout" one, or the one of the
    /// variant's own use; made for `variant`, or with null for every material. Id 0, with the reason logged, when
    /// it does not build.
    Program Link(const DekiRendering::ShaderAsset* shader, bool cutout, const Variant* variant)
    {
        std::string vertex;
        std::string fragment;
        if (!ProgramTexts(shader, cutout, variant, vertex, fragment))
        {
            return {};
        }
        const char* what = shader ? "a mesh's shader" : "the built-in mesh shader";
        // As the driver kept it the last time this text was linked, if it
        // was: loading it takes a few milliseconds where compiling takes a
        // small GPU a fifth of a second and more.
        const uint64_t kept = KeptName(vertex, fragment);
        GLuint id = LoadKept(kept);
        if (!id)
        {
            std::string error;
            id = BuildProgram(vertex, fragment, error);
            if (!id)
            {
                DEKI_LOG_ERROR("deki-3d: %s does not build; drawing without it: %s", what, error.c_str());
                return {};
            }
            Keep(kept, id);
        }
        return FinishProgram(id, vertex, fragment);
    }

    /// The texts of Link's program: false, with the reason logged, when the
    /// shader has none for it.
    bool ProgramTexts(const DekiRendering::ShaderAsset* shader, bool cutout, const Variant* variant,
                      std::string& vertexOut, std::string& fragmentOut)
    {
        const bool es = m_Context->IsES();
        std::string vertex = es ? kBuiltinMeshVertexES : kBuiltinMeshVertexGL;
        std::string fragment = cutout ? (es ? kBuiltinMeshCutoutFragmentES : kBuiltinMeshCutoutFragmentGL)
                                      : (es ? kBuiltinMeshFragmentES : kBuiltinMeshFragmentGL);
        if (shader)
        {
            const bool ownUse = variant && variant->use[0];
            const DekiRendering::ShaderProgramSource* source =
                shader->Program(ownUse ? variant->use : (cutout ? "mesh-cutout" : "mesh"), es);
            if (!source && cutout && !ownUse)
            {
                // Compiled before there was a cutout version: its one program
                // has the alpha test.
                source = shader->Program("mesh", es);
            }
            if (!source && ownUse)
            {
                DEKI_LOG_ERROR("deki-3d: a mesh's shader has no \"%s\" program; drawing without it", variant->use);
                return false;
            }
            if (!source)
            {
                DEKI_LOG_ERROR("deki-3d: a mesh's shader has neither Shade() nor Displace(), so it is not a mesh "
                               "shader; drawing without it");
                return false;
            }
            vertex = source->vertex;
            fragment = source->fragment;
        }

        if (variant)
        {
            for (std::string* text : { &vertex, &fragment })
            {
                FixUniform(*text, "uShading", variant->shading);
                FixUniform(*text, "uHasNormals", variant->hasNormals ? 1 : 0);
                FixUniform(*text, "uHasData", variant->hasData ? 1 : 0);
                FixUniform(*text, "uTexMode", variant->texMode);
                FixUniform(*text, "uShadowMaps", variant->shadowMaps);
                FixUniform(*text, "uCloudShade", variant->cloudShade ? 1 : 0);
                FixUniform(*text, "uWeathered", variant->weathered);
                FixUniform(*text, "uLaidOver", variant->laidOver ? 1 : 0);
                FixUniform(*text, "uVariant", variant->own);
                FixUniform(*text, "uAffine", variant->affine ? 1 : 0);
                FixUniform(*text, "uInMirror", variant->mirror ? 1 : 0);
                FixUniform(*text, "uGraded", variant->graded ? 1 : 0);
                FixUniform(*text, "uCasting", variant->casting ? 1 : 0);
                // Not uTextures: with it written in, the Mali-G31's driver
                // (r20p0) faults on the ground's program, reading address 0.
            }
        }
        vertexOut = std::move(vertex);
        fragmentOut = std::move(fragment);
        return true;
    }

    /// Compiles and links the two texts in the context current on the
    /// calling thread, the drawing one's or the linker's: the program, or 0
    /// with what the driver said in `error`.
    GLuint BuildProgram(const std::string& vertex, const std::string& fragment, std::string& error)
    {
        const GLuint vs = Compile(gl::VERTEX_SHADER, vertex, error);
        const GLuint fs = vs ? Compile(gl::FRAGMENT_SHADER, fragment, error) : 0;
        if (!vs || !fs)
        {
            m_GL.DeleteShader(vs);
            return 0;
        }
        const GLuint id = m_GL.CreateProgram();
        m_GL.AttachShader(id, vs);
        m_GL.AttachShader(id, fs);
        m_GL.LinkProgram(id);
        m_GL.DeleteShader(vs);
        m_GL.DeleteShader(fs);
        GLint linked = 0;
        m_GL.GetProgramiv(id, gl::LINK_STATUS, &linked);
        if (!linked)
        {
            error = InfoLog(id, false);
            m_GL.DeleteProgram(id);
            return 0;
        }
        return id;
    }

    /// A linked program ready to draw with, on the drawing thread: where
    /// its uniforms are, and its samplers each on its own unit.
    Program FinishProgram(GLuint id, const std::string& vertex, const std::string& fragment)
    {
        // The program in use is put back: this may come between a frame's
        // draws, which keep track of the one they use.
        constexpr GLenum kCurrentProgram = 0x8B8D;
        GLint inUse = 0;
        m_GL.GetIntegerv(kCurrentProgram, &inUse);
        Program program;
        program.id = id;
        // The compiler keeps the uniforms in one struct, `u`, and names a
        // texture as the shader does (deki-editor's ShaderCompiler.h).
        auto at = [&](const char* name) { return m_GL.GetUniformLocation(program.id, name); };
        program.u.mvp = at("u.uMvp");
        program.u.model = at("u.uModel");
        program.u.normalMatrix = at("u.uNormalMatrix");
        program.u.ambient = at("u.uAmbient");
        program.u.ambientGround = at("u.uAmbientGround");
        program.u.lightCount = at("u.uLightCount");
        program.u.shading = at("u.uShading");
        program.u.hasNormals = at("u.uHasNormals");
        program.u.hasData = at("u.uHasData");
        program.u.affine = at("u.uAffine");
        program.u.snap = at("u.uSnap");
        program.u.viewport = at("u.uViewport");
        program.u.texture = at("uTexture");
        program.u.texMode = at("u.uTexMode");
        program.u.alphaTest = at("u.uAlphaTest");
        program.u.tint = at("u.uTint");
        program.u.time = at("u.uTime");
        program.u.params = at("u.uParams");
        program.u.color = at("u.uColor");
        program.u.opacity = at("u.uOpacity");
        program.u.laidOver = at("u.uLaidOver");
        program.u.shadowMatrix0 = at("u.uShadowMatrix0");
        program.u.shadowMatrix1 = at("u.uShadowMatrix1");
        program.u.shadowBias = at("u.uShadowBias");
        program.u.shadowMap0 = at("uShadowMap0");
        program.u.shadowMap1 = at("uShadowMap1");
        program.u.shadowMaps = at("u.uShadowMaps");
        program.u.textures = at("u.uTextures");
        program.u.haze = at("u.uHaze");
        program.u.hazeSun = at("u.uHazeSun");
        program.u.hazeToward = at("u.uHazeToward");
        program.u.fog = at("u.uFog");
        program.u.eye = at("u.uEye");
        program.u.hazed = at("u.uHazed");
        program.u.cloudShade = at("u.uCloudShade");
        program.u.inMirror = at("u.uInMirror");
        program.u.casting = at("u.uCasting");
        program.u.cloudThrough = at("u.uCloudThrough");
        program.u.waterLevel = at("u.uWaterLevel");
        program.u.wind = at("u.uWind");
        program.u.graded = at("u.uGraded");
        program.u.grade = at("u.uGrade");
        program.u.gradeLift = at("u.uGradeLift");
        program.u.gradeYellow = at("u.uGradeYellow");
        program.u.lightStep = at("u.uLightStep");
        program.u.cloudPlace = at("u.uCloudPlace");
        program.u.shadowClouded = at("u.uShadowClouded");
        program.u.weathered = at("u.uWeathered");
        program.u.weather = at("u.uWeather");
        program.u.snowWhite = at("u.uSnowWhite");
        program.u.cloudMap = at("uCloudShadeMap");
        program.u.lastFrame = at("uLastFrame");
        program.u.lastFrameAt = at("u.uLastFrameAt");
        program.readsLastFrame = program.u.lastFrame >= 0;
        program.u.mirror = at("uMirror");
        program.readsMirror = program.u.mirror >= 0;
        program.u.lastFrameDepth = at("uLastFrameDepth");
        program.readsLastDepth = program.u.lastFrameDepth >= 0;
        program.u.probe = at("uProbe");
        program.u.probePlace = at("u.uProbePlace");
        program.readsProbe = program.u.probe >= 0;
        // Each sampler on its own unit, from the start: a colour and a shadow
        // sampler on one unit is an error at the first draw.
        m_GL.UseProgram(program.id);
        m_GL.Uniform1i(program.u.texture, 0);
        m_GL.Uniform1i(program.u.shadowMap0, 1);
        m_GL.Uniform1i(program.u.shadowMap1, 2);
        for (int t = 0; t < Material3D::kShaderTextures; ++t)
        {
            char textureName[16];
            std::snprintf(textureName, sizeof(textureName), "uTexture%d", t + 1);
            program.u.shaderTexture[t] = at(textureName);
            m_GL.Uniform1i(program.u.shaderTexture[t], kFirstShaderTextureUnit + t);
        }
        program.u.shaderArray = at("uTextureArray");
        m_GL.Uniform1i(program.u.shaderArray, kArrayUnit);
        m_GL.Uniform1i(program.u.cloudMap, kCloudUnit);
        m_GL.Uniform1i(program.u.lastFrame, kLastFrameUnit);
        m_GL.Uniform1i(program.u.mirror, kMirrorUnit);
        m_GL.Uniform1i(program.u.lastFrameDepth, kLastDepthUnit);
        m_GL.Uniform1i(program.u.probe, kProbeUnit);
        // An array is a struct of its own, its elements in `data`.
        char name[48];
        for (int l = 0; l < RasterConfig::kMaxLights; ++l)
        {
            std::snprintf(name, sizeof(name), "u.uLightPosition.data[%d]", l);
            program.u.lightPosition[l] = at(name);
            std::snprintf(name, sizeof(name), "u.uLightDirection.data[%d]", l);
            program.u.lightDirection[l] = at(name);
            std::snprintf(name, sizeof(name), "u.uLightColor.data[%d]", l);
            program.u.lightColor[l] = at(name);
            std::snprintf(name, sizeof(name), "u.uLightCone.data[%d]", l);
            program.u.lightCone[l] = at(name);
        }
        // The compiler writes a read of a member as "u.uTime"; the struct's
        // declaration names it without the "u.".
        program.readsTime =
            vertex.find("u.uTime") != std::string::npos || fragment.find("u.uTime") != std::string::npos;
        m_GL.UseProgram(static_cast<GLuint>(inUse));
        return program;
    }

    // Linked programs kept between runs, each a file of the game's own
    // (F:/programs/): what the driver hands back for a linked program
    // (glGetProgramBinary), under a name made of its two texts and of the
    // driver, as another driver's is of no use. Only on OpenGL ES: a
    // desktop compiles in no time. 0 for none kept.
    static constexpr uint32_t kKeptMagic = 0x42504B44u;  // "DKPB"

    uint64_t KeptName(const std::string& vertex, const std::string& fragment)
    {
        if (!m_Context->IsES() || !m_GL.GetProgramBinary || !m_GL.ProgramBinary)
        {
            return 0;
        }
        uint64_t name = 14695981039346656037ull;
        const auto mix = [&](const char* text, size_t length)
        {
            for (size_t i = 0; i < length; ++i)
            {
                name = (name ^ static_cast<uint8_t>(text[i])) * 1099511628211ull;
            }
        };
        mix(vertex.data(), vertex.size());
        mix("|", 1);
        mix(fragment.data(), fragment.size());
        for (const GLenum which : { gl::RENDERER, gl::VERSION })
        {
            const char* said = reinterpret_cast<const char*>(m_GL.GetString(which));
            mix(said ? said : "", said ? std::strlen(said) : 0);
        }
        return name | 1u;
    }

    static void KeptPath(uint64_t name, char* path, size_t room)
    {
        std::snprintf(path, room, "F:/programs/%016llx.bin", static_cast<unsigned long long>(name));
    }

    GLuint LoadKept(uint64_t name)
    {
        if (!name)
        {
            return 0;
        }
        char path[48];
        KeptPath(name, path, sizeof(path));
        Deki::IFileSystem* files = Deki::FileSystem::GetFileSystemForPath(path);
        if (!files || !files->FileExists(path))
        {
            return 0;
        }
        Deki::IFileSystem::FileHandle file = files->OpenFile(path, Deki::IFileSystem::OpenMode::ReadBinary);
        if (!file)
        {
            return 0;
        }
        uint32_t head[3] = {};  // the magic, the driver's format, the bytes
        std::vector<uint8_t> binary;
        bool read = files->ReadFile(file, head, sizeof(head)) == sizeof(head) && head[0] == kKeptMagic && head[2] > 0 &&
                    head[2] < (8u << 20);
        if (read)
        {
            binary.resize(head[2]);
            read = files->ReadFile(file, binary.data(), binary.size()) == binary.size();
        }
        files->CloseFile(file);
        if (!read)
        {
            return 0;
        }
        const GLuint id = m_GL.CreateProgram();
        m_GL.ProgramBinary(id, head[1], binary.data(), static_cast<GLsizei>(binary.size()));
        GLint linked = 0;
        m_GL.GetProgramiv(id, gl::LINK_STATUS, &linked);
        // A driver may refuse one it made before, and says so with an error.
        while (m_GL.GetError() != 0)
        {
        }
        if (!linked)
        {
            m_GL.DeleteProgram(id);
            return 0;
        }
        return id;
    }

    void Keep(uint64_t name, GLuint id)
    {
        if (!name)
        {
            return;
        }
        constexpr GLenum kProgramBinaryLength = 0x8741;
        GLint length = 0;
        m_GL.GetProgramiv(id, kProgramBinaryLength, &length);
        if (length <= 0)
        {
            return;
        }
        std::vector<uint8_t> binary(static_cast<size_t>(length));
        GLsizei written = 0;
        GLenum format = 0;
        m_GL.GetProgramBinary(id, length, &written, &format, binary.data());
        if (m_GL.GetError() != 0 || written <= 0)
        {
            return;
        }
        char path[48];
        KeptPath(name, path, sizeof(path));
        Deki::IFileSystem* files = Deki::FileSystem::GetFileSystemForPath(path);
        Deki::IFileSystem::FileHandle file =
            files ? files->OpenFile(path, Deki::IFileSystem::OpenMode::WriteBinary) : nullptr;
        if (!file)
        {
            return;
        }
        const uint32_t head[3] = { kKeptMagic, format, static_cast<uint32_t>(written) };
        files->WriteFile(file, head, sizeof(head));
        files->WriteFile(file, binary.data(), static_cast<size_t>(written));
        files->CloseFile(file);
    }

    GLuint Compile(GLenum type, const std::string& source, std::string& error)
    {
        const GLuint shader = m_GL.CreateShader(type);
        const GLchar* sources[] = { source.c_str() };
        m_GL.ShaderSource(shader, 1, sources, nullptr);
        m_GL.CompileShader(shader);
        GLint ok = 0;
        m_GL.GetShaderiv(shader, gl::COMPILE_STATUS, &ok);
        if (!ok)
        {
            error = InfoLog(shader, true);
            m_GL.DeleteShader(shader);
            return 0;
        }
        return shader;
    }

    std::string InfoLog(GLuint object, bool shader)
    {
        GLint length = 0;
        (shader ? m_GL.GetShaderiv : m_GL.GetProgramiv)(object, gl::INFO_LOG_LENGTH, &length);
        std::string log(static_cast<size_t>(std::max(length, 1)), '\0');
        (shader ? m_GL.GetShaderInfoLog : m_GL.GetProgramInfoLog)(object, length, nullptr, log.data());
        return log;
    }

    // ------------------------------------------------------------------
    // The linker: a thread of its own, with a context sharing this one
    // (GLContext::StartWorker), where the platform gives one. Programs made
    // ahead of their use are compiled and linked there, so the frames go on
    // while a small GPU's driver takes a fifth of a second and more on each:
    // made on the drawing thread one a frame, the dozens a scene needs for
    // the weathers to come held the RG40XX H to 3 frames a second for the
    // first seconds of a game.
    // ------------------------------------------------------------------

    struct LinkJob
    {
        bool custom = false;  // m_Custom's, else m_BuiltinVariants'
        uint64_t key = 0;
        std::string vertex;
        std::string fragment;
        const char* what = "";
    };
    struct LinkDone
    {
        bool custom = false;
        uint64_t key = 0;
        std::string vertex;
        std::string fragment;
        const char* what = "";
        GLuint id = 0;  // 0 when it did not build, said in `error`
        std::string error;
    };

    /// Whether the linker runs: started the first time it is asked for,
    /// where the platform offers a context for it. A thread for each core
    /// but the drawing one's, up to three: a driver compiles on the thread
    /// that asks, so the first frame's programs are made side by side.
    bool LinkerUp()
    {
        if (m_LinkerState == 0)
        {
            m_LinkerState = -1;
            if (m_Context->OffersWorkers() && m_GL.Finish)
            {
                const unsigned cores = std::thread::hardware_concurrency();
                const int threads = static_cast<int>(std::min(std::max(cores, 2u) - 1u, 3u));
                std::unique_lock<std::mutex> lock(m_LinkLock);
                m_LinkersStarting = threads;
                for (int t = 0; t < threads; ++t)
                {
                    m_Linkers.emplace_back([this] { LinkerLoop(); });
                }
                m_LinkWake.wait(lock, [this] { return m_LinkersStarting == 0; });
                m_LinkerState = m_LinkersRunning > 0 ? 1 : -1;
                if (m_LinkersRunning == 0)
                {
                    lock.unlock();
                    for (std::thread& linker : m_Linkers)
                    {
                        linker.join();
                    }
                    m_Linkers.clear();
                }
            }
        }
        return m_LinkerState > 0;
    }

    void LinkerLoop()
    {
        void* worker = m_Context->StartWorker();
        {
            std::lock_guard<std::mutex> lock(m_LinkLock);
            m_LinkersRunning += worker ? 1 : 0;
            --m_LinkersStarting;
        }
        m_LinkWake.notify_all();
        if (!worker)
        {
            return;
        }
        for (;;)
        {
            LinkJob job;
            {
                std::unique_lock<std::mutex> lock(m_LinkLock);
                m_LinkWake.wait(lock, [this] { return m_LinkerStop || !m_LinkJobs.empty(); });
                if (m_LinkerStop)
                {
                    break;
                }
                job = std::move(m_LinkJobs.front());
                m_LinkJobs.pop_front();
            }
            LinkDone done;
            done.custom = job.custom;
            done.key = job.key;
            done.what = job.what;
            done.id = BuildProgram(job.vertex, job.fragment, done.error);
            // Finished here, it is whole in the drawing context once bound there.
            m_GL.Finish();
            done.vertex = std::move(job.vertex);
            done.fragment = std::move(job.fragment);
            {
                std::lock_guard<std::mutex> lock(m_LinkLock);
                m_LinkDone.push_back(std::move(done));
            }
            m_LinkWake.notify_all();
        }
        m_Context->EndWorker(worker);
    }

    /// Stops the linker; what it linked and was not taken is deleted, with
    /// the context current (`current`).
    void StopLinker(bool current)
    {
        if (m_LinkerState <= 0)
        {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(m_LinkLock);
            m_LinkerStop = true;
        }
        m_LinkWake.notify_all();
        for (std::thread& linker : m_Linkers)
        {
            linker.join();
        }
        m_Linkers.clear();
        m_LinkerState = -1;
        for (const LinkDone& done : m_LinkDone)
        {
            if (current)
            {
                m_GL.DeleteProgram(done.id);
            }
        }
        m_LinkDone.clear();
    }

    /// Hands `slot`'s program to the linker: as the driver kept it, at
    /// once, if it did; else linking until TakeLinked takes it in.
    void QueueLink(Program& slot, bool custom, uint64_t key, const DekiRendering::ShaderAsset* shader,
                   const Variant& variant, bool now)
    {
        LinkJob job;
        if (!ProgramTexts(shader, variant.cutout, &variant, job.vertex, job.fragment))
        {
            slot = Program{};
            return;
        }
        if (const GLuint id = LoadKept(KeptName(job.vertex, job.fragment)))
        {
            slot = FinishProgram(id, job.vertex, job.fragment);
            return;
        }
        job.custom = custom;
        job.key = key;
        job.what = shader ? "a mesh's shader" : "the built-in mesh shader";
        slot = Program{};
        slot.linking = true;
        {
            // One a frame waits for goes ahead of those made for later.
            std::lock_guard<std::mutex> lock(m_LinkLock);
            if (now)
            {
                m_LinkJobs.push_front(std::move(job));
            }
            else
            {
                m_LinkJobs.push_back(std::move(job));
            }
        }
        m_LinkWake.notify_all();
    }

    /// Takes in what the linker has linked: kept for the next run, and
    /// ready to draw with. On the drawing thread, with its context current.
    void TakeLinked()
    {
        std::vector<LinkDone> taken;
        {
            std::lock_guard<std::mutex> lock(m_LinkLock);
            taken.swap(m_LinkDone);
        }
        for (LinkDone& done : taken)
        {
            Program* slot = nullptr;
            if (done.custom)
            {
                auto it = m_Custom.find(done.key);
                slot = it != m_Custom.end() ? &it->second : nullptr;
            }
            else
            {
                auto it = m_BuiltinVariants.find(static_cast<uint32_t>(done.key));
                slot = it != m_BuiltinVariants.end() ? &it->second : nullptr;
            }
            if (!slot || !slot->linking)
            {
                m_GL.DeleteProgram(done.id);
                continue;
            }
            if (!done.id)
            {
                DEKI_LOG_ERROR("deki-3d: %s does not build; drawing without it: %s", done.what, done.error.c_str());
                *slot = Program{};
                continue;
            }
            Keep(KeptName(done.vertex, done.fragment), done.id);
            *slot = FinishProgram(done.id, done.vertex, done.fragment);
        }
    }

    /// A program a frame needs now that the linker has queued for later:
    /// moved ahead of the rest.
    void Hurry(bool custom, uint64_t key)
    {
        std::lock_guard<std::mutex> lock(m_LinkLock);
        for (auto it = m_LinkJobs.begin(); it != m_LinkJobs.end(); ++it)
        {
            if (it->custom == custom && it->key == key)
            {
                if (it != m_LinkJobs.begin())
                {
                    LinkJob job = std::move(*it);
                    m_LinkJobs.erase(it);
                    m_LinkJobs.push_front(std::move(job));
                }
                return;
            }
        }
    }

    std::vector<std::thread> m_Linkers;
    std::mutex m_LinkLock;
    std::condition_variable m_LinkWake;
    std::deque<LinkJob> m_LinkJobs;
    std::vector<LinkDone> m_LinkDone;
    int m_LinkerState = 0;  // 0 not asked for yet, 1 running, -1 none
    int m_LinkersStarting = 0;
    int m_LinkersRunning = 0;
    bool m_LinkerStop = false;
    // Until a frame has drawn every mesh it asked for: the game is starting,
    // and programs a frame needs go to the linker (Make).
    bool m_Starting = true;
    bool m_Skipped = false;
    Program m_NotYet;  // id 0: what Make has not made yet
    bool m_FallbackTried[2] = { false, false };

    /// Points `index` at a vertex attribute, or holds it at a constant when
    /// the layout has none.
    void Point(GLuint index, GLint size, GLenum type, bool normalized, uint16_t stride, int16_t offset, float x,
               float y, float z, float w)
    {
        if (offset < 0)
        {
            m_GL.DisableVertexAttribArray(index);
            m_GL.VertexAttrib4f(index, x, y, z, w);
            return;
        }
        m_GL.EnableVertexAttribArray(index);
        m_GL.VertexAttribPointer(index, size, type, normalized ? gl::kTrue : gl::kFalse, stride,
                                 reinterpret_cast<const void*>(static_cast<uintptr_t>(offset)));
    }

    void Evict()
    {
        constexpr uint32_t kKeepFrames = 600;  // ten seconds at 60 fps
        for (auto it = m_Meshes.begin(); it != m_Meshes.end();)
        {
            if (m_Frame - it->second.lastUsed > kKeepFrames)
            {
                m_GL.DeleteBuffers(2, it->second.buffers);
                it = m_Meshes.erase(it);
            }
            else
            {
                ++it;
            }
        }
        for (auto it = m_Textures.begin(); it != m_Textures.end();)
        {
            if (m_Frame - it->second.lastUsed > kKeepFrames)
            {
                m_GL.DeleteTextures(1, &it->second.texture);
                it = m_Textures.erase(it);
            }
            else
            {
                ++it;
            }
        }
    }

    struct MeshEntry
    {
        GLuint buffers[2] = { 0, 0 };  // vertices, indices
        uint32_t lastUsed = 0;
    };
    struct TextureEntry
    {
        GLuint texture = 0;
        uint32_t lastUsed = 0;
    };

    std::shared_ptr<GLContext> m_Context;
    const GL& m_GL;
    // For every material, without and with the alpha test: what a variant
    // falls back to.
    Program m_Builtin;
    Program m_BuiltinCutout;
    // By Variant::Key; one that did not build keeps id 0.
    std::unordered_map<uint32_t, Program> m_BuiltinVariants;
    // By shader revision and variant (the revision shifted past the key's 32 bits);
    // one that did not build keeps id 0.
    std::unordered_map<uint64_t, Program> m_Custom;
    // Programs to make ahead of their use: a material's for the weathers it
    // is not in yet. A change of weather needs every material's program
    // anew at once, which made on the spot stalls the game for a second or
    // two on a small GPU; made one a frame beforehand, it shows as nothing.
    struct Warm
    {
        const DekiRendering::ShaderAsset* shader;
        Variant variant;
    };
    std::vector<Warm> m_Warm;
    std::vector<const DekiRendering::ShaderAsset*> m_ShadersSeen;  // this frame's
    bool m_LinkedThisFrame = false;

    /// Queues the programs `shader` will need in another weather than
    /// `variant`'s: dry, wet and under snow.
    void WarmLater(const DekiRendering::ShaderAsset* shader, const Variant& variant)
    {
        m_LinkedThisFrame = true;
        for (uint8_t weathered = 0; weathered < 3; ++weathered)
        {
            if (weathered != variant.weathered)
            {
                Warm warm{ shader, variant };
                warm.variant.weathered = weathered;
                m_Warm.push_back(warm);
            }
        }
    }
    GLuint m_VertexArray = 0;
    GLuint m_ScratchBuffers[2] = { 0, 0 };
    // One for each unit BindTexture binds to: the material's, its shader's
    // and the clouds' shade.
    static constexpr int kScratchTextures = kCloudUnit - kFirstShaderTextureUnit + 2;
    GLuint m_ScratchTexture[kScratchTextures] = {};
    // Whether this GPU reads ETC2: -1 until the first compressed texture, then 0 or 1.
    int m_ReadsEtc2 = -1;
    std::unordered_map<uint32_t, MeshEntry> m_Meshes;
    std::unordered_map<uint32_t, TextureEntry> m_Textures;
    uint32_t m_Frame = 0;
    int m_MaxTextureSize = 0;
    bool m_ErrorReported = false;
};

// ---------------------------------------------------------------------------
// The backend
// ---------------------------------------------------------------------------

GLMesh3DBackend::GLMesh3DBackend(GLDevice& device)
    : m_Device(device)
{
}

GLMesh3DBackend::~GLMesh3DBackend()
{
    if (m_Device.MakeCurrent())
    {
        ReleaseTargets();
        ReleaseShadowMaps();
        ReleaseTimingTarget();
        // The probe is not the frame's size: it goes only with the backend.
        const GL& gl = m_Device.gl();
        if (m_ProbeFramebuffer)
        {
            gl.DeleteFramebuffers(1, &m_ProbeFramebuffer);
            gl.DeleteTextures(1, &m_ProbeTexture);
            gl.DeleteRenderbuffers(1, &m_ProbeDepth);
        }
    }
}

void GLMesh3DBackend::ReleaseShadowMaps()
{
    const GL& gl = m_Device.gl();
    for (int i = 0; i < RasterConfig::kMaxShadows; ++i)
    {
        if (m_ShadowFramebuffer[i])
        {
            gl.DeleteFramebuffers(1, &m_ShadowFramebuffer[i]);
        }
        if (m_ShadowTexture[i])
        {
            gl.DeleteTextures(1, &m_ShadowTexture[i]);
        }
        m_ShadowFramebuffer[i] = m_ShadowTexture[i] = 0;
        m_ShadowSize[i] = 0;
        m_ShadowKey[i] = 0;
    }
}

bool GLMesh3DBackend::EnsureShadowMap(int slot, int size)
{
    if (m_ShadowTexture[slot] && m_ShadowSize[slot] == size)
    {
        return true;
    }
    m_ShadowKey[slot] = 0;
    const GL& gl = m_Device.gl();
    if (!m_ShadowTexture[slot])
    {
        gl.GenTextures(1, &m_ShadowTexture[slot]);
        gl.GenFramebuffers(1, &m_ShadowFramebuffer[slot]);
    }
    gl.ActiveTexture(slot == 0 ? gl::TEXTURE1 : gl::TEXTURE2);
    gl.BindTexture(gl::TEXTURE_2D, m_ShadowTexture[slot]);
    gl.TexImage2D(gl::TEXTURE_2D, 0, static_cast<GLint>(gl::DEPTH_COMPONENT24), size, size, 0, gl::DEPTH_COMPONENT,
                  gl::UNSIGNED_INT, nullptr);
    // Compared, not read: a lookup says how much of the light gets past,
    // filtered between the four nearest texels.
    gl.TexParameteri(gl::TEXTURE_2D, gl::TEXTURE_MIN_FILTER, static_cast<GLint>(gl::LINEAR));
    gl.TexParameteri(gl::TEXTURE_2D, gl::TEXTURE_MAG_FILTER, static_cast<GLint>(gl::LINEAR));
    gl.TexParameteri(gl::TEXTURE_2D, gl::TEXTURE_WRAP_S, static_cast<GLint>(gl::CLAMP_TO_EDGE));
    gl.TexParameteri(gl::TEXTURE_2D, gl::TEXTURE_WRAP_T, static_cast<GLint>(gl::CLAMP_TO_EDGE));
    gl.TexParameteri(gl::TEXTURE_2D, gl::TEXTURE_COMPARE_MODE, static_cast<GLint>(gl::COMPARE_REF_TO_TEXTURE));
    gl.TexParameteri(gl::TEXTURE_2D, gl::TEXTURE_COMPARE_FUNC, static_cast<GLint>(gl::LEQUAL));
    gl.ActiveTexture(gl::TEXTURE0);
    gl.BindFramebuffer(gl::FRAMEBUFFER, m_ShadowFramebuffer[slot]);
    gl.FramebufferTexture2D(gl::FRAMEBUFFER, gl::DEPTH_ATTACHMENT, gl::TEXTURE_2D, m_ShadowTexture[slot], 0);
    // Depth only: no colour to draw into or read from.
    const GLenum none = gl::NONE;
    gl.DrawBuffers(1, &none);
    gl.ReadBuffer(gl::NONE);
    if (gl.CheckFramebufferStatus(gl::FRAMEBUFFER) != gl::FRAMEBUFFER_COMPLETE)
    {
        DEKI_LOG_WARNING("deki-3d: no %dx%d shadow map; its light casts no shadows", size, size);
        gl.DeleteFramebuffers(1, &m_ShadowFramebuffer[slot]);
        gl.DeleteTextures(1, &m_ShadowTexture[slot]);
        m_ShadowFramebuffer[slot] = m_ShadowTexture[slot] = 0;
        m_ShadowSize[slot] = 0;
        return false;
    }
    m_ShadowSize[slot] = size;
    return true;
}

void GLMesh3DBackend::BindShadowMaps()
{
    const GL& gl = m_Device.gl();
    for (int i = 0; i < RasterConfig::kMaxShadows; ++i)
    {
        if (i >= m_Config.shadowCount && !m_ShadowTexture[i])
        {
            EnsureShadowMap(i, 1);
        }
        gl.ActiveTexture(i == 0 ? gl::TEXTURE1 : gl::TEXTURE2);
        gl.BindTexture(gl::TEXTURE_2D, m_ShadowTexture[i]);
    }
    gl.ActiveTexture(gl::TEXTURE0);
}

bool GLMesh3DBackend::KeepsShadowMap(int slot, uint64_t key)
{
    if (!m_Ready || slot < 0 || slot >= m_Config.shadowCount || !m_Device.MakeCurrent())
    {
        return false;
    }
    const int size = std::min(std::max(m_Config.shadows[slot].resolution, 16), 8192);
    if (key != 0 && m_ShadowKey[slot] == key && m_ShadowTexture[slot] && m_ShadowSize[slot] == size)
    {
        m_ShadowCleared[slot] = true;
        return true;
    }
    if (!EnsureShadowMap(slot, size))
    {
        return false;
    }
    // Empty now, so a map whose casters are all out of view is empty too.
    Stage("3D shadows");
    const GL& gl = m_Device.gl();
    gl.BindFramebuffer(gl::FRAMEBUFFER, m_ShadowFramebuffer[slot]);
    gl.Viewport(0, 0, size, size);
    gl.Disable(gl::SCISSOR_TEST);
    gl.DepthMask(gl::kTrue);
    gl.SetClearDepth(1.0f);
    gl.Clear(gl::DEPTH_BUFFER_BIT);
    m_ShadowCleared[slot] = true;
    m_ShadowKey[slot] = key;
    return false;
}

void GLMesh3DBackend::DrawShadowCaster(int slot, const Mesh3D& mesh, const Material3D* materials,
                                       uint16_t materialCount, const Deki::Mat4& model)
{
    if (!m_Ready || slot < 0 || slot >= m_Config.shadowCount || !mesh.vertices || !mesh.indices ||
        mesh.layout.positionOffset < 0 || mesh.vertexCount == 0 || !m_Device.MakeCurrent())
    {
        return;
    }
    const ShadowMap& map = m_Config.shadows[slot];
    const int size = std::min(std::max(map.resolution, 16), 8192);
    if (!EnsureShadowMap(slot, size))
    {
        return;
    }
    Stage("3D shadows");
    const GL& gl = m_Device.gl();
    // Nothing samples a map while it is drawn into.
    for (GLenum unit : { gl::TEXTURE1, gl::TEXTURE2 })
    {
        gl.ActiveTexture(unit);
        gl.BindTexture(gl::TEXTURE_2D, 0);
    }
    gl.ActiveTexture(gl::TEXTURE0);
    gl.BindFramebuffer(gl::FRAMEBUFFER, m_ShadowFramebuffer[slot]);
    gl.Viewport(0, 0, size, size);
    gl.Disable(gl::BLEND);
    gl.Disable(gl::SCISSOR_TEST);
    gl.Enable(gl::DEPTH_TEST);
    gl.DepthFunc(gl::LESS);
    gl.DepthMask(gl::kTrue);
    if (!m_ShadowCleared[slot])
    {
        m_ShadowCleared[slot] = true;
        gl.SetClearDepth(1.0f);
        gl.Clear(gl::DEPTH_BUFFER_BIT);
    }
    // Both faces cast; the slope offset keeps a lit surface off its own depth.
    gl.Disable(gl::CULL_FACE);
    gl.ColorMask(gl::kFalse, gl::kFalse, gl::kFalse, gl::kFalse);
    gl.Enable(gl::POLYGON_OFFSET_FILL);
    gl.PolygonOffset(1.5f, 4.0f);

    m_Device.Use();
    m_Device.BindMesh(mesh);
    Deki::Mat4 mvp = Mul(map.viewProjection, model);
    // Things on the ground nearer the light by the map's lift: their depth,
    // not where they fall (a light without perspective).
    const float lift = mesh.standsOnGround ? map.lift : 0.0f;
    for (int c = 0; c < 4 && lift > 0.0f; ++c)
    {
        mvp.m[c][2] -= 2.0f * lift * mvp.m[c][3];
    }
    for (uint16_t s = 0; s < mesh.submeshCount; ++s)
    {
        const Submesh3D& sub = mesh.submeshes[s];
        // Nothing to draw (a piece left out of the view), or past the end.
        if (sub.indexCount < 3 || static_cast<uint64_t>(sub.firstIndex) + sub.indexCount > mesh.indexCount)
        {
            continue;
        }
        const Material3D material =
            (materials && sub.materialIndex < materialCount) ? materials[sub.materialIndex] : Material3D{};
        // A coat casts nothing of its own: the solid under it has.
        if (material.coat)
        {
            continue;
        }
        // The mesh's own program, so its shader moves the vertices as when
        // it is drawn; unlit, which samples no shadow map.
        GLDevice::Variant variant;
        variant.cutout = material.alphaTest;
        variant.shading = static_cast<uint8_t>(ShadingModel::Unlit);
        variant.hasNormals = mesh.layout.HasNormals();
        variant.hasData = mesh.layout.HasData();
        variant.texMode = material.alphaTest ? static_cast<uint8_t>(TexModeOf(material)) : 0;
        variant.casting = true;
        // Only a shader of the material's own reads it.
        variant.own = material.shader ? static_cast<uint8_t>(material.shaderVariant & 15u) : 0;
        variant.SetUse(material.shader ? material.shaderUse : nullptr);
        const GLDevice::Program& program = m_Device.ProgramFor(material.shader, variant);
        const GLDevice::Uniforms& u = program.u;
        if (program.readsTime || !program.id)
        {
            // Its shader moves the caster with the time, or its program is
            // not made yet: drawn again each frame.
            m_ShadowKey[slot] = 0;
        }
        if (!program.id)
        {
            continue;
        }
        gl.UseProgram(program.id);
        gl.UniformMatrix4fv(u.mvp, 1, gl::kTrue, &mvp.m[0][0]);
        gl.UniformMatrix4fv(u.model, 1, gl::kTrue, &model.m[0][0]);
        gl.UniformMatrix4fv(u.normalMatrix, 1, gl::kTrue, &model.m[0][0]);
        gl.Uniform1i(u.hasNormals, mesh.layout.HasNormals() ? 1 : 0);
        gl.Uniform1i(u.hasData, mesh.layout.HasData() ? 1 : 0);
        gl.Uniform1i(u.shading, static_cast<GLint>(ShadingModel::Unlit));
        gl.Uniform1i(u.lightCount, 0);
        gl.Uniform1i(u.affine, 0);
        gl.Uniform1i(u.snap, 0);
        gl.Uniform2f(u.viewport, static_cast<float>(size), static_cast<float>(size));
        gl.Uniform1f(u.time, m_Time);
        gl.Uniform4f(u.wind, m_Config.wind.towardX, m_Config.wind.towardZ, m_Config.wind.movedX, m_Config.wind.movedZ);
        gl.Uniform1i(u.texture, 0);
        gl.Uniform3f(u.params, material.shaderParams.x, material.shaderParams.y, material.shaderParams.z);
        // A shader's own values, as when it is drawn: an impostor's card
        // reads its pictures' grid from them.
        SetTint(gl, u.color, material.shaderColor);
        // The map's bias, in x, less the lift the caster has had: a shader
        // may stand its caster nearer the light by as much (an impostor's
        // card does).
        gl.Uniform2f(u.shadowBias, map.bias - lift, map.bias - lift);
        gl.Uniform1i(u.alphaTest, material.alphaTest ? 1 : 0);
        gl.Uniform1f(u.opacity, 1.0f);
        gl.Uniform1i(u.hazed, 0);  // a shadow is depth alone
        gl.Uniform1i(u.casting, 1);
        const Texture3D* tex = material.texture;
        if (tex && tex->Valid() && material.alphaTest)
        {
            m_Device.BindTexture(*tex);
            const bool coverageOnly = !tex->palette && tex->format == TexelFormat::ALPHA8;
            gl.Uniform1i(u.texMode, coverageOnly ? 2 : 1);
        }
        else
        {
            gl.Uniform1i(u.texMode, 0);
        }
        gl.Uniform1i(u.textures, 0);  // a shadow is the shape alone
        const GLsizei count = static_cast<GLsizei>(sub.indexCount - sub.indexCount % 3);
        ++m_Stats.shadowDraws;
        m_Stats.shadowTriangles += static_cast<uint32_t>(count / 3);
        gl.DrawElements(gl::TRIANGLES, count, mesh.indexBytes == 4 ? gl::UNSIGNED_INT : gl::UNSIGNED_SHORT,
                        reinterpret_cast<const void*>(static_cast<uintptr_t>(sub.firstIndex) * mesh.indexBytes));
    }
    gl.Disable(gl::POLYGON_OFFSET_FILL);
    gl.ColorMask(gl::kTrue, gl::kTrue, gl::kTrue, gl::kTrue);
    m_Program = nullptr;  // the next mesh sets its program's uniforms again
    m_Device.CheckErrors("drawing a shadow map");
}

void GLMesh3DBackend::ReleaseTargets()
{
    const GL& gl = m_Device.gl();
    if (m_Framebuffer)
    {
        gl.DeleteFramebuffers(1, &m_Framebuffer);
    }
    const GLuint renderbuffers[2] = { m_ColorBuffer, m_DepthBuffer };
    gl.DeleteRenderbuffers(2, renderbuffers);
    m_Framebuffer = m_ColorBuffer = m_DepthBuffer = 0;
    m_TargetWidth = m_TargetHeight = 0;
    if (m_LastFrameFramebuffer)
    {
        gl.DeleteFramebuffers(1, &m_LastFrameFramebuffer);
        gl.DeleteTextures(1, &m_LastFrameTexture);
    }
    m_LastFrameFramebuffer = m_LastFrameTexture = 0;
    m_LastFrameWidth = m_LastFrameHeight = 0;
    m_LastFrameKept = false;
    if (m_MirrorFramebuffer)
    {
        gl.DeleteFramebuffers(1, &m_MirrorFramebuffer);
        gl.DeleteTextures(1, &m_MirrorTexture);
        gl.DeleteRenderbuffers(1, &m_MirrorDepth);
    }
    m_MirrorFramebuffer = m_MirrorTexture = m_MirrorDepth = 0;
    m_MirrorWidth = m_MirrorHeight = 0;
    if (m_LastDepthFramebuffer)
    {
        gl.DeleteFramebuffers(1, &m_LastDepthFramebuffer);
        gl.DeleteTextures(1, &m_LastDepthTexture);
    }
    m_LastDepthFramebuffer = m_LastDepthTexture = 0;
    m_LastDepthWidth = m_LastDepthHeight = 0;
    m_LastDepthKept = false;
}

bool GLMesh3DBackend::EnsureMirror(int32_t width, int32_t height)
{
    if (m_MirrorFramebuffer && width == m_MirrorWidth && height == m_MirrorHeight)
    {
        return true;
    }
    const GL& gl = m_Device.gl();
    if (!m_MirrorFramebuffer)
    {
        gl.GenFramebuffers(1, &m_MirrorFramebuffer);
        gl.GenTextures(1, &m_MirrorTexture);
        gl.GenRenderbuffers(1, &m_MirrorDepth);
    }
    gl.BindTexture(gl::TEXTURE_2D, m_MirrorTexture);
    gl.TexImage2D(gl::TEXTURE_2D, 0, static_cast<GLint>(gl::RGBA8), width, height, 0, gl::RGBA, gl::UNSIGNED_BYTE,
                  nullptr);
    gl.TexParameteri(gl::TEXTURE_2D, gl::TEXTURE_MIN_FILTER, static_cast<GLint>(gl::LINEAR));
    gl.TexParameteri(gl::TEXTURE_2D, gl::TEXTURE_MAG_FILTER, static_cast<GLint>(gl::LINEAR));
    gl.TexParameteri(gl::TEXTURE_2D, gl::TEXTURE_WRAP_S, static_cast<GLint>(gl::CLAMP_TO_EDGE));
    gl.TexParameteri(gl::TEXTURE_2D, gl::TEXTURE_WRAP_T, static_cast<GLint>(gl::CLAMP_TO_EDGE));
    gl.BindRenderbuffer(gl::RENDERBUFFER, m_MirrorDepth);
    gl.RenderbufferStorage(gl::RENDERBUFFER, gl::DEPTH_COMPONENT24, width, height);
    gl.BindFramebuffer(gl::FRAMEBUFFER, m_MirrorFramebuffer);
    gl.FramebufferTexture2D(gl::FRAMEBUFFER, gl::COLOR_ATTACHMENT0, gl::TEXTURE_2D, m_MirrorTexture, 0);
    gl.FramebufferRenderbuffer(gl::FRAMEBUFFER, gl::DEPTH_ATTACHMENT, gl::RENDERBUFFER, m_MirrorDepth);
    if (gl.CheckFramebufferStatus(gl::FRAMEBUFFER) != gl::FRAMEBUFFER_COMPLETE)
    {
        DEKI_LOG_WARNING("deki-3d: no %dx%d framebuffer for the mirror image; nothing is mirrored", width, height);
        m_MirrorWidth = m_MirrorHeight = 0;
        return false;
    }
    m_MirrorWidth = width;
    m_MirrorHeight = height;
    return true;
}

void GLMesh3DBackend::BeginMirror(const Deki::Vector3& eye)
{
    m_Mirror = false;
    if (!m_Ready || !m_Device.MakeCurrent())
    {
        return;
    }
    const GL& gl = m_Device.gl();
    // First: making a map, or the image, binds its framebuffer.
    BindShadowMaps();
    if (!EnsureMirror(std::max(m_Width / 2, 1), std::max(m_Height / 2, 1)))
    {
        return;
    }
    Stage("3D mirror");
    gl.BindFramebuffer(gl::FRAMEBUFFER, m_MirrorFramebuffer);
    gl.Viewport(0, 0, m_MirrorWidth, m_MirrorHeight);
    // The haze's colour where nothing is drawn: the horizon's, with a sky.
    const Deki::Vector3& far = m_Config.haze.color;
    gl.ClearColor(far.x, far.y, far.z, 1.0f);
    gl.SetClearDepth(1.0f);
    gl.DepthMask(gl::kTrue);
    gl.Clear(gl::COLOR_BUFFER_BIT | gl::DEPTH_BUFFER_BIT);
    gl.Disable(gl::BLEND);
    gl.Disable(gl::SCISSOR_TEST);
    gl.Disable(gl::DITHER);
    // A mirror turns every triangle's winding round: its back faces the eye.
    gl.FrontFace(gl::CCW);
    gl.CullFace(gl::FRONT);
    if (m_Config.depthTest)
    {
        gl.Enable(gl::DEPTH_TEST);
        gl.DepthFunc(gl::LESS);
    }
    else
    {
        gl.Disable(gl::DEPTH_TEST);
    }
    m_Device.Use();
    Prepare();
    m_FrameEye = m_Config.eye;
    m_Config.eye = eye;
    m_Program = nullptr;
    m_Mirror = true;
}

bool GLMesh3DBackend::EnsureProbe()
{
    if (m_ProbeFramebuffer)
    {
        return true;
    }
    const GL& gl = m_Device.gl();
    const int32_t width = kProbeFace * 3;
    const int32_t height = kProbeFace * 2;
    gl.GenFramebuffers(1, &m_ProbeFramebuffer);
    gl.GenTextures(1, &m_ProbeTexture);
    gl.GenRenderbuffers(1, &m_ProbeDepth);
    gl.BindTexture(gl::TEXTURE_2D, m_ProbeTexture);
    gl.TexImage2D(gl::TEXTURE_2D, 0, static_cast<GLint>(gl::RGBA8), width, height, 0, gl::RGBA, gl::UNSIGNED_BYTE,
                  nullptr);
    gl.TexParameteri(gl::TEXTURE_2D, gl::TEXTURE_MIN_FILTER, static_cast<GLint>(gl::LINEAR));
    gl.TexParameteri(gl::TEXTURE_2D, gl::TEXTURE_MAG_FILTER, static_cast<GLint>(gl::LINEAR));
    gl.TexParameteri(gl::TEXTURE_2D, gl::TEXTURE_WRAP_S, static_cast<GLint>(gl::CLAMP_TO_EDGE));
    gl.TexParameteri(gl::TEXTURE_2D, gl::TEXTURE_WRAP_T, static_cast<GLint>(gl::CLAMP_TO_EDGE));
    gl.BindRenderbuffer(gl::RENDERBUFFER, m_ProbeDepth);
    gl.RenderbufferStorage(gl::RENDERBUFFER, gl::DEPTH_COMPONENT24, width, height);
    gl.BindFramebuffer(gl::FRAMEBUFFER, m_ProbeFramebuffer);
    gl.FramebufferTexture2D(gl::FRAMEBUFFER, gl::COLOR_ATTACHMENT0, gl::TEXTURE_2D, m_ProbeTexture, 0);
    gl.FramebufferRenderbuffer(gl::FRAMEBUFFER, gl::DEPTH_ATTACHMENT, gl::RENDERBUFFER, m_ProbeDepth);
    if (gl.CheckFramebufferStatus(gl::FRAMEBUFFER) != gl::FRAMEBUFFER_COMPLETE)
    {
        gl.DeleteFramebuffers(1, &m_ProbeFramebuffer);
        gl.DeleteTextures(1, &m_ProbeTexture);
        gl.DeleteRenderbuffers(1, &m_ProbeDepth);
        m_ProbeFramebuffer = m_ProbeTexture = m_ProbeDepth = 0;
        return false;
    }
    return true;
}

void GLMesh3DBackend::BeginProbeFace(int face, const Deki::Vector3& eye)
{
    m_Mirror = false;
    m_InProbe = false;
    if (!m_Ready || face < 0 || face >= kProbeFaces || !m_Device.MakeCurrent())
    {
        return;
    }
    const GL& gl = m_Device.gl();
    BindShadowMaps();
    if (!EnsureProbe())
    {
        return;
    }
    Stage("3D probe");
    gl.BindFramebuffer(gl::FRAMEBUFFER, m_ProbeFramebuffer);
    // Its place among the faces: three across, two up.
    const int32_t x = (face % 3) * kProbeFace;
    const int32_t y = (face / 3) * kProbeFace;
    gl.Viewport(x, y, kProbeFace, kProbeFace);
    gl.Scissor(x, y, kProbeFace, kProbeFace);
    gl.Enable(gl::SCISSOR_TEST);
    const Deki::Vector3& far = m_Config.haze.color;
    gl.ClearColor(far.x, far.y, far.z, 1.0f);
    gl.SetClearDepth(1.0f);
    gl.DepthMask(gl::kTrue);
    gl.Clear(gl::COLOR_BUFFER_BIT | gl::DEPTH_BUFFER_BIT);
    gl.Disable(gl::BLEND);
    gl.Disable(gl::DITHER);
    gl.FrontFace(gl::CCW);
    gl.CullFace(gl::BACK);
    if (m_Config.depthTest)
    {
        gl.Enable(gl::DEPTH_TEST);
        gl.DepthFunc(gl::LESS);
    }
    else
    {
        gl.Disable(gl::DEPTH_TEST);
    }
    m_Device.Use();
    Prepare();
    m_FrameEye = m_Config.eye;
    m_Config.eye = eye;
    m_Program = nullptr;
    // Drawn as the mirror image is: not the frame, its cheaper shapes.
    m_Mirror = true;
    m_InProbe = true;
}

void GLMesh3DBackend::EndProbeFace()
{
    if (!m_InProbe)
    {
        return;
    }
    m_InProbe = false;
    m_Mirror = false;
    m_Config.eye = m_FrameEye;
    m_Device.gl().Disable(gl::SCISSOR_TEST);
    Stage(nullptr);
    m_Program = nullptr;
    m_Device.CheckErrors("drawing the reflection probe");
}

void GLMesh3DBackend::EndMirror()
{
    if (!m_Mirror)
    {
        return;
    }
    m_Mirror = false;
    m_Config.eye = m_FrameEye;
    m_Device.gl().CullFace(gl::BACK);
    Stage(nullptr);
    m_Program = nullptr;  // the frame's meshes set their programs' uniforms again
    m_Device.CheckErrors("drawing the mirror image");
}

void GLMesh3DBackend::Prepare()
{
    if (m_Prepared)
    {
        return;
    }
    m_Prepared = true;
    m_Config.lightCount = std::min(std::max(m_Config.lightCount, 0), RasterConfig::kMaxLights);
    for (int i = 0; i < m_Config.lightCount; ++i)
    {
        Deki::Vector3& d = m_Config.lights[i].direction;
        if (d.LengthSquared() > 0.0f)
        {
            d.Normalize();
        }
    }
    // Seconds since the program started: a shader's clock.
    static const auto s_Start = std::chrono::steady_clock::now();
    m_Time = std::chrono::duration<float>(std::chrono::steady_clock::now() - s_Start).count();
}

bool GLMesh3DBackend::EnsureLastDepth()
{
    if (m_LastDepthFramebuffer && m_Width == m_LastDepthWidth && m_Height == m_LastDepthHeight)
    {
        return true;
    }
    const GL& gl = m_Device.gl();
    constexpr GLenum kDrawFramebufferBinding = 0x8CA6;
    GLint drawn = 0;
    gl.GetIntegerv(kDrawFramebufferBinding, &drawn);
    if (!m_LastDepthFramebuffer)
    {
        gl.GenFramebuffers(1, &m_LastDepthFramebuffer);
        gl.GenTextures(1, &m_LastDepthTexture);
    }
    // The frame's depth format (both its own and the presenter's), so it
    // copies; read as it is, unfiltered.
    gl.BindTexture(gl::TEXTURE_2D, m_LastDepthTexture);
    gl.TexImage2D(gl::TEXTURE_2D, 0, static_cast<GLint>(gl::DEPTH_COMPONENT24), m_Width, m_Height, 0,
                  gl::DEPTH_COMPONENT, gl::UNSIGNED_INT, nullptr);
    gl.TexParameteri(gl::TEXTURE_2D, gl::TEXTURE_MIN_FILTER, static_cast<GLint>(gl::NEAREST));
    gl.TexParameteri(gl::TEXTURE_2D, gl::TEXTURE_MAG_FILTER, static_cast<GLint>(gl::NEAREST));
    gl.TexParameteri(gl::TEXTURE_2D, gl::TEXTURE_WRAP_S, static_cast<GLint>(gl::CLAMP_TO_EDGE));
    gl.TexParameteri(gl::TEXTURE_2D, gl::TEXTURE_WRAP_T, static_cast<GLint>(gl::CLAMP_TO_EDGE));
    gl.BindFramebuffer(gl::FRAMEBUFFER, m_LastDepthFramebuffer);
    gl.FramebufferTexture2D(gl::FRAMEBUFFER, gl::DEPTH_ATTACHMENT, gl::TEXTURE_2D, m_LastDepthTexture, 0);
    const bool complete = gl.CheckFramebufferStatus(gl::FRAMEBUFFER) == gl::FRAMEBUFFER_COMPLETE;
    gl.BindFramebuffer(gl::FRAMEBUFFER, static_cast<GLuint>(drawn));
    if (!complete)
    {
        static bool s_Told = false;
        if (!s_Told)
        {
            s_Told = true;
            DEKI_LOG_WARNING("deki-3d: no depth picture of the frame here; what reads it sees nothing in front");
        }
        gl.DeleteFramebuffers(1, &m_LastDepthFramebuffer);
        gl.DeleteTextures(1, &m_LastDepthTexture);
        m_LastDepthFramebuffer = m_LastDepthTexture = 0;
        return false;
    }
    m_LastDepthWidth = m_Width;
    m_LastDepthHeight = m_Height;
    return true;
}

void GLMesh3DBackend::KeepLastFrame()
{
    const GL& gl = m_Device.gl();
    const int32_t width = std::max(m_Width / 2, 1);
    const int32_t height = std::max(m_Height / 2, 1);
    // The framebuffer being drawn into: the presenter's frame, or this
    // backend's own.
    constexpr GLenum kDrawFramebufferBinding = 0x8CA6;
    GLint drawn = 0;
    gl.GetIntegerv(kDrawFramebufferBinding, &drawn);
    if (!m_LastFrameFramebuffer || width != m_LastFrameWidth || height != m_LastFrameHeight)
    {
        if (!m_LastFrameFramebuffer)
        {
            gl.GenFramebuffers(1, &m_LastFrameFramebuffer);
            gl.GenTextures(1, &m_LastFrameTexture);
        }
        gl.BindTexture(gl::TEXTURE_2D, m_LastFrameTexture);
        gl.TexImage2D(gl::TEXTURE_2D, 0, static_cast<GLint>(gl::RGBA8), width, height, 0, gl::RGBA, gl::UNSIGNED_BYTE,
                      nullptr);
        gl.TexParameteri(gl::TEXTURE_2D, gl::TEXTURE_MIN_FILTER, static_cast<GLint>(gl::LINEAR));
        gl.TexParameteri(gl::TEXTURE_2D, gl::TEXTURE_MAG_FILTER, static_cast<GLint>(gl::LINEAR));
        gl.TexParameteri(gl::TEXTURE_2D, gl::TEXTURE_WRAP_S, static_cast<GLint>(gl::CLAMP_TO_EDGE));
        gl.TexParameteri(gl::TEXTURE_2D, gl::TEXTURE_WRAP_T, static_cast<GLint>(gl::CLAMP_TO_EDGE));
        gl.BindFramebuffer(gl::FRAMEBUFFER, m_LastFrameFramebuffer);
        gl.FramebufferTexture2D(gl::FRAMEBUFFER, gl::COLOR_ATTACHMENT0, gl::TEXTURE_2D, m_LastFrameTexture, 0);
        m_LastFrameWidth = width;
        m_LastFrameHeight = height;
    }
    // Its depth too, at the frame's own size (depth copies only whole), for a
    // program that reads it: what was drawn how far off.
    const bool depth = m_WantLastDepth && EnsureLastDepth();
    if (m_Presenter)
    {
        // The presenter's frame: copied when it is shown, whole, which costs
        // a tiled GPU far less than a copy now. What is drawn over the
        // meshes after this is in it too.
        gl.BindFramebuffer(gl::FRAMEBUFFER, static_cast<GLuint>(drawn));
        m_Presenter->KeepFrameWhenShown(m_LastFrameFramebuffer, width, height, depth ? m_LastDepthFramebuffer : 0);
    }
    else
    {
        gl.BindFramebuffer(gl::READ_FRAMEBUFFER, static_cast<GLuint>(drawn));
        gl.BindFramebuffer(gl::DRAW_FRAMEBUFFER, m_LastFrameFramebuffer);
        gl.BlitFramebuffer(0, 0, m_Width, m_Height, 0, 0, width, height, gl::COLOR_BUFFER_BIT, gl::LINEAR);
        if (depth)
        {
            gl.BindFramebuffer(gl::DRAW_FRAMEBUFFER, m_LastDepthFramebuffer);
            gl.BlitFramebuffer(0, 0, m_Width, m_Height, 0, 0, m_Width, m_Height, gl::DEPTH_BUFFER_BIT, gl::NEAREST);
        }
        gl.BindFramebuffer(gl::FRAMEBUFFER, static_cast<GLuint>(drawn));
    }
    m_LastDepthKept = depth;
    m_LastFrameAt = m_Config.toClip;
    m_LastFrameKept = true;
    m_Device.CheckErrors("keeping the last frame");
}

bool GLMesh3DBackend::Resize(int32_t width, int32_t height)
{
    if (m_Framebuffer && width == m_TargetWidth && height == m_TargetHeight)
    {
        return true;
    }
    ReleaseTargets();
    const GL& gl = m_Device.gl();
    gl.GenFramebuffers(1, &m_Framebuffer);
    gl.GenRenderbuffers(1, &m_ColorBuffer);
    gl.GenRenderbuffers(1, &m_DepthBuffer);
    gl.BindRenderbuffer(gl::RENDERBUFFER, m_ColorBuffer);
    gl.RenderbufferStorage(gl::RENDERBUFFER, gl::RGBA8, width, height);
    gl.BindRenderbuffer(gl::RENDERBUFFER, m_DepthBuffer);
    gl.RenderbufferStorage(gl::RENDERBUFFER, gl::DEPTH_COMPONENT24, width, height);
    gl.BindFramebuffer(gl::FRAMEBUFFER, m_Framebuffer);
    gl.FramebufferRenderbuffer(gl::FRAMEBUFFER, gl::COLOR_ATTACHMENT0, gl::RENDERBUFFER, m_ColorBuffer);
    gl.FramebufferRenderbuffer(gl::FRAMEBUFFER, gl::DEPTH_ATTACHMENT, gl::RENDERBUFFER, m_DepthBuffer);
    if (gl.CheckFramebufferStatus(gl::FRAMEBUFFER) != gl::FRAMEBUFFER_COMPLETE)
    {
        DEKI_LOG_WARNING("deki-3d: no %dx%d framebuffer; this frame's meshes are not drawn", width, height);
        ReleaseTargets();
        return false;
    }
    m_TargetWidth = width;
    m_TargetHeight = height;
    return true;
}

void GLMesh3DBackend::BeginFrame(uint8_t* buffer, int32_t width, int32_t height, Deki::ColorFormat format,
                                 const RasterConfig& config)
{
    m_Buffer = buffer;
    m_Width = width;
    m_Height = height;
    m_Format = format;
    m_Config = config;
    m_Drawn = false;
    m_Started = false;
    m_Prepared = false;
    m_Mirror = false;
    m_WantLastFrame = false;
    m_WantLastDepth = false;
    for (bool& cleared : m_ShadowCleared)
    {
        cleared = false;
    }
    m_MinX = m_MinY = 0;
    m_MaxX = m_MaxY = -1;
    m_Ready = buffer && width > 0 && height > 0;

    // A frame timed draw by draw: when asked, and on a device being
    // profiled, once by itself when the game has settled: after a run of
    // frames that each came soon after the one before.
    constexpr uint32_t kSettledFrames = 120;
    constexpr auto kSoonAfter = std::chrono::milliseconds(150);
    if (m_Ready && !m_AutoTimed && DekiRendering::RenderProfiler::IsEnabled())
    {
        const auto now = std::chrono::steady_clock::now();
        m_SettledFrames = now - m_LastBegun < kSoonAfter ? m_SettledFrames + 1 : 0;
        m_LastBegun = now;
        if (m_SettledFrames >= kSettledFrames)
        {
            m_AutoTimed = true;
            m_AutoTiming = true;
            RequestDrawTimes();
        }
    }
    m_TimeDraws = m_Ready && TakeDrawTimesRequest();
    if (m_TimeDraws)
    {
        m_DrawTimes = DrawTimes{};
        m_DrawTimes.width = width;
        m_DrawTimes.height = height;
        m_DrawName.clear();
    }

    // Into the presenter's frame when it is in this context and can take the
    // buffer as layers; read back otherwise (the editor, a display that does
    // not present through GL, a scene that keeps its frame).
    // Not while the Frame Debugger takes the frame apart: it reads each
    // mesh's picture back, as on a display that does not present on the GPU.
    GLPresenter* presenter =
        config.composeOnGpu && !DekiRendering::FrameDebug::Capturing() ? GLPresenter::Active() : nullptr;
    m_Presenter =
        presenter && &presenter->Context() == m_Device.Context() && presenter->TakesLayers(width, height, format)
            ? presenter
            : nullptr;
    if (m_Presenter)
    {
        // From its next frame: this one may have begun already.
        m_Presenter->SetSamples(config.samples);
    }
    // Which way the meshes reach the screen, said once and again whenever it
    // changes, since the two differ so much in cost.
    const int mode = m_Presenter ? 1 : 2;
    if (mode != m_LoggedMode)
    {
        m_LoggedMode = mode;
        DEKI_LOG_INFO(m_Presenter ? "deki-3d: drawing meshes straight into the presented frame"
                                  : "deki-3d: drawing meshes off-screen and reading them back");
    }
}

void GLMesh3DBackend::Stage(const char* stage)
{
    if (stage == m_Stage)
    {
        return;
    }
    DekiGL::GpuTimer& timer = m_Device.Context()->Timer();
    if (m_Stage)
    {
        timer.End();
    }
    m_Stage = stage && timer.Begin(stage) ? stage : nullptr;
}

bool GLMesh3DBackend::Start()
{
    if (!m_Device.MakeCurrent())
    {
        return false;
    }
    // The shadow maps are drawn; what sorts below the meshes, pushed now, is
    // the presenter's to time.
    Stage(nullptr);
    const GL& gl = m_Device.gl();
    const int32_t width = m_Width;
    const int32_t height = m_Height;
    const RasterConfig& config = m_Config;
    // First: making a map binds its framebuffer.
    BindShadowMaps();
    if (m_Presenter)
    {
        // What sorts below these meshes goes up as a layer; what sorts above
        // starts from transparent.
        m_Presenter->PushLayer(m_Buffer, width, height, m_Format);
        std::memset(m_Buffer, 0, Deki::FrameBufferBytes(m_Format, width, height));
        m_Presenter->BindFrame(width, height);
        Stage("3D meshes");
        gl.SetClearDepth(1.0f);
        gl.DepthMask(gl::kTrue);
        gl.Clear(gl::DEPTH_BUFFER_BIT);
    }
    else
    {
        if (!Resize(width, height))
        {
            return false;
        }
        gl.BindFramebuffer(gl::FRAMEBUFFER, m_Framebuffer);
        gl.Viewport(0, 0, width, height);
        Stage("3D meshes");
        // Transparent, so EndFrame can tell what the meshes drew.
        gl.ClearColor(0.0f, 0.0f, 0.0f, 0.0f);
        gl.SetClearDepth(1.0f);
        gl.DepthMask(gl::kTrue);
        gl.Clear(gl::COLOR_BUFFER_BIT | gl::DEPTH_BUFFER_BIT);
    }
    gl.Disable(gl::BLEND);
    gl.Disable(gl::SCISSOR_TEST);
    gl.Disable(gl::DITHER);
    gl.FrontFace(gl::CCW);
    gl.CullFace(gl::BACK);
    if (config.depthTest)
    {
        gl.Enable(gl::DEPTH_TEST);
        gl.DepthFunc(gl::LESS);
    }
    else
    {
        gl.Disable(gl::DEPTH_TEST);
    }
    gl.DepthMask(config.depthWrite ? gl::kTrue : gl::kFalse);

    m_Device.Use();
    Prepare();
    m_Program = nullptr;
    return true;
}

void GLMesh3DBackend::Cover(const Mesh3D& mesh, const Deki::Mat4& mvp)
{
    const Deki::Vector3& lo = mesh.boundsMin;
    const Deki::Vector3& hi = mesh.boundsMax;
    const bool noBounds = lo.x > hi.x || lo.y > hi.y || lo.z > hi.z || (lo.x == hi.x && lo.y == hi.y && lo.z == hi.z);
    bool whole = noBounds;
    float minX = 0.0f, minY = 0.0f, maxX = 0.0f, maxY = 0.0f;
    for (int i = 0; i < 8 && !whole; ++i)
    {
        const Deki::Vector3 corner((i & 1) ? hi.x : lo.x, (i & 2) ? hi.y : lo.y, (i & 4) ? hi.z : lo.z);
        float w = 1.0f;
        const Deki::Vector3 clip = TransformPoint(mvp, corner, w);
        if (w <= 1e-6f)
        {
            whole = true;  // behind the eye: the projection of the box is unbounded
            break;
        }
        const float x = (clip.x / w + 1.0f) * 0.5f * static_cast<float>(m_Width);
        const float y = (1.0f - clip.y / w) * 0.5f * static_cast<float>(m_Height);
        minX = i == 0 ? x : std::min(minX, x);
        maxX = i == 0 ? x : std::max(maxX, x);
        minY = i == 0 ? y : std::min(minY, y);
        maxY = i == 0 ? y : std::max(maxY, y);
    }
    int32_t x0 = 0, y0 = 0, x1 = m_Width - 1, y1 = m_Height - 1;
    if (!whole)
    {
        // A pixel of slack for rasterisation and vertex snapping.
        x0 = std::max<int32_t>(0, static_cast<int32_t>(std::floor(minX)) - 1);
        y0 = std::max<int32_t>(0, static_cast<int32_t>(std::floor(minY)) - 1);
        x1 = std::min<int32_t>(m_Width - 1, static_cast<int32_t>(std::ceil(maxX)) + 1);
        y1 = std::min<int32_t>(m_Height - 1, static_cast<int32_t>(std::ceil(maxY)) + 1);
        if (x0 > x1 || y0 > y1)
        {
            return;  // entirely off-screen
        }
    }
    if (m_MaxX < m_MinX)
    {
        m_MinX = x0;
        m_MinY = y0;
        m_MaxX = x1;
        m_MaxY = y1;
    }
    else
    {
        m_MinX = std::min(m_MinX, x0);
        m_MinY = std::min(m_MinY, y0);
        m_MaxX = std::max(m_MaxX, x1);
        m_MaxY = std::max(m_MaxY, y1);
    }
}

void GLMesh3DBackend::DrawMesh(const Mesh3D& mesh, const Material3D* materials, uint16_t materialCount,
                               const Deki::Mat4& mvp, const Deki::Mat4& normalMatrix, const Deki::Mat4& model)
{
    if (!m_Ready || !mesh.vertices || !mesh.indices || mesh.layout.positionOffset < 0 || mesh.vertexCount == 0)
    {
        return;
    }
    if (!m_Presenter && !m_Mirror)
    {
        Cover(mesh, mvp);
        if (m_MaxX < m_MinX)
        {
            return;  // nothing of this batch is on screen yet
        }
    }
    if (!m_Started && !m_Mirror)
    {
        m_Started = true;
        m_Ready = Start();
        if (!m_Ready)
        {
            return;
        }
    }

    const GL& gl = m_Device.gl();
    m_Device.BindMesh(mesh);
    m_Mvp = &mvp;
    m_NormalMatrix = &normalMatrix;
    m_Model = &model;
    m_HasNormals = mesh.layout.HasNormals();
    m_HasData = mesh.layout.HasData();
    m_MeshUniformsOn = nullptr;

    bool coated = false;  // Material3D::coat: nearer by a polygon offset
    for (uint16_t s = 0; s < mesh.submeshCount; ++s)
    {
        const Submesh3D& sub = mesh.submeshes[s];
        // Nothing to draw (a piece left out of the view), or past the end.
        if (sub.indexCount < 3 || static_cast<uint64_t>(sub.firstIndex) + sub.indexCount > mesh.indexCount)
        {
            continue;
        }
        const Material3D material =
            (materials && sub.materialIndex < materialCount) ? materials[sub.materialIndex] : Material3D{};

        // The material's program: its shader's, or the built-in one. A switch
        // sets the batch's uniforms on it, and the mesh's once per mesh.
        GLDevice::Variant variant;
        variant.cutout = material.alphaTest;
        variant.shading = static_cast<uint8_t>(material.shading);
        variant.hasNormals = m_HasNormals;
        variant.hasData = m_HasData;
        variant.texMode = static_cast<uint8_t>(TexModeOf(material));
        variant.laidOver = material.opacity < 1.0f;
        // Only a shader of the material's own reads it.
        variant.own = material.shader ? static_cast<uint8_t>(material.shaderVariant & 15u) : 0;
        // A material no shadow falls on gets the program made for a frame without any.
        // 3: the sun's near map and its far one (RasterConfig::farShadow).
        variant.shadowMaps = !material.shadowed      ? 0
                             : m_Config.farShadow ? 3
                                                  : static_cast<uint8_t>(std::min(std::max(m_Config.shadowCount, 0), 2));
        const CloudShade3D& clouds = m_Config.clouds;
        variant.cloudShade = material.shadowed && clouds.map && clouds.map->Valid() && clouds.perMetre > 0.0f;
        const Weather3D& weather = m_Config.weather;
        variant.weathered = weather.snow > 0.0f ? 2 : (weather.wet > 0.0f ? 1 : 0);
        variant.affine = !m_Config.perspectiveCorrect;
        variant.mirror = m_Mirror;
        // Not in the mirror image: what reads it is graded, and that once.
        variant.graded = !m_Mirror && !m_Config.grade.Neutral();
        variant.SetUse(material.shader ? material.shaderUse : nullptr);
        const GLDevice::Program& program = m_Device.ProgramFor(material.shader, variant);
        if (!program.id)
        {
            continue;  // not made yet, while the game starts: the frame is not shown
        }
        const GLDevice::Uniforms& u = program.u;
        if (m_Program != &program)
        {
            gl.UseProgram(program.id);
            gl.Uniform1i(u.texture, 0);
            gl.Uniform3f(u.ambient, m_Config.ambient.x, m_Config.ambient.y, m_Config.ambient.z);
            gl.Uniform3f(u.ambientGround, m_Config.ambientGround.x, m_Config.ambientGround.y, m_Config.ambientGround.z);
            gl.Uniform1i(u.lightCount, m_Config.lightCount);
            for (int l = 0; l < m_Config.lightCount; ++l)
            {
                const Light3D& light = m_Config.lights[l];
                gl.Uniform4f(u.lightPosition[l], light.position.x, light.position.y, light.position.z,
                             static_cast<float>(light.kind));
                gl.Uniform4f(u.lightDirection[l], light.direction.x, light.direction.y, light.direction.z, light.range);
                gl.Uniform4f(u.lightColor[l], light.color.x, light.color.y, light.color.z, 0.0f);
                // Its shadow map, 1 or 2, or 0 for none.
                const float map = light.shadow >= 0 && light.shadow < m_Config.shadowCount
                                      ? static_cast<float>(light.shadow + 1)
                                      : 0.0f;
                gl.Uniform4f(u.lightCone[l], light.cosOuter, light.cosInner, map, 0.0f);
            }
            gl.Uniform1i(u.shadowMap0, 1);
            gl.Uniform1i(u.shadowMap1, 2);
            // Written into a variant's text; set for a program made without one.
            gl.Uniform1i(u.shadowMaps, m_Config.farShadow ? 3 : m_Config.shadowCount);
            gl.UniformMatrix4fv(u.shadowMatrix0, 1, gl::kTrue, &m_Config.shadows[0].viewProjection.m[0][0]);
            gl.UniformMatrix4fv(u.shadowMatrix1, 1, gl::kTrue, &m_Config.shadows[1].viewProjection.m[0][0]);
            gl.Uniform2f(u.shadowBias, m_Config.shadows[0].bias, m_Config.shadows[1].bias);
            gl.Uniform1i(u.affine, m_Config.perspectiveCorrect ? 0 : 1);
            gl.Uniform1i(u.snap, m_Config.vertexSnap ? 1 : 0);
            gl.Uniform2f(u.viewport, static_cast<float>(m_Width), static_cast<float>(m_Height));
            gl.Uniform1f(u.time, m_Time);
            const Haze3D& haze = m_Config.haze;
            gl.Uniform4f(u.haze, haze.color.x, haze.color.y, haze.color.z, haze.density);
            gl.Uniform3f(u.hazeSun, haze.sunColor.x, haze.sunColor.y, haze.sunColor.z);
            gl.Uniform3f(u.hazeToward, haze.toward.x, haze.toward.y, haze.toward.z);
            gl.Uniform3f(u.fog, std::max(haze.fogDensity, 0.0f), haze.fogFloor, std::max(haze.fogHeight, 0.1f));
            gl.Uniform3f(u.eye, m_Config.eye.x, m_Config.eye.y, m_Config.eye.z);
            if (program.readsLastFrame)
            {
                // Kept at the end of this frame for the next; this one reads the last.
                m_WantLastFrame = true;
                // All zero while there is none, which the shader's LastFrameAt reads as nowhere.
                static const float kNone[16] = {};
                gl.UniformMatrix4fv(u.lastFrameAt, 1, gl::kTrue, m_LastFrameKept ? &m_LastFrameAt.m[0][0] : kNone);
                gl.ActiveTexture(gl::TEXTURE0 + static_cast<GLenum>(GLDevice::kLastFrameUnit));
                gl.BindTexture(gl::TEXTURE_2D, m_LastFrameTexture);
                gl.ActiveTexture(gl::TEXTURE0);
            }
            if (program.readsLastDepth)
            {
                // Kept with the frame (KeepLastFrame), from the next one on.
                m_WantLastDepth = true;
                gl.ActiveTexture(gl::TEXTURE0 + static_cast<GLenum>(GLDevice::kLastDepthUnit));
                gl.BindTexture(gl::TEXTURE_2D, m_LastDepthKept ? m_LastDepthTexture : 0);
                gl.ActiveTexture(gl::TEXTURE0);
            }
            if (program.readsMirror)
            {
                // Not while it is drawn into: a mesh that mirrors is not in its own image.
                gl.ActiveTexture(gl::TEXTURE0 + static_cast<GLenum>(GLDevice::kMirrorUnit));
                gl.BindTexture(gl::TEXTURE_2D, m_Mirror ? 0 : m_MirrorTexture);
                gl.ActiveTexture(gl::TEXTURE0);
            }
            // Written into a variant's text; set for a program made without one.
            gl.Uniform1i(u.cloudShade, variant.cloudShade ? 1 : 0);
            gl.Uniform1i(u.inMirror, variant.mirror ? 1 : 0);
            gl.Uniform1i(u.casting, 0);
            // Under the clouds all alike, where the map is not read.
            const bool clouded = clouds.map && clouds.map->Valid() && clouds.perMetre > 0.0f;
            gl.Uniform1f(u.cloudThrough,
                         clouded && !variant.cloudShade ? std::min(std::max(clouds.through, 0.0f), 1.0f) : 1.0f);
            gl.Uniform1f(u.waterLevel, m_Config.waterLevel);
            const Wind3D& wind = m_Config.wind;
            gl.Uniform4f(u.wind, wind.towardX, wind.towardZ, wind.movedX, wind.movedZ);
            if (program.readsProbe)
            {
                // Not while a face of it is drawn: what reads it is not in it.
                const bool ready = m_ProbeReady && !m_InProbe && m_ProbeTexture;
                gl.Uniform4f(u.probePlace, m_ProbePlace.x, m_ProbePlace.y, m_ProbePlace.z, ready ? 1.0f : 0.0f);
                gl.ActiveTexture(gl::TEXTURE0 + static_cast<GLenum>(GLDevice::kProbeUnit));
                gl.BindTexture(gl::TEXTURE_2D, ready ? m_ProbeTexture : 0);
                gl.ActiveTexture(gl::TEXTURE0);
            }
            gl.Uniform1i(u.graded, variant.graded ? 1 : 0);
            {
                // (grey + (colour - grey) * saturation - 0.5) * contrast + 0.5, the
                // colour's part and its grey's apart.
                const Grade3D& grade = m_Config.grade;
                const float grey = (1.0f - grade.saturation) * grade.contrast;
                gl.Uniform4f(u.grade, 0.299f * grey, 0.587f * grey, 0.114f * grey, grade.saturation * grade.contrast);
                gl.Uniform1f(u.gradeLift, 0.5f - 0.5f * grade.contrast);
                gl.Uniform1f(u.gradeYellow, std::min(std::max(grade.yellowing, 0.0f), 1.0f));
                gl.Uniform1f(u.lightStep, std::min(std::max(grade.lightStep, 0.0f), 1.0f));
            }
            gl.Uniform1i(u.weathered, variant.weathered);
            {
                // What the shader would otherwise work out for every pixel.
                const float wet = std::min(std::max(weather.wet, 0.0f), 1.0f);
                const float snow = std::min(std::max(weather.snow, 0.0f), 1.0f);
                const float dark = 1.0f - 0.45f * wet;
                gl.Uniform4f(u.weather, wet, snow, dark, std::min(snow * 1.6f, 1.0f));
                gl.Uniform3f(u.snowWhite, 0.8f / dark, 0.82f / dark, 0.86f / dark);
            }
            if (variant.cloudShade)
            {
                // The clouds hold back a shadow map's light where it is directional.
                float clouded[2] = { 0.0f, 0.0f };
                for (int l = 0; l < m_Config.lightCount; ++l)
                {
                    const Light3D& light = m_Config.lights[l];
                    if (light.kind == Light3D::Kind::Directional && light.shadow >= 0 && light.shadow < 2 &&
                        light.shadow < m_Config.shadowCount)
                    {
                        clouded[light.shadow] = 1.0f;
                    }
                }
                gl.Uniform2f(u.shadowClouded, clouded[0], clouded[1]);
                gl.Uniform3f(u.cloudPlace, clouds.perMetre, clouds.offsetX, clouds.offsetZ);
                m_Device.BindTexture(*clouds.map, GLDevice::kCloudUnit);
            }
            if (program.readsTime)
            {
                // A shader that reads the time moves on its own.
                Deki::Time::NoteTimeDrivenFrame();
            }
            m_Program = &program;
            m_MeshUniformsOn = nullptr;
            ++m_Stats.programs;
        }
        if (m_MeshUniformsOn != &program)
        {
            // Transposed: the shaders read matrices row-major (ShaderCompiler.h).
            gl.UniformMatrix4fv(u.mvp, 1, gl::kTrue, &m_Mvp->m[0][0]);
            gl.UniformMatrix4fv(u.normalMatrix, 1, gl::kTrue, &m_NormalMatrix->m[0][0]);
            gl.UniformMatrix4fv(u.model, 1, gl::kTrue, &m_Model->m[0][0]);
            gl.Uniform1i(u.hasNormals, m_HasNormals ? 1 : 0);
            gl.Uniform1i(u.hasData, m_HasData ? 1 : 0);
            m_MeshUniformsOn = &program;
        }

        SetTint(gl, u.tint, material.tint);
        SetTint(gl, u.color, material.shaderColor);
        gl.Uniform3f(u.params, material.shaderParams.x, material.shaderParams.y, material.shaderParams.z);
        gl.Uniform1i(u.shading, static_cast<GLint>(material.shading));
        gl.Uniform1i(u.alphaTest, material.alphaTest ? 1 : 0);
        gl.Uniform1i(u.hazed, material.hazed ? 1 : 0);
        // A material laid over what is drawn already: blended, its colour
        // already multiplied by how much of it shows, and writing no depth.
        const bool laidOver = material.opacity < 1.0f;
        gl.Uniform1f(u.opacity, std::min(std::max(material.opacity, 0.0f), 1.0f));
        // Written into a variant's text; set for a program made without one.
        gl.Uniform1i(u.laidOver, laidOver ? 1 : 0);
        if (laidOver)
        {
            gl.Enable(gl::BLEND);
            gl.BlendFunc(gl::ONE, gl::ONE_MINUS_SRC_ALPHA);
            gl.DepthMask(material.hides && m_Config.depthWrite ? gl::kTrue : gl::kFalse);
        }
        else
        {
            gl.Disable(gl::BLEND);
            gl.DepthMask(m_Config.depthWrite ? gl::kTrue : gl::kFalse);
        }
        // A coat is the solid's own triangles again, at the solid's own
        // depth: nearer by a step of the depth buffer and a slope's worth,
        // it passes the depth test all over and never in patches.
        if (material.coat != coated)
        {
            coated = material.coat;
            if (coated)
            {
                gl.Enable(gl::POLYGON_OFFSET_FILL);
                gl.PolygonOffset(-1.0f, -2.0f);
            }
            else
            {
                gl.Disable(gl::POLYGON_OFFSET_FILL);
            }
        }
        const Texture3D* tex = material.texture;
        if (tex && tex->Valid())
        {
            m_Device.BindTexture(*tex);
            const bool coverageOnly = !tex->palette && tex->format == TexelFormat::ALPHA8;
            gl.Uniform1i(u.texMode, coverageOnly ? 2 : 1);
        }
        else
        {
            gl.Uniform1i(u.texMode, 0);
        }
        int textures = 0;
        for (int t = 0; t < Material3D::kShaderTextures; ++t)
        {
            const Texture3D* extra = material.shaderTextures[t];
            if (extra && extra->Valid() && u.shaderTexture[t] >= 0)
            {
                m_Device.BindTexture(*extra, GLDevice::kFirstShaderTextureUnit + t);
                textures |= 1 << t;
            }
        }
        if (material.shaderArray && material.shaderArray->Valid() && u.shaderArray >= 0 &&
            m_Device.BindArray(*material.shaderArray))
        {
            textures |= 1 << Material3D::kShaderTextures;
        }
        gl.Uniform1i(u.textures, textures);
        if (m_Config.backfaceCull && !material.doubleSided)
        {
            gl.Enable(gl::CULL_FACE);
        }
        else
        {
            gl.Disable(gl::CULL_FACE);
        }

        const GLsizei count = static_cast<GLsizei>(sub.indexCount - sub.indexCount % 3);
        const GLenum indexType = mesh.indexBytes == 4 ? gl::UNSIGNED_INT : gl::UNSIGNED_SHORT;
        const void* offset = reinterpret_cast<const void*>(static_cast<uintptr_t>(sub.firstIndex) * mesh.indexBytes);
        gl.DrawElements(gl::TRIANGLES, count, indexType, offset);
        if (m_TimeDraws)
        {
            const bool writesDepth = m_Config.depthWrite && (!laidOver || material.hides);
            TimeDraw(count, indexType, offset, s, writesDepth, material.shader != nullptr);
        }
        ++(m_Mirror ? m_Stats.mirrorDraws : m_Stats.draws);
        (m_Mirror ? m_Stats.mirrorTriangles : m_Stats.triangles) += static_cast<uint32_t>(count / 3);
    }
    if (coated)
    {
        gl.Disable(gl::POLYGON_OFFSET_FILL);
    }
    // The frame's own meshes: the mirror image is not the frame.
    m_Drawn = m_Drawn || !m_Mirror;
}

namespace
{

/// Writes the pixels the meshes drew (alpha set) from a bottom-up RGBA
/// readback of the rectangle into the framebuffer, in its format. A pixel
/// only a material laid over the frame reached (Material3D::opacity) has
/// part alpha, and its colour already multiplied by it: it goes over what
/// the framebuffer holds.
template <Deki::ColorFormat F>
void Composite(const uint8_t* rgba, uint8_t* buffer, int32_t width, int32_t x0, int32_t y0, int32_t x1, int32_t y1)
{
    const int32_t w = x1 - x0 + 1;
    const size_t bpp = Deki::FrameBufferBytes(F, 1, 1);
    for (int32_t y = y0; y <= y1; ++y)
    {
        const uint8_t* src = rgba + static_cast<size_t>(y1 - y) * w * 4;
        uint8_t* row = buffer + static_cast<size_t>(y) * width * bpp;
        for (int32_t x = 0; x < w; ++x, src += 4)
        {
            if (src[3] == 255)
            {
                DekiPixel::WriteDstPixel<F>(row, static_cast<size_t>(x0 + x), src[0], src[1], src[2], 255);
            }
            else if (src[3] != 0)
            {
                uint8_t r, g, b, a;
                DekiPixel::ReadDstPixel<F>(row, static_cast<size_t>(x0 + x), r, g, b, a);
                const uint32_t under = 255u - src[3];
                const auto over = [under](uint8_t top, uint8_t below)
                { return static_cast<uint8_t>(std::min(255u, top + (below * under + 127u) / 255u)); };
                DekiPixel::WriteDstPixel<F>(row, static_cast<size_t>(x0 + x), over(src[0], r), over(src[1], g),
                                            over(src[2], b), 255);
            }
        }
    }
}

}  // namespace

bool GLMesh3DBackend::ReadTarget(std::vector<uint8_t>& rgba, int32_t& width, int32_t& height)
{
    if (!m_Ready || m_Presenter || !m_Device.MakeCurrent())
    {
        return false;
    }
    const GL& gl = m_Device.gl();
    width = m_Width;
    height = m_Height;
    const size_t row = static_cast<size_t>(width) * 4;
    std::vector<uint8_t> upsideDown(row * height);
    gl.PixelStorei(gl::PACK_ALIGNMENT, 4);
    gl.ReadPixels(0, 0, width, height, gl::RGBA, gl::UNSIGNED_BYTE, upsideDown.data());
    // GL counts rows from the bottom.
    rgba.resize(upsideDown.size());
    for (int32_t y = 0; y < height; ++y)
    {
        std::memcpy(rgba.data() + row * y, upsideDown.data() + row * (height - 1 - y), row);
    }
    return true;
}

bool GLMesh3DBackend::EnsureTimingTarget(int32_t width, int32_t height)
{
    if (m_TimingFramebuffer && width == m_TimingWidth && height == m_TimingHeight)
    {
        return true;
    }
    ReleaseTimingTarget();
    const GL& gl = m_Device.gl();
    gl.GenFramebuffers(1, &m_TimingFramebuffer);
    gl.GenRenderbuffers(1, &m_TimingColor);
    gl.GenRenderbuffers(1, &m_TimingDepth);
    gl.BindRenderbuffer(gl::RENDERBUFFER, m_TimingColor);
    gl.RenderbufferStorage(gl::RENDERBUFFER, gl::RGBA8, width, height);
    gl.BindRenderbuffer(gl::RENDERBUFFER, m_TimingDepth);
    gl.RenderbufferStorage(gl::RENDERBUFFER, gl::DEPTH_COMPONENT24, width, height);
    gl.BindFramebuffer(gl::FRAMEBUFFER, m_TimingFramebuffer);
    gl.FramebufferRenderbuffer(gl::FRAMEBUFFER, gl::COLOR_ATTACHMENT0, gl::RENDERBUFFER, m_TimingColor);
    gl.FramebufferRenderbuffer(gl::FRAMEBUFFER, gl::DEPTH_ATTACHMENT, gl::RENDERBUFFER, m_TimingDepth);
    if (gl.CheckFramebufferStatus(gl::FRAMEBUFFER) != gl::FRAMEBUFFER_COMPLETE)
    {
        ReleaseTimingTarget();
        return false;
    }
    m_TimingWidth = width;
    m_TimingHeight = height;
    return true;
}

void GLMesh3DBackend::ReleaseTimingTarget()
{
    const GL& gl = m_Device.gl();
    if (m_TimingFramebuffer)
    {
        gl.DeleteFramebuffers(1, &m_TimingFramebuffer);
        const GLuint renderbuffers[2] = { m_TimingColor, m_TimingDepth };
        gl.DeleteRenderbuffers(2, renderbuffers);
    }
    m_TimingFramebuffer = m_TimingColor = m_TimingDepth = 0;
    m_TimingWidth = m_TimingHeight = 0;
}

void GLMesh3DBackend::TimeDraw(int count, unsigned int indexType, const void* offset, uint16_t part, bool writesDepth,
                               bool ownShader)
{
    const GL& gl = m_Device.gl();
    // Where the draw went, to go back to.
    constexpr GLenum kFramebufferBinding = 0x8CA6;
    constexpr GLenum kViewport = 0x0BA2;
    GLint bound = 0;
    GLint view[4] = {};
    gl.GetIntegerv(kFramebufferBinding, &bound);
    gl.GetIntegerv(kViewport, view);
    if (view[2] <= 0 || view[3] <= 0 || !EnsureTimingTarget(view[2], view[3]))
    {
        gl.BindFramebuffer(gl::FRAMEBUFFER, static_cast<GLuint>(bound));
        return;
    }
    gl.BindFramebuffer(gl::FRAMEBUFFER, m_TimingFramebuffer);
    gl.Viewport(0, 0, view[2], view[3]);

    // Each time a picture of its own: cleared, the draw, and a pixel read
    // back, which waits until the GPU has drawn it all; and right beside it
    // the same without the draw, which comes off. The middle of five, so a
    // time the driver or the system took for something else (a program
    // made for this picture, another window drawn, the GPU's clock
    // changing) drops out.
    constexpr int kRepeats = 5;
    uint8_t pixel[4];
    const auto pass = [&](bool draw)
    {
        const auto start = std::chrono::steady_clock::now();
        gl.DepthMask(gl::kTrue);
        gl.Clear(gl::COLOR_BUFFER_BIT | gl::DEPTH_BUFFER_BIT);
        if (draw)
        {
            gl.DepthMask(writesDepth ? gl::kTrue : gl::kFalse);
            gl.DrawElements(gl::TRIANGLES, static_cast<GLsizei>(count), static_cast<GLenum>(indexType), offset);
        }
        gl.ReadPixels(0, 0, 1, 1, gl::RGBA, gl::UNSIGNED_BYTE, pixel);
        return std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - start).count();
    };
    // First what the frame queued before it, which the GPU does in order.
    pass(false);
    float took[kRepeats];
    for (float& ms : took)
    {
        const float empty = pass(false);
        ms = pass(true) - empty;
    }
    std::nth_element(took, took + kRepeats / 2, took + kRepeats);
    DrawTime time;
    time.object = m_DrawName;
    time.part = part;
    time.triangles = static_cast<uint32_t>(count / 3);
    time.ms = std::max(took[kRepeats / 2], 0.0f);
    time.mirror = m_Mirror;
    time.ownShader = ownShader;
    m_DrawTimes.draws.push_back(std::move(time));
    m_DrawTimes.repeats = kRepeats;

    gl.BindFramebuffer(gl::FRAMEBUFFER, static_cast<GLuint>(bound));
    gl.Viewport(view[0], view[1], view[2], view[3]);
    gl.DepthMask(writesDepth ? gl::kTrue : gl::kFalse);
}

void GLMesh3DBackend::EndFrame()
{
    if (m_TimeDraws)
    {
        m_TimeDraws = false;
        if (!m_DrawTimes.draws.empty())
        {
            NoteDrawTimes(std::move(m_DrawTimes));
            m_AutoTiming = false;
        }
        else if (m_AutoTiming)
        {
            // A frame is begun again after 2D drawn over its meshes; timed
            // there, nothing was drawn. The next one, then.
            RequestDrawTimes();
        }
        m_DrawTimes = DrawTimes{};
    }
    if (m_Ready && m_Drawn && m_Device.MakeCurrent())
    {
        // Programs still being made as the game starts left meshes out:
        // black rather than half a scene, until every one is made.
        const bool skipped = m_Device.TakeSkipped();
        if (skipped)
        {
            const GL& gl = m_Device.gl();
            if (m_Presenter)
            {
                m_Presenter->BindFrame(m_Width, m_Height);
            }
            else
            {
                gl.BindFramebuffer(gl::FRAMEBUFFER, m_Framebuffer);
                gl.Viewport(0, 0, m_Width, m_Height);
            }
            gl.Disable(gl::SCISSOR_TEST);
            gl.ClearColor(0.0f, 0.0f, 0.0f, m_Presenter ? 1.0f : 0.0f);
            gl.DepthMask(gl::kTrue);
            gl.Clear(gl::COLOR_BUFFER_BIT | gl::DEPTH_BUFFER_BIT);
        }
        m_Device.FrameDrawn(skipped);
        // A program for a weather to come, while this frame's are all made.
        m_Device.WarmOne();
        m_Program = nullptr;
    }
    if (m_Ready && m_Drawn && m_WantLastFrame && m_Device.MakeCurrent())
    {
        KeepLastFrame();
    }
    else if (m_Ready && m_Drawn && !m_WantLastFrame)
    {
        // Nothing read it: the next frame to has none to read. Only a batch
        // that drew: 2D between meshes splits a frame into batches, and an
        // empty one after the one that kept it dropped it every frame.
        m_LastFrameKept = false;
    }
    if (m_Stage && m_Device.MakeCurrent())
    {
        Stage(nullptr);
    }
    m_Stage = nullptr;
    // Drawn into the presenter's frame: nothing to bring back.
    if (!m_Ready || !m_Drawn || m_Presenter || m_MaxX < m_MinX)
    {
        m_Ready = false;
        return;
    }
    m_Ready = false;

    const GL& gl = m_Device.gl();
    const int32_t w = m_MaxX - m_MinX + 1;
    const int32_t h = m_MaxY - m_MinY + 1;
    m_Readback.resize(static_cast<size_t>(w) * h * 4);
    gl.PixelStorei(gl::PACK_ALIGNMENT, 4);
    {
        DekiGL::GpuStage stage(*m_Device.Context(), "3D readback");
        // GL counts rows from the bottom.
        gl.ReadPixels(m_MinX, m_Height - 1 - m_MaxY, w, h, gl::RGBA, gl::UNSIGNED_BYTE, m_Readback.data());
    }
    m_Device.CheckErrors("drawing meshes");

    switch (m_Format)
    {
        case Deki::ColorFormat::RGB565:
            Composite<Deki::ColorFormat::RGB565>(m_Readback.data(), m_Buffer, m_Width, m_MinX, m_MinY, m_MaxX, m_MaxY);
            break;
        case Deki::ColorFormat::RGB888:
            Composite<Deki::ColorFormat::RGB888>(m_Readback.data(), m_Buffer, m_Width, m_MinX, m_MinY, m_MaxX, m_MaxY);
            break;
        case Deki::ColorFormat::ARGB8888:
            Composite<Deki::ColorFormat::ARGB8888>(m_Readback.data(), m_Buffer, m_Width, m_MinX, m_MinY, m_MaxX,
                                                   m_MaxY);
            break;
        case Deki::ColorFormat::RGB565A8:
            Composite<Deki::ColorFormat::RGB565A8>(m_Readback.data(), m_Buffer, m_Width, m_MinX, m_MinY, m_MaxX,
                                                   m_MaxY);
            break;
    }
}

// ---------------------------------------------------------------------------
// The backends passes draw through (Mesh3DBackend.h). The device comes up
// with the first. When the program ends, or the editor unloads the package,
// whatever backends are left go before the device, and a pass destroying its
// own after that finds nothing to do.
// ---------------------------------------------------------------------------

namespace
{

std::unique_ptr<GLDevice> s_Device;
bool s_DeviceFailed = false;
std::vector<GLMesh3DBackend*> s_Backends;

struct Teardown
{
    ~Teardown()
    {
        for (GLMesh3DBackend* backend : s_Backends)
        {
            delete backend;
        }
        s_Backends.clear();
        s_Device.reset();
    }
};
Teardown s_Teardown;

}  // namespace

Mesh3DBackend* CreateGpuBackend()
{
    if (!s_Device && !s_DeviceFailed)
    {
        s_Device = GLDevice::Create();
        s_DeviceFailed = !s_Device;
    }
    if (!s_Device)
    {
        return nullptr;
    }
    GLMesh3DBackend* backend = new GLMesh3DBackend(*s_Device);
    s_Backends.push_back(backend);
    return backend;
}

void DestroyGpuBackend(Mesh3DBackend* backend)
{
    auto it = std::find(s_Backends.begin(), s_Backends.end(), backend);
    if (it != s_Backends.end())
    {
        s_Backends.erase(it);
        delete backend;
    }
}

const char* GpuBackendName()
{
#if defined(_WIN32)
    return "OpenGL 3.3";
#else
    return "OpenGL ES 3.0";
#endif
}

}  // namespace Deki3D

#endif  // DEKI_CAPABILITY_OPENGL

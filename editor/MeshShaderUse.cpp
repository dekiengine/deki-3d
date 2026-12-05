// Editor-only translation unit (a firmware build compiles nothing from it).
#ifdef DEKI_EDITOR

// The GPU meshes' shader use (deki-rendering's ShaderUses.h), and with no
// hooks the built-in program every material without a shader draws with
// (GLMesh3DBuiltinShader.inl, generated from this; see
// tests/GLBackendTests.cpp). The shading model, the texture kind and the
// alpha test are uniforms, so a batch of materials never switches programs.
//
// A file's hooks, each optional:
//   float3 Displace(float3 position, float3 normal)   moves a vertex; it can
//                                                     read the corner's
//                                                     colour (gCornerColour)
//   float4 Shade(Fragment f)                          colours a pixel; f is
//                                                     what the shading model
//                                                     would draw, and why
// and LightAt(position, normal), the scene's light at a world position,
// shadows and all, for a Shade that lights per pixel.
//
// Colours, light, normals and shares (0 to a few) are half: what OpenGL ES
// calls mediump, 16-bit on a GPU that has it, where it runs at twice the
// rate and holds twice as many values (a Mali's). Places, distances, uvs and
// time stay float: a half counts to about 3 digits, so a place 100 metres
// off would be 6 centimetres out. Fragment's fields are so, and a Shade that
// does its sums in half (half3, half(x)) gets the same.

#include "MeshShaderUse.h"

#include "deki-rendering/editor/ShaderUses.h"

namespace Deki3D
{

const char* const kMeshShaderHead = R"(
uniform float4x4 uMvp;
uniform float4x4 uModel;         // object to world
uniform float4x4 uNormalMatrix;  // rotation only, as in the software rasteriser
// The scene's light (Mesh3DBackend.h's Light3D): the ambient (from above and
// from below), and up to 8
// lights, each its position and kind (0 directional, 1 point, 2 spot), the
// way it travels and its range, its colour times its intensity, and a spot's
// cone (the cosines of its edge and of where it starts to fade).
uniform float3 uAmbient;
uniform float3 uAmbientGround;
uniform int uLightCount;
uniform float4 uLightPosition[8];
uniform float4 uLightDirection[8];
uniform float4 uLightColor[8];
uniform float4 uLightCone[8];    // z: the shadow map it casts into, 1 or 2, or 0
// The shadow maps (Mesh3DBackend.h's ShadowMap): world to each light's clip
// space, and each one's depth bias.
uniform float4x4 uShadowMatrix0;
uniform float4x4 uShadowMatrix1;
uniform float2 uShadowBias;
uniform int uShading;            // ShadingModel: 0 unlit, 1 vertex lit, 2 flat
uniform int uShadowMaps;         // how many shadow maps the lights cast into this frame, 0 for none; 3 for the sun's and its far map
uniform int uHasNormals;
uniform int uHasData;            // the mesh has bytes of its own (VertexLayout::dataOffset), written into the program
uniform int uAffine;             // texturing without perspective correction
uniform int uSnap;               // projected vertices on whole pixels
uniform float2 uViewport;
uniform float uTime;             // seconds, for a shader that moves
#ifdef DEKI_DISPLACE
// The corner Displace moves: its colour, as the mesh gives it. A mesh can
// carry numbers for it there, such as how far up a tree the corner is.
static float4 gCornerColour;
#endif
uniform float3 uParams;          // the component's shader parameters
uniform float4 uColor;           // the component's shader colour
uniform int uTexMode;            // 0 none, 1 colour texels, 2 coverage only (ALPHA8)
uniform int uAlphaTest;          // discard the texels the texture calls holes
uniform float4 uTint;
uniform float uOpacity;          // 1 solid; below 1, how much shows of a material laid over what is drawn already
uniform int uLaidOver;           // the material is laid over (uOpacity below 1), written into the program: Shade's alpha counts
uniform int uVariant;            // the material's own switch (Material3D::shaderVariant, 0 to 15), written into the program
uniform int uTextures;           // which of uTexture1 to uTexture6 the material gives: bit 0 uTexture1; bit 6 uTextureArray
// The scene's haze (Mesh3D.h's Haze3D): its colour away from the sun (rgb)
// and how much a unit of distance thickens it (a, 0 for none); its colour
// towards the sun; towards the sun; the eye, in the world; and whether the
// material takes it (0 for a sky).
uniform float4 uHaze;
uniform float3 uHazeSun;
uniform float3 uHazeToward;
uniform float3 uEye;
uniform int uHazed;
// The low fog in the haze (Haze3D's fogDensity, fogFloor, fogHeight): how
// much a unit of distance thickens it at its floor (0 for none), the floor's
// height in the world, and how far up it thins to a third.
uniform float3 uFog;
// The shade the scene's clouds cast (Mesh3D.h's CloudShade3D): whether there
// is one (written into the program), and its repeats a metre and offset.
uniform int uCloudShade;
// 1 in the program that draws a mesh into the mirror image (written into
// it): a shader can leave out there what a small image bent by ripples
// does not show.
uniform int uInMirror;
// 1 in the program that draws a mesh into a shadow map (written into it):
// only where it is counts there, not its colour.
uniform int uCasting;
uniform float3 uCloudPlace;
// How much of the directional lights' light a mesh that does not read the
// clouds' shade takes: what gets through the clouds all over, 1 without any.
uniform float uCloudThrough;
uniform float2 uShadowClouded;   // 1 for a shadow map whose light is directional, which the clouds hold back
// The frame before this one (uLastFrame): the world to its clip space, all
// zero while there is none.
uniform float4x4 uLastFrameAt;
// The weather on the surfaces (Mesh3D.h's Weather3D): written into the
// program, 0 for none, 1 wet, 2 with snow; how wet (x), how much snow lies
// (y), what a wet surface's light is multiplied by (z) and how much of a
// surface settled snow covers (w); and snow's white, lifted by as much as
// the wet darkens the light.
uniform int uWeathered;
// The frame's colour grade (Mesh3D.h's Grade3D): whether there is one
// (written into the program), and the grade worked out as far as it can be
// without the colour: what the colour is multiplied by (a), and what its
// grey, each channel's share (rgb), adds to that; uGradeLift is added last.
uniform int uGraded;
uniform float4 uGrade;
uniform float uGradeLift;
// How far the grade turns greens towards yellow (Grade3D::yellowing): the
// red taken that far towards the green, before the rest, which leaves greys
// as they are.
uniform float uGradeYellow;
// How lit meshes take a light as they turn from it (Grade3D::lightStep):
// 0 as the angle has it, 1 lit or in shade with a soft step between (Facing).
uniform float uLightStep;
// The height of the scene's water (MeshComponent's levelWater), in the
// world; far below everything in a scene without any.
uniform float uWaterLevel;
// The scene's wind (Mesh3D.h's Wind3D): which way it blows (xy, a unit x
// and z) and how far its air near the ground has moved, in metres (zw, 0 to
// Wind3D::kRepeat, 2048, as it starts again there). Roll gusts by zw, read
// from a pattern that repeats every 2048 metres: a wind that turns then
// changes only the way they go.
uniform float4 uWind;
// Where the reflection probe was taken from (xyz), and w 1 when there is
// one to read (ProbeAt).
uniform float4 uProbePlace;
uniform float4 uWeather;
uniform float3 uSnowWhite;

Texture2D uTexture;
SamplerState uTextureSampler;
Texture2D uShadowMap0;
SamplerComparisonState uShadowMap0Sampler;
Texture2D uShadowMap1;
SamplerComparisonState uShadowMap1Sampler;
// More images for a shader (Mesh3D.h's Material3D::shaderTextures), each
// with its own filter, mipmaps and wrapping.
Texture2D uTexture1;
SamplerState uTexture1Sampler;
Texture2D uTexture2;
SamplerState uTexture2Sampler;
Texture2D uTexture3;
SamplerState uTexture3Sampler;
Texture2D uTexture4;
SamplerState uTexture4Sampler;
Texture2D uTexture5;
SamplerState uTexture5Sampler;
Texture2D uTexture6;
SamplerState uTexture6Sampler;
// An array of images (Material3D::shaderArray), read by their number:
// uTextureArray.Sample(uTextureArraySampler, float3(uv, number)).
Texture2DArray uTextureArray;
// The clouds' shade, laid flat over the world: alpha how much of the
// directional lights' light gets through.
Texture2D uCloudShadeMap;
SamplerState uCloudShadeMapSampler;
// The frame before this one as the camera drew it, at half its size, kept
// only while a shader that reads it is drawn: for water that mirrors the
// scene, or glass that bends it (LastFrameAt).
Texture2D uLastFrame;
SamplerState uLastFrameSampler;
// The frame before's depth, at the frame's own size: how far off what was
// drawn at each place lay, as the depth buffer holds it (0 near, 1 far, and
// 1 where nothing was). Kept only while a shader that reads it is drawn:
// for water that reflects the screen, to leave out what stands in front of
// it (LastFrameDepthAt).
Texture2D uLastFrameDepth;
SamplerState uLastFrameDepthSampler;
// The scene as a level mirror shows it, at half the frame's size, drawn
// before the frame's meshes: for a mesh that is one (MeshComponent's
// mirrorsScene), such as water. Read with MirrorAt.
Texture2D uMirror;
SamplerState uMirrorSampler;
// The reflection probe: the scene round a place, five views of 256 pixels
// side by side (deki-3d's Mesh3DBackend::BeginProbeFace), drawn now and
// then for a mesh that asks for it (MeshComponent's wantsProbe). Read with
// ProbeAt.
Texture2D uProbe;
SamplerState uProbeSampler;
SamplerState uTextureArraySampler;

// Where the sun's near map gives way to its far one (uShadowMaps 3): over
// the last this share of it the two are blended, so no line shows.
static const float kFarShadowBlend = 0.08;

// Where `position`, world space, lies in shadow map `map`'s light's clip
// space (1 or 2). It changes evenly across a triangle, so a corner can work
// it out for its pixels: on a small GPU the multiply is half a shadow read.
float4 ShadowPlace(int map, float3 position)
{
    return mul(map == 1 ? uShadowMatrix0 : uShadowMatrix1, float4(position, 1.0));
}

// How much of shadow map `map`'s light (1 or 2) reaches the place `p` in it
// (ShadowPlace): 0 in its shadow, 1 in its light, between at a shadow's edge
// (the depth compare filtered over the four nearest texels). Outside the
// map, all of it. In `edge`, how far inside the map it is, 0 to 0.5 of it
// across; under 0 off it.
float ShadowIn(int map, float4 p, out float edge)
{
    edge = -1.0;
    if (p.w <= 0.0)
    {
        return 1.0;
    }
    const float3 ndc = p.xyz / p.w;
    const float2 uv = ndc.xy * 0.5 + 0.5;
    const float depth = ndc.z * 0.5 + 0.5 - (map == 1 ? uShadowBias.x : uShadowBias.y);
    edge = min(min(uv.x, uv.y), min(1.0 - uv.x, 1.0 - uv.y));
    if (edge < 0.0 || depth >= 1.0)
    {
        return 1.0;
    }
    return map == 1 ? uShadowMap0.SampleCmpLevelZero(uShadowMap0Sampler, uv, depth)
                    : uShadowMap1.SampleCmpLevelZero(uShadowMap1Sampler, uv, depth);
}

// How much of shadow map `map`'s light (1 or 2) reaches what lies at `place0`
// in map 1 and `place1` in map 2 (ShadowPlace). With the sun's far map
// (uShadowMaps 3), map 1 reads it past its own edge: a pixel reads one map,
// two only in the band where they blend.
float ShadowAt(int map, float4 place0, float4 place1)
{
    float edge;
    const float close = ShadowIn(map, map == 1 ? place0 : place1, edge);
    if (uShadowMaps == 3 && map == 1 && edge < kFarShadowBlend)
    {
        float farEdge;
        const float wide = ShadowIn(2, place1, farEdge);
        return lerp(wide, close, saturate(edge / kFarShadowBlend));
    }
    return close;
}

// ShadowAt for `position`, world space: its place in the far map worked out
// only in the band where it is read.
float ShadowAt(int map, float3 position)
{
    float edge;
    const float close = ShadowIn(map, ShadowPlace(map, position), edge);
    if (uShadowMaps == 3 && map == 1 && edge < kFarShadowBlend)
    {
        float farEdge;
        const float wide = ShadowIn(2, ShadowPlace(2, position), farEdge);
        return lerp(wide, close, saturate(edge / kFarShadowBlend));
    }
    return close;
}

// How much of the directional lights' light the clouds let through at
// `position`, world space: 1 without cloud shade (Mesh3DBackend.cpp's
// CloudShadeAt).
float CloudShadeAt(float3 position)
{
    if (uCloudShade == 0)
    {
        return 1.0;
    }
    return uCloudShadeMap.SampleLevel(uCloudShadeMapSampler, position.xz * uCloudPlace.x + uCloudPlace.yz, 0.0).a;
}

// The frame before this one where `at` was in it: a place in the world (w 1)
// or a way to look from the eye (w 0). In a, how far it can be trusted: 1 on
// the screen, fading to 0 at its edge, 0 off it and while there is no frame.
float4 LastFrameAt(float4 at)
{
    const float4 clip = mul(uLastFrameAt, at);
    if (clip.w <= 0.0)
    {
        return float4(0.0, 0.0, 0.0, 0.0);
    }
    const float2 screen = clip.xy / clip.w;
    const float2 inside = saturate((1.0 - abs(screen)) * 8.0);
    const float3 colour = uLastFrame.SampleLevel(uLastFrameSampler, screen * 0.5 + 0.5, 0.0).rgb;
    return float4(colour, inside.x * inside.y);
}

// The frame before's depth at `uv` (0 to 1 across its screen, as
// LastFrameAt reads it), and in `place.w` that of a place in the world
// there then (place: xyz, w 1): what was drawn there lay beyond the place
// when the first is the larger. Both as the depth buffer holds them.
float2 LastFrameDepthAt(float2 uv, float3 place)
{
    const float4 clip = mul(uLastFrameAt, float4(place, 1.0));
    const float placeDepth = clip.w > 0.0 ? clip.z / clip.w * 0.5 + 0.5 : 0.0;
    return float2(uLastFrameDepth.SampleLevel(uLastFrameDepthSampler, uv, 0.0).r, placeDepth);
}

// What the reflection probe saw looking `way` (any length) from where it was
// taken: rgb, and a 1 where there is a probe, 0 where none. Looking down,
// the nearest of the views round stands in: a probe has no view down.
float4 ProbeAt(float3 way)
{
    if (uProbePlace.w < 0.5)
    {
        return float4(0.0, 0.0, 0.0, 0.0);
    }
    const float3 d = normalize(way);
    const float3 a = abs(d);
    float3 ahead;
    float3 up = float3(0.0, 1.0, 0.0);
    float face;
    if (d.y > a.x && d.y > a.z)
    {
        ahead = float3(0.0, 1.0, 0.0);
        up = float3(0.0, 0.0, 1.0);
        face = 4.0;
    }
    else if (a.x > a.z)
    {
        ahead = float3(d.x > 0.0 ? 1.0 : -1.0, 0.0, 0.0);
        face = d.x > 0.0 ? 0.0 : 1.0;
    }
    else
    {
        ahead = float3(0.0, 0.0, d.z > 0.0 ? 1.0 : -1.0);
        face = d.z > 0.0 ? 2.0 : 3.0;
    }
    // As the face's camera saw it (LookAt: right = ahead x up).
    const float3 right = normalize(cross(ahead, up));
    const float3 trueUp = cross(right, ahead);
    const float along = max(dot(d, ahead), 1e-3);
    // Half a texel in from the face's edges, so its neighbours do not bleed.
    const float inset = 0.5 / 256.0;
    const float2 uv = clamp(float2(dot(d, right), dot(d, trueUp)) / along * 0.5 + 0.5, inset, 1.0 - inset);
    const float2 cell = float2(face - 3.0 * floor(face / 3.0), floor(face / 3.0));
    return float4(uProbe.SampleLevel(uProbeSampler, (cell + uv) / float2(3.0, 2.0), 0.0).rgb, 1.0);
}

// What a level mirror shows behind a pixel (Fragment.pixel): the scene's
// mirror image, read `bend` of the screen away from it, as a ripple bends
// the line of sight.
float3 MirrorAt(float2 pixel, float2 bend)
{
    return uMirror.SampleLevel(uMirrorSampler, pixel / uViewport + bend, 0.0).rgb;
}

// What the light on a lit surface is multiplied by in the weather: wet, it
// soaks up more of it and is darker. The same everywhere, so it is laid on
// the light, where it is worked out once a corner.
float WetDarkening()
{
    return uWeathered == 0 ? 1.0 : uWeather.z;
}

// How far snow settles on a surface facing `normal` (unit, world space):
// over 0 where it lies, up to about 60 degrees with a heavy fall, before
// the surface's own grain has its say (WeatheredAlbedo).
float SnowLevel(float3 normal)
{
    return uWeathered < 2 ? -8.0 : (normal.y - 1.0 + 0.5 * uWeather.y) * 8.0;
}

// The weather where a surface faces `normal` (unit, world space) at
// `position`: x its SnowLevel; y how much of the sky's light a wet surface
// mirrors there, more at a grazing angle (Fresnel), where it faces up and no
// snow lies. Worked out once a corner: the sheen is laid over with the haze,
// the snow level blended across (Fragment.weather).
float2 WeatherAt(float3 normal, float3 position)
{
    if (uWeathered == 0)
    {
        return float2(-8.0, 0.0);
    }
    // By how low the eye looks across level ground, not by this corner's
    // own normal: on a coarse mesh that showed its triangles.
    const float grazing = 1.0 - saturate(normalize(uEye - position).y);
    const float grazing2 = grazing * grazing;
    const float mirror = 0.04 + 0.96 * grazing2 * grazing2 * grazing;
    const float bare = 1.0 - saturate(uWeather.y * 3.0);
    return float2(SnowLevel(normal), mirror * 0.6 * uWeather.x * bare * saturate(normal.y * 2.0 - 0.6));
}

// WeatheredAlbedo for a shader that has the surface's grain at hand (0 to 1,
// half way plain): the fewest sums a pixel can pay for snow.
float3 SnowOn(float3 albedo, float level, float grain)
{
    if (uWeathered < 2)
    {
        return albedo;
    }
    return lerp(albedo, uSnowWhite, saturate(level + grain * 1.6 - 0.8) * uWeather.w);
}

// The colour `albedo` takes with snow settled as far as `level` says (a
// SnowLevel: Fragment.weather from the corners, or a shader's own from a
// finer normal): white where it lies, keeping a little of the surface's
// grain, and lying first where the surface is pale, so its edge follows the
// ground rather than the mesh. Lit by a light already darker where wet
// (WetDarkening), so snow's own white is lifted to make up for it.
float3 WeatheredAlbedo(float3 albedo, float level)
{
    if (uWeathered < 2)
    {
        return albedo;
    }
    return SnowOn(albedo, level, saturate(dot(albedo, float3(0.75, 1.5, 0.25))));
}

// How much of the haze lies between the eye and `position`, in the world, 0
// to 1: thicker with distance, and with the low fog, thicker near its floor.
float HazeAmount(float3 position)
{
    const float distance = length(position - uEye);
    float thick = uHaze.a * distance;
    if (uFog.x > 0.0)
    {
        // The fog's mean thickness along the line from the eye, worked out
        // whole: it thins by e every uFog.z up from its floor, and is as
        // thick as at the floor below it.
        const float up = 1.0 / max(uFog.z, 0.1);
        const float from = max(uEye.y - uFog.y, 0.0) * up;
        const float to = max(position.y - uFog.y, 0.0) * up;
        const float rise = to - from;
        const float mean = abs(rise) > 1e-3 ? (exp(-from) - exp(-to)) / rise : exp(-from);
        thick += uFog.x * mean * distance;
    }
    return 1.0 - exp(-thick);
}

// How much of a light a surface takes that faces it at `cosine`, the dot of
// its normal and the way to the light: 0 to 1, as the angle has it with
// uLightStep 0; with 1 lit or in shade, a soft step between them just past
// the edge, and a little of the angle kept on the lit side.
float Facing(float cosine)
{
    const float smooth = max(cosine, 0.0);
    return lerp(smooth, smoothstep(-0.14, 0.42, cosine) * 0.8 + smooth * 0.2, uLightStep);
}

half Facing(half cosine)
{
    const half smooth = max(cosine, half(0.0));
    return lerp(smooth, smoothstep(half(-0.14), half(0.42), cosine) * half(0.8) + smooth * half(0.2),
                half(uLightStep));
}

// The frame's colour grade over a pixel's colour, in a program made for one
// (uGraded): the last step of every mesh, the sky and the haze.
float3 Graded(float3 seen)
{
    seen.r = lerp(seen.r, seen.g, uGradeYellow);
    return seen * uGrade.a + (dot(seen, uGrade.rgb) + uGradeLift);
}

half3 Graded(half3 seen)
{
    seen.r = lerp(seen.r, seen.g, half(uGradeYellow));
    return seen * half(uGrade.a) + (dot(seen, half3(uGrade.rgb)) + half(uGradeLift));
}

// The same three in half, for a pixel's colour in half (Fragment).
half SnowLevel(half3 normal)
{
    return uWeathered < 2 ? half(-8.0) : (normal.y - half(1.0) + half(0.5 * uWeather.y)) * half(8.0);
}

half3 SnowOn(half3 albedo, half level, half grain)
{
    if (uWeathered < 2)
    {
        return albedo;
    }
    return lerp(albedo, half3(uSnowWhite), saturate(level + grain * half(1.6) - half(0.8)) * half(uWeather.w));
}

half3 WeatheredAlbedo(half3 albedo, half level)
{
    if (uWeathered < 2)
    {
        return albedo;
    }
    return SnowOn(albedo, level, saturate(dot(albedo, half3(half(0.75), half(1.5), half(0.25)))));
}

// The light reaching a surface at `position` facing `normal` (unit), world
// space, before shadows and the clouds' shade: the ambient, plus each light
// by how near it is and how much the surface faces it (Mesh3DBackend.cpp's
// LightAt). In `open` what nothing can hold back; in `sun` the directional
// lights that cast no shadows, which the clouds' shade holds back
// (CloudShadeAt); in `shaded0` and `shaded1` what maps 1 and 2 can, and the
// clouds' shade where the map's light is directional (ShadowsAtUnder).
void LightPieces(float3 position, float3 normal, out float3 open, out float3 sun, out float3 shaded0,
                 out float3 shaded1)
{
    open = lerp(uAmbientGround, uAmbient, normal.y * 0.5 + 0.5);
    sun = float3(0.0, 0.0, 0.0);
    shaded0 = float3(0.0, 0.0, 0.0);
    shaded1 = float3(0.0, 0.0, 0.0);
    for (int i = 0; i < uLightCount; i++)
    {
        const float4 at = uLightPosition[i];
        const float3 travels = uLightDirection[i].xyz;
        float3 toward = -travels;
        float share = uCloudThrough;
        if (at.w > 0.5)
        {
            share = 1.0;
            toward = at.xyz - position;
            const float range = uLightDirection[i].w;
            const float d2 = dot(toward, toward);
            const float t = 1.0 - d2 / (range * range);
            if (t <= 0.0)
            {
                continue;
            }
            share = t * t;
            if (d2 > 0.0)
            {
                toward *= rsqrt(d2);
            }
            if (at.w > 1.5)
            {
                const float4 cone = uLightCone[i];
                const float s = saturate((-dot(toward, travels) - cone.x) / (cone.y - cone.x));
                share *= s * s * (3.0 - 2.0 * s);
            }
        }
        const float3 light = uLightColor[i].rgb * (Facing(dot(normal, toward)) * share);
        // Only with that many shadow maps (uShadowMaps is written into the
        // program): a material no shadow falls on then has all its light
        // in `open`, and a pixel of it reads one light, not four. Map 2 is a
        // light's only with two (uShadowMaps 2); with 3 it is the sun's far
        // map, which ShadowAt reads for map 1.
        const float map = uLightCone[i].z;
        if (uShadowMaps == 2 && map > 1.5)
        {
            shaded1 += light;
        }
        else if (uShadowMaps > 0 && map > 0.5)
        {
            shaded0 += light;
        }
        else if (uCloudShade != 0 && at.w < 0.5)
        {
            sun += light;
        }
        else
        {
            open += light;
        }
    }
}

// The light reaching a surface at `position` facing `normal` (unit), world
// space, before shadows (LightPieces): in `open` what no shadow map can
// block, the clouds' shade taken in; in `shaded0` and `shaded1` what maps 1
// and 2 can (Shadowed).
void LightParts(float3 position, float3 normal, out float3 open, out float3 shaded0, out float3 shaded1)
{
    float3 sun;
    LightPieces(position, normal, open, sun, shaded0, shaded1);
    open += sun * CloudShadeAt(position);
}

// How much of shadow map 1's and 2's light reaches `position`, for each
// whose light falls here at all, with `clouds` of it where the map's light is
// directional (CloudShadeAt); 1 for one whose light does not. With no
// shadow maps (uShadowMaps written into the program as 0), none of this is
// in it: on a small GPU the shadow reads cost registers even when untaken.
float2 ShadowsAtUnder(float clouds, float3 shaded0, float3 shaded1, float3 position)
{
    float2 reach = float2(1.0, 1.0);
    if (uShadowMaps > 0 && any(shaded0 > 0.0))
    {
        reach.x = ShadowAt(1, position);
    }
    if (uShadowMaps == 2 && any(shaded1 > 0.0))
    {
        reach.y = ShadowAt(2, position);
    }
    // The clouds' shade, on a map whose light is directional.
    return reach * lerp(float2(1.0, 1.0), float2(clouds, clouds), uShadowClouded);
}

// ShadowsAtUnder for what lies at `place0` in map 1 and `place1` in map 2
// (ShadowPlace), worked out at the corners.
float2 ShadowsAtUnder(float clouds, float3 shaded0, float3 shaded1, float4 place0, float4 place1)
{
    float2 reach = float2(1.0, 1.0);
    if (uShadowMaps > 0 && any(shaded0 > 0.0))
    {
        reach.x = ShadowAt(1, place0, place1);
    }
    if (uShadowMaps == 2 && any(shaded1 > 0.0))
    {
        reach.y = ShadowAt(2, place0, place1);
    }
    return reach * lerp(float2(1.0, 1.0), float2(clouds, clouds), uShadowClouded);
}

// ShadowsAtUnder, the clouds' shade read at `position`.
float2 ShadowsAt(float3 shaded0, float3 shaded1, float3 position)
{
    return ShadowsAtUnder(CloudShadeAt(position), shaded0, shaded1, position);
}

// The parts put together, through the shadow maps at `position`: at most
// twice a colour.
float3 Shadowed(float3 open, float3 shaded0, float3 shaded1, float3 position)
{
    const float2 reach = ShadowsAt(shaded0, shaded1, position);
    return min(open + shaded0 * reach.x + shaded1 * reach.y, 2.0);
}

// The light reaching a surface at `position` facing `normal`, shadows and all.
float3 LightAt(float3 position, float3 normal)
{
    float3 open, shaded0, shaded1;
    LightParts(position, normal, open, shaded0, shaded1);
    return Shadowed(open, shaded0, shaded1, position);
}

// What a shader's Shade() is given for each pixel: colours, light and
// shares in half, places in float.
struct Fragment
{
    half4 base;       // what the shading model draws: albedo times the light
    // Before the light: the texel, or vertex colour times tint. Its alpha
    // is how much of the mesh is there: the texel's, and without a texture
    // the corners' own.
    half4 albedo;
    float2 uv;
    half3 normal;     // world space: the vertex normal, or the face's when flat
    half3 light;      // the shading model's light per channel, 0 to 2 (1 the colour as it is)
    // Vertex lit: how much of shadow map 1's and 2's light reaches this pixel
    // (uLightCone's z says which light casts into which), the clouds' shade
    // in for a directional light's, 1 where none is blocked. A Shade that lights a light again per pixel shadows it with
    // this, rather than reading the map a second time. 1 lit any other way.
    half2 shadow;
    float3 position;  // world space
    float2 pixel;     // window position, bottom left (0, 0)
    // How much of the directional lights' light the clouds let through here
    // (CloudShadeAt): 1 without cloud shade. `light` has it in.
    half clouds;
    // How much snow lies here (WeatherAt): a Shade lays it on its colour with
    // WeatheredAlbedo; `base` and `albedo` are without it. `light` is already
    // darker where wet, and the wet sheen is laid over with the haze.
    half weather;
    // The mesh's own eight bytes (VertexLayout::dataOffset), each 0 to 1,
    // blended between its corners: a terrain's layers, say. 0 for a mesh
    // without them.
    half4 data0;
    half4 data1;
};
)";

const char* const kMeshShaderTail = R"(
struct VertexIn
{
    [[vk::location(0)]] float3 position : POSITION;
    [[vk::location(1)]] float3 normal : NORMAL;
    [[vk::location(2)]] float2 uv : TEXCOORD0;
    [[vk::location(3)]] float4 color : COLOR0;
    [[vk::location(4)]] float4 data0 : COLOR1;
    [[vk::location(5)]] float4 data1 : COLOR2;
};

// What a corner hands its pixels: places in float, colours, light and
// shares in half, which a GPU with 16-bit arithmetic also blends across a
// triangle at twice the rate.
struct Varyings
{
    float4 clip : SV_Position;
    [[vk::location(0)]] half4 color : COLOR0;
    [[vk::location(1)]] half3 light : TEXCOORD0;
    // The uv times w (xy), and w (z): 1 but for affine texturing.
    [[vk::location(2)]] float3 uvw : TEXCOORD1;
    [[vk::location(3)]] float3 position : TEXCOORD2;  // world space
    [[vk::location(4)]] half3 normal : TEXCOORD3;
    // A vertex lit mesh's light from each shadow map's light, shadowed per
    // pixel; `light` holds the rest.
    [[vk::location(5)]] half3 shaded0 : TEXCOORD4;
    [[vk::location(6)]] half3 shaded1 : TEXCOORD5;
    // The haze between the eye and the vertex: its colour times how much of
    // it there is (rgb), and how much (a).
    [[vk::location(7)]] half4 haze : TEXCOORD6;
    // A vertex lit mesh's light from the directional lights that cast no
    // shadows, held back per pixel by the clouds' shade (rgb), and how much
    // snow lies at the corners (a, WeatherAt).
    [[vk::location(8)]] half4 sun : TEXCOORD7;
    // The mesh's own bytes, 0 where it has none (uHasData).
    [[vk::location(9)]] half4 data0 : TEXCOORD8;
    [[vk::location(10)]] half4 data1 : TEXCOORD9;
    // Where the corner lies in shadow maps 1 and 2 (ShadowPlace), for a lit
    // mesh in a program that reads them.
    [[vk::location(11)]] float4 shadow0 : TEXCOORD10;
    [[vk::location(12)]] float4 shadow1 : TEXCOORD11;
};

Varyings VertexMain(VertexIn v)
{
    float3 position = v.position;
#ifdef DEKI_DISPLACE
    gCornerColour = v.color;
    position = Displace(v.position, v.normal);
#endif
    float4 clip = mul(uMvp, float4(position, 1.0));
    if (uSnap != 0 && clip.w > 0.0)
    {
        float2 pixel = floor((clip.xy / clip.w * 0.5 + 0.5) * uViewport + 0.5);
        clip.xy = (pixel / uViewport * 2.0 - 1.0) * clip.w;
    }

    Varyings o;
    o.clip = clip;
    o.color = half4(v.color);
    o.data0 = uHasData != 0 ? half4(v.data0) : half4(0.0h, 0.0h, 0.0h, 0.0h);
    o.data1 = uHasData != 0 ? half4(v.data1) : half4(0.0h, 0.0h, 0.0h, 0.0h);
    const float3 normal = mul((float3x3)uNormalMatrix, v.normal);
    o.normal = half3(normal);
    o.position = mul(uModel, float4(position, 1.0)).xyz;
    float3 light = float3(1.0, 1.0, 1.0);
    float3 sun = float3(0.0, 0.0, 0.0);
    float3 shaded0 = float3(0.0, 0.0, 0.0);
    float3 shaded1 = float3(0.0, 0.0, 0.0);
    float weather = -8.0;
    float sheen = 0.0;
    if (uWeathered != 0 && uShading != 0)
    {
        const float normalLen = length(normal);
        const float2 here = WeatherAt(normalLen > 0.0 ? normal / normalLen : float3(0.0, 1.0, 0.0), o.position);
        weather = here.x;
        sheen = here.y;
    }
    if (uShading == 1 && uHasNormals != 0)
    {
        float3 n = normal;
        float len = length(n);
        if (len > 0.0)
        {
            n /= len;
        }
        LightPieces(o.position, n, light, sun, shaded0, shaded1);
        // Wet, a surface soaks up more of the light.
        const float dark = WetDarkening();
        light *= dark;
        sun *= dark;
        shaded0 *= dark;
        shaded1 *= dark;
    }
    o.light = half3(light);
    o.sun = half4(half3(sun), half(weather));
    o.shaded0 = half3(shaded0);
    o.shaded1 = half3(shaded1);
    o.shadow0 = float4(0.0, 0.0, 0.0, 1.0);
    o.shadow1 = float4(0.0, 0.0, 0.0, 1.0);
    if (uShading != 0 && uShadowMaps > 0)
    {
        o.shadow0 = ShadowPlace(1, o.position);
    }
    if (uShading != 0 && uShadowMaps > 1)
    {
        o.shadow1 = ShadowPlace(2, o.position);
    }

    // The haze: thicker with distance, and near the low fog's floor,
    // leaning to its sun colour round the sun. Per vertex, so a pixel pays
    // one blend.
    float4 haze = float4(0.0, 0.0, 0.0, 0.0);
    if (uHazed != 0 && (uHaze.a > 0.0 || uFog.x > 0.0))
    {
        const float3 sight = o.position - uEye;
        const float distance = length(sight);
        const float amount = HazeAmount(o.position);
        float sunward = saturate(dot(sight, uHazeToward) / max(distance, 1e-6));
        sunward *= sunward;
        sunward *= sunward;
        haze = float4(lerp(uHaze.rgb, uHazeSun, sunward) * amount, amount);
    }
    // A wet surface's sheen, laid over with the haze: a pixel pays nothing
    // more for it.
    haze.rgb += uAmbient * (sheen * (1.0 - haze.a));
    o.haze = half4(haze);

    // Affine texturing: interpolating uv*w and w perspective-correctly, then
    // dividing, leaves uv interpolated linearly across the screen.
    const float w = uAffine != 0 ? clip.w : 1.0;
    o.uvw = float3(v.uv * w, w);
    return o;
}

float4 FragmentMain(Varyings i, bool frontFacing : SV_IsFrontFace) : SV_Target0
{
    half4 colour = i.color * half4(uTint);
    // How much of the mesh is there: a texture's alpha, and without a
    // texture the corners' own (uTexMode is written into the program).
    half coverage = uTexMode == 0 ? colour.a : half(1.0);
    // Divided only in a program made for affine texturing (uAffine is
    // written into it): any other reads the uv alone.
    float2 uv = i.uvw.xy;
    if (uAffine != 0)
    {
        uv /= i.uvw.z;
    }
    if (uTexMode != 0)
    {
        const half4 texel = half4(uTexture.Sample(uTextureSampler, uv));
        coverage = texel.a;
        if (uTexMode != 2)
        {
            // The texel alone, as the software rasteriser draws it: vertex
            // colour and tint colour only untextured and coverage-only meshes.
            colour = half4(texel.rgb, half(1.0));
        }
    }
#ifdef DEKI_ALPHA_TEST
    // Only in "mesh-cutout": a discard anywhere in a program, taken or not,
    // stops a tiled GPU from skipping the pixels its meshes hide.
    if (uAlphaTest != 0 && coverage < 0.5)
    {
        discard;
    }
#endif

    // The face normal, from screen-space derivatives: they face the viewer,
    // and a back face's normal does not. Worked out only where it is used, a
    // flat mesh and one without normals of its own: on a small GPU it costs
    // a good part of a pixel.
    float3 face = float3(0.0, 0.0, 1.0);
    if (uShading == 2 || uHasNormals == 0)
    {
        face = cross(ddx(i.position), ddy(i.position));
        const float faceLen = length(face);
        face = faceLen > 0.0 ? face / faceLen : float3(0.0, 0.0, 1.0);
        if (!frontFacing)
        {
            face = -face;
        }
    }

    half3 light = i.light;
    half2 shadow = half2(1.0h, 1.0h);
    // The clouds' shade, read for each pixel: across a large triangle its
    // corners' would smear it.
    half clouds = half(1.0);
    if (uShading != 0)
    {
        clouds = half(CloudShadeAt(i.position));
    }
    if (uShading == 0)
    {
        light = half3(1.0h, 1.0h, 1.0h);
    }
    else if (uShading == 2)
    {
        // Per pixel, from its face.
        float3 open, sun, shaded0, shaded1;
        LightPieces(i.position, face, open, sun, shaded0, shaded1);
        const half2 reach = half2(ShadowsAtUnder(clouds, shaded0, shaded1, i.shadow0, i.shadow1));
        light = min(half3(open) + half3(sun) * clouds + half3(shaded0) * reach.x + half3(shaded1) * reach.y,
                    half(2.0));
    }
    else if (uShading == 1)
    {
        // Each part only in a program that has it (LightPieces): what a
        // pixel reads from its corners is a good part of a light one's cost
        // on a small GPU.
        if (uCloudShade != 0)
        {
            light += i.sun.rgb * clouds;
        }
        if (uShadowMaps > 0)
        {
            shadow = half2(ShadowsAtUnder(clouds, i.shaded0, i.shaded1, i.shadow0, i.shadow1));
            light += i.shaded0 * shadow.x;
        }
        if (uShadowMaps == 2)
        {
            light += i.shaded1 * shadow.y;
        }
        light = min(light, half(2.0));
    }
    // The weather on a lit surface: snow from the corners, the light already
    // darker where wet and the sheen in the haze; for a flat face, all from
    // the face, here. A shader with a Shade of
    // its own lays the snow on its own colour (WeatheredAlbedo), so it is
    // not paid for twice: f.base and f.albedo are without it.
    half3 sheen = half3(0.0h, 0.0h, 0.0h);
    half weather = i.sun.a;
    if (uWeathered != 0 && uShading != 0)
    {
        if (uShading == 2 || uHasNormals == 0)
        {
            const float2 here = WeatherAt(face, i.position);
            weather = half(here.x);
            sheen = half3(uAmbient * here.y);
            light *= half(WetDarkening());
        }
#ifndef DEKI_SHADE
        colour.rgb = WeatheredAlbedo(colour.rgb, weather);
#endif
    }
    const half4 base = half4(colour.rgb * light + sheen, half(1.0));

#ifdef DEKI_SHADE
    Fragment f;
    f.base = base;
    f.albedo = half4(colour.rgb, coverage);
    f.uv = uv;
    const half vertexLen = length(i.normal);
    f.normal = (uShading == 2 || uHasNormals == 0 || vertexLen == half(0.0)) ? half3(face) : i.normal / vertexLen;
    // `face` is (0, 0, 1) where a mesh with normals has a corner without one.
    f.light = light;
    f.shadow = shadow;
    f.position = i.position;
    f.pixel = i.clip.xy;
    f.clouds = clouds;
    f.weather = weather;
    f.data0 = i.data0;
    f.data1 = i.data1;
    const half4 shadedShows = half4(Shade(f));
    const half3 shaded = shadedShows.rgb;
    // A material laid over what is drawn already shows as much of each
    // pixel as Shade's alpha says, times its opacity: a soft round flake, a
    // streak fading at its ends. A solid one ignores it.
    // Only in a program made for one: in a solid one the alpha would hold a
    // register for nothing, which on a small GPU can halve a heavy shader's
    // speed.
    const half shows = uLaidOver != 0 ? saturate(shadedShows.a) : half(1.0);
#else
    const half3 shaded = base.rgb;
    // Without a Shade, a material laid over shows as much of each pixel as
    // there is of the mesh there: its texture's alpha, or its corners'.
    const half shows = uLaidOver != 0 ? coverage : half(1.0);
#endif
    // The haze over it; solid unless the material is laid over what is
    // drawn already, its colour then already multiplied by how much shows.
    const half opacity = half(uOpacity) * shows;
    half3 seen = shaded * (half(1.0) - i.haze.a) + i.haze.rgb;
    // The frame's colour grade, last of all, so it is the same over every
    // mesh, the sky and the haze.
    if (uGraded != 0)
    {
        seen = Graded(seen);
    }
    return float4(seen * opacity, opacity);
}
)";

const char* MeshShaderHead()
{
    return kMeshShaderHead;
}

DekiRendering::ShaderUse MeshShaderUse()
{
    DekiRendering::ShaderUse use;
    use.name = "mesh";
    use.hooks = { { "Displace", "DEKI_DISPLACE", false }, { "Shade", "DEKI_SHADE", false } };
    use.head = kMeshShaderHead;
    use.tail = kMeshShaderTail;
    return use;
}

DekiRendering::ShaderUse MeshCutoutShaderUse()
{
    DekiRendering::ShaderUse use = MeshShaderUse();
    use.name = "mesh-cutout";
    use.defines = { "DEKI_ALPHA_TEST" };
    return use;
}

namespace
{
struct MeshShaderUseRegistrar
{
    MeshShaderUseRegistrar()
    {
        DekiRendering::RegisterShaderUse(MeshShaderUse());
        DekiRendering::RegisterShaderUse(MeshCutoutShaderUse());
    }
};
MeshShaderUseRegistrar s_MeshShaderUseRegistrar;
}  // namespace

}  // namespace Deki3D

#endif  // DEKI_EDITOR

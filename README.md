# deki-3d

> **Experimental.** Published so it can be tried and talked about, not because
> it is settled. The component properties, the compiled mesh format and the
> render pass hooks may all change without a migration path. It runs on the
> desktop, on a T-Deck (ESP32-S3) and on a Miyoo Mini. Pin a version if you
> depend on it.

Software-rasterised 3D for the Deki engine.

Geometry is drawn by a render pass, not by a replacement renderer, so a 3D
scene and a 2D interface share one framebuffer and one sort order. The
rasteriser bins triangles into tiles and keeps a depth buffer for one tile at
a time: 2 KB at a 32-pixel tile, rather than the 150 KB a full-screen depth
buffer would cost at 320x240.

Per-vertex work is float, per-pixel work is fixed point. On a part with no
hardware FPU that means emulation is only paid at vertex rate.

## Components

- `MeshComponent` draws an imported mesh, or a built-in primitive while no
  mesh asset is assigned. The object's transform places it.
- The scene camera (`DekiRendering::CameraComponent`) draws meshes when its
  Projection is Perspective; its field of view and clip planes live there.
  With an orthographic camera, meshes are not drawn.
- `Mesh3DSettings` sets how the pass draws: the renderer, tile size, the retro
  switches and the fill threads. Put one anywhere in the scene; without one the
  pass uses its declared defaults.
- The scene's `DekiRendering::Light` components light the meshes (below,
  "Lights"). A scene with none draws its lit meshes unlit, and says so.
- `ImpostorComponent` beside a `MeshComponent` draws the mesh as one flat
  picture of it while it is small on the screen (below, "Impostors").
- A component deriving from `MeshSourceComponent` makes a mesh in code, and
  the `MeshComponent` on the same object draws it. The pass tells it how many
  pixels across the mesh is, so it can give a cheaper one for a small one,
  and where the camera is in the mesh's own space and what the view takes in
  (`ProvideMeshSeen`, a `MeshView`), so a mesh in parts can draw each at its
  own detail and leave out those off the screen. While shadows are drawn the
  view is the light's, the detail still the camera's.
- A second mesh can be laid over a Mesh's: a `MeshSourceComponent` gives one
  with `ProvideLaidOver`, and any other component beside the Mesh as a
  `MeshLaidOverComponent`. It is drawn after the solid meshes and the
  ground, in materials of its own. A material that draws a solid's own
  triangles again says so with `Material3D::coat`, and is drawn a hair
  nearer the eye so the two do not flicker: the foot of a rock drawn a
  second time as the ground it stands in (deki-placement's Ground Blend).

## Lights

Lit meshes (VertexLit, Flat) are lit by the scene's Lights: the ambient, and
up to 8 directional, point and spot lights, the strongest if there are more
(the ones left out are named once). A surface takes each light by how near
it is and how much it faces it, in colour, up to twice its own. A spot faces
along its object's X axis, as in 2D.

- The software rasteriser lights each vertex (a flat face at its middle) by
  the 4 lights that reach the mesh most, and a triangle by its first vertex.
- The GPU lights each vertex the same way and blends across the triangle.
- Shadows, GPU only: a directional or spot light with Cast Shadows, at most
  two in a frame, casts the shadows of every mesh with `castShadows` on (the
  default). Each light's shadow map is drawn before the frame's meshes, with
  each mesh's own shader, so a `Displace()` or a texture's holes shape its
  shadow too; a lookup compares depth over the four nearest texels, for a
  softened edge. The software rasteriser, and so a board, draws the light
  without shadows, and says so; point lights cast none yet.
- Haze, GPU only: a backdrop such as deki-sky's Sky gives the scene its haze
  (`MeshSourceComponent::ProvideHaze`, `Haze3D`), and far meshes fade into
  the sky's colour at the horizon, warmer towards the sun. It is worked out
  at each corner and laid over each pixel with one blend, the meshes' own
  shaders included; a material with `hazed` off (the sky) keeps its colour.

A scene saved with Mesh3DSettings' old light (`lightYaw`, `lightPitch`,
`ambient`) opens with two Lights in its place on the same object, an Ambient
one and a Directional one, that light it exactly as before.

## Impostors

A forest of trees a long way off is thousands of triangles nobody can tell
apart. An **Impostor** on an object with a Mesh draws the mesh as one flat
card instead, from pictures of it, while it is fewer than **Pixels** across
on the screen.

The editor takes the pictures by itself: it pictures what the object's Mesh
draws, a model or a mesh made in code, from 64 directions all round it and
above, and saves them as an `.impostor` file in `assets/impostors`. It does
this when an Impostor has no pictures, and again whenever the mesh, its tint
or the settings below change, once the mesh has stayed the same for a second
(a tree being shaped is not baked at every step). Objects with the same mesh
share one set of pictures. **Bake** in the Impostor's Inspector bakes at
once, and so does the `bake_impostor` tool:

```
DekiEditor <project> --tool bake_impostor --args '{"object_id": 10}'
```

A file's name ends in a stamp of the mesh it shows, so pictures of a changed
mesh never overwrite pictures other objects still show. The files of meshes
nothing shows any more stay in the project until you delete them.

**Frames** and **Picture Size** on the
component say how many pictures and how large; eight 128-pixel pictures to a
side is 8 MB in memory; a tall or wide object's pictures are half as wide
or half as tall, and take half that.

Each picture is taken twice: of the mesh's colours, and of which way its
surface faces. On the GPU every pixel of the card is lit from the second, by
the scene's lights, so a picture is lit as its mesh is, whatever the light
and however the object is turned. A little above its size the picture comes
in over the mesh, more of it the smaller the mesh is, so the one gives way to
the other with nothing seen to change. The software rasteriser draws the
colours alone, lights the card as a whole, and changes at once.

Each picture also keeps how near its surface is. On the GPU the card is made,
pixel by pixel, of the three pictures round the line of sight, each moved by
that depth to where its surface is seen from here, so going round an object
one picture turns into the next. The software rasteriser shows the nearest
picture alone.

## Models

Drop a `.obj`, `.gltf` or `.glb` into the project. The editor compiles it to a flat binary in the
asset cache and a `MeshComponent` can then point at it. The `mtllib` it names
is read too: each material's `map_Kd` becomes its texture, and a `map_d`
beside it the texture's cutout. Faces may be polygons, indices may be
negative, `usemtl` starts a submesh, paths may use either slash, and normals
are generated when the file has none.

A mesh of any size compiles. Its indices are 16-bit while it has at most
65535 vertices and 32-bit past that, so only a big mesh pays for the larger;
both renderers draw either.

### Each platform gets its own build

The model keeps everything; each platform's build of it keeps what that
platform can use. The Model inspector shows what the editor's build holds,
then the Targets cards, Default for every platform and one per platform the
project can build for, which may differ from it:

- **Detail**: the share of the triangles kept (All, 75% down to 1%). The
  mesh is reduced by collapsing the edges that change its shape least; its
  seams, open edges and material borders stay where they are, so a model of
  many pieces may keep more than asked, and the build says how many.

It is kept in the model's `.data` (`settings.model`).

A model's textures are images of the project, and each is stored and drawn
as its image's own settings say, per platform, in the image's inspector:
**Format**, **Max Size** (the stored sides are the largest powers of two
within it) and **Filter** (Point, Bilinear or Trilinear; a platform without a
GPU draws Point). Select several images in the Asset Browser to set them
together. A change to an image, or to its settings, rebuilds the models that
use it.

The editor's own build follows the active platform, so the viewport shows
what that platform gets.

A board build checks that each model fits: a mesh needs its vertices,
indices and textures in the board's external memory, and one that needs more
than the board has stops the build, naming the model, what it needs and what
the board has. A board that declares no memory is said to be unchecked.

### Drawing in software

A board without OpenGL draws meshes with the software rasteriser. It collects
the frame's triangles, bins them into tiles (32x32 on a microcontroller,
below) and fills tile by tile; past
`RasterConfig::batchTriangles` it fills what it has and starts again against a
depth buffer for the whole screen, so a mesh of any size draws in fixed
memory, in PSRAM where the board has it. Parts of a mesh out of view are
skipped, triangles facing away are dropped before they are lit, and each
vertex is transformed once per part. Set the scene's 3D Settings
`fillThreads` to 2 on a dual-core board to draw on both cores.

Sponza at Detail 10% (82k triangles) draws at about 1 frame a second on a
LilyGO T-Deck; `RasterStats` says where the time goes.

The pixels are filled by a loop chosen per triangle. An RGB565 framebuffer (a
board's) with a flat colour, a palette or an RGB565 texture, and an ARGB8888
one (a handheld's, a desktop's) with a flat colour or an RGB565, RGB888 or
RGBA8888 texture, have loops of their own, with the shading, cutout and depth
test picked once per triangle; any other pair takes a generic loop through
8-bit channels. The pixels are the same either way, which the tests check.
On a desktop the ARGB8888 loop fills a 640x480 frame of lit cubes in about a
quarter less time textured, and about half untextured
(`RasterSpans.DISABLED_Argb8888FillSpeed` measures it).

## Seeing it in the editor

The editor's viewport has its own camera with no 3D settings, so the pass
borrows the lens of the scene's perspective camera. The preview looks straight
down -Z, pulled back so the plane at z = 0 covers what the viewport shows in
2D. An object at z = 0 is the same size as 2D content of the same size, and
zooming scales both. Anything further back is smaller.

## Threads

`Mesh3DSettings.fillThreads` splits the drawing across cores on a device or
simulator build. Tiles are independent, so the fill needs no coordination. A
part of a mesh with a few hundred triangles or more also has its geometry
(transform, lighting, clipping, projection) shared out in blocks, each thread
writing its triangles into its own memory, which the calling thread then bins
in their original order. The output is identical whatever the count; only the
speed changes. The editor always previews with one thread,
because it loads packages as unloadable DLLs and joining a thread while one
unloads deadlocks the Windows loader.

## Tiles

The software rasteriser's tile size is the platform's unless the scene fixes
one (`Mesh3DSettings.tiles`, Platform or Fixed). A platform sets its own with
a define in its platform file, `"defines": ["DEKI_3D_TILE_SIZE=64"]`, and one
that names none gets 32, whose depth buffer (2 KB a thread) a microcontroller
keeps in its internal RAM. The Miyoo Mini's file names 64, which beat 32 there
(a 6k-triangle scene from 52.8 to 56.6 frames a second in RGB565, 58.0 to
59.7 in ARGB8888), and the desktop build's 128; the editor previews at
128. The inspector shows what each of the project's targets uses. The picture
is the same at any size; only the speed changes.

A scene saved before had one size for every platform, saved as 32 unless
changed: with 32 it now takes the platform's, as a new scene does, and with
any other size it keeps it, Fixed.

## The retro switches

`perspectiveCorrect` off gives you PlayStation-era texture warping,
`vertexSnap` gives you its vertex jitter. Both are there for the look: correct
texturing divides once per span rather than per pixel, so affine only buys
about a tenth.

## On the GPU

Where the platform provides `opengl`, the same meshes draw on the GPU (OpenGL
ES 3.0, or desktop OpenGL 3.3 on Windows): the same picture, many times
faster, and nothing to install. The backend (`GLMesh3DBackend`) is compiled
only there (`DEKI_CAPABILITY_OPENGL`); a board without a GPU builds the
software rasteriser alone. The pass talks to either through `Mesh3DBackend`.

> **Experimental.** Run in the editor and a desktop build on Windows
> (desktop OpenGL 3.3); its tests compare it with the software rasteriser
> picture for picture. Not yet run on a handheld.

### How it fits

The 2D content and the meshes share one sort order, as with the software
rasteriser, and the scene format is unchanged. How the meshes reach the
screen depends on the display:

- **Into the presented frame.** Where the display presents through
  deki-rendering's GL presenter (the desktop build does), the 2D drawn before a batch goes up as a layer at its first
  mesh, the meshes draw straight into the frame the presenter is building,
  and the CPU buffer starts over transparent for the 2D after them. Nothing
  is read back.
- **Read back.** Everywhere else (the editor, a display that shows a CPU
  buffer), each batch draws into an off-screen framebuffer cleared to
  transparent, and its end reads back the rectangle the meshes can have
  touched and writes the pixels they drew over the 2D below.

The log says which, once. OpenGL itself, and the context, come from
deki-rendering: loaded at run time, so a machine without a driver logs why and its
meshes draw in software.

### Choosing the renderer

`Mesh3DSettings.renderer` on the scene:

- **Auto**, the default: the GPU where the platform has OpenGL and a
  driver, the software rasteriser everywhere else.
- **Software**: always the rasteriser. In the editor, this is the exact
  picture a board without a GPU shows.
- **GPU**: the GPU. Where there is none it still draws, in software, and says
  so once.

The editor always has OpenGL, so on Auto it previews on the GPU even while
the active platform is a microcontroller. Pick Software to see that
board's picture.

### What it draws

What the software rasteriser draws: the three shading models (Unlit,
VertexLit, Flat) against the scene's lights, textures in every `Texture3D`
format with the same holes (palette index 0, RGB565 magenta, alpha below half)
when the material asks for the alpha test, and the retro switches
(`perspectiveCorrect` off for affine texturing, `vertexSnap`).

Where the GPU does better at no cost, it does: lighting and vertex colours are
interpolated across a triangle, where the rasteriser takes its first vertex's,
and light is not cut to 32 levels. On a cube, where each face has one normal,
the pictures are the same.

As in the rasteriser, a textured mesh draws its texels alone: the material
tint and vertex colours apply to untextured and coverage-only (ALPHA8)
meshes.

A Mesh's **Tint** alpha is how much of the mesh shows. Under 255 the mesh is
laid over what is drawn already, that much of it showing (times what its
shader's `Shade` gives as alpha for each pixel): it is drawn after the solid
meshes, the farthest first, and hides nothing drawn after it. At 0 it is not
drawn at all, so a mesh faded out costs nothing. A component fades a mesh in
and out this way (deki-sky's Night Glow does). The software rasteriser draws
every mesh solid, and skips one at 0. Without a shader, a mesh laid over
shows as much of each pixel as there is of it there: its texture's alpha,
or without a texture its corners' own, which a shader reads as `f.albedo.a`.

### Shaders

A `MeshComponent` can name a `.shader` (deki-rendering's `ShaderAsset`): HLSL
that defines either hook or both.

```hlsl
// A mesh that breathes and glows toward uColor.
float3 Displace(float3 position, float3 normal)
{
    return position + normal * sin(uTime * uParams.y) * uParams.x;
}

float4 Shade(Fragment f)
{
    float glow = 0.5 + 0.5 * sin(uTime * uParams.y);
    return float4(lerp(f.base.rgb, uColor.rgb * f.light, glow), 1.0);
}
```

- `Displace(position, normal)`, optional, returns the object-space position.
- `Shade(Fragment f)`, optional, returns the colour. `f.base` is what the
  shading model would draw; `f.albedo` (texel or vertex colour times tint,
  alpha the coverage), `f.uv`, `f.normal` and `f.position` (world space),
  `f.light` (per channel, 1 the colour as it is), `f.shadow` (vertex lit: how
  much of shadow map 1's and 2's light reaches the pixel) and `f.pixel` are
  there to build on. `f.data0` and `f.data1` are the mesh's own eight bytes,
  each 0 to 1, blended between its corners, for a mesh whose vertex layout
  has them (`VertexLayout::dataOffset`, `VertexPNTCD`): a terrain's layers,
  say. They are 0 for any other mesh, which pays nothing for them. `LightAt(position, normal)` is the scene's light at a
  world position, shadows and all, for a shader that lights per pixel.
- Uniforms: `uTime` (seconds), `uParams` and `uColor` (the component's
  `shaderParams` and `shaderColor`), `uAmbient` and `uAmbientGround` (the
  ambient from above and from below), the light arrays, `uTexture`.
  Matrices are row-major: `mul(M, v)`.
- `MirrorAt(float2 pixel, float2 bend)` gives what a level mirror shows
  behind a pixel (`Fragment.pixel`), read `bend` of the screen away: the
  scene's mirror image, drawn before the frame at half its size for a mesh
  whose component says it is a mirror (`MeshComponent::mirrorsScene`;
  deki-terrain's Water does). `uInMirror` is 1 in a program drawing into
  that image, and `uWaterLevel` is the height of the scene's water.
- `uWind` is the scene's wind (`Wind3D`, a sky's): which way it blows (xy)
  and how far its air near the ground has moved, in metres (zw, 0 to 2048,
  as it starts again there). Roll gusts by zw across waves fixed to the
  ground that repeat every 2048 metres, and a wind that turns changes only
  the way they roll.
- `LastFrameAt(float4 at)` gives the frame before this one where `at` was in
  it: a place in the world (w 1) or a way to look from the eye (w 0). Its
  alpha says how far to trust it: 1 on the screen, fading to 0 at its edge,
  0 off it and while there is no frame. The frame is kept, at half its size, only
  while a shader that reads it is drawn; a board drawing in software has
  none. Where the display shows the frame through the GPU it is the whole
  frame, with what is drawn over the meshes (a HUD) in it.
- More images: a material's `shaderTextures` (up to six, set by a
  `MeshSourceComponent` that makes them) are `uTexture1` to `uTexture6`, each
  with its own filter, mipmaps and wrapping, so a tiled photo repeats on its
  own. `uTextures` says which are set, bit 0 for `uTexture1`. An array of images (`Texture3D::layers`, a
  material's `shaderArray`) is `uTextureArray`, read by number with
  `uTextureArray.Sample(uTextureArraySampler, float3(uv, number))`; bit 6.

Each file compiles to two mesh programs: `mesh`, with no alpha test, for
every material without one, and `mesh-cutout` for a material with
`alphaTest`. A `discard` anywhere in a program, even one never taken, makes
a tiled GPU shade every pixel a mesh covers, hidden or not: on a one-core
Mali-G31 the Terrain package's ground went from 26 to under 17 ms a frame
without it. Drawing near things first helps the same way. Arm's Mali
Offline Compiler (`malioc`, in Arm Performance Studio) shows what a program
costs on a Mali, cycle by cycle and register by register, and says "Modifies
coverage" and "late ZS update" for a program that keeps the GPU from skipping
hidden pixels.

The GPU makes each program for the material it draws: the shading model,
whether the mesh has normals and the texture's kind (`uShading`,
`uHasNormals`, `uTexMode`) go into its text as numbers, the first time a
material with those values draws, so the code for the others is left out. A
shader reads them as before. On the Mali-G31 that took a quarter off the
Terrain package's ground.

The editor compiles the file to GLSL for each device that draws it
(deki-rendering's README, "Shaders"); one that does not compile is an error
there, at the file's line. A build for a board without a GPU stops if a scene
it ships uses a shader. The built-in program, for meshes without a shader, is
the same HLSL with no hooks (`editor/MeshShaderUse.cpp`), compiled into
`GLMesh3DBuiltinShader.inl`; `GLBackend.TheBuiltInShaderIsWhatTheMeshUseCompilesTo`
fails when that is stale, and rewrites it with `DEKI_UPDATE_GENERATED=1`.

### Uploads

Meshes and textures are uploaded once per `revision` (`Mesh3D::revision`,
`Texture3D::revision`) and dropped after ten seconds unused. Mesh assets and
the built-in primitives set it; geometry built by hand with revision 0 is
uploaded every draw.

A mesh made anew every frame should be small, as every byte of it is copied
on the way to the GPU. What all its corners share goes in the mesh, once, and
not in every vertex: leave the attribute out of the layout and set
`Mesh3D::sharedNormal`, `sharedU`, `sharedV` or `sharedColor`, which a shader
then reads at every vertex. deki-grass's corners are three numbers this way.

### Platforms

A platform gets the GPU backend when it provides `opengl`: its build then
defines `DEKI_CAPABILITY_OPENGL`. The Desktop platform does; a
handheld platform will once it exists. A board without it compiles none of
the GPU code.

### Speed

On a desktop (RTX 2080), 400 vertex-lit cubes at 640x480: software 10.5 ms a
frame, GPU 1.4 ms with the readback. The test
`GLBackend.DISABLED_BenchmarkAgainstSoftware` measures it on any machine:

```
Deki3DTests --gtest_also_run_disabled_tests --gtest_filter=*Benchmark*
```

## Requires

`deki-rendering`, and a project at the 3D transform width (this package's
`transform_3d` tag arranges that).

## Dependencies

| Dependency | Type |
|---|---|
| `deki-rendering` | Deki package |

## Namespace

Types live in `Deki3D`. Scene files store the qualified name, and so does code:

```cpp
using namespace Deki3D;
obj->AddComponent<SomeComponent>();
```

## Community

Questions, ideas and what you made with Deki: [the Deki Discord](https://dekiengine.com/discord/).

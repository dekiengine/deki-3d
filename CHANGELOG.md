# Changelog

Notable changes to `deki-3d`. Engine and editor changes are in the
[engine changelog](https://github.com/dekiengine/deki-engine/blob/master/CHANGELOG.md).

A package's `minEngine` names the engine version it needs. Before 1.0 a
breaking change bumps the minor across the editor, the engine and every
package together, so a package with no changes of its own is still released
alongside one that has them.

## Unreleased

### Added
- **Meshes draw in strips in software**, filled in fast memory. A 3D picture that
  stands still is not drawn again with `redrawChanges`, and one that moves leaves
  what is around it.
- **Textures of 256 colours, and in blocks** (`Texture3D::blocked`), which read
  slow memory less when they are turned.
- Settings for small processors, software only: `tileWidth`, `linearError`
  (triangles too small to show it are drawn without perspective), `pixels`
  (half or a quarter are drawn and the rest worked out) and `smoothEdges`
  (edges smoothed at one sample a pixel).

### Changed
- Code moved off C idioms, with no change in behaviour: `[[maybe_unused]]` in
  place of `(void)x`, `()` in place of `(void)` in parameter lists,
  `std::unique_ptr` in place of `delete` on each error path.

## 0.60.0

### Changed
- Code moved off C idioms, with no change in behaviour: `[[maybe_unused]]` in
  place of `(void)x`, `()` in place of `(void)` in parameter lists,
  `std::unique_ptr` in place of `delete` on each error path.

## 0.50.0

### Added
- **A second mesh laid over the first**: a `MeshSourceComponent` gives one
  with `ProvideLaidOver`, and any component beside a Mesh as a
  `MeshLaidOverComponent`. It is drawn after the batch's solid meshes and
  its ground, with the other meshes laid over what is behind them, in
  materials of its own that the Mesh's tint, shading and shader are not
  put on. For the feet of what stands in a ground, drawn again as the
  ground (deki-placement's Ground Blend). A GPU's to draw.
- **A coat**: `Material3D::coat` marks a material that draws a solid's own
  triangles a second time, laid over it. It is drawn a hair nearer the eye
  (a polygon offset), so the solid under it neither hides it nor flickers
  through it, and it casts no shadow. The software rasteriser leaves it
  out.
- **A mesh without a texture is laid over by its corners' alpha**: a
  shader's `f.albedo.a` is then the corners' own alpha (it was 1), and a
  material laid over without a shader shows as much of each pixel as its
  texture's or its corners' alpha says (it showed all of it).
- **A mesh says once what all its corners share**: `Mesh3D` takes
  `sharedNormal`, `sharedU`, `sharedV` and `sharedColor`, what a GPU shader
  reads for an attribute the mesh's layout leaves out. A mesh made anew
  every frame keeps only what differs in its vertices, so there is less to
  make and to send: deki-grass's corners went from 36 bytes to 12. Left
  alone they are what such an attribute read before.
- **A Mesh's Tint alpha fades it**: under 255 the mesh is laid over what
  is drawn already, that much of it showing, and at 0 it is not drawn at
  all. Before, the alpha was read by nothing. A component can fade a mesh
  in and out with it (deki-sky's Night Glow). The software rasteriser
  draws every mesh solid, and skips one at 0.
- **Low fog in the haze**: `Haze3D` takes `fogDensity`, `fogFloor` and
  `fogHeight`, a fog in the haze's colour that is thickest at its floor
  and below, and thins to a third every `fogHeight` above it. Worked out
  at the corners with the haze (`HazeAmount`, for a `.shader` too), so a
  pixel pays nothing more.
- **A grade can warm greens and step the light**: `Grade3D::yellowing`
  turns greens towards yellow; `Grade3D::lightStep` lights a mesh lit or
  in shade with a soft step between, as a painting has it (`Facing`).
  `Graded` is the grade's last step, for a `.shader` to use.
- **Far shadows**: in a world wider than 150 m the sun has a second map
  beside its near one, 600 m round the camera, so a mountain or a forest
  far off shades the ground under it too. A mesh within 150 m reads the
  near map and blends into the far one at its edge; past it, the far one.
  Casters draw into it with their cheapest look (`MeshView::farShadow`): a
  Placement's far models or impostor cards, not its whole trees. It is
  drawn again only when its own grid line is crossed or the sun turns.
  Its bias grows with its reach, to 3.6 m, which would lift a tree out of
  its own shadow: a mesh standing on the ground (`Mesh3D::standsOnGround`,
  a Placement's) is drawn into it nearer the sun by what is past the near
  map's bias (`ShadowMap::lift`), and shades the ground round it as near.
  The ground keeps the whole bias, so it does not shadow itself.
- **Programs linked on threads of their own**: where the platform gives a
  context to compile in on another thread (deki-rendering's
  `GLContext::StartWorker`; the RG40XX H does), up to three threads link
  mesh programs while the game goes on. The programs made ahead for the
  weathers to come no longer hold the game to 3 frames a second for its
  first seconds, the first frame's are linked side by side and the game
  shows black until they all are, and one needed later (a mesh coming
  into view) is left out for the frames it takes instead of stopping the
  game for a fifth of a second and more. The programs for every material
  are made there only if a program fails. On the RG40XX H the lake valley's
  first start after an install shows its first whole frame after 4.7 s
  instead of about 6, and runs at 25 to 30 frames a second while the rest
  link, where it had seconds at 3; a start after it, 1.7 s. A Development
  Build logs when the first whole frame is drawn.
- **A mesh's own bytes on its corners** (`VertexLayout::dataOffset`,
  `VertexPNTCD`): eight bytes a corner, each read as 0 to 1, that a mesh
  shader reads as `f.data0` and `f.data1`, blended between the corners: a
  terrain's layers, say. Only a program drawing a mesh that has them passes
  them on (`uHasData`, written into the program); for any other they are 0.
- **`uWind`**: the scene's wind in every mesh shader, which way it blows and
  how far its air near the ground has moved (`Wind3D::movedX`, `movedZ`;
  without a sky, a steady wind's). Gusts rolled by it do not jump when the
  wind turns, as waves laid along the wind did far from the world's middle.
- **A reflection probe** (`uProbe`, `ProbeAt`, `MeshComponent::wantsProbe`):
  for a mesh that asks for one, the scene round it is drawn from just
  above its middle into five 256-pixel views (round and up), one view a
  frame and only when it moved, the sun turned or a minute has gone by. A
  shader then reflects the scene for one read a pixel, from any angle.
  Drawn as the mirror image is: the cheaper models, no grass.
- **The frame before's depth** (`uLastFrameDepth`, `LastFrameDepthAt`): a
  shader that reads it has the frame's depth kept with the frame before,
  at the frame's own size, so it can tell what stood in front of a place
  from what lay beyond it. Water reflecting the screen follows its line of
  sight against it. Kept on the GPU only, and only while such a shader is
  drawn.
- **Each draw call's GPU time** (`RequestDrawTimes`, `DrawTime`): a frame
  has each draw drawn again on its own into a picture of its own and timed,
  the middle of five with an empty picture's cost taken off. A tile-based
  GPU such as the RG40XX H's Mali shades a picture only after all its draws
  are in, so no timer round a draw in the frame can tell its cost. The
  Frame Debugger times the frame it takes: every 3D step and the mirror
  image show their draw calls with what each took. While it takes a frame
  the meshes draw into a picture of their own and are read back, also on a
  device that composes its frame on the GPU, so each step shows there too. The `time_draws` tool
  reads the last frame timed, and a device with its profiler on times one
  frame by itself some seconds in and writes it to its log, each object's
  total and the costliest draws.
- **gCornerColour**: a shader's Displace can read the corner's colour, so a
  mesh can carry numbers for it there (deki-placement's sway keeps how far
  up a tree each corner is). **MeshView::shadow**: set while a mesh is
  drawn into a shadow map, so it can give a cheaper shape with the same
  outline.
- **In Mirror, on a Mesh**: off keeps a mesh out of the scene's mirror
  image, for what would not show there; set by the component that makes the
  mesh, not saved. deki-grass's grass is kept out: on the RG40XX H that
  spared the mirror every blade's corners.
- **`mesh_stats`, a tool**: what the scene's meshes took to draw in the last
  frame of each picture the editor draws: draw calls and triangles into
  the frame, the mirror image and the shadow maps, and how often the
  program changed. What a small GPU's vertex work goes by, read in the
  editor without a build for the device.
- **A colour grade for the frame**: a backdrop gives one
  (`MeshSourceComponent::ProvideGrade`, `Grade3D`: how strong the colours,
  how far apart lights and darks), and every mesh, the sky and the haze are
  drawn through it, last of all. In a program made for it, so a frame
  without one pays nothing. deki-sky's Look sets it.
- **Light under the clouds for what reads no shade**: a material no shadow
  falls on takes of the directional lights what gets through the clouds all
  over (`CloudShade3D::through`), worked out at its corners. Water no longer
  stays sunlit under a storm.
- **Mirror images**: for a mesh that is a level mirror, as water is
  (`MeshComponent::mirrorsScene`, which deki-terrain's Water sets), a GPU
  draws the scene's mirror image before the frame, at half its size: every
  solid mesh and backdrop above the mirror, through the camera mirrored in
  it. Its shader reads it with `MirrorAt(pixel, bend)` (`uMirror`), so what
  it mirrors is right from any angle, off the screen too. A program made
  for the image has `uInMirror` written into it as 1, for a shader to leave
  out there what a small image does not show. Not drawn while the mirror is
  out of sight. About 1.3 M GPU cycles a frame on the RG40XX H with a
  terrain 2 km across.
- **The scene's water level**: `uWaterLevel` is the height of the mesh that
  says it is the scene's water (`MeshComponent::levelWater`), for a shader
  that wets the ground along it.
- **A shader's own switch**: `Material3D::shaderVariant` (0 to 3) reaches
  a shader as `uVariant`, written into the program made for the material.
  One shader can then draw several kinds of surface, each with only its own
  code: a branch on an ordinary uniform carries both ways on a small GPU.
- **A material no shadow falls on**: with `Material3D::shadowed` off, a GPU
  reads neither the shadow maps nor the clouds' shade for its pixels: a
  third of a simple shader's time on a Mali-G31. For what shows shadows
  little, as water does under what it mirrors.
- **See-through meshes draw last by themselves**: a mesh with a material
  laid over what is behind it (`opacity` below 1) is drawn after the solid
  meshes and the backdrops, the farthest first, wherever it is in the
  hierarchy. Before, what was behind it had to come earlier in the scene.
  Its solid parts are drawn in their turn, so a GPU still skips what they
  hide.
- **A laid-over material that still hides**: `Material3D::hides` has a
  material with `opacity` below 1 write depth where it is drawn, so what is
  drawn after it stays behind it: water, over which the sky and the rain
  beyond are not drawn.
- **The frame before, for a shader**: `LastFrameAt(float4 at)` gives the
  colour the last frame had where a place in the world (w 1) or a way to look
  (w 0) was in it, and in its alpha how far that can be trusted (0 off the
  screen and while there is none). For water that mirrors the scene or glass
  that bends it, without drawing anything twice. The GPU keeps the frame, at
  half its size, only while a shader that reads it is drawn
  (`uLastFrame`, `uLastFrameAt`; `RasterConfig::toClip`). Drawing into the
  presenter's frame, it is copied when the frame is shown
  (`GLPresenter::KeepFrameWhenShown`): about 0.2 M GPU cycles a frame on the
  RG40XX H, against 0.8 M copied in the middle of the frame.
- **The ambient from above and below**: `RasterConfig::ambientGround`, the
  ambient on what faces down, blended to `ambient` on what faces up
  (`AmbientAt`). Shaders get `uAmbientGround`. Set from an ambient Light that
  lights by sky and ground.
- **Weather on surfaces**: `MeshSourceComponent::ProvideWeather`
  (`Weather3D`): how wet the scene's surfaces are and how much snow lies on
  them. Lit meshes on the GPU are darker and glossier wet, white on top under
  snow. The wet darkening goes on the light and the sheen with the haze, at
  each corner; the snow settles per pixel, first where a surface is pale, so
  its edge has grain. Programs are made for no weather, wet, or snow, so each
  carries only what it draws. Shaders with a Shade of their own lay the snow
  on their colour: `WeatheredAlbedo(colour, f.weather)`, or
  `SnowOn(colour, SnowLevel(normal), grain)` from a finer normal.
- A laid-over material's `Shade` alpha says how much of each pixel shows,
  times its opacity: soft round particles, streaks that fade at the ends.
- **Overlays**: `MeshSourceComponent::IsOverlay`, a see-through mesh drawn
  after the batch's other meshes and its backdrops, so it is laid over all
  of them, the sky too (rain). It casts no shadows.
- **Cloud shade**: `MeshSourceComponent::ProvideCloudShade`, a map a
  backdrop lays flat over the world that holds back the directional lights
  (`CloudShade3D`, `CloudShadeAt`). Read once a pixel on the GPU (once a
  corner in the software rasteriser); a program is made without it when
  there is none. Shaders get `f.clouds`, and `f.shadow` has it in for a
  directional light's shadow map.
- **Frame Debugger steps** for each mesh, impostor and backdrop, shown in
  the 3D picture they draw into, with triangles, draw calls, vertices,
  materials and size on the screen (`Mesh3DBackend::ReadTarget`). The pass
  is named "3D meshes" in the Render Profiler and the Profiler.
- **Profiling scopes** on the mesh pass's stages (start, lights, shadows,
  each mesh, impostors, the end of the frame): the editor Profiler's Timeline
  shows them, and the GPU lane beside them.
- **Haze.** A backdrop gives the scene its haze (`ProvideHaze`, `Haze3D`):
  on the GPU far meshes fade into its colours, worked out at each corner and
  laid over each pixel with one blend, in custom shaders too. A material
  with `hazed` off keeps its colour. Custom shaders compiled before this
  draw without haze until they are compiled again.
- **Backdrops.** A `MeshSourceComponent` whose `IsBackdrop()` says so, as
  deki-sky's Sky does, is drawn after the other meshes of its batch, so a
  GPU skips its pixels they hide, and it casts no shadows.
- **Arrays of images for a shader.** `Texture3D::layers` stacks images one
  below the other; a material's `shaderArray` hands one to its shader, which
  reads it as `uTextureArray`, an image by its number (`uTextures` bit 6):
  one read of whichever of many, as deki-terrain's layers past the fourth.
- **GPU time for the meshes.** With the render profiler on, the GPU
  backend times `3D shadows`, `3D meshes` and `3D readback` (deki-rendering's
  `GpuTimer`), shown in the editor's Render Profiler and a handheld's
  profile report.
- **Meshes made in code.** A component deriving from `MeshSourceComponent`
  provides a mesh and its materials, and the `MeshComponent` on the same
  object draws them in place of a mesh asset or a primitive. The Trees
  package grows its trees this way.
- **A mesh's size on the screen.** The pass tells a mesh's source how many
  pixels across the mesh is (`MeshSourceComponent::ProvideMeshAt`), so the
  source can give a cheaper mesh for a small one. A tree draws fewer leaves
  far away this way.
- **Where a mesh is seen from.** `MeshSourceComponent::ProvideMeshSeen` gives
  a source the camera in the mesh's own space and the view's clip transform
  (`MeshView`), for a mesh in parts that each have their own detail: the
  Terrain package draws near ground finely, far ground coarsely, and none off
  the screen. Shadow maps ask too, with the light's view and the camera's
  detail. A source without parts is asked as before.
- **Empty submeshes cost nothing on the GPU.** A submesh with no triangles
  (a part left out of the view) is skipped before its uniforms are set.
- **Impostors.** An **Impostor** beside a Mesh draws the mesh as one flat
  picture of it while it is small on the screen. The editor bakes the
  pictures, 64 of them from all round the mesh and above, from whatever the
  Mesh draws (a model, a tree grown in code) into an `.impostor` asset, by
  itself whenever the pictures are missing or the mesh changed; objects with
  the same mesh share them. **Bake** in the Inspector and the `bake_impostor`
  tool bake at once. Each picture is taken
  twice, of the mesh's colours and of which way its surface faces, and the
  GPU lights every pixel of the first from the second: a picture is lit as
  its mesh is, under any light and however the object is turned. The
  software rasteriser lights the card as a whole. On the GPU the picture
  comes in over the mesh a little above its size, so the one gives way to
  the other with nothing seen to change, and the card is made of the three
  pictures round the line of sight, each moved by its baked depth so they
  show the same spot: going round an object, one picture turns into the next.
- **Textures for a shader.** `Material3D::shaderTextures` gives a material's
  shader up to six more images, read as `uTexture1` to `uTexture6`, each
  with its own filter, mipmaps and wrapping; `uTextures` says which are set.
  The Terrain package draws its ground map and grain this way.
- **`f.shadow` in `Shade()`.** How much of each shadow map's light reaches
  a vertex lit pixel, so a shader that lights a light again per pixel
  shadows it without reading the map a second time.
- **Compressed textures.** `Texture3D` can hold ETC2 (RGB8, and RGBA8 with
  EAC alpha) with its mipmaps. A GPU that reads ETC2 gets it as it is, one
  that cannot gets it unpacked when it is uploaded. A target with OpenGL
  gets its impostors compressed when it is built: a quarter the size.
- **Materials laid over what is drawn.** `Material3D::opacity` below 1 lays
  a material over the frame, that much of it showing, on the GPU. An
  impostor's picture comes in this way.

### Changed
- `minEngine` 0.50.0: uses what is new in engine 0.50.0, so an older editor keeps
  this package's previous version.
- **The mesh shader's colours in 16 bits**: the colour, light, normal,
  shadow and cloud shade a mesh's pixel works with are `half` (deki-editor's
  compiler makes them OpenGL ES `mediump`), as are the varyings that carry
  them; positions, distances and texture coordinates stay `float`. A
  Fragment's `albedo`, `light`, `normal`, `shadow` and `clouds` are `half`
  now, and `SnowLevel`, `SnowOn` and `WeatheredAlbedo` take `half` too. On a
  Mali-G31 the built-in program needs fewer registers (58 to 51) and the
  terrain's no longer spills them.
- **Shadow map places worked out at the corners**: a lit mesh's corners
  work out where they lie in each shadow map (`ShadowPlace`), and its pixels
  read the maps at what is blended between them, rather than each pixel
  multiplying its position by the map's matrix. It is exact, as the place
  changes evenly across a triangle. On a Mali-G31 a shadowed pixel of the
  built-in program costs 9.4 cycles, not 13.9, and the terrain's 34.9, not
  39.5; on the RG40XX H the grass test scene's GPU work falls by about
  1.5%. `ShadowsAtUnder` takes the two places too; the one that takes a
  position stays for a shader that reads shadows at its corners. Varyings
  are packed so a corner hands on no more than before: `uvw` carries `w`,
  `sun` carries the weather.
- **A shader's own switch goes to 15**: `Material3D::shaderVariant` (read
  as `uVariant`, written into the program) takes 0 to 15, not 0 to 3, so a
  shader can fold more than one choice into it, as deki-terrain's water
  does with its part and what it reflects.
- **Map 2 read only for a light that casts into it**: with the sun's far
  map (`uShadowMaps` 3) map 2 is the far one, which `ShadowAt` reads for map
  1, so the second light's part of the mesh use (`shaded1`) is now only in a
  program with two lights' maps (`uShadowMaps` 2). A shader that asks
  `ShadowsAtUnder` for both maps' light, as an impostor card does, no longer
  reads the far map twice more for nothing. On a Mali-G31 a shadowed pixel
  of the built-in program costs 6.5 cycles, not 9.4, and fits in half the
  registers (all threads run again); the terrain's 32.5, not 34.9. On the
  RG40XX H the grass test scene's GPU work falls by about 7%.
- **Ground drawn after what stands on it**: a mesh whose source says it is
  ground (`MeshSourceComponent::IsGround`, a terrain's) waits until the
  batch's other solid meshes are drawn, then goes before the backdrops. A
  terrain is often the parent of its grass and trees, so it was drawn
  first and every pixel of it shaded, then covered; now a GPU skips what
  they hide. On the RG40XX H, a meadow view went from 31.1 to 27.9 ms a
  frame, with the same picture.
- **A change of weather no longer stalls, and a game starts sooner**: on
  OpenGL ES a linked program is kept between runs as the driver hands it
  back (`glGetProgramBinary`), a file of the game's own under
  `F:/programs/`, named by its text and the driver. Linking one takes the
  RG40XX H 130 to 490 ms and a tour of the weathers makes 60; loaded, the
  same tour holds 30 frames a second throughout, where it fell to 8 for
  seconds, and the six seconds of stutter at the start are gone. The first
  run after a new build still makes them. A material's programs for the
  weathers it is not in yet (dry, wet, under snow) are also made ahead, one
  a frame, so that first run's are not all made at the turn.
- **A material no shadow falls on costs less to draw**: a pixel of it reads
  its light as one value, not as the four that shadows and the clouds' shade
  need apart. About a tenth of a heavy shader's cost on a Mali-G31.
- **Textured meshes cost a little less to draw**: only a program made for
  affine texturing carries what that needs to each pixel.
- **Shadow maps are kept while nothing in them changes.** Each map is
  drawn again only when the light's view or a caster changes (its place,
  mesh, detail or materials; `Mesh3DBackend::KeepsShadowMap`), and the sun's
  view stays as it was while the sun turns less than a quarter of a degree.
  A still scene's shadows cost nothing after the first frame: on the
  RG40XX H the terrain with sun shadows went from 40 to 60 fps. Casters a
  shader moves with the time are drawn every frame.
- **No shadow reads without shadow maps.** How many shadow maps a frame has
  is written into each material's program, so with none no program carries
  the shadow reads (`uShadowMaps`). On the Anbernic RG40XX H (Mali-G31) the
  Terrain's ground is about 10% of a frame cheaper.
- **Each material draws with a program made for it.** The shading model,
  whether the mesh has normals and the texture's kind are written into the
  program as numbers, the first time a material with those values draws, and
  the GPU's compiler leaves out the code for the others. The Terrain
  package's ground on an Anbernic RG40XX H (Mali-G31) takes a quarter less of
  the GPU, 7.5 million cycles a frame down to 5.7. A variant that does not
  build draws with the program for every material.
- **Opaque meshes draw without the alpha test.** Every mesh program, the
  built-in one and each `.shader`'s, comes in two: `mesh` with no `discard`,
  for every material that does not alpha test, and `mesh-cutout` with it.
  A `discard` in a program, taken or not, kept a tiled GPU from skipping the
  pixels nearer meshes hide: on an Anbernic RG40XX H (Mali-G31) the Terrain
  package's ground went from 24 ms a frame to under 17. A `.shader` compiled
  before has only `mesh`, which alpha-tested materials go on drawing with.
- **Less work a pixel.** The shading model works out a face's normal from
  the screen only for a flat mesh or one without normals, and an impostor's
  turned normal only on its card. On a small GPU that was a good part of
  every pixel.

### Fixed
- **The sun's two shadow maps follow it in turns**: while it turns, each
  is drawn again one frame in four, never both in one frame, and keeps the
  sun where it was in between while it is within 3 degrees. Drawn again
  every frame, both cost more than a frame has with the day sped up: on
  the RG40XX H the walk camera's fast day went from 24 to 28.8 fps (30 with
  the sun still). At a day's real pace the sun turns a quarter of a degree
  in seconds, and nothing changes.
- The frame before was dropped every frame where 2D drew after the meshes:
  that splits the frame's meshes into batches, and the empty batch after
  the one that kept it said nothing had read it. Only a batch that draws
  meshes drops it now.
- The sun's shadows in a big world were faint and blurred: its map was
  stretched over every caster, a 1.2 km valley at about 1.7 m a pixel, and
  the bias grew with it. In a world wider than 150 m the map now covers the
  ground within 150 m of the camera, on a grid so it is drawn again only
  when the camera crosses a line, and the bias pushes as far as it did for
  a map that wide. Trees cast clear shadows again.
- A custom shader could draw with another's program: the program cache's
  key shifted the shader's revision by only 8 bits, and the variant's bits
  (two shadow maps, cloud shade, weather) fell on it. A sky over wet ground
  drew nothing.
- A material with a program of its own (a package's, named by its
  `shaderUse`) took the Mesh's shader values over its own: a Placement's
  impostor cards were drawn with the wind's sway values in place of their
  pictures' grid, and showed garbage. Only a material drawn with the Mesh's
  own shader takes them now.
- A material with a program of its own cast its shadow without that
  program's own values and variant: an impostor card read a grid of no
  pictures and cast nothing. It casts as it is drawn now.
- A Mesh casting from its still shape (`stillShadow`, a swaying
  Placement's) lost every material's shader in its shadow, a program of the
  shader's own too: an impostor card, every corner of which arrives at its
  tree's middle, cast nothing. Only the shader that moves it is left out
  now.

## 0.40.0

### Added
- **glTF models.** `.gltf` and `.glb` files compile like `.obj` files, with their
  node transforms, base colours and base colour textures. Animation and
  skinning are not imported yet.

### Changed
- `minEngine` 0.40.0: built against engine 0.40.0. A build of this package
  from before does not load and is rebuilt.
- A lit triangle wholly in front of the eye lights only its first corner,
  the one its light is taken from; all three were lit. Geometry of a scene
  of small lit cubes is about 9% cheaper on a desktop.
- A background fills 4-byte pixels a row at a time, as it did 2-byte ones:
  the fill of a 320x240 ARGB8888 frame went from 560 to 300 microseconds on
  a desktop.
- A tile with no triangle draws its background without resetting a depth
  buffer it never reads.
- The pixels are the same: `RasterCost` draws the scene in RGB565 and
  ARGB8888 and prints its times and a hash of the frame.
### Fixed
- Texture coordinates far round a texture (32 turns of a 1024-texel texture,
  2048 of a 16-texel one) overflowed the fixed point a span steps them in,
  and each processor drew its own smear. They are brought back by whole
  turns first; nearer coordinates draw exactly as before.
- The table of reciprocals a span reads is made before the fill threads
  start. It was made by the first thread to need it, which another could
  read half made.
- **Vertex Lit** is described as what it does: a triangle is shaded by the
  scene's lights from the normals of its corners, where the tooltip and a
  comment said each vertex was shaded.
## 0.30.3

### Changed
- `Mesh3DRenderer::Gpu` is `Mesh3DRenderer::GPU`, so the Renderer list
  shows "GPU" in English as in the other languages. Scenes keep the value,
  which is stored as a number; code naming `Mesh3DRenderer::Gpu` changes to
  `GPU`.
- The README says where it has run: the desktop, a T-Deck and a Miyoo Mini.

## 0.30.0

### Changed
- `minEngine` 0.30.0: built against engine 0.30.0. A build of this package
  from before does not load and is rebuilt.
- The pass gathers lights only with deki-rendering's `lights` feature on
  (`DEKI_FEATURE_LIGHTS`): a device build with no Light in its scenes leaves
  Light out, and meshes draw unlit as in a scene without one.

### Declares the capabilities it uses
- `package.json` has `"capabilityDefines": ["opengl"]` and
  `"filtersTexturesWith": ["opengl"]`: its GL mesh backend tests
  `DEKI_CAPABILITY_OPENGL` and samples textures filtered. The editor reads
  them instead of knowing `opengl` itself; needs the editor from this release.

### The memory check covers hosted targets that state their memory
- A model is checked against `externalMemorySize` on any target that states
  it. A target that provides `hosted` (an operating system runs the game: a
  desktop, the Miyoo Mini) used to be skipped whatever it stated, as one that
  provided `desktop-os`; it is skipped only when it states no memory, since
  its memory is then its operating system's.

### The software rasteriser draws a model of any size, faster
- A frame of more triangles than `RasterConfig::batchTriangles` (8192) is
  drawn in batches against one depth buffer for the screen, so any mesh draws
  in fixed memory; a frame within one batch fills tile by tile as before. The
  triangles and tile lists are in PSRAM where the board has it
  (`RegionArray`): as std::vectors they took a board's internal heap and, with
  Sponza, aborted the T-Deck. With no memory for another batch the frame draws
  what it has and says so once. The build's memory check counts this working
  memory (`Raster3D::WorkingBytes`) beside each model on a board without
  OpenGL.
- A part of a mesh out of view is skipped (`Submesh3D` bounds, worked out when
  the mesh loads), and a triangle outside the view or facing away is dropped
  before it is lit.
- Each vertex is transformed and lit once per part, not once per triangle
  using it (a 128-vertex cache).
- Each row of a triangle is filled from where its edges cross the row, not by
  testing every pixel of its box; setup and the edge walk are 32-bit for a
  triangle near the screen. The same pixels as before.
- An RGB565 framebuffer with a flat, palette or RGB565 texture has a loop of
  its own (`FillSpan565`): the span's settings in registers, and its shading
  and cutout chosen once per span rather than tested per pixel. The same
  pixels; on a T-Deck a full screen of textured 3D fills about 8 ms sooner.
- An ARGB8888 framebuffer (the Miyoo Mini's, a desktop's in software) with a
  flat colour or an RGB565, RGB888 or RGBA8888 texture has one too
  (`FillSpan8888`): the same structure, a pixel kept as its red and blue and
  its green so a grey light shades it with two multiplies, and a flat colour
  shaded once a span. The same pixels as the generic loop, which the new
  `RasterSpans` test checks against an RGB888 framebuffer for every texture
  kind, shading, cutout and depth setting (and in the big-endian build). On a
  desktop a 640x480 frame of lit cubes at 128-pixel tiles fills in 0.50 ms
  untextured (from 0.93), 1.07 with an RGB888 texture (from 1.41), 1.09 with
  RGB565 (from 1.44) and 1.19 with a cut-out RGBA8888 one (from 1.43)
  (`RasterSpans.DISABLED_Argb8888FillSpeed`). A palette, RGB565A8 or ALPHA8
  texture still takes the generic loop.
- A triangle's span settings and the loop that fills its spans are set once
  per triangle, not per span, and a span's step comes from a table of
  reciprocals. The same pixels.
- Each vertex is projected once, in the vertex cache: a triangle wholly in
  front of the near plane is binned from its corners' projections without
  the clip's copies, and the early backface test reads them instead of
  dividing six times. The same pixels.
- A binned triangle keeps its colour and light once, its first corner's,
  the only ones the fill reads: 92 bytes, not 124, written to PSRAM once and
  read back once a tile. The same pixels.
- On an Xtensa FPU (ESP32-S3) that divide, and a triangle's 1/area, are the
  FPU's reciprocal estimate and two Newton steps, inline, where a divide is
  a library call: within an ulp, and the T-Deck's corridor frames come out
  pixel for pixel the same.
- A row of a triangle is bounded by two of its edges, not three: above its
  middle corner by the two from the top corner, below by the two to the
  bottom one (the same pixels). Its spans step from the row's values at x = 0,
  with u and v already in texels and z in depth units, so a span keeps four
  bases and four steps, which the FPU holds, instead of reading the whole
  gradients back from the stack. Depth can round an ulp differently, which
  settles a tie between two surfaces at the same depth the other way: about
  0.5% of Sponza's pixels, in the distance.
- One divide per span finds the w at both its ends (a divide is a library
  call on a microcontroller's FPU). w can differ by an ulp, which moves a
  texel only where its edge falls within about a millionth of a texel of a
  pixel's centre.
- The frame's clear is drawn by the rasteriser, under each tile as its
  first fill reaches it (`Raster3D::SetBackground`, from
  `QuadBlit::TakePendingClear`), rather than over the whole screen first; a
  frame lit the same all over gets it lit (deki-rendering). Otherwise the
  clear is made before a mesh can write (`QuadBlit::BeforeWriting`).
- `fillThreads` 2 fills on the second core of an ESP32-S3: the fill worker is
  pinned to the core the engine is not on (it ran on the same one). deki-3d
  now needs ESP-IDF's `pthread` component.
- `fillThreads` above 1 shares out the geometry too (transform, lighting,
  clipping, projection) for a part of a mesh of 256 triangles or more: each
  thread takes blocks of 256 triangles in turn, into its own vertex cache and
  triangle list, and the calling thread bins them in their order, so the
  picture, the batches and `RasterStats` are the same on any number of
  threads. The memory is reserved on the calling thread first, since
  `Deki::Memory`'s tracking is not thread-safe, and a board's worker gets a
  4 KB stack for the clip and lighting. More than 16 threads
  (`RasterConfig::kMaxThreads`) are held to 16, with a warning. On a T-Deck
  (ESP32-S3, two cores) the 2k-triangle corridor's geometry drops from
  11.8 ms to about 9.6; on a Miyoo Mini (two Cortex-A7s) the 13k-triangle
  island scene runs at a steady 30 frames a second.
- `RasterStats` counts batches, triangles dropped, parts skipped, and the time
  spent on geometry and on filling.
- Sponza (Detail 10%, which keeps 82k triangles, one directional and one
  ambient light) on a LilyGO T-Deck: 1 frame a second, from a reboot loop.
  Now 1.3. A textured corridor of 2,000 triangles at 320x240: 20.4 frames
  a second (21.1 unlit), from 11; of 1,000, 26.7, from 14 (drawn in strips,
  the frame in PSRAM).
- `DISABLED_DrawACompiledMesh` (by hand) draws a compiled mesh file, or an
  .obj at a Detail, as a T-Deck does (320x240 RGB565, one and two threads), to
  compare a board's picture with the desktop's.
- The tile size is the platform's unless the scene fixes one: the new
  `Mesh3DSettings.tiles` is Platform (the default) or Fixed, and Fixed uses
  `tileSize` everywhere. A platform names its own with
  `DEKI_3D_TILE_SIZE=<n>` in its platform file's `defines`; one that names
  none gets 32, which a microcontroller's internal RAM holds. The Miyoo Mini
  (deki-miyoo-boards) names 64, which beat 32 there (a 6k-triangle scene from
  52.8 to 56.6 frames a second in RGB565, 58.0 to 59.7 in ARGB8888), and the
  desktop simulator (deki-desktop-integration) 128; the editor previews at
  128. The inspector shows each target's, and the build's memory check counts
  a target's own. A scene saved before, which had one size for every
  platform, takes the platform's if it kept the old default of 32 and stays
  Fixed at any other size (a scene migration). The picture is the same at
  any size.

### Fewer divisions on a 32-bit core
- A row's covered span is found without 64-bit divisions: where the edge
  values are 64-bit, a short shift-and-subtract finds the pixel count, which
  never exceeds the tile's width. On the Miyoo Mini (built for the Cortex-A7,
  whose hardware divide the compiler now uses) software division went from
  8 to 12% of the CPU to 0.1%, and the 2k-triangle island from 11.8 to 11.1 ms
  of render a frame; on the T-Deck the 2k corridor from 43.0 to 42.7 ms.

### Models at any size, built for each platform
- A mesh of any size compiles: 16-bit indices up to 65535 vertices, 32-bit
  past that (`Mesh3D::indexBytes`, `Mesh3D::IndexAt`). Both renderers draw
  either. Mesh files are version 5 (the header ends in `flags`); version 4
  files still load.
- Each platform's build keeps what it can use. A model's own setting is
  Detail, per platform: the share of triangles kept (`editor/MeshSimplify.h`:
  edge collapse by quadric error, never moving a seam, an open edge or a
  material border, never turning a triangle over).
- A model's textures follow their images' own settings for the platform:
  Format, Max Size and Filter (Point, Bilinear, Trilinear;
  `Texture3D::filter`, from the engine's `TextureFilter`), set in the image's
  inspector, several at once. There is no cap of the model's own: a board's
  build says when a model does not fit. On the GPU Bilinear is linear, and
  Trilinear linear between mipmaps; the software rasteriser draws Point.
  `MeshCompileOptions::textureFor` gives each texture's settings by its
  image's path.
- What a model is compiled from (`ObjSourceFiles`: its material library and
  images) is part of its cache stamp, so a change to one rebuilds it.
- The Model inspector (`.obj`): what the editor's build holds, and the
  Targets cards for Detail, Default and per platform. Settings in
  `editor/ModelSettings.h`; a model's `.data` from before, with texture
  settings of its own, loses them when saved.
- A board build stops when a model needs more external memory than the board
  has, naming its images' Max Size and its Detail, and warns when Detail
  stops above what it asks.
- A mesh loads from its file part by part, each straight into its own buffer
  (`MeshAsset::LoadFromFile`), so loading takes the mesh's size in memory. The
  loader read the whole file in first and then copied it, so a load held twice
  the mesh (8.6 MB for a 4.3 MB one), and a mesh the build check let through
  could still not load on the board.
- The importer reads `map_d` as a texture's cutout and paths written with
  backslashes. `CompileObjToMesh` takes a `MeshCompileOptions` (each
  texture's settings, detail, and a report of what it did) in place of its
  last two arguments.
- Breaking: `Mesh3D::indices` is a `const void*` read through `IndexAt`.
- Tests: `BigMeshTests.cpp`, `MeshSimplifyTests.cpp`, the GPU drawing past
  65535 vertices, bilinear and trilinear textures, and an off-centre shadow, which the
  centred cube test could not catch a mirrored lookup with. By hand:
  `DISABLED_CompileAModel` and `DISABLED_AModelUnderTheSun` take a real model
  (`DEKI_TEST_OBJ`).

### Lights and shadows
- Meshes are lit by the scene's `DekiRendering::Light` components: an
  ambient colour and up to 8 directional, point and spot lights, in colour,
  by distance, cone and facing, up to twice a colour (`LightAt`,
  `Light3D`, `RasterConfig::lights`). The software rasteriser lights a mesh
  by the 4 lights that reach it most and shades per channel.
- Shadows on the GPU, from up to two directional or spot lights a frame
  (`ShadowMap`, `Mesh3DBackend::DrawShadowCaster`), cast by every mesh with
  the new `MeshComponent::castShadows` (on by default). The software
  rasteriser draws without them and says so.
- A scene without a Light draws its lit meshes unlit and says so once per
  mesh; a lit mesh `LightsItself()`, so the 2D light goes under it.
- Breaking: `Mesh3DSettings` loses `lightYaw`, `lightPitch` and `ambient`; a
  scene saved with them opens with an Ambient and a Directional Light that
  light it as before. `RasterConfig::lightDirection` and `ambient` (a float)
  become `ambient` (a colour) and `lights`. `DrawMesh` takes the model
  matrix, `Identity` by default.
- Breaking, for shaders: `Fragment.light` is a `float3`, one light per
  channel; `Fragment.position` (world space) and `LightAt(position, normal)`
  are new. `uLightDir` is gone.
- `Ortho` in Math3D.h.

### Added
- `Mesh3DBackend`: what draws the pass's meshes. `Raster3D` is one;
  `GLMesh3DBackend` draws them on the GPU, through OpenGL ES 3.0 or desktop
  OpenGL 3.3, where the platform provides `opengl` (`DEKI_CAPABILITY_OPENGL`).
  A board without it compiles none of it. `RasterConfig` and `RasterStats` moved to its
  header (`Raster3D.h` still includes it).
- `Mesh3DSettings.renderer`: Auto (the GPU where the platform has OpenGL),
  Software or GPU.
- `MeshComponent.shader`, `shaderParams` and `shaderColor`, and the same on
  `Material3D`: a GPU shader for the mesh (deki-rendering's `ShaderAsset`),
  in HLSL with `Displace()` and `Shade()` hooks (`editor/MeshShaderUse.cpp`,
  which the built-in program is generated from too). The software rasteriser
  draws the shading model and warns once.
- `Mesh3DSettings.composeOnGpu` and `RasterConfig::composeOnGpu`: a GPU
  backend may draw straight into a frame the display builds on the GPU,
  leaving the CPU buffer with only the 2D drawn after the meshes. On by
  default; off for a scene that reads the whole frame back.
- `Mesh3D::revision` and `Texture3D::revision`, which change with the data so
  a GPU backend can keep its uploads. Mesh assets and the built-in primitives
  set them (`NextRevision()`).
- `Mesh3DBackend::WritesBuffer`: whether a batch reached the frame through
  the buffer. Where the 2D is drawn on the GPU too (deki-rendering's
  `QuadBlit::BlitSink`), `Mesh3DPass` tells it after a batch that did (the
  software rasteriser, a GPU backend reading back), so the meshes stay
  between the 2D drawn before and after them. The pass itself says it writes
  nothing (`RenderPass::WritesBuffer`).

### Fixed
- Tint colours were packed in the wrong byte order (`ToRGBA8888` where
  materials keep 0xAABBGGRR), so any tint but white came out with its
  channels swapped. With the default tint, opaque black, that turned every
  mesh red. The default is now white, as its tooltip always said; a scene
  that saved the old default now draws its meshes black, as it asks.
- Big-endian boards (`DEKI_RGB565_BIG_ENDIAN`): RGB565 into an RGB565
  framebuffer came out byte-swapped, while every other framebuffer format was
  right. Meshes now hold RGB565 and RGB565A8 textures in memory's byte order
  once loaded, as images do, and the rasteriser reads and writes 565 values
  in that order. Nothing changes on little-endian boards.

## 0.22.0

### Changed
- `minEngine` 0.22.0: built against engine 0.22.0. A build of this package
  from before does not load and is rebuilt.

## 0.19.0

### Changed
- `minEngine` 0.19.0: built against engine 0.19.0, whose component metadata records the package each class is in. A build of this package from before does not load and is rebuilt.

### Added
- Japanese, Simplified Chinese and Korean: `editor/lang/ja.json`, `zh.json`
  and `ko.json` translate the names, tooltips and enum values this
  package's components show in the Inspector.
- The package's editor text goes through the editor's translation (`Tr`), so
  it shows in the editor's language. Needs the editor release that adds
  `Localization.h`; raise `minEngine` to it when releasing.

## 0.18.0

### Changed
- `minEngine` 0.18.0. Reflection ABI 21: the package must be rebuilt.
- **Names follow the code style** (deki-engine/docs/codestyle): types, functions and enum values are PascalCase, constants kPascalCase, members m_PascalCase, locals and parameters camelCase. The code is formatted with clang-format 22.
- The functions the editor finds by name are PascalCase: Deki3DRegisterComponents, Deki3DGetAutoComponentCount, Deki3DEnsureRegistered and the rest. Built against engine ABI 21; a build of this package from before does not load and is rebuilt.
- Renamed: `MeshAttribute_Position` and the other mesh flags are `MeshAttributePosition`, ...; `MeshMaterial_AlphaTest` is `MeshMaterialAlphaTest`; `AssetTypeName` is `kAssetTypeName`.

### Removed
- Reading version 3 mesh files (before 0.17.0). The editor builds them again.
- The loader for `Camera3DComponent`, the 3D camera of scenes saved before
  0.17.0. Open and save such a scene with 0.17 first.
- The former names from before 0.16.0 (bare class names, and deki-gpio's
  `DekiEsp32::ESP32PinSetup`). A scene that old is upgraded with 0.17 first.

## 0.17.0

### Added
- A model's texture takes Max Size from its `.data` file (per target, like an
  image's): the stored powers of two are capped by it, and by 256 when it has
  none. `CompileObjToMesh` takes `maxTextureSize`. The per-target entry's
  object form (`{"format", "maxSize"}`) reads, as does the older string.
- **Every format.** Meshes draw into RGB565, RGB888, ARGB8888 and RGB565A8
  framebuffers, and textures can be RGB565, RGB565A8, RGB888, RGBA8888 or
  alpha-only. The RGB565-into-RGB565 path is the loop it always was. A texel
  with alpha below half is a hole when the material has alpha test, which the
  importer turns on for a texture with transparent pixels.
- Imported models store their texture in the format their `.data` settings
  and the target ask for (Automatic follows the target's screen), and export
  per target. Mesh files are version 4 (a format byte per texture); version 3
  files still load as RGB565.
- `Deki3DTests`: every texture format into every framebuffer format, cutout,
  and the mesh file. The two standalone programs moved to `tests/standalone/`.

### Changed
- `minEngine` 0.17.0. Reflection ABI 20: the package must be rebuilt.
- **The scene camera holds the lens.** `Camera3DComponent` is now
  `Mesh3DSettings` (tiles, retro switches, light, threads); its field of view
  and clip planes moved to `DekiRendering::CameraComponent`, which draws meshes
  when its projection is Perspective. The editor moves an old scene's values
  onto the camera when it loads it.
- The field of view is vertical on every screen, like the orthographic
  camera's height, so meshes and sprites line up on every screen.

### Fixed
- A firmware build drew no 3D: the mesh render pass registers from a static
  object in a file nothing referenced, which a static link drops. The
  package's system init now keeps it (seen under QEMU with its new display:
  the test scene's model now draws, matching the editor).
- A mesh too big for a board's memory rebooted it: the loader read the file,
  and the asset kept its vertices, indices and texture, in std::vectors on the
  internal heap, which abort when full. They are Deki::Buffers now, the big
  ones External (PSRAM where the board has it): a mesh that does not fit logs
  "no room for ..." and does not load, and with PSRAM it loads there
  (verified under QEMU: 201 KB external, 1 KB internal).
- A firmware build has a Mesh loader. It was registered only by a static
  object in a file nothing referenced, which a static link drops;
  `Deki3D_InitSystem` (the package's system init) registers it now.
- Removed an `if` with an empty body from the rasteriser, which ESP-IDF 6's
  GCC 15 build rejects. It did nothing either way.

## 0.16.0

### Changed
- **Moved into the `Deki3D` namespace.** Every component was declared at global
  scope, which made its identity a bare class name — the name a scene file
  stores and the name the registry keys on — so two packages defining one name
  collided there with nothing to tell them apart. Each component carries
  `DEKI_FORMER_NAME` with the name it was saved under before, so existing
  scenes load unchanged and are written back qualified on the next save.
  Code naming these types needs the namespace: `using namespace Deki3D;` or a
  qualified name.
- Enum properties are stored by name rather than by number, so appending to an
  enum or reordering one no longer changes what a saved scene means. Files
  written before this still read.
- `minEngine` 0.16.0. Reflection ABI 17: the package must be rebuilt.

## 0.15.0

### Changed
- No changes of its own. Released alongside engine 0.15.0 so `minEngine`
  tracks the engine version.

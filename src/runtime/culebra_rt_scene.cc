// `Scene` facade — raylib backend (v2: lighting + custom meshes).
//
// v1 validated the retained-scene + fluent-node architecture with flat-colour
// shapes. v2 adds:
//   * a directional-sun + ambient lighting shader (escapes raylib's unlit
//     DrawCube), so shapes read as solid 3D — `sun()` / `ambient()`.
//   * custom triangle meshes built by scalar push (`add_mesh()` -> vertex/tri/
//     build), since wrap can't marshal arrays on the JIT path. Track surfaces.
//
// Shapes are drawn as lit Models via DrawMesh with an explicit world matrix, so
// the parent/child hierarchy composes through raymath instead of the rlgl stack.
// Node handles stay owning (shared_ptr); fluent setters stay borrowed_method.
//
// Built into the driver (and force-loaded into `culebra build` outputs that name
// Scene) with -DCULEBRA_ENABLE_SCENE=ON; raylib + SDL3 come from the vendored
// submodules and CULEBRA_SCENE_LINK. No `culebra wrap` step.

// Windows puts three of raylib's names in <windows.h> too: GDI's Rectangle()
// hides `struct Rectangle` (a class name loses to a function name in the same
// scope), and USER32's CloseWindow(HWND) / ShowCursor(BOOL) are a different
// signature for the same extern "C" symbol. raylib's own raudio.c cuts them the
// same way. This has to be here rather than in os_compat.h, which is what
// wrap.h reaches <windows.h> through: every other TU keeps the full API, and
// nothing in culebra calls into GDI or USER32 anyway (SDL and raylib do their
// own windowing).
#if defined(_WIN32)
#define NOGDI   // Rectangle() and the rest of the drawing API
#define NOUSER  // CloseWindow(), ShowCursor() and the rest of the window API
#endif

#include <base/io_record.h>  // --record-io: view.font(path)
#include <base/read_rest.h>
#include <interop/value_args.h>
#include <interop/wrap.h>
#include <stdlib/pixel_size.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <limits>
#include <unordered_set>
#include <vector>

#include "raylib.h"     // vendored: vendor/raylib/src (added to include path by CMake)
#include "raymath.h"
#include "rlgl.h"       // FBO / shader / matrix stack for shadows
#include "external/glad.h"  // glPolygonOffset and others rlgl doesn't wrap (glad lives in libraylib.a)
#include "base/packable.h"      // fixed_hash_bytes
#include "stdlib/keynames.h"    // key / pad names, shared with the Canvas backend
#include "stdlib/os_window.h"   // fullscreen as the OS has it, shared with Canvas
#include "culebra_joystick.h"   // generic joysticks, shared with the Canvas backend

namespace gfx {

// A channel saturates at the ends of its range. The cast alone would wrap —
// 256 to black, -1 to full — turning an off-by-one brightness tweak into the
// opposite colour.
static unsigned char chan(int64_t v) {
  return (unsigned char)(v < 0 ? 0 : v > 255 ? 255 : v);
}

static Color col(int64_t r, int64_t g, int64_t b, int64_t a = 255) {
  return Color{chan(r), chan(g), chan(b), chan(a)};
}

// 0-255 RGB to a normalized linear-ish Vector3, scaled by `k` (light intensity).
// `k` is deliberately not clamped: intensity above 1 is a brighter light.
static Vector3 rgb01(int64_t r, int64_t g, int64_t b, double k = 1.0) {
  return Vector3{(float)(chan(r) / 255.0 * k), (float)(chan(g) / 255.0 * k),
                 (float)(chan(b) / 255.0 * k)};
}

// raylib reports a graphics device it could not create with LOG_FATAL, and its
// default log handler exits the process — the View ctor never gets to turn the
// failure into an error the script can see. Printing without exiting lets
// InitPlatform's failure reach InitWindow, which reports it through
// IsWindowReady() like any other (same shape as the Canvas backend's handler).
// Body identical to the Canvas backend's: raylib holds ONE process-global
// callback slot, so whichever TU installs last serves both — the bodies must
// agree, with verbosity left to each TU's SetTraceLogLevel (raylib applies it
// before the callback).
static void trace_log(int level, const char* text, va_list args) {
  if (level < LOG_WARNING) return;
  std::fprintf(stderr, "%s: ", level >= LOG_FATAL     ? "FATAL"
                               : level >= LOG_ERROR   ? "ERROR"
                                                      : "WARNING");
  std::vfprintf(stderr, text, args);
  std::fputc('\n', stderr);
}

// The surface shader: one directional sun + flat ambient, Lambert diffuse.
// raylib provides mvp / matProjection / matModel / matNormal / colDiffuse; we add lightDir,
// lightColor, ambient. GLSL 330 (raylib's desktop GL backend).
//
// The fragment shader is one source and six programs (SurfaceShader): LIT is
// everything a light needs (the normal, the shadow cascades, specular, the
// reflected sky), SHADE an unlit surface's mat.shade, never with LIT, and
// DISCARD the ways a fragment is dropped
// (distance_fade, edge_fade, cutout, alpha_to_coverage). A surface is drawn by the program that holds only
// what its material asks for: an unlit one computes no lighting to throw
// away, and a program with no `discard` in it lets the GPU reject hidden
// fragments before it shades them (early depth, a tiled GPU's hidden-surface
// pass), which one `discard` anywhere in the source turns off for every
// surface it draws.
//
// The vertex shader is the same text for all six: two surfaces that share an edge or a
// plane (a marking on its runway, a cutout layer over its ground) may be
// drawn by two of the programs, and their vertices must land on the same
// bits or the samples along the edge go to the wrong one.
//
// The depth comes of w and the lens's two numbers (z = B - A w, a perspective's,
// which every pass drawn with it has), not of mvp's own row for z: the two
// round apart far from the node's origin, and a wall behind shows through.
static const char* kVS = R"(#version 330
in vec3 vertexPosition;
in vec3 vertexNormal;
in vec2 vertexTexCoord;
in vec4 vertexColor;
uniform mat4 mvp;
uniform mat4 matProjection;
uniform mat4 matModel;
uniform mat4 matNormal;
uniform vec4 uvXform;     // per-material UV scale.xy + offset.zw (tiling, flips)
uniform vec4 detailXform; // the detail texture's, from the mesh's own UVs
uniform vec3 viewPos;     // the camera, as the fragment shader has it
out vec3 fragNormal;
out vec3 fragWorld;
// The vertex from the camera: taken here, before it is interpolated, so a
// fragment's neighbours differ by small numbers even far from the origin.
out vec3 fragEye;
out vec2 fragUV;
out vec2 fragDetailUV;
out vec4 fragColor;
void main() {
  fragNormal = normalize((matNormal * vec4(vertexNormal, 0.0)).xyz);
  fragWorld = (matModel * vec4(vertexPosition, 1.0)).xyz;
  fragEye = fragWorld - viewPos;
  fragUV = vertexTexCoord * uvXform.xy + uvXform.zw;
  fragDetailUV = vertexTexCoord * detailXform.xy + detailXform.zw;
  fragColor = vertexColor;
  gl_Position = mvp * vec4(vertexPosition, 1.0);
  gl_Position.z = matProjection[3][2] - matProjection[2][2] * gl_Position.w;
}
)";

// What every lit-pass fragment shader ends with, the lit one and the line one
// alike: the distance fade, the fog, and the output the pass wants. A line and
// a surface at the same spot must fade and report depth the same way.
static const char* kGLSL_FINISH = R"(
uniform vec3 viewPos;     // camera position (specular + fog distance)
uniform vec2 fade;        // (gone, whole) distances; equal: no distance fade
uniform vec3 fogColor;
uniform vec2 fogTo;       // fog carries a colour to fogColor * x + y (BlendRule)
uniform float fogStart;   // fogStart huge => fog effectively off
uniform float fogEnd;
uniform vec2 heightFog;   // (density, falloff); density 0 => distance fog above
uniform float fogOn;      // 0: fog does not reach this surface
uniform float opacity;    // 0..1: node x material; a surface's texture alpha and a line's edges multiply it
// Which pass: 0 = opaque, alpha carries depth for the post stack; 1 = the
// transparent pass, colour times coverage (BlendRule), and the blend leaves the
// destination's alpha (the depth) alone; 2 = opaque into a render target,
// alpha 1: what a cutout keeps covers its pixel whole, whatever its texture's
// alpha there.
uniform float alphaMode;
// The 4x4 ordered-dither thresholds (Bayer): each 2x2 block holds an even
// spread too, so a 2x resolve averages four levels and a 4x one all sixteen.
const float kBayer[16] = float[16](0.0, 8.0, 2.0, 10.0, 12.0, 4.0, 14.0, 6.0,
                                   3.0, 11.0, 1.0, 9.0, 15.0, 7.0, 13.0, 5.0);
// This pixel's threshold of the dither, (0, 1): a share k of a surface's
// pixels is kept, or takes a colour, where the threshold is below k. Every
// share a pixel is weighed by reads the same threshold, so two shares of one
// surface overlap as far as they can: the pixels the smaller keeps, the
// larger keeps too.
float ditherAt() {
  ivec2 cell = ivec2(gl_FragCoord.xy) & 3;
  return (kBayer[cell.y * 4 + cell.x] + 0.5) / 16.0;
}
// Distance fade: the share of the pixels kept goes from none at `gone` to all
// at `whole`, by the eye's distance to `world`. A fading-out one (gone > whole)
// reads each threshold as its complement, so the pair with the two distances
// swapped keeps every pixel exactly once.
bool fadeDrops(vec3 world) {
  if (fade.x == fade.y) return false;
  float kept = clamp((length(world - viewPos) - fade.x) / (fade.y - fade.x), 0.0, 1.0);
  float t = ditherAt();
  return kept < (fade.x > fade.y ? 1.0 - t : t);
}
vec4 finish(vec3 col, vec3 world, float cover) {
  // Distance fog (off when fogStart is set very large).
  float dist = length(world - viewPos);
  float fogF = clamp((dist - fogStart) / max(fogEnd - fogStart, 1.0), 0.0, 1.0);
  if (heightFog.x > 0.0) {
    // Exponential height fog: density(y) = d0 * exp(-k * y). Optical depth
    // along the eye-to-fragment line is d0 * dist * (exp(-k*yE) - exp(-k*yP))
    // / (k * (yP - yE)); written as exp(-k*yE) * (1 - exp(-e)) / e with
    // e = k * (yP - yE), whose e -> 0 limit (a level line, or k = 0) is 1.
    float k = heightFog.y;
    float e = k * (world.y - viewPos.y);
    float g = abs(e) < 1e-3 ? 1.0 - 0.5 * e : (1.0 - exp(-e)) / e;
    float tau = heightFog.x * dist * exp(min(-k * viewPos.y, 60.0)) * g;
    fogF = 1.0 - exp(-tau);
  }
  col = mix(col, fogColor * fogTo.x + fogTo.y, fogF * fogOn);
  // Opaque pass: alpha carries linear camera depth (0=near .. 1=far) for the
  // post pass's SSAO + depth-of-field — packing it here avoids a second
  // sampler on macOS. Transparent pass: the colour is clipped to 0..1 before
  // the coverage weighs it, as the target would clip it before blending.
  if (alphaMode < 0.5) return vec4(col, clamp(dist / 3000.0, 0.0, 1.0));
  return alphaMode < 1.5 ? vec4(clamp(col, 0.0, 1.0) * cover, cover) : vec4(col, 1.0);
}
)";

static const char* kFS = R"(
in vec3 fragWorld;
in vec3 fragEye;
in vec2 fragUV;
in vec2 fragDetailUV;
in vec4 fragColor;
uniform sampler2D texture0;
// The detail texture rides the OCCLUSION map slot (texture4), as the normal
// map rides ROUGHNESS.
uniform sampler2D detailMap;
uniform float detailStrength;   // 0 = no detail texture
uniform float detailMasked;     // 1: texture0's alpha is the detail's strength, not coverage
uniform float detailOutside;    // under detailMasked, the strength where the alpha is 0
uniform float detailFilter;     // detailMap sampled here, as texelFilter says of texture0
uniform float detailBias;       // detailMap's mip_bias, as texelBias is texture0's
uniform float detailAniso;      // detailMap's anisotropy, as texelAniso is texture0's
uniform float lodBias;          // log2 of a supersampled pass's factor, else 0
uniform float texelFilter;      // texture0 sampled here: 1 "point_coverage", 2 "point_majority"
uniform float texelBias;        // texture0's mip_bias: levels added to the one picked
uniform float texelAniso;       // texture0's anisotropy: the most reads along a footprint
uniform vec4 colDiffuse;
uniform vec3 emissive;    // added after lighting, before fog
uniform vec3 skyTop;      // zenith colour (also drives reflections)
uniform vec3 skyBot;      // horizon colour
// reflect_sky: (F0, strength, masked); strength 0 = none. Masked, texture0's
// alpha is where the surface reflects, not its coverage.
uniform vec3 skyReflect;
// The sun in what reflect_sky mirrors: its strength (0: none), the variance of
// the slopes of the waves that spread it, and how the detail texture breaks it.
uniform vec3 skySun;
uniform vec3 lightDir;     // the way the sun's light goes, and its colour
uniform vec3 lightColor;

// mat.smooth: 1, the surface faces as its mesh's normals say.
uniform float smoothed;

// Square to the surface's plane, either way and of any length, worked out from
// the pixel's neighbours (fragEye's, which stay precise far from the origin),
// so a mesh needs no normals. Derivatives: not under a branch pixels differ on.
vec3 surfacePlane() { return cross(dFdx(fragEye), dFdy(fragEye)); }

// The way the surface faces, unit, on the eye's side of it: square to its
// `plane` (surfacePlane's); or, smoothed, the mesh's normals blended
// across the face. Those are turned by the plane's side, not the eye's: near an
// outline a blended normal leans past edge-on on a face still seen. One the
// vertex shader could not normalize (NaN by here) leaves the plane.
vec3 surfaceFacing(vec3 plane, vec3 normal) {
  vec3 n = normalize(plane);
  if (dot(n, fragEye) > 0.0) n = -n;
  if (smoothed < 0.5 || !(length(normal) > 0.0)) return n;
  vec3 s = normalize(normal);
  return dot(s, n) < 0.0 ? -s : s;
}

// reflect_sky's Fresnel (Schlick's) at cosine `c`
float skyFresnel(float c) {
  return skyReflect.x + (1.0 - skyReflect.x) * pow(1.0 - clamp(c, 0.0, 1.0), 5.0);
}

// The gradient sky view.sky gives, in direction `dir`: what surfaces mirror.
vec3 skyGradient(vec3 dir) {
  return mix(skyBot, skyTop, clamp(dir.y, 0.0, 1.0));
}
#ifndef LIT
// view.sun_shadows: the sun's depth over four slices of the view, near to far,
// each slice's texel in metres; and mat.baked_sun: a surface whose colours hold
// the sun's light already, by how squarely it faces it.
uniform sampler2DArrayShadow sunMap;
uniform mat4 sunVP[4];
uniform vec4 sunTexel;    // metres a texel, a slice; x 0: no shadows
uniform vec4 sunLayer;    // where each slice lies in sunMap
uniform float sunReach;   // metres from the eye the shadows go to
uniform vec3 sunKeep;     // the sun's light and the sky's, as the colours hold them
uniform vec3 skyKeep;
#ifdef SHADE
// mat.shade: the way to its light, and the light a surface facing it at cosine
// `w` or less, and at `w` or more, is drawn in.
uniform vec3 shadeTo;
uniform vec4 shadeLow;
uniform vec4 shadeHigh;
#endif
uniform vec4 bakedSun;    // mat.baked_sun: (floor, lo, hi, the floor it is given); w 0: none

// How much of a tent five texels wide about `q` on a slice the sun reaches:
// an edge that runs askew to the texels comes out a straight ramp, where one
// filtered read steps with them. Nine filtered reads, each placed between the
// texels so that its own blend weighs them as the tent does.
float sunRead(vec3 q, float layer) {
  vec2 size = vec2(textureSize(sunMap, 0).xy);
  vec2 at = q.xy * size + 0.5, base = floor(at), f = at - base;
  base -= 0.5;
  vec2 w[3] = vec2[3](4.0 - 3.0 * f, vec2(7.0), 1.0 + 3.0 * f);
  vec2 o[3] = vec2[3]((3.0 - 2.0 * f) / w[0] - 2.0, (3.0 + f) / w[1], f / w[2] + 2.0);
  float lit = 0.0;
  for (int y = 0; y < 3; y++)
    for (int x = 0; x < 3; x++)
      lit += w[x].x * w[y].y *
             texture(sunMap, vec4((base + vec2(o[x].x, o[y].y)) / size, layer, q.z));
  return lit / 144.0;
}

// The share of the sun's light that reaches `world`, of a surface facing `n`:
// read from the finest slice that holds it, the surface moved off itself by
// as many of its texels as the read is wide to a side.
float sunlit(vec3 world, vec3 n, vec3 toSun) {
  for (int i = 0; i < 4; i++) {
    vec3 at = world + (n * 2.5 + toSun) * sunTexel[i];
    vec3 q = (sunVP[i] * vec4(at, 1.0)).xyz * 0.5 + 0.5;
    vec2 off = abs(q.xy - 0.5);
    if (max(off.x, off.y) > 0.49 || q.z <= 0.0 || q.z >= 1.0) continue;
    return sunRead(q, sunLayer[i]);
  }
  return 1.0;
}
// The light a baked surface holds: `least` of it all in shade, and `sun` of the rest.
vec3 bakedLight(float least, float sun) {
  return skyKeep * least + sunKeep * (1.0 - least) * sun;
}
#endif
#ifdef DISCARD
// Per-material (see Material): the coverage a surface drops fragments by.
uniform float cutoff;     // > 0: discard where coverage is below it (leaf cards)
// alpha_to_coverage: 1 when the vertex colour's alpha is the share of the
// pixels kept, by the dither
uniform float alphaCover;
// This pixel's threshold for alpha_to_coverage, (0, 1): the dither's, made
// 256 levels fine by the 4x4 block it is in (each block holds the sixteen
// coarse ones, so a 4x resolve still averages them all into an output pixel,
// and a share under a sixteenth shows as a share of the blocks, not none or a
// sixteenth), and shifted by an amount of its triangle's own (the golden
// ratio's steps): two triangles of a mesh over one another keep pixels apart,
// on average a share of what the other left, as two blended ones would.
float coverThreshold() {
  ivec2 block = (ivec2(gl_FragCoord.xy) >> 2) & 3;
  float fine = (kBayer[block.y * 4 + block.x] + 0.5) / 16.0 - 0.5;
  return fract(ditherAt() + fine / 16.0 + float(gl_PrimitiveID) * 0.6180339887);
}
#endif
// edge_fade: (gone, whole, 1 when the facing is the texture's alpha, 2 when
// the alpha is the facing the edge stands at); gone == whole: none.
uniform vec3 edgeFade;
// rim: the way its light goes (from the light into the scene), its share k
// (w), and the colour it adds; black: none.
uniform vec4 rimDir;
uniform vec3 rimColor;
out vec4 finalColor;
// Every program's: unlit ones read it for edge_fade, rim and mat.smooth.
in vec3 fragNormal;

// The facing the edge stands at, with the edge inset: texture0's alpha
// between its texels' middles, whatever its own filter. The surface turns from
// pixel to pixel, so an alpha that stepped at a texel's side would step the
// edge there.
float insetAt(vec2 uv) {
  vec2 size = vec2(textureSize(texture0, 0));
  vec2 p = uv * size - 0.5;
  vec2 i = floor(p), f = p - i;
  return mix(mix(textureLod(texture0, (i + vec2(0.5, 0.5)) / size, 0.0).a,
                 textureLod(texture0, (i + vec2(1.5, 0.5)) / size, 0.0).a, f.x),
             mix(textureLod(texture0, (i + vec2(0.5, 1.5)) / size, 0.0).a,
                 textureLod(texture0, (i + vec2(1.5, 1.5)) / size, 0.0).a, f.x), f.y);
}
// How squarely the surface faces the eye, 0 seen edge-on to 1 head on: from
// the mesh's normals, or the texture's alpha where edge_fade says so (a card
// carrying the facing of what it pictures). A normal the vertex shader could
// not normalize (a zero one, NaN by here, fails l > 0) faces it. With the edge
// inset, what faces the eye less than the alpha is past the edge, and the rest
// faces it as a ball whose outline is where that facing is does: a ball's
// facing squared falls evenly with the square of the way from its middle, from
// 1 there to 0 at its outline.
float facing(vec4 tex) {
  if (edgeFade.z > 0.5 && edgeFade.z < 1.5) return tex.a;
  float l = length(fragNormal);
  float c = l > 0.0 ? abs(dot(fragNormal / l, normalize(-fragEye))) : 1.0;
  if (edgeFade.z < 1.5) return c;
  float at = insetAt(fragUV);
  return at < 1.0 ? sqrt(max(c * c - at * at, 0.0) / (1.0 - at * at)) : 0.0;
}
#ifdef DISCARD
// Edge fade: the share of the pixels kept goes from none at facing `gone` to
// all at `whole`, by the same dither as the distance fade.
bool edgeDrops(float c) {
  if (edgeFade.x == edgeFade.y) return false;
  return clamp((c - edgeFade.x) / (edgeFade.y - edgeFade.x), 0.0, 1.0) < ditherAt();
}
#endif

#ifdef LIT
// Shadow cascades carried on raylib's own material-map samplers (texture1 =
// MAP_SPECULAR, texture2 = MAP_NORMAL) — the same proven binding path as
// texture0. Binding them as ad-hoc extra samplers read a zero texture on macOS.
uniform sampler2D texture1;     // near cascade (tight, crisp)
uniform sampler2D texture2;     // far cascade (wide)
// The normal map rides the ROUGHNESS map slot (texture3) — the same working
// material path as the cascades. Meshes carry no tangents, so the tangent
// frame is rebuilt per fragment from screen-space derivatives of position
// and UV (Schüler's method): exact on flat faces, good enough on curved ones.
uniform sampler2D normalMap;
uniform float normalStrength;   // 0 = no normal map
uniform mat4 lightVP0;
uniform mat4 lightVP1;
uniform vec3 ambient;
uniform float metallic;   // 0 dielectric .. 1 metal
uniform float roughness;  // 0 glossy .. 1 matte

// Analytic environment for image-based reflections: the same gradient sky we
// draw behind the scene, evaluated in an arbitrary direction, plus a sun disc.
// The lower hemisphere fades to a dim ground tone. No cubemap needed.
vec3 envColor(vec3 dir, vec3 sunDir, vec3 sunCol) {
  vec3 ground = mix(skyBot, vec3(0.13, 0.14, 0.12), 0.6);
  float up = dir.y;
  vec3 env = mix(ground, skyGradient(dir), smoothstep(-0.15, 0.05, up));
  float s = max(dot(dir, -sunDir), 0.0);
  env += sunCol * (pow(s, 350.0) * 1.4 + pow(s, 9.0) * 0.12);   // disc + soft glow
  return env;
}

bool inRange(vec3 p) {
  return p.z <= 1.0 && p.x >= 0.0 && p.x <= 1.0 && p.y >= 0.0 && p.y <= 1.0;
}
float unpackDepth(vec4 c) {
  return dot(c, vec4(1.0, 1.0 / 255.0, 1.0 / 65025.0, 1.0 / 16581375.0));
}
float pcf(sampler2D sm, vec3 proj, float bias) {
  vec2 texel = 1.0 / vec2(textureSize(sm, 0));
  float lit = 0.0;
  for (int x = -1; x <= 1; x++)
    for (int y = -1; y <= 1; y++)
      lit += (proj.z - bias > unpackDepth(texture(sm, proj.xy + vec2(x, y) * texel))) ? 0.0 : 1.0;
  return lit / 9.0;
}
#endif
// "point_coverage" at one mip level: inside a texel its colour as is, across
// an edge a ramp one pixel (`span`, in uv) wide, so each side counts by the
// share of the pixel it covers. A pixel wider than a texel reads bilinear.
vec4 coverLevel(sampler2D s, vec2 uv, float level, vec2 span) {
  vec2 size = vec2(textureSize(s, int(level)));
  vec2 p = uv * size;
  vec2 w = max(min(span * size, vec2(1.0)), vec2(1e-6));
  vec2 edge = floor(p + 0.5);
  p = edge + clamp((p - edge) / w, -0.5, 0.5);
  return textureLod(s, p / size, level);
}
// "point_majority" magnified: of the four texels bilinear filtering blends,
// the colour whose texels hold the most of its weight (the first of a tie).
// Each pixel takes one texel's colour, and a region's outline runs where its
// weight crosses its neighbour's, a curve through the texel corners rather
// than their square edges.
bool sameTexel(vec4 a, vec4 b) { return all(lessThan(abs(a - b), vec4(0.5 / 255.0))); }
vec4 majority(sampler2D s, vec2 uv) {
  vec2 size = vec2(textureSize(s, 0));
  vec2 p = uv * size - 0.5;
  vec2 i = floor(p), f = p - i;
  vec4 c[4] = vec4[4](textureLod(s, (i + vec2(0.5, 0.5)) / size, 0.0),
                      textureLod(s, (i + vec2(1.5, 0.5)) / size, 0.0),
                      textureLod(s, (i + vec2(0.5, 1.5)) / size, 0.0),
                      textureLod(s, (i + vec2(1.5, 1.5)) / size, 0.0));
  float w[4] = float[4]((1.0 - f.x) * (1.0 - f.y), f.x * (1.0 - f.y),
                        (1.0 - f.x) * f.y, f.x * f.y);
  int best = 0;
  float top = -1.0;
  for (int a = 0; a < 4; a++) {
    float s = 0.0;
    for (int b = 0; b < 4; b++) s += sameTexel(c[a], c[b]) ? w[b] : 0.0;
    if (s > top) { top = s; best = a; }
  }
  return c[best];
}
// The levels the hardware would pick (lodBias and the texture's own `bias`
// included), each read by coverLevel and blended as trilinear blends them.
// "point_majority" reads the majority where a texel spans two pixels or more,
// point_coverage where it spans one or fewer, and blends the two between.
// With `aniso` above 1 a footprint longer one way than the other (a wall seen
// slantwise) is read as EXT_texture_filter_anisotropic reads it, up to `aniso`
// reads spread along its long axis, so what it is not shrunk along keeps its
// texels. The level is where it parts from the extension, whose
// log2(Pmax / N), N rounded up, reads up to a level finer than the short axis
// and jumps a level as N steps; a texel narrower than the pixel then comes and
// goes as the eye moves. Here the level is never finer than the short axis
// (nor than the long one over `aniso`), and it moves with the footprint's
// shape without a jump: up to 1.5 to 1 it is the long axis's, as with one read
// (a wall seen nearly square on keeps its level, and so its calm), from 2 to 1
// the short axis's, and between the two it slides from one to the other.
// `s` is sampled as `mode` says (texelFilter's values): texture0 and the
// detail texture alike.
vec4 filtered(sampler2D s, vec2 uv, float mode, float bias, float aniso) {
  float shift = lodBias + bias;
  if (mode < 0.5) return texture(s, uv, shift);
  vec2 dx = dFdx(uv), dy = dFdy(uv);
  vec2 size0 = vec2(textureSize(s, 0));
  float lx = length(dx * size0), ly = length(dy * size0);
  vec2 major = lx >= ly ? dx : dy;
  vec2 minor = lx >= ly ? dy : dx;
  float pmax = max(lx, ly), pmin = min(lx, ly);
  float ratio = pmax / max(pmin, 1e-8);
  // the short axis times this: the ratio itself (the long axis) up to 1.5,
  // 1 from 2; min() keeps one read's level exactly the long axis's
  float widen = clamp(3.0 - ratio, 1.0, max(ratio, 1.0));
  float rho = max(max(pmax / max(aniso, 1.0), min(pmin * widen, pmax)), 1e-8);
  // the reads that cover the long axis at that level (a hair over a whole
  // number of them is that number, not one more)
  float n = clamp(ceil(pmax / rho - 0.01), 1.0, max(aniso, 1.0));
  float top = floor(log2(max(size0.x, size0.y)));
  float lod = clamp(log2(max(rho, 1e-8)) + shift, 0.0, top);
  float l0 = floor(lod);
  float t = lod - l0;
  // each read covers its share of the long axis
  vec2 span = abs(major) / n + abs(minor);
  vec4 c = vec4(0.0);
  for (float i = 0.0; i < n; i += 1.0) {
    vec2 at = uv + major * ((i + 0.5) / n - 0.5);
    vec4 r = coverLevel(s, at, l0, span);
    if (t > 0.0) r = mix(r, coverLevel(s, at, l0 + 1.0, span), t);
    c += r;
  }
  c /= n;
  if (mode < 1.5) return c;
  // magnified along the long axis too: a slanted footprint shrunk along it
  // is read along it, not by the one texel the majority takes
  float near = log2(max(pmax, 1e-8)) + shift;
  return near >= 0.0 ? c : mix(majority(s, uv), c, smoothstep(-1.0, 0.0, near));
}
void main() {
#ifdef DISCARD
  if (fadeDrops(fragWorld)) discard;
#endif
  // texture0 defaults to a 1x1 white texture, so untextured shapes are
  // unaffected (white * colour). A material can swap in a real texture.
  vec4 tex = filtered(texture0, fragUV, texelFilter, texelBias, texelAniso);
  // (worked out only for a material that reads it: a uniform branch)
  float c = edgeFade.x != edgeFade.y || rimColor != vec3(0.0) ? facing(tex) : 1.0;
  bool masked = detailMasked > 0.5 || skyReflect.z > 0.5;
  // an alpha that is the facing covers its texel whole wherever it is above 0,
  // one that is where the edge stands wherever it is
  float cover = opacity * (masked || edgeFade.z > 1.5 ? 1.0 : edgeFade.z > 0.5 ? step(1e-6, tex.a) : tex.a);
  // Added about grey 128, so a pattern averaging it — as its far mip levels
  // do — leaves the colour's mean alone.
  float wave = 0.0;   // the detail texture about its mean grey
  if (detailStrength != 0.0) {
    float k = detailMasked > 0.5 ? mix(detailOutside, detailStrength, tex.a) : detailStrength;
    vec3 d = filtered(detailMap, fragDetailUV, detailFilter, detailBias, detailAniso).rgb - 128.0 / 255.0;
    wave = dot(d, vec3(1.0 / 3.0));
    tex.rgb = clamp(tex.rgb + d * k, 0.0, 1.0);
  }
#ifdef DISCARD
  if (edgeDrops(c)) discard;
  if (cutoff > 0.0 && cover < cutoff) discard;
  // the alpha as the byte it was given, which interpolation may leave a hair
  // under 1 where all three corners are 255
  if (alphaCover > 0.5 && floor(fragColor.a * 255.0 + 0.5) <= coverThreshold() * 255.0) discard;
#endif
  vec3 base = fragColor.rgb * colDiffuse.rgb * tex.rgb;
  float sunHere = 1.0;   // the share of the sun's light that gets here (view.sun_shadows)
#ifdef LIT
  vec3 N = normalize(fragNormal);
  if (normalStrength > 0.0) {
    vec3 dp1 = dFdx(fragWorld), dp2 = dFdy(fragWorld);
    vec2 duv1 = dFdx(fragUV), duv2 = dFdy(fragUV);
    vec3 dp2perp = cross(dp2, N), dp1perp = cross(N, dp1);
    vec3 T = dp2perp * duv1.x + dp1perp * duv2.x;
    vec3 B = dp2perp * duv1.y + dp1perp * duv2.y;
    float invmax = inversesqrt(max(dot(T, T), dot(B, B)));
    vec3 nm = texture(normalMap, fragUV, lodBias).xyz * 2.0 - 1.0;
    nm.xy *= normalStrength;
    N = normalize(mat3(T * invmax, B * invmax, N) * normalize(nm));
  }
  vec3 L = -normalize(lightDir);
  float d = max(dot(N, L), 0.0);

  // Cascaded directional shadow: use the first cascade that contains the
  // fragment — near cascade for crisp close shadows, far for the rest.
  float bias = max(0.0035 * (1.0 - d), 0.0012);
  vec3 wp = fragWorld;
  float shadowLit = 1.0;
  vec4 l0 = lightVP0 * vec4(wp, 1.0);
  vec3 p0 = l0.xyz / l0.w * 0.5 + 0.5;
  if (inRange(p0)) {
    shadowLit = pcf(texture1, p0, bias);
  } else {
    vec4 l1 = lightVP1 * vec4(wp, 1.0);
    vec3 p1 = l1.xyz / l1.w * 0.5 + 0.5;
    if (inRange(p1)) shadowLit = pcf(texture2, p1, bias);
  }
  float shadow = mix(0.3, 1.0, shadowLit);

  // PBR-ish: metals have little diffuse; rough surfaces have weak/broad spec.
  vec3 diffuse = base * (ambient + lightColor * d * shadow) * mix(1.0, 0.25, metallic);

  vec3 V = normalize(viewPos - fragWorld);
  vec3 H = normalize(L + V);
  float shininess = mix(8.0, 120.0, 1.0 - roughness);
  float specStr = mix(0.05, 1.0, metallic) * (1.0 - roughness);
  vec3 specTint = mix(vec3(1.0), base, metallic);   // metals tint the highlight
  vec3 spec = specTint * lightColor *
              (pow(max(dot(N, H), 0.0), shininess) * specStr * shadow * step(0.0001, d));
  vec3 col = diffuse + spec;

  // --- image-based reflection: mirror the environment off the surface -------
  // Fresnel-weighted (metals reflect by base colour, dielectrics get a grazing
  // sheen); rough surfaces blur toward the average sky and reflect less.
  vec3 R = reflect(-V, N);
  vec3 envAvg = (skyTop + skyBot) * 0.5;
  vec3 env = mix(envColor(R, -L, lightColor), envAvg, roughness);
  vec3 F0 = mix(vec3(0.04), base, metallic);
  float ct = max(dot(N, V), 0.0);
  vec3 F = F0 + (max(vec3(1.0 - roughness), F0) - F0) * pow(1.0 - ct, 5.0);
  col += env * F * mix(1.0, 0.35, roughness);
#else
  // Unlit: the base colour as is, no light, shadow or reflection, but what
  // mat.shade gives it.
  vec3 col = base;
#ifdef SHADE
  float shadeT = (dot(surfaceFacing(surfacePlane(), fragNormal), shadeTo) - shadeLow.w) / (shadeHigh.w - shadeLow.w);
  col *= mix(shadeLow.rgb, shadeHigh.rgb, clamp(shadeT, 0.0, 1.0));
#endif
  if (bakedSun.w > 0.0 && sunTexel.x > 0.0) {
    vec3 n = surfaceFacing(surfacePlane(), fragNormal);
    vec3 toSun = -normalize(lightDir);
    float facing = dot(n, toSun);
    // Afar all of it is as the colours have it, by the way to the eye, which no
    // map drawn anew moves. The deeper floor goes long before the shadows do:
    // of faces a pixel or two wide it parts the lit from the unlit, and they
    // trade places from frame to frame.
    float away = length(fragEye) / sunReach;
    float near = 1.0 - smoothstep(0.75, 0.95, away);
    if (near > 0.0) {
      sunHere = facing > 0.0 ? sunlit(fragWorld, n, toSun) * smoothstep(0.0, 0.06, facing) : 0.0;
      sunHere = mix(1.0, sunHere, near);
      float t = clamp((facing - bakedSun.y) / (bakedSun.z - bakedSun.y), 0.0, 1.0);
      float least = mix(bakedSun.w, bakedSun.x, smoothstep(0.3, 0.95, away));
      col *= bakedLight(least, t * sunHere) / max(bakedLight(bakedSun.x, t), vec3(1e-4));
    }
  }
#endif
  // The sky the surface mirrors, by Schlick's Fresnel of the angle it is seen
  // at: F0 head on, all of it at grazing. The sky is the gradient alone, the
  // sun coming after it (skySun). The plane is read before the branch on the
  // mask, as derivatives must be; where it is 0 the rest is skipped.
  if (skyReflect.y > 0.0 || skySun.x > 0.0) {
    vec3 plane = surfacePlane();
    float w = skyReflect.z > 0.5 ? tex.a : 1.0;
    if (w > 0.0) {
      vec3 P = surfaceFacing(plane, fragNormal);
      vec3 V = normalize(-fragEye);
      col = mix(col, skyGradient(reflect(-V, P)), clamp(skyFresnel(dot(P, V)) * skyReflect.y * w, 0.0, 1.0));
      // The sun off the waves (Cox and Munk): the share of their slopes, a
      // normal spread about the plane, that turn it to the eye. It takes the
      // surface toward the sun's own colour and no brighter, and breaks up
      // where the detail texture is dark. None under the horizon.
      if (skySun.x > 0.0) {
        vec3 L = -normalize(lightDir);
        vec3 H = normalize(V + L);
        float c2 = max(dot(P, H) * dot(P, H), 1e-4);
        float D = exp((1.0 - 1.0 / c2) / skySun.y) / (skySun.y * c2 * c2);
        float g = skySun.x * smoothstep(0.0, 0.06, dot(P, L)) * skyFresnel(dot(V, H)) * D /
                  (4.0 * max(dot(P, V), 0.05)) * exp(skySun.z * wave);
        col = mix(col, lightColor, (1.0 - exp(-g)) * w * sunHere);
      }
    }
  }
  // The rim: a share of the pixels takes its colour, the more as the surface
  // is seen edge-on and the eye looks toward the light, by the dither.
  if (rimColor != vec3(0.0)) {
    float toward = max(dot(normalize(fragEye), -normalize(rimDir.xyz)), 0.0);
    float edge = 1.0 - c;
    if (rimDir.w * edge * edge * pow(toward, 4.0) > ditherAt()) col += rimColor;
  }
  col += emissive;
  finalColor = finish(col, fragWorld, cover);
}
)";

// A 3D line (Shape::Lines): each segment is a quad the vertex shader spreads
// across the screen to a width in pixels, as three.js's LineSegments2 does —
// GL_LINES is one pixel wide on a core profile, which a supersampled target
// would average down to a quarter of a pixel. Each of a quad's four vertices
// carries its own end, the other end (in the normal) and which corner it is
// (in the UV). An end behind the near plane is moved along the segment to it
// first, so the part in front still projects with its true direction.
//
// The quad reaches half a pixel past the line all round, and the fragment
// shader covers each pixel by the share of it the line takes (a box filter),
// so a line's brightness does not jump with where it falls between pixels —
// whole-sample coverage made a diagonal pulse by a fifth as it moved.
//
// What hides a line is never tested below its axis: a row of lights just
// above the ground, seen at a grazing angle, would lose the lower half of its
// width to the nearer ground below it, by an amount that changed with the
// fraction of a pixel it sat at. So the hardware depth test is off for lines,
// and the fragment shader compares the depth of the axis point beside it with
// the pass's depth (View::read_depth) in its own column, at its own
// row or the axis point's if that is higher. Above the axis it is its own
// pixel, so an edge crossing a light hides its upper half row by row, not all
// of it at once as the edge passes the axis (a light over a roof line popped
// as the eye crept). Clamping the row rather than picking a side of the
// segment keeps the sample continuous as a segment turns through vertical.
//
// Where a fragment sits relative to its segment is worked out from
// gl_FragCoord against the segment's start on the screen and its direction,
// handed over flat, not interpolated: a quad the near plane cuts is
// re-triangulated by the clipper, and llvmpipe's noperspective values then
// drifted.
//
// Every vertex of a segment works out the same numbers, from the segment's
// start to its end, never from its own end to the other: a
// compiler may round the two ends' transforms differently (Mesa's d3d12 does),
// and a quad whose two ends then took opposite directions collapsed to
// nothing. The direction is the projection's derivative at the start along the
// segment, taken from the ends' difference in the model: a straight segment
// projects to a straight line, so it is the direction from the start to the
// end on the screen, and a dot's is exactly zero wherever it is drawn, where
// the difference of its ends' projections was rounding noise that grew with
// the distance from the screen's centre. The segment's length on the screen
// and the window depth's change a pixel along it come from the same
// derivative, not from the two ends' projections, whose difference for a dot
// or a segment seen end on was that noise.
static const char* kVS_LINE = R"(#version 330
// A segment is an instance (upload_segments), its quad's corners told by
// gl_VertexID: every attribute is the segment's own.
in vec3 vertexPosition;   // the segment's start
in vec3 vertexNormal;     // and its end
in vec4 vertexColor;
in vec2 vertexTexCoord2;  // the segment's facing, octahedral; outside -1..1 none (facingOn)
uniform mat4 matModel;
uniform mat4 matView;
uniform mat4 matProjection;
uniform mat4 matNormal;
uniform vec2 targetSize;  // the pass's target, in its own pixels
uniform float halfWidth;  // in the target's pixels
uniform float worldHalf;  // > 0: half the width in world units, halfWidth unused
uniform float widest;     // > 0: a world width's most, in target pixels
uniform float nearPlane;
uniform float facingOn;   // 1: the node's segments carry vertexTexCoord2
// This end, interpolated along the segment: the world point of the axis a
// fragment lies beside, which the fog and the distance fade measure.
out vec3 fragWorld;
out vec4 fragColor;
// The segment's start in window x, y (target pixels) and depth; the
// direction the quad is spread by, the segment's length along it and the
// window depth's change a pixel along it. Every vertex of a segment works out
// the same, so the provoking one is any.
flat out vec3 segStart;
flat out vec4 segDir;
// The width at the segment's start and at its end, in target pixels: a
// world width's at each end's depth (at most `widest`), else the pass's
// (at least a pixel: the draw thins a narrower one). Flat, as segStart is,
// the fragment taking it along the segment by where it lies.
flat out vec2 segWide;
void main() {
  // The strip's corners: start+, start-, end+, end-.
  bool atStart = gl_VertexID < 2;
  float side = (gl_VertexID & 1) == 0 ? 1.0 : -1.0;
  vec3 p0 = vertexPosition, p1 = vertexNormal;
  vec4 w0 = matModel * vec4(p0, 1.0), w1 = matModel * vec4(p1, 1.0);
  vec4 a = matView * w0, b = matView * w1;   // eye space: -z is ahead
  vec4 run = matView * (matModel * vec4(p1 - p0, 0.0));   // start to end, eye space
  fragColor = vertexColor;
  float lim = -nearPlane;
  // A segment with a facing shows only while the eye is on its side of the
  // plane through the segment's start, every vertex of it deciding alike, so
  // the whole quad goes.
  bool away = false;
  if (facingOn > 0.5 && abs(vertexTexCoord2.x) <= 1.0) {
    vec2 f = vertexTexCoord2;
    vec3 n = vec3(f, 1.0 - abs(f.x) - abs(f.y));
    if (n.z < 0.0) n.xy = (1.0 - abs(n.yx)) * vec2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
    vec3 ne = mat3(matView) * (mat3(matNormal) * n);
    away = dot(-a.xyz, ne) <= 0.0;
  }
  if (away || (a.z > lim && b.z > lim)) {   // facing away, or all of it behind the eye: outside the clip volume
    fragWorld = w0.xyz;
    segStart = vec3(0.0);
    segDir = vec4(0.0);
    segWide = vec2(0.0);
    gl_Position = vec4(2.0, 2.0, 2.0, 1.0);
    return;
  }
  // The share of the run that is left of it in front of the near plane.
  float kept = 1.0;
  if (a.z > lim) {
    float t = (lim - a.z) / (b.z - a.z);
    a = mix(a, b, t);
    w0 = mix(w0, w1, t);
    kept = 1.0 - t;
  } else if (b.z > lim) {
    float t = (lim - b.z) / (a.z - b.z);
    b = mix(b, a, t);
    w1 = mix(w1, w0, t);
    kept = 1.0 - t;
  }
  vec4 ca = matProjection * a, cb = matProjection * b, dc = matProjection * run;
  vec2 halfSize = 0.5 * targetSize;
  // d runs start to end, and dz is the window depth's change with it (w is
  // positive in front of the near plane, so the derivatives' common 1 / w^2
  // is left out). The segment's length on the screen is the same derivative's,
  // over the two ends' w, so that of a dot is 0 and that of a segment seen end
  // on is its own, not the rounding of two projections; one under 1e-4 of a
  // pixel draws a square dot, at its start's depth.
  vec2 d = (dc.xy * ca.w - ca.xy * dc.w) * halfSize;
  float dz = 0.5 * (dc.z * ca.w - ca.z * dc.w);
  float len = length(d);
  float span = kept * len / (ca.w * cb.w);
  bool isDot = !(span > 1e-4);
  d = isDot ? vec2(1.0, 0.0) : d / len;
  // Across by the side, and out past this end by half the width (a square
  // cap, so the segments of a polyline meet without a notch), each plus the
  // half pixel the coverage ramps down over.
  float toward = atStart ? 1.0 : -1.0;
  vec4 c = atStart ? ca : cb;
  segWide = vec2(2.0 * halfWidth);
  if (worldHalf > 0.0) {
    // world units to target pixels at each end's depth (w, positive in
    // front of the near plane)
    float k = 2.0 * worldHalf * matProjection[1][1] * halfSize.y;
    segWide = vec2(k / ca.w, k / cb.w);
    if (widest > 0.0) segWide = min(segWide, vec2(widest));
    // a dot is a square: the larger end's width on both sides, as its
    // corners reach (both ends at nearly one place on the screen)
    if (isDot) segWide = vec2(max(segWide.x, segWide.y));
  }
  float reach = 0.5 * max(atStart ? segWide.x : segWide.y, 1.0) + 0.5;
  vec2 off = (vec2(-d.y, d.x) * side - d * toward) * reach;
  segStart = vec3(ca.xy / ca.w * halfSize + halfSize, ca.z / ca.w * 0.5 + 0.5);
  segDir = isDot ? vec4(d, 0.0, 0.0) : vec4(d, span, dz / len);
  c.xy += off / halfSize * c.w;
  gl_Position = c;
  fragWorld = atStart ? w0.xyz : w1.xyz;
}
)";

static const char* kFS_LINE = R"(
in vec3 fragWorld;
in vec4 fragColor;
flat in vec3 segStart;
flat in vec4 segDir;
uniform sampler2D texture0;   // the pass's depth so far (View::read_depth)
uniform vec2 targetSize;
uniform vec4 colDiffuse;
flat in vec2 segWide;
uniform float depthTest;  // 0: the material's depth_test(false)
uniform vec2 depthBias;   // the material's depth_bias: slope, and units in window depth
out vec4 finalColor;
float depthAt(ivec2 p) {
  return texelFetch(texture0, clamp(p, ivec2(0), ivec2(targetSize) - 1), 0).r;
}
// The depth slope of the surface at `at` along `step`, from the side that
// carries on as a plane through it (Turanszki's choice when rebuilding normals
// from depth): an outline has a jump on one side, and so has the seam of two
// coplanar surfaces only one of which is biased.
float slopeAlong(ivec2 at, ivec2 step, float c) {
  float n1 = depthAt(at - step), n2 = depthAt(at - 2 * step);
  float p1 = depthAt(at + step), p2 = depthAt(at + 2 * step);
  return abs(2.0 * n1 - n2 - c) < abs(2.0 * p1 - p2 - c) ? abs(c - n1) : abs(p1 - c);
}
float slopeAt(ivec2 p) {
  float c = depthAt(p);
  return max(slopeAlong(p, ivec2(1, 0), c), slopeAlong(p, ivec2(0, 1), c));
}
void main() {
  if (fadeDrops(fragWorld)) discard;
  // Along from the start and across from the axis, in target pixels, by the
  // direction the vertices spread the quad by; the axis point beside this
  // fragment, its depth carried on along the segment (NDC depth is affine
  // along a projected line).
  vec2 d = segDir.xy;
  float span = segDir.z;
  vec2 rel = gl_FragCoord.xy - segStart.xy;
  float along = dot(rel, d), across = dot(rel, vec2(-d.y, d.x));
  vec3 axis = vec3(segStart.xy + d * along, segStart.z + segDir.w * along);
  if (depthTest > 0.5) {
    // GL_LEQUAL of the axis point's depth at this fragment's pixel, raised
    // to the axis point's row when below it (window y runs up), offset as
    // glPolygonOffset offsets a surface: slope x the depth slope of the
    // surface there + units. A line given the bias of the surface it lies on
    // stays in front of it. The slope is the steepest of that pixel's and its
    // four neighbours': at the corner of a biased surface no side of the
    // pixel itself is plane.
    ivec2 at = ivec2(gl_FragCoord.x, max(gl_FragCoord.y, axis.y));
    float dz = 0.0;
    if (depthBias.x != 0.0) {   // the slope costs 45 reads; most lines have none
      dz = slopeAt(at);
      dz = max(dz, max(slopeAt(at + ivec2(1, 0)), slopeAt(at - ivec2(1, 0))));
      dz = max(dz, max(slopeAt(at + ivec2(0, 1)), slopeAt(at - ivec2(0, 1))));
    }
    if (axis.z + depthBias.x * dz + depthBias.y > depthAt(at)) discard;
  }
  // The width where this fragment lies along the segment (the inverse
  // depth a world width goes by is affine on the screen), drawn a pixel
  // wide at least; one narrower than that keeps its share of the light
  // across, and along it what a pixel-wide cap adds over its own (a dot's
  // light goes as its width squared, a long line's as its width).
  // (written out, not mix(): ends of one width give it exactly)
  float wide = segWide.x + (segWide.y - segWide.x) *
                               (span > 0.0 ? clamp(along / span, 0.0, 1.0) : 0.0);
  float halfW = 0.5 * max(wide, 1.0);
  float faint = wide < 1.0 ? wide * (span + wide) / (span + 1.0) : 1.0;
  float cover = clamp(halfW + 0.5 - abs(across), 0.0, 1.0) *
                clamp(halfW + 0.5 + min(along, span - along), 0.0, 1.0);
  finalColor = finish(fragColor.rgb * colDiffuse.rgb, fragWorld, opacity * cover * faint);
}
)";

// A lit-pass fragment shader: the version line, its #defines, the shared
// ending, the body.
static std::string with_finish(const char* body, const char* defs = "") {
  return std::string("#version 330\n") + defs + kGLSL_FINISH + body;
}

// Where one shader keeps the uniforms of kGLSL_FINISH (and its opacity), so
// the View sets the fog and the eye on every shader that ends with it.
struct FinishLocs {
  int viewpos = -1, fogcol = -1, fogstart = -1, fogend = -1, heightfog = -1;
  int fogon = -1, fogto = -1, alphamode = -1, opacity = -1;
  static FinishLocs of(const Shader& sh) {
    auto at = [&](const char* n) { return GetShaderLocation(sh, n); };
    return FinishLocs{at("viewPos"), at("fogColor"), at("fogStart"), at("fogEnd"),
                      at("heightFog"), at("fogOn"), at("fogTo"), at("alphaMode"),
                      at("opacity")};
  }
};

// What one draw tells kGLSL_FINISH besides its opacity: whether fog reaches it,
// where fog carries it (its blend's) and which pass it is in (alphaMode).
struct Ending {
  float fog_on, alpha_mode;
  Vector2 fog_to;
};

// A uniform of one program, sent only when its value changes. GL keeps a
// program's uniforms from draw to draw, and consecutive surfaces mostly share
// theirs; each one sent is its own glUseProgram and glUniform.
template <size_t N>
struct Uniform {
  int loc = -1;
  bool sent = false;
  float last[N]{};
  void set(const Shader& sh, const float* v) {
    if (loc < 0 || (sent && std::memcmp(last, v, sizeof last) == 0)) return;
    std::memcpy(last, v, sizeof last);
    sent = true;
    // raylib numbers FLOAT, VEC2, VEC3, VEC4 in a row
    SetShaderValue(sh, loc, v, SHADER_UNIFORM_FLOAT + (int)N - 1);
  }
};
static_assert(SHADER_UNIFORM_VEC4 == SHADER_UNIFORM_FLOAT + 3);

// The sampler of a map a material may leave out (the normal map, the detail
// texture). DrawMesh points it at the map's unit when the material has one.
// With none the map is left unbound, and the sampler goes back to unit 0,
// where texture0 always is: the program does not sample it then (its
// strength is 0), but Apple's GL logs a sampler left on a unit with no
// texture.
struct OptionalMap {
  int loc = -1;
  bool away = false;   // DrawMesh last pointed it at its own unit
  void use(const Shader& sh, bool bound) {
    if (!bound && away) {
      int unit = 0;
      SetShaderValue(sh, loc, &unit, SHADER_UNIFORM_INT);
    }
    away = bound;
  }
};

// The texture unit of view.sun_shadows' maps, past those DrawMesh binds.
constexpr int kSunUnit = 14;

// The surface shader's six programs, by what a material asks of it (kVS): lit
// and shaded never go together.
enum : unsigned { kSurfDiscard = 1, kSurfLit = 2, kSurfShade = 4, kSurfVariants = 6 };

// One of them: where it keeps its uniforms, and the raylib material that draws
// with it. DrawMesh binds every map that holds a texture, whether the program
// samples it or not, so each material carries only the maps its program reads.
struct SurfaceShader {
  Shader sh{};
  ::Material mat{};
  FinishLocs fin;
  // The lit programs' alone: -1 in the others, which SetShaderValue then
  // leaves out.
  int amb = -1, lvp0 = -1, lvp1 = -1;
  // Every program's.
  int dir = -1, lcol = -1, skytop = -1, skybot = -1, lodbias = -1;
  Uniform<1> metallic, rough, cutoff, alpha_cover, texfilter, texbias, texaniso, nstrength, detail_k, detail_masked, detail_outside, detail_filter, detail_bias, detail_aniso, smoothed, sun_reach;
  Uniform<1> fogon, alphamode, opacity;
  Uniform<2> fade, fogto;
  Uniform<3> emissive, sky_reflect, sky_sun, edge_fade, rim_color, sun_keep, sky_keep, shade_to;
  Uniform<4> shade_low, shade_high, uv, detail_uv, rim_dir, baked_sun, sun_texel, sun_layer;
  int sunvp = -1;
  OptionalMap normal_map, detail_map;

  void load(unsigned variant) {
    std::string defs = std::string(variant & kSurfLit ? "#define LIT\n" : "") +
                       (variant & kSurfShade ? "#define SHADE\n" : "") +
                       (variant & kSurfDiscard ? "#define DISCARD\n" : "");
    sh = LoadShaderFromMemory(kVS, with_finish(kFS, defs.c_str()).c_str());
    fin = FinishLocs::of(sh);
    auto at = [&](const char* n) { return GetShaderLocation(sh, n); };
    dir = at("lightDir"), lcol = at("lightColor"), amb = at("ambient");
    lvp0 = at("lightVP0"), lvp1 = at("lightVP1");
    skytop = at("skyTop"), skybot = at("skyBot"), lodbias = at("lodBias");
    metallic.loc = at("metallic"), rough.loc = at("roughness");
    cutoff.loc = at("cutoff"), alpha_cover.loc = at("alphaCover"), fade.loc = at("fade"), emissive.loc = at("emissive");
    texfilter.loc = at("texelFilter"), texbias.loc = at("texelBias"), texaniso.loc = at("texelAniso"), uv.loc = at("uvXform"), nstrength.loc = at("normalStrength");
    detail_uv.loc = at("detailXform"), detail_k.loc = at("detailStrength");
    detail_masked.loc = at("detailMasked"), detail_filter.loc = at("detailFilter");
    detail_outside.loc = at("detailOutside"), sky_reflect.loc = at("skyReflect");
    sky_sun.loc = at("skySun");
    detail_bias.loc = at("detailBias"), detail_aniso.loc = at("detailAniso");
    edge_fade.loc = at("edgeFade"), rim_dir.loc = at("rimDir"), rim_color.loc = at("rimColor");
    baked_sun.loc = at("bakedSun"), smoothed.loc = at("smoothed");
    shade_to.loc = at("shadeTo"), shade_low.loc = at("shadeLow"), shade_high.loc = at("shadeHigh");
    sunvp = at("sunVP"), sun_texel.loc = at("sunTexel"), sun_layer.loc = at("sunLayer");
    sun_reach.loc = at("sunReach");
    sun_keep.loc = at("sunKeep"), sky_keep.loc = at("skyKeep");
    // a unit of its own always: a shadow sampler may not share texture0's
    int unit = kSunUnit;
    SetShaderValue(sh, at("sunMap"), &unit, SHADER_UNIFORM_INT);
    fogon.loc = fin.fogon, fogto.loc = fin.fogto;
    alphamode.loc = fin.alphamode, opacity.loc = fin.opacity;
    // DrawMesh binds maps[i] to shader.locs[MAP_DIFFUSE + i]; raylib fills the
    // first three (texture0..2), so the other two slots are named here.
    sh.locs[SHADER_LOC_MAP_ROUGHNESS] = normal_map.loc = at("normalMap");
    sh.locs[SHADER_LOC_MAP_OCCLUSION] = detail_map.loc = at("detailMap");
    mat = LoadMaterialDefault();   // its diffuse map is the default 1x1 white
    mat.shader = sh;
  }
};

// Depth pass shaders. We write depth into the COLOR target as a packed RGBA
// value and sample THAT in the lit pass — sampling a real depth texture as a
// plain sampler2D returns a "zero texture" on this GL path (raylib warns
// "texture unloadable"), which made the whole scene read as shadowed.
static const char* kVS_DEPTH = R"(#version 330
in vec3 vertexPosition;
uniform mat4 mvp;
void main() { gl_Position = mvp * vec4(vertexPosition, 1.0); }
)";
static const char* kFS_DEPTH = R"(#version 330
out vec4 c;
void main() {
  float d = gl_FragCoord.z;
  vec4 e = vec4(d, fract(d * 255.0), fract(d * 65025.0), fract(d * 16581375.0));
  e -= e.yzww * vec4(1.0 / 255.0, 1.0 / 255.0, 1.0 / 255.0, 0.0);
  c = e;
}
)";

// The sun's depth pass (view.sun_shadows): a surface's own distance fade, by
// the eye's distance, keeps the shadow of what the eye sees of it.
static const char* kVS_SUN = R"(#version 330
in vec3 vertexPosition;
uniform mat4 mvp;
uniform mat4 matModel;
out vec3 fragWorld;
void main() {
  fragWorld = (matModel * vec4(vertexPosition, 1.0)).xyz;
  gl_Position = mvp * vec4(vertexPosition, 1.0);
}
)";
static const char* kFS_SUN = R"(#version 330
in vec3 fragWorld;
uniform vec3 viewPos;
uniform vec2 fade;
void main() {
  if (fade.x != fade.y &&
      (length(fragWorld - viewPos) - fade.x) / (fade.y - fade.x) < 0.5) discard;
}
)";

// Resolve of a supersampled render target: the mean of each n x n block (a bilinear tap would average only 2 x 2).
static const char* kFS_BOX = R"(#version 330
out vec4 finalColor;
uniform sampler2D texture0;
uniform int ssFactor;
void main() {
  ivec2 base = ivec2(gl_FragCoord.xy) * ssFactor;
  vec4 sum = vec4(0.0);
  for (int j = 0; j < ssFactor; j++)
    for (int i = 0; i < ssFactor; i++)
      sum += texelFetch(texture0, base + ivec2(i, j), 0);
  finalColor = sum / float(ssFactor * ssFactor);
}
)";

// Colour grading through a 3D LUT, shared by the post pass and a graded
// sprite: a horizontal strip of lutSize slices, each lutSize x lutSize (blue
// selects the slice, red runs across it, green down), read through the LUT's
// own filter within the two nearest slices and mixed between them by blue.
static const char* kGLSL_LUT = R"(
uniform sampler2D lutTex;
uniform float lutSize;          // 0 = no LUT
uniform float lutAmount;        // 0..1
vec3 graded(vec3 c) {
  if (lutSize < 0.5) return c;
  float n = lutSize;
  vec3 q = clamp(c, 0.0, 1.0) * (n - 1.0);
  float b0 = floor(q.b);
  float b1 = min(b0 + 1.0, n - 1.0);
  vec2 uv0 = vec2((b0 * n + q.r + 0.5) / (n * n), (q.g + 0.5) / n);
  vec2 uv1 = vec2((b1 * n + q.r + 0.5) / (n * n), (q.g + 0.5) / n);
  vec3 g = mix(texture(lutTex, uv0).rgb, texture(lutTex, uv1).rgb, q.b - b0);
  return mix(c, g, lutAmount);
}
)";

// A 2D fragment shader: the version line, the LUT, the body.
static std::string with_lut(const char* body) {
  return std::string("#version 330\n") + kGLSL_LUT + body;
}

// Where one shader keeps the uniforms of kGLSL_LUT.
struct LutLocs {
  int tex = -1, size = -1, amount = -1;
  static LutLocs of(const Shader& sh) {
    return LutLocs{GetShaderLocation(sh, "lutTex"), GetShaderLocation(sh, "lutSize"),
                   GetShaderLocation(sh, "lutAmount")};
  }
};

// Post-process (composite) fragment shader: cheap bloom (bright-pass bleed) +
// exposure + saturation + a soft exposure-style tonemap, for the warm "broadcast"
// look. Pairs with raylib's default 2D vertex shader (vs = nullptr).
static const char* kFS_POST = R"(
in vec2 fragTexCoord;
uniform sampler2D texture0;     // .rgb = lit scene, .a = linear camera depth
uniform float aaScale;          // supersample factor: keep screen-space radii constant
// The knobs (View::exposure and friends); the defaults are the numbers the
// look was tuned with, and a script that never touches them gets that look.
uniform float dofStrength;      // 0.85
uniform float dofRange;         // 3.5
uniform float ssaoStrength;     // 0.45
uniform float ssaoRadius;       // 3.0 (texels at aaScale)
uniform float bloomThreshold;   // 0.7
uniform float bloomStrength;    // 1.5
uniform float exposure;         // 1.35
uniform float saturation;       // 1.10
uniform float vignette;         // 0
out vec4 finalColor;
void main() {
  vec2 texel = aaScale / vec2(textureSize(texture0, 0));
  vec4 center = texture(texture0, fragTexCoord);
  float depth = center.a;
  float focus = texture(texture0, vec2(0.5, 0.5)).a;   // auto-focus on screen centre

  // --- depth of field: gentle blur by circle-of-confusion from |depth-focus|.
  // Subtle (cinematic), so the track stays readable; only the far background
  // and the very near foreground soften.
  float coc = clamp(abs(depth - focus) * dofRange, 0.0, 1.0);
  vec3 c = center.rgb;
  if (coc > 0.05 && dofStrength > 0.0) {
    vec3 acc = vec3(0.0);
    for (int i = 0; i < 8; i++) {
      float a = float(i) * 0.7853982;
      acc += texture(texture0, fragTexCoord + vec2(cos(a), sin(a)) * texel * coc * 2.0).rgb;
    }
    c = mix(c, acc / 8.0, coc * dofStrength);
  }

  // --- SSAO (depth-only): darken where neighbours sit nearer the camera ----
  // Depth lives in an 8-bit alpha channel, so its quantization step is ~1/256.
  // The occlusion bias must clear that step, else iso-depth quantization
  // contours show up as banding lines across flat ground. Real geometry edges
  // jump far more than the bias, so contact AO survives.
  float occ = 0.0;
  for (int i = 0; i < 8; i++) {
    float a = float(i) * 0.7853982;
    float nd = texture(texture0, fragTexCoord + vec2(cos(a), sin(a)) * texel * ssaoRadius).a;
    occ += step(nd, depth - 0.008);
  }
  c *= 1.0 - (occ / 8.0) * ssaoStrength;

  // --- bloom (wide bright-pass bleed for a soft glow) ---
  vec3 bloom = vec3(0.0);
  for (int x = -2; x <= 2; x++)
    for (int y = -2; y <= 2; y++)
      bloom += max(texture(texture0, fragTexCoord + vec2(x, y) * texel * 4.5).rgb - bloomThreshold, vec3(0.0));
  c += (bloom / 25.0) * bloomStrength;

  // --- tonemap + saturation + vignette ---
  c = vec3(1.0) - exp(-c * exposure);
  float l = dot(c, vec3(0.299, 0.587, 0.114));
  c = mix(vec3(l), c, saturation);
  c *= 1.0 - vignette * smoothstep(0.35, 0.85, distance(fragTexCoord, vec2(0.5)));

  // --- colour grading through the LUT, the last word on the colour ---
  finalColor = vec4(graded(c), 1.0);
}
)";

// A sprite drawn graded (View::sprite with lut/vignette/grain): the texture as
// the plain sprite samples it, tinted, then the LUT, a vignette over the drawn
// box (half its diagonal = 1) and a film grain of one value per texel of the
// texture, from an integer hash of the texel and the seed. Default 2D VS.
static const char* kFS_SPRITE_GRADE = R"(
in vec2 fragTexCoord;
in vec4 fragColor;
uniform sampler2D texture0;
uniform vec4 colDiffuse;
uniform vec2 boxSize;           // the drawn box, window points
uniform float vignette;
uniform float grain;
uniform int seed;
out vec4 finalColor;
uint mix32(uint h) {
  h = (h ^ (h >> 13)) * 1274126177u;
  return h ^ (h >> 16);
}
void main() {
  vec4 src = texture(texture0, fragTexCoord) * colDiffuse * fragColor;
  vec3 c = graded(src.rgb);
  vec2 off = (fragTexCoord - 0.5) * boxSize;
  c *= 1.0 - vignette * smoothstep(0.35, 1.0, length(off) / (0.5 * length(boxSize)));
  ivec2 size = textureSize(texture0, 0);
  uvec2 t = uvec2(clamp(ivec2(floor(fragTexCoord * vec2(size))), ivec2(0), size - 1));
  uint h = mix32(t.x * 374761393u + t.y * 668265263u + mix32(uint(seed) * 2654435761u));
  c += grain * (float(h & 0xFFFFu) / 65535.0 * 2.0 - 1.0);
  finalColor = vec4(clamp(c, 0.0, 1.0), src.a);
}
)";

// Shadow map = a normal colour render target (RGBA8 colour + depth buffer).
// The depth pass writes packed depth into the colour texture, which we then
// sample reliably as a plain sampler2D in the lit pass.
static RenderTexture2D LoadShadowmap(int w, int h) {
  return LoadRenderTexture(w, h);
}

// A target a lit pass draws into: raylib's LoadRenderTexture with the depth
// in a texture, which the line shader reads (View::read_depth) where a
// renderbuffer would have to be copied into one, a second depth buffer of the
// target's size. It is sized 24-bit: raylib's unsized GL_DEPTH_COMPONENT let a
// driver keep 16 bits in a texture, a step of over 10 m at 1.5 km with the
// default near plane, which buried a line's depth_bias and hid half a runway
// marking.
static RenderTexture2D LoadLitTarget(int w, int h) {
  RenderTexture2D t{};
  t.id = rlLoadFramebuffer();
  if (t.id == 0) return t;
  t.texture.id = rlLoadTexture(nullptr, w, h, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8, 1);
  t.texture.width = w;
  t.texture.height = h;
  t.texture.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;
  t.texture.mipmaps = 1;
  glGenTextures(1, &t.depth.id);
  glBindTexture(GL_TEXTURE_2D, t.depth.id);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT24, w, h, 0, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, nullptr);
  // texelFetch reads level 0 only, but an incomplete texture reads as zero.
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
  glBindTexture(GL_TEXTURE_2D, 0);
  t.depth.width = w;
  t.depth.height = h;
  t.depth.format = PIXELFORMAT_UNCOMPRESSED_R32;   // one channel, as a sampler reads it
  t.depth.mipmaps = 1;
  rlFramebufferAttach(t.id, t.texture.id, RL_ATTACHMENT_COLOR_CHANNEL0, RL_ATTACHMENT_TEXTURE2D, 0);
  rlFramebufferAttach(t.id, t.depth.id, RL_ATTACHMENT_DEPTH, RL_ATTACHMENT_TEXTURE2D, 0);
  return t;
}

enum class Shape { Group, Box, Sphere, Cylinder, Plane, Mesh, Lines };

// GL names belong to the context that made them, and a View owns its context:
// closing one and opening the next starts the numbering over, so a mesh built
// under the old View holds ids that now name nothing — or name one of the new
// View's meshes. Nodes outlive their View (the script may hold one), so every
// View bumps this and a mesh records the value it was uploaded under.
// IsWindowReady() alone can't tell the two apart: it is true again as soon as
// the next View opens.
static uint64_t& gl_epoch() {
  static uint64_t epoch = 0;
  return epoch;
}

// The most vertices a mesh holds: raylib's mesh indices are 16-bit.
constexpr int kMeshMaxVertices = 65535;
// What an indexed mesh's `indices` points at once its indices are on the GPU
// (Node::adopt): never read nor written, only told apart from null.
static unsigned short kIndexed = 0;

// A mesh loaded without normals or UVs reads them from one buffer of
// up-facing normals and one of zero UVs, long enough for the largest mesh and
// made once per context, instead of uploading a buffer of those same values
// of its own. Every buffer the driver holds can cost a page (16 KB on Apple's
// GL), so a scene of thousands of small meshes paid more for the copies than
// for its geometry. A buffer, not the attribute's current value: GL leaves
// that undefined after a draw with the array enabled. The mesh's vboId slots
// stay 0, so UnloadMesh never deletes the shared ones; they go with their
// context.
static void share_absent(const ::Mesh& m, bool normals, bool uvs) {
  if (!(normals || uvs)) return;
  assert(m.vaoId != 0);   // GL33: DrawMesh draws a mesh through its VAO
  struct Shared { uint64_t epoch = 0; unsigned normals = 0, uvs = 0; };
  static Shared s;
  if (s.epoch != gl_epoch()) {
    constexpr int kMax = kMeshMaxVertices;
    std::vector<float> up(3 * kMax, 0.0f);
    for (int i = 0; i < kMax; i++) up[3 * i + 1] = 1.0f;
    std::vector<float> zero(2 * kMax, 0.0f);
    s.normals = rlLoadVertexBuffer(up.data(), (int)(up.size() * sizeof(float)), false);
    s.uvs = rlLoadVertexBuffer(zero.data(), (int)(zero.size() * sizeof(float)), false);
    s.epoch = gl_epoch();
  }
  rlEnableVertexArray(m.vaoId);
  auto attach = [](unsigned vbo, int loc, int comps) {
    rlEnableVertexBuffer(vbo);
    rlSetVertexAttribute(loc, comps, RL_FLOAT, false, 0, 0);
    rlEnableVertexAttribute(loc);
  };
  if (normals) attach(s.normals, RL_DEFAULT_SHADER_ATTRIB_LOCATION_NORMAL, 3);
  if (uvs) attach(s.uvs, RL_DEFAULT_SHADER_ATTRIB_LOCATION_TEXCOORD, 2);
  rlDisableVertexArray();
  rlDisableVertexBuffer();
}

// A mesh's positions as four i16 a vertex (Node::load's `positions_as`
// "i16"): x, y, z and a spare, whole units the node's scale turns into its
// own. The spare keeps a vertex a multiple of 4 bytes, the only stride Metal
// and WebGPU read a buffer by. Uploaded as raylib's UploadMesh uploads a mesh
// of f32 positions, attribute by attribute, the position's array aside: it
// has no way to be told of another type. (The bones' attributes, which no
// Scene shader reads, are left as a new array object has them: off.) The
// attribute is not normalized, so the shader reads each i16 as that many
// units.
constexpr int kShortVertexBytes = 8;
constexpr int kGlShort = 0x1402;   // GL_SHORT: rlgl.h names the byte and the float alone
// As many ids as UnloadMesh walks in a mesh's vboId, or more (raylib's
// MAX_MESH_VERTEX_BUFFERS, private to rmodels.c: 9, or 7 without GPU
// skinning).
constexpr int kMeshBufferIds = 16;
static void upload_short(::Mesh& m, const void* positions) {
  assert(m.vaoId == 0 && m.vboId == nullptr && m.vertexCount > 0);
  m.vboId = static_cast<unsigned int*>(MemAlloc(kMeshBufferIds * sizeof(unsigned int)));
  m.vaoId = rlLoadVertexArray();
  assert(m.vaoId != 0);   // GL33: without one, DrawMesh binds the positions as f32 itself
  rlEnableVertexArray(m.vaoId);
  auto array = [&m](int loc, const void* data, int bytes, int comps, int type, bool normalized, int stride) {
    m.vboId[loc] = rlLoadVertexBuffer(data, bytes, false);
    rlSetVertexAttribute(loc, comps, type, normalized, stride, 0);
    rlEnableVertexAttribute(loc);
  };
  // (a default is the context's, not the array object's: set where the
  // attribute has no array, as UploadMesh sets it)
  auto absent = [](int loc, std::initializer_list<float> value, int type) {
    rlSetVertexAttributeDefault(loc, value.begin(), type, (int)value.size());
    rlDisableVertexAttribute(loc);
  };
  const int n = m.vertexCount;
  array(RL_DEFAULT_SHADER_ATTRIB_LOCATION_POSITION, positions, n * kShortVertexBytes, 3, kGlShort, false,
        kShortVertexBytes);
  if (m.texcoords) array(RL_DEFAULT_SHADER_ATTRIB_LOCATION_TEXCOORD, m.texcoords, n * 8, 2, RL_FLOAT, false, 0);
  else absent(RL_DEFAULT_SHADER_ATTRIB_LOCATION_TEXCOORD, {0.0f, 0.0f}, SHADER_ATTRIB_VEC2);
  if (m.normals) array(RL_DEFAULT_SHADER_ATTRIB_LOCATION_NORMAL, m.normals, n * 12, 3, RL_FLOAT, false, 0);
  else absent(RL_DEFAULT_SHADER_ATTRIB_LOCATION_NORMAL, {0.0f, 0.0f, 1.0f}, SHADER_ATTRIB_VEC3);
  if (m.colors) array(RL_DEFAULT_SHADER_ATTRIB_LOCATION_COLOR, m.colors, n * 4, 4, RL_UNSIGNED_BYTE, true, 0);
  else absent(RL_DEFAULT_SHADER_ATTRIB_LOCATION_COLOR, {1.0f, 1.0f, 1.0f, 1.0f}, SHADER_ATTRIB_VEC4);
  absent(RL_DEFAULT_SHADER_ATTRIB_LOCATION_TANGENT, {1.0f, 0.0f, 0.0f, 1.0f}, SHADER_ATTRIB_VEC4);
  absent(RL_DEFAULT_SHADER_ATTRIB_LOCATION_TEXCOORD2, {0.0f, 0.0f}, SHADER_ATTRIB_VEC2);
  if (m.indices)
    m.vboId[RL_DEFAULT_SHADER_ATTRIB_LOCATION_INDICES] =
        rlLoadVertexBufferElement(m.indices, m.triangleCount * 3 * (int)sizeof(unsigned short), false);
  rlDisableVertexArray();
}

// A lines node's segments on the GPU, one interleaved record each: the two
// ends (6 x f32), rgba u8 and, with `faced`, the facing (2 x f32,
// octahedral). Every attribute advances once an instance, and the line
// shader spreads the instance into its quad: written out as six vertices, a
// segment took 216 bytes, 264 with a facing, where a record is 28 or 36. A
// strip of four, not two triangles of six: a city of dots at night drew at 26
// fps with six and at 49 with four, 46 written out (M1 Pro).
constexpr int kSegmentBytes = 28;
constexpr int kSegmentFacingBytes = 8;
constexpr int kSegmentVertices = 4;
static ::Mesh upload_segments(const void* records, int segments, bool faced) {
  ::Mesh m{};
  m.vertexCount = segments * kSegmentVertices;
  m.triangleCount = segments * 2;
  m.vboId = static_cast<unsigned int*>(MemAlloc(kMeshBufferIds * sizeof(unsigned int)));
  m.vaoId = rlLoadVertexArray();
  assert(m.vaoId != 0);
  rlEnableVertexArray(m.vaoId);
  const int stride = kSegmentBytes + (faced ? kSegmentFacingBytes : 0);
  m.vboId[0] = rlLoadVertexBuffer(records, segments * stride, false);
  auto attribute = [stride](int loc, int comps, int type, bool normalized, int offset) {
    rlSetVertexAttribute(loc, comps, type, normalized, stride, offset);
    rlEnableVertexAttribute(loc);
    rlSetVertexAttributeDivisor(loc, 1);
  };
  attribute(RL_DEFAULT_SHADER_ATTRIB_LOCATION_POSITION, 3, RL_FLOAT, false, 0);
  attribute(RL_DEFAULT_SHADER_ATTRIB_LOCATION_NORMAL, 3, RL_FLOAT, false, 12);
  attribute(RL_DEFAULT_SHADER_ATTRIB_LOCATION_COLOR, 4, RL_UNSIGNED_BYTE, true, 24);
  if (faced) attribute(RL_DEFAULT_SHADER_ATTRIB_LOCATION_TEXCOORD2, 2, RL_FLOAT, false, kSegmentBytes);
  rlDisableVertexArray();
  rlDisableVertexBuffer();
  return m;
}

// DrawMesh for what upload_segments uploaded: raylib's own draws one instance,
// its instanced one takes a matrix for each, and neither draws a strip. Only
// what the line shader reads is handed over: the matrices, the colour and the
// one texture.
static void draw_segments(const ::Mesh& m, const ::Material& mat, const Matrix& transform) {
  const int* locs = mat.shader.locs;
  const MaterialMap& map = mat.maps[MATERIAL_MAP_DIFFUSE];
  rlEnableShader(mat.shader.id);
  const float colour[4] = {map.color.r / 255.0f, map.color.g / 255.0f, map.color.b / 255.0f, map.color.a / 255.0f};
  rlSetUniform(locs[SHADER_LOC_COLOR_DIFFUSE], colour, SHADER_UNIFORM_VEC4, 1);
  Matrix model = MatrixMultiply(transform, rlGetMatrixTransform());
  rlSetUniformMatrix(locs[SHADER_LOC_MATRIX_VIEW], rlGetMatrixModelview());
  rlSetUniformMatrix(locs[SHADER_LOC_MATRIX_PROJECTION], rlGetMatrixProjection());
  rlSetUniformMatrix(locs[SHADER_LOC_MATRIX_MODEL], model);
  rlSetUniformMatrix(locs[SHADER_LOC_MATRIX_NORMAL], MatrixTranspose(MatrixInvert(model)));
  const int slot = 0;
  rlActiveTextureSlot(slot);
  rlEnableTexture(map.texture.id);
  rlSetUniform(locs[SHADER_LOC_MAP_DIFFUSE], &slot, SHADER_UNIFORM_INT, 1);
  rlEnableVertexArray(m.vaoId);
  glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, kSegmentVertices, m.vertexCount / kSegmentVertices);
  rlDisableVertexArray();
  rlDisableTexture();
  rlDisableShader();
}

// GPU-upload an Image as a repeat-wrapped texture, consuming it. Mipmapped
// trilinear for tiled materials; plain bilinear for baked canvas drawings.
// Mipmaps, filter and wrap for a freshly loaded texture. The filter follows
// the mipmaps in one place, so two textures born of the same request cannot
// end up sampling differently.
static Texture2D configure(Texture2D t, bool mipmaps, bool repeat) {
  if (mipmaps && t.mipmaps <= 1) GenTextureMipmaps(&t);   // an upload may carry its own
  SetTextureFilter(t, mipmaps ? TEXTURE_FILTER_TRILINEAR
                              : TEXTURE_FILTER_BILINEAR);
  SetTextureWrap(t, repeat ? TEXTURE_WRAP_REPEAT : TEXTURE_WRAP_CLAMP);
  return t;
}

static Texture2D upload(::Image im, bool mipmaps) {
  Texture2D t = configure(LoadTextureFromImage(im), mipmaps, /*repeat=*/true);
  UnloadImage(im);
  return t;
}

// A texture the script holds by handle: a plain upload (checker / grain / a
// baked canvas) or, while a canvas is open, the render target being drawn
// into. Its GL names belong to the View's context (gl_epoch), so a handle kept
// past view.drop() is inert — it samples as the 1x1 white, and its destructor
// frees nothing the next context could have reused. The typed handle is what
// keeps a texture out of node.material() and a material out of
// material.texture(): each is a TypeError at the call, where an integer id
// could only degrade to "untextured" and stay silent.
class Texture : public std::enable_shared_from_this<Texture> {
 public:
  Texture2D tex{};
  RenderTexture2D rt{};   // a canvas or render target: tex is rt.texture
  bool is_rt = false;
  // A supersampled render target draws into ss_rt (n times larger each way) and
  // is averaged down into rt, which is what every reader samples.
  RenderTexture2D ss_rt{};
  int supersample() const { return ss_rt.id ? ss_rt.texture.width / rt.texture.width : 1; }
  const RenderTexture2D& draw_target() const { return ss_rt.id ? ss_rt : rt; }
  // How many of a render target's own pixels a line's width counts each of
  // (render_target's line_scale): what render_to draws its lines nodes in.
  float line_scale = 1.0f;
  // A render target is stored bottom-up. Rather than bake an upright copy
  // (a GPU -> CPU -> GPU round trip, unthinkable per frame for a mirror), the
  // flip is folded into wherever the texture is read: the material's UV
  // transform (emit) and a sprite's source rectangle. One flag, every reader.
  bool flip_v = false;
  // filter("point_coverage") (1) and filter("point_majority") (2): the lit
  // shader samples the texture itself (texelFilter as texture0, detailFilter
  // as a detail texture), on linear sampling.
  int texel_filter = 0;
  // mip_bias: levels added to the one the surface shader picks, either filter
  float mip_bias_ = 0.0f;
  // anisotropy: the most reads along a footprint, either filter (1: one)
  float anisotropy_ = 1.0f;
  uint64_t epoch = gl_epoch();
  // A UV transform (scale.xy, offset.zw) that reads this texture upright:
  // v' = 1 - (v * vs + vo) = v * -vs + (1 - vo). The flip composes with the
  // material's own transform, so a mirror's uv(-1, 1, 1, 0) still mirrors.
  Vector4 upright(Vector4 uv) const {
    if (flip_v) { uv.y = -uv.y; uv.w = 1.0f - uv.w; }
    return uv;
  }

  Texture() = default;
  Texture(const Texture&) = delete;
  Texture& operator=(const Texture&) = delete;
  ~Texture() {
    if (!live()) return;
    // Queued 2D draws name this texture by GPU id: draw them before the id can
    // be handed to the next texture.
    rlDrawRenderBatchActive();
    if (ss_rt.id) UnloadRenderTexture(ss_rt);
    if (is_rt) UnloadRenderTexture(rt); else UnloadTexture(tex);
  }
  // The context that made these ids has to still be current. The epoch alone
  // does not say so: ~View closes the window without opening the next one, so
  // between two Views every handle would still match. Both halves, in one
  // place, so a reader cannot be inert here and live one line down.
  bool live() const { return epoch == gl_epoch() && IsWindowReady(); }
  double width() const { return tex.width; }
  double height() const { return tex.height; }
  // Sampling: "point" for pixel art and a LUT's exact cells, "bilinear",
  // "trilinear" (mipmapped — built here if the upload skipped them),
  // "point_mipmap" (mipmapped; magnified texels stay sharp), "point_coverage"
  // (point_mipmap whose texel edges are blended by the share of the pixel
  // each side covers, so an edge slides instead of jumping a pixel),
  // "point_majority" (point_coverage whose magnified texels take the colour
  // holding most of the bilinear weight, so a region's outline is a curve).
  Texture& filter(std::string name) {
    if (!live()) return *this;
    int shader_filter = 0;
    if (name == "point") SetTextureFilter(tex, TEXTURE_FILTER_POINT);
    else if (name == "bilinear") SetTextureFilter(tex, TEXTURE_FILTER_BILINEAR);
    else if (name == "trilinear") { ensure_mipmaps(); SetTextureFilter(tex, TEXTURE_FILTER_TRILINEAR); }
    else if (name == "point_mipmap") {
      ensure_mipmaps();
      rlTextureParameters(tex.id, RL_TEXTURE_MAG_FILTER, RL_TEXTURE_FILTER_NEAREST);
      rlTextureParameters(tex.id, RL_TEXTURE_MIN_FILTER, RL_TEXTURE_FILTER_NEAREST_MIP_LINEAR);
    }
    else if (name == "point_coverage" || name == "point_majority") {
      // The shader picks the level and where in it to sample; the hardware
      // only interpolates between the two texels it lands between.
      ensure_mipmaps();
      SetTextureFilter(tex, TEXTURE_FILTER_TRILINEAR);
      shader_filter = name == "point_coverage" ? 1 : 2;
    }
    else {
      TraceLog(LOG_ERROR, "Scene: filter('%s') names no mode (point / bilinear / trilinear / point_mipmap / point_coverage / point_majority) — unchanged.", name.c_str());
      return *this;
    }
    texel_filter = shader_filter;
    return *this;
  }
  void ensure_mipmaps() { if (tex.mipmaps <= 1) GenTextureMipmaps(&tex); }
  // Read `levels` mip levels coarser than the size on screen picks (finer
  // below 0), as GL_TEXTURE_LOD_BIAS does: a detail about a pixel across is
  // averaged with its surround instead of swinging between filling a pixel
  // and straddling two as the camera moves. Where a texture is sampled on a
  // mesh (texture and detail alike); a sprite reads it as it is.
  Texture& mip_bias(double levels) {
    mip_bias_ = float(levels);
    return *this;
  }
  // Read a footprint longer one way than the other (a wall or the ground
  // seen slantwise) with up to `n` reads along its long axis, as
  // GL_TEXTURE_MAX_ANISOTROPY does: what it is not shrunk along keeps its
  // texels instead of melting into the level its long axis picks. Under the
  // shader's filters the level is the surface shader's `filtered` (never finer
  // than the short axis, nor a jump as a read is added); the GPU's
  // anisotropy is set as well, for the filters it samples itself. 1 (the
  // default) reads it once; 16 at most.
  Texture& anisotropy(int64_t n) {
    if (n < 1 || n > 16)
      throw culebra::CulebraError("ValueError",
          culebra::format("tex.anisotropy: n must be 1 to 16, got {}", n), 0, 0);
    anisotropy_ = float(n);
    if (live()) rlTextureParameters(tex.id, RL_TEXTURE_FILTER_ANISOTROPIC, (int)n);
    return *this;
  }
  // Past the edge: "repeat" (a tiled road), "clamp" (a LUT, a sprite),
  // "mirror".
  Texture& wrap(std::string name) {
    if (!live()) return *this;
    if (name == "repeat") SetTextureWrap(tex, TEXTURE_WRAP_REPEAT);
    else if (name == "clamp") SetTextureWrap(tex, TEXTURE_WRAP_CLAMP);
    else if (name == "mirror") SetTextureWrap(tex, TEXTURE_WRAP_MIRROR_REPEAT);
    else TraceLog(LOG_ERROR, "Scene: wrap('%s') names no mode (repeat / clamp / mirror) — unchanged.", name.c_str());
    return *this;
  }
};

// How a transparent surface's colour meets what is already there. The alpha factors are always (ZERO, ONE) so the destination's alpha — the
// depth the post stack reads — is left as the opaque pass wrote it. That is
// also the right answer: glass, a mirror plate or a blob shadow contributes no
// depth, so SSAO and DoF key off the solid geometry behind it.
enum class Blend { Over, Add, Multiply, Screen };

// All that differs between the blends. `src`, `dst` are the RGB factors for a
// colour already times its coverage, which is the alpha (kGLSL_FINISH). Fog
// carries the colour to fogColor * fog_to.x + fog_to.y: the one this blend
// leaves what is behind unchanged by, or for `over` the fog's, as what is behind
// is fogged to it too. An opaque surface is `over`.
struct BlendRule {
  int src, dst;
  Vector2 fog_to;
};
static BlendRule blend_rule(Blend b) {
  switch (b) {
    case Blend::Over: break;
    case Blend::Add: return {RL_ONE, RL_ONE, {0, 0}};
    case Blend::Multiply: return {RL_DST_COLOR, RL_ONE_MINUS_SRC_ALPHA, {0, 1}};
    case Blend::Screen: return {RL_ONE, RL_ONE_MINUS_SRC_COLOR, {0, 0}};
  }
  return {RL_ONE, RL_ONE_MINUS_SRC_ALPHA, {1, 0}};
}

// A reusable material: tint + optional texture + PBR-ish response (metallic
// 0..1, roughness 0..1), plus what the surface opts out of. Defaults are a
// matte, opaque dielectric that casts a shadow and takes fog. The setters are
// fluent, so a material is one expression: view.add_material().rgb(…).pbr(…).
// Arguments are const: a material only reads the texture it is given, so the
// call must not stale the caller's other borrows of that texture.
class Material : public std::enable_shared_from_this<Material> {
 public:
  Color color = WHITE;
  std::shared_ptr<const Texture> tex;
  float metallic = 0.0f;
  float roughness = 0.85f;
  int64_t opacity_ = 255;
  float cutoff = 0.0f;
  bool alpha_cover_ = false;   // alpha_to_coverage: the vertex alpha is the share kept
  Vector2 fade_{0, 0};   // (gone, whole) distances; equal: none
  Vector3 edge_{0, 0, 0};   // edge_fade: (gone, whole, 1: the facing is the alpha, 2: the edge's is)
  Vector3 rim_dir_{0, -1, 0}, rim_color_{0, 0, 0};   // rim: its light's way, its colour
  float rim_k_ = 0.0f;                                // rim: its share; 0: none
  Vector3 emissive_{0, 0, 0};
  bool unlit_ = false, double_sided_ = false, depth_write_ = true, depth_test_ = true;
  bool casts_shadow_ = true, fog_ = true;
  Vector2 depth_bias_{0, 0};   // glPolygonOffset(factor, units)
  Blend blend_ = Blend::Over;
  Vector4 uv_{1, 1, 0, 0};   // scale.xy, offset.zw
  std::shared_ptr<const Texture> normal;
  float normal_strength = 0.0f;
  std::shared_ptr<const Texture> detail_tex;
  Vector4 detail_uv{1, 1, 0, 0};   // scale.xy; the offset is 0
  float detail_strength = 0.0f;
  float detail_outside = 0.0f;   // masked: the strength where the alpha is 0
  bool detail_masked = false;
  Vector4 baked_sun_{0, 0, 1, 0};   // (floor, lo, hi, the floor it is given); that one 0: none
  bool smooth_ = false;   // the mesh's normals say how it faces, not its plane
  Vector3 shade_to_{0, 0, 0};   // shade: the way to its light; zero: none
  Vector4 shade_low_{1, 1, 1, 0}, shade_high_{1, 1, 1, 1};   // the light at a cosine (w) and under, and over
  Vector3 sky_reflect_{0, 0, 0};   // (F0, strength, masked); strength 0: none
  Vector3 sky_sun_{0, 0, 0};       // the sun in it: (strength, the waves' slope variance, ripple)

  Material& rgb(int64_t r, int64_t g, int64_t b) { color = col(r, g, b); return *this; }
  // The alpha is edge_fade's (the facing, or the edge's), so nothing else may
  // read it.
  [[noreturn]] static void alpha_taken(const char* who) {
    throw culebra::CulebraError(
        "ValueError",
        std::string(who) + ": edge_fade and a masked detail or reflect_sky both read the texture's alpha",
        0, 0);
  }
  // A tangent-space normal map (Scene.Image.to_normal makes one); nil removes it.
  Material& normal_map(const Texture* t, double strength) {
    normal = t ? t->shared_from_this() : nullptr;
    normal_strength = t ? (float)strength : 0.0f;
    return *this;
  }
  // A second texture repeated at its own scale of the mesh's UVs, added to
  // the texture's colour about grey 128; nil removes it.
  Material& detail(const Texture* t, double us, double vs, double strength, bool masked,
                   double outside) {
    if (!(outside >= 0.0))
      throw culebra::CulebraError("ValueError", "mat.detail: outside must be 0 or more", 0, 0);
    if (t && masked && edge_.z > 0.5f) alpha_taken("mat.detail");
    detail_tex = t ? t->shared_from_this() : nullptr;
    detail_uv = Vector4{(float)us, (float)vs, 0, 0};
    detail_strength = t ? (float)strength : 0.0f;
    detail_masked = t && masked;
    detail_outside = t && masked ? (float)outside : 0.0f;
    return *this;
  }
  // The sky's colour in the direction the surface mirrors, mixed in by
  // Schlick's Fresnel of the angle it is seen at (`f0` head on, all of it at
  // grazing) times `strength`; `masked`: the texture's alpha is where. `sun`:
  // the strength of the sun in it, off waves whose slopes have variance
  // `waves`, broken up by the detail texture as much as `ripple` says.
  Material& reflect_sky(double f0, double strength, bool masked, double sun, double waves,
                        double ripple) {
    if (!(f0 >= 0.0 && f0 <= 1.0))
      throw culebra::CulebraError("ValueError", "mat.reflect_sky: f0 must be 0 to 1", 0, 0);
    if (!(strength >= 0.0))
      throw culebra::CulebraError("ValueError", "mat.reflect_sky: strength must be 0 or more", 0, 0);
    if (!(sun >= 0.0))
      throw culebra::CulebraError("ValueError", "mat.reflect_sky: sun must be 0 or more", 0, 0);
    if (!(waves > 0.0))
      throw culebra::CulebraError("ValueError", "mat.reflect_sky: waves must be more than 0", 0, 0);
    if (!(ripple >= 0.0))
      throw culebra::CulebraError("ValueError", "mat.reflect_sky: ripple must be 0 or more", 0, 0);
    bool mask = masked && (strength > 0.0 || sun > 0.0);
    if (mask && edge_.z > 0.5f) alpha_taken("mat.reflect_sky");
    sky_reflect_ = Vector3{(float)f0, (float)strength, mask ? 1.0f : 0.0f};
    sky_sun_ = Vector3{(float)sun, (float)waves, (float)ripple};
    return *this;
  }
  // The sun's light is in the surface's colours already: `floor` of the whole
  // light in shade, the rest as it faces the sun at cosine `lo` to `hi`. Where
  // view.sun_shadows says the sun does not reach, that rest is taken away.
  // `deep`: the floor it is given instead, 0 for the one it has.
  Material& baked_sun(double floor, double lo, double hi, double deep) {
    if (!(floor > 0.0 && floor <= 1.0))
      throw culebra::CulebraError("ValueError", "mat.baked_sun: floor must be more than 0, to 1", 0, 0);
    if (!(lo < hi))
      throw culebra::CulebraError("ValueError", "mat.baked_sun: lo must be less than hi", 0, 0);
    if (!(deep >= 0.0 && deep <= 1.0))
      throw culebra::CulebraError("ValueError", "mat.baked_sun: deep must be 0 to 1", 0, 0);
    baked_sun_ = Vector4{(float)floor, (float)lo, (float)hi, (float)(deep > 0.0 ? deep : floor)};
    return *this;
  }
  // Light an unlit surface by how squarely it faces a light that goes the way
  // (dx, dy, dz): (kr, kg, kb) at cosine `lo` and under, (sr, sg, sb) at `hi`
  // and over, a straight line between.
  Material& shade(double dx, double dy, double dz, double lo, double hi, double kr, double kg,
                  double kb, double sr, double sg, double sb) {
    const double l = std::sqrt(dx * dx + dy * dy + dz * dz);
    if (!(l > 0.0 && std::isfinite(l)))
      throw culebra::CulebraError("ValueError", "mat.shade: the light's way must not be zero", 0, 0);
    if (!(lo < hi))
      throw culebra::CulebraError("ValueError", "mat.shade: lo must be less than hi", 0, 0);
    for (double c : {kr, kg, kb, sr, sg, sb})
      if (!(c >= 0.0))
        throw culebra::CulebraError("ValueError", "mat.shade: a light must be 0 or more", 0, 0);
    shade_to_ = Vector3{(float)(-dx / l), (float)(-dy / l), (float)(-dz / l)};
    shade_low_ = Vector4{(float)kr, (float)kg, (float)kb, (float)lo};
    shade_high_ = Vector4{(float)sr, (float)sg, (float)sb, (float)hi};
    return *this;
  }
  // How it faces, for shade, baked_sun and reflect_sky, is what its mesh's
  // normals say, blended across each face.
  Material& smooth(bool on) { smooth_ = on; return *this; }
  Material& pbr(double m, double r) { metallic = (float)m; roughness = (float)r; return *this; }
  Material& texture(const Texture* t) { tex = t ? t->shared_from_this() : nullptr; return *this; }
  Material& opacity(int64_t a) { opacity_ = chan(a); return *this; }
  Material& cutout(double t) { cutoff = (float)t; return *this; }
  // Keep the share of the surface's pixels its vertex colours' alpha says, by
  // the dither: it stays opaque.
  Material& alpha_to_coverage(bool on) { alpha_cover_ = on; return *this; }
  // Dither the surface away with the distance from the eye: none of it at
  // `gone`, all of it at `whole`.
  Material& distance_fade(double gone, double whole) {
    fade_ = Vector2{(float)gone, (float)whole}; return *this;
  }
  // Dither the surface away by how squarely it faces the eye (|n . v|, from
  // the mesh's normals, or the texture's alpha): none of it at `gone`, all of
  // it at `whole`. `inset`: the texture's alpha is the facing its edge stands
  // at, and the facing is counted from there.
  Material& edge_fade(double gone, double whole, bool alpha, bool inset) {
    if (!(gone >= 0.0 && gone <= whole && whole <= 1.0))
      throw culebra::CulebraError("ValueError",
                                  "mat.edge_fade: gone and whole must be 0 <= gone <= whole <= 1",
                                  0, 0);
    if (alpha && inset)
      throw culebra::CulebraError("ValueError", "mat.edge_fade: alpha and inset both read the texture's alpha", 0, 0);
    if ((alpha || inset) && (detail_masked || sky_reflect_.z > 0.5f)) alpha_taken("mat.edge_fade");
    edge_ = Vector3{(float)gone, (float)whole, inset ? 2.0f : alpha ? 1.0f : 0.0f};
    return *this;
  }
  // Colour added to a share of the pixels seen edge-on with the light behind
  // them: k * (1 - facing)^2 * (the eye's line toward the light)^4.
  Material& rim(double dx, double dy, double dz, int64_t r, int64_t g, int64_t b, double k) {
    if (!(k >= 0.0))
      throw culebra::CulebraError("ValueError", "mat.rim: k must be 0 or more", 0, 0);
    if (k > 0.0 && dx == 0.0 && dy == 0.0 && dz == 0.0)
      throw culebra::CulebraError("ValueError", "mat.rim: the light's way must not be zero", 0, 0);
    rim_dir_ = k > 0.0 ? Vector3{(float)dx, (float)dy, (float)dz} : Vector3{0, -1, 0};
    rim_color_ = rgb01(r, g, b, k > 0.0 ? 1.0 : 0.0);
    rim_k_ = (float)k;
    return *this;
  }
  Material& emissive(int64_t r, int64_t g, int64_t b, double k) { emissive_ = rgb01(r, g, b, k); return *this; }
  Material& unlit(bool on) { unlit_ = on; return *this; }
  Material& double_sided(bool on) { double_sided_ = on; return *this; }
  Material& depth_write(bool on) { depth_write_ = on; return *this; }
  Material& depth_test(bool on) { depth_test_ = on; return *this; }
  Material& depth_bias(double slope, double units) {
    depth_bias_ = Vector2{(float)slope, (float)units}; return *this;
  }
  Material& casts_shadow(bool on) { casts_shadow_ = on; return *this; }
  Material& fog(bool on) { fog_ = on; return *this; }
  Material& uv(double us, double vs, double uo, double vo) {
    uv_ = Vector4{(float)us, (float)vs, (float)uo, (float)vo}; return *this;
  }
  Material& blend(std::string name) {
    if (name == "over") blend_ = Blend::Over;
    else if (name == "add") blend_ = Blend::Add;
    else if (name == "multiply") blend_ = Blend::Multiply;
    else if (name == "screen") blend_ = Blend::Screen;
    else TraceLog(LOG_ERROR, "Scene: blend('%s') names no mode (over / add / multiply / screen) — unchanged.", name.c_str());
    return *this;
  }
  // A blend other than plain "over" is transparent even at full opacity: it
  // reads what is behind it.
  bool transparent(int64_t node_opacity) const {
    return opacity_ * node_opacity < 255 * 255 || blend_ != Blend::Over;
  }
};

// A TTF/OTF rasterized at one pixel size into a glyph atlas (raylib's rtext,
// which is already linked — the same stb_truetype Canvas.Font builds on, one
// atlas per (font, size) instead of a glyph cache). Same context rule as a
// Texture: a handle kept past the View is inert and frees nothing.
class Font {
 public:
  ::Font font{};   // raylib's
  uint64_t epoch = gl_epoch();

  Font() = default;
  Font(const Font&) = delete;
  Font& operator=(const Font&) = delete;
  ~Font() {
    if (live() && IsWindowReady()) {
      rlDrawRenderBatchActive();   // queued text names the atlas by GPU id (see ~Texture)
      UnloadFont(font);
      return;
    }
    // The atlas texture went with the context, but the glyph images and the
    // rectangles are plain heap — the same split unload_mesh() makes. Both
    // calls take a null (font_from leaves ::Font{} behind on failure).
    UnloadFontData(font.glyphs, font.glyphCount);
    MemFree(font.recs);
  }
  // Deliberately not IsWindowReady(): a Font's glyph images are CPU data, and
  // Image::text draws with them after the View is gone (that is what makes
  // Scene.Image usable with no display).
  bool live() const { return epoch == gl_epoch(); }
  double size() const { return font.baseSize; }
  int64_t glyphs() const { return font.glyphCount; }
  // At baseSize: how far below the top of a line the baseline falls, and the
  // em square's height (view.text_baseline / view.text_em scale them).
  double baseline = 0, em = 0;
};

// The vertical metrics raylib sizes a TTF/OTF by — stb_truetype's: size is
// hhea's ascender minus its descender, the baseline the ascender scaled and
// truncated (rtext.c's LoadFontData) — and head's units per em, read from the
// font's bytes. A table that is not there reads as 0.
struct FontMetrics {
  int ascent = 0, descent = 0, units_per_em = 0;

  static FontMetrics of(std::string_view d) {
    auto u16 = [&](size_t at) -> int {
      return at + 2 <= d.size() ? ((uint8_t)d[at] << 8) | (uint8_t)d[at + 1] : 0;
    };
    auto u32 = [&](size_t at) { return ((uint32_t)u16(at) << 16) | (uint32_t)u16(at + 2); };
    FontMetrics m;
    for (int i = 0, n = u16(4); i < n; ++i) {
      const size_t rec = 12 + 16 * (size_t)i;
      if (rec + 16 > d.size()) break;
      const std::string_view tag = d.substr(rec, 4);
      const size_t at = u32(rec + 8);
      if (tag == "head") m.units_per_em = u16(at + 18);
      if (tag == "hhea") m.ascent = (int16_t)u16(at + 4), m.descent = (int16_t)u16(at + 6);
    }
    return m;
  }
  // Font::baseline and Font::em for a font loaded at `size`.
  void place(Font& f, int64_t size) const {
    if (ascent - descent <= 0) return;
    const float scale = (float)size / (float)(ascent - descent);   // stbtt_ScaleForPixelHeight
    f.baseline = (int)((float)ascent * scale);
    f.em = (double)units_per_em * (double)size / (double)(ascent - descent);
  }
};

// A CPU image: the baker for the procedural textures a scene is dressed with
// (liveries, signage, road grain, lamp glows, a colour-grading LUT) and the
// way a PNG's pixels come in. rtextures is plain CPU code, so none of this
// needs a window: an image can be built, read back pixel by pixel, or written
// out before any View exists, and it is the one part of Scene a test can run
// without a display. view.texture(img) is the upload. Always RGBA8, so get()
// and to_normal() read one layout.
class Image {
 public:
  ::Image im{};   // raylib's

  Image(int64_t w, int64_t h)
      : im(generate(culebra::PixelSize::checked(w, h, "Scene.Image.new", 0, 0))) {}
  explicit Image(::Image i) : im(i) { ImageFormat(&im, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8); }
  Image(const Image&) = delete;
  Image& operator=(const Image&) = delete;
  ~Image() { UnloadImage(im); }

  // A transparent image of `size`. raylib answers an allocation it could not
  // make with no pixels.
  static ::Image generate(culebra::PixelSize size) {
    ::Image i = GenImageColor(size.w(), size.h(), BLANK);
    if (i.data == nullptr && size.count() != 0) size.refuse();
    return i;
  }

  static std::shared_ptr<Image> from_png(std::string bytes) {
    ::Image i = LoadImageFromMemory(".png", reinterpret_cast<const unsigned char*>(bytes.data()),
                                    (int)bytes.size());
    if (i.data == nullptr) throw std::runtime_error("Scene.Image.from_png: not a PNG");
    return std::make_shared<Image>(i);
  }

  double width() const { return im.width; }
  double height() const { return im.height; }
  // One pixel, packed 0xRRGGBBAA — for a test's exact answer, or a lookup.
  int64_t get(int64_t x, int64_t y) const {
    Color c = GetImageColor(im, (int)x, (int)y);
    return ((int64_t)c.r << 24) | ((int64_t)c.g << 16) | ((int64_t)c.b << 8) | c.a;
  }
  std::shared_ptr<Image> copy() const { return std::make_shared<Image>(ImageCopy(im)); }
  bool save_png(std::string path) const {
    return ExportImage(im, std::filesystem::absolute(path).string().c_str());
  }
  std::string to_png() const {
    int n = 0;
    unsigned char* p = ExportImageToMemory(im, ".png", &n);
    std::string out(reinterpret_cast<const char*>(p), (size_t)n);
    MemFree(p);
    return out;
  }

  // --- drawing (all fluent; alpha per call, the image having no shared one) ---
  Image& fill(int64_t r, int64_t g, int64_t b, int64_t a) { ImageClearBackground(&im, col(r, g, b, a)); return *this; }
  Image& pixel(int64_t x, int64_t y, int64_t r, int64_t g, int64_t b, int64_t a) {
    ImageDrawPixel(&im, (int)x, (int)y, col(r, g, b, a)); return *this;
  }
  Image& rect(int64_t x, int64_t y, int64_t w, int64_t h, int64_t r, int64_t g, int64_t b, int64_t a) {
    ImageDrawRectangle(&im, (int)x, (int)y, (int)w, (int)h, col(r, g, b, a)); return *this;
  }
  Image& rect_line(int64_t x, int64_t y, int64_t w, int64_t h, int64_t r, int64_t g, int64_t b, int64_t a) {
    ImageDrawRectangleLines(&im, (int)x, (int)y, (int)w, (int)h, col(r, g, b, a)); return *this;
  }
  Image& circle(int64_t x, int64_t y, int64_t radius, int64_t r, int64_t g, int64_t b, int64_t a) {
    ImageDrawCircle(&im, (int)x, (int)y, (int)radius, col(r, g, b, a)); return *this;
  }
  Image& circle_line(int64_t x, int64_t y, int64_t radius, int64_t r, int64_t g, int64_t b, int64_t a) {
    ImageDrawCircleLines(&im, (int)x, (int)y, (int)radius, col(r, g, b, a)); return *this;
  }
  Image& line(double x0, double y0, double x1, double y1, int64_t thick, int64_t r, int64_t g, int64_t b, int64_t a) {
    ImageDrawLineEx(&im, Vector2{(float)x0, (float)y0}, Vector2{(float)x1, (float)y1}, (int)thick,
                    col(r, g, b, a));
    return *this;
  }
  Image& triangle(double x0, double y0, double x1, double y1, double x2, double y2,
                  int64_t r, int64_t g, int64_t b, int64_t a) {
    ImageDrawTriangle(&im, Vector2{(float)x0, (float)y0}, Vector2{(float)x1, (float)y1},
                      Vector2{(float)x2, (float)y2}, col(r, g, b, a));
    return *this;
  }
  // raylib draws text into an image of its own — at the font's base size,
  // then scaled to `size` — and both are image sizes the text and the number
  // choose, so both go through PixelSize first.
  static void text_fits(const ::Font& f, const std::string& s, float size, float spacing) {
    for (float at : {(float)f.baseSize, size}) {
      Vector2 m = MeasureTextEx(f, s.c_str(), at, spacing);
      culebra::PixelSize::checked((int64_t)std::min(m.x, 1e18f) + 1,
                                  (int64_t)std::min(m.y, 1e18f) + 1, "img.text", 0, 0);
    }
  }
  // Text: in a Font, or raylib's built-in font — which exists only once a
  // window does, so a nil font before any View draws nothing and says so.
  Image& text(std::string s, int64_t x, int64_t y, int64_t size, int64_t r, int64_t g, int64_t b, int64_t a,
              const Font* font, double spacing) {
    Color c = col(r, g, b, a);
    if (font && font->live()) {
      text_fits(font->font, s, (float)size, (float)spacing);
      ImageDrawTextEx(&im, font->font, s.c_str(), Vector2{(float)x, (float)y}, (float)size,
                      (float)spacing, c);
    } else if (IsWindowReady()) {
      text_fits(GetFontDefault(), s, (float)size, 1.0f);  // ImageDrawText's own spacing
      ImageDrawText(&im, s.c_str(), (int)x, (int)y, (int)size, c);
    } else {
      TraceLog(LOG_ERROR, "Scene.Image.text: the built-in font needs a window; pass a Font");
    }
    return *this;
  }
  // Generators, blended over the whole image. `direction` is degrees: 0 is
  // top to bottom, 90 left to right.
  Image& gradient(int64_t r1, int64_t g1, int64_t b1, int64_t r2, int64_t g2, int64_t b2, int64_t direction) {
    return over(GenImageGradientLinear(im.width, im.height, (int)direction, col(r1, g1, b1), col(r2, g2, b2)), 255);
  }
  // centre -> rim; `density` (0..1) is how far out the inner colour holds.
  Image& gradient_radial(double density, int64_t r1, int64_t g1, int64_t b1, int64_t r2, int64_t g2, int64_t b2) {
    return over(GenImageGradientRadial(im.width, im.height, (float)density, col(r1, g1, b1), col(r2, g2, b2)), 255);
  }
  // Perlin noise (`scale` = feature size, larger is smoother) mixed in at
  // `amount` (0..255) — the grain asphalt and grass are made of.
  Image& noise(int64_t seed, double scale, int64_t amount) {
    return over(GenImagePerlinNoise(im.width, im.height, (int)seed, (int)seed, (float)scale), amount);
  }
  // Worley cells of `tile` pixels, mixed in at `amount` — gravel, stone.
  Image& cellular(int64_t tile, int64_t amount) {
    return over(GenImageCellular(im.width, im.height, (int)(tile < 1 ? 1 : tile)), amount);
  }
  Image& blit(const Image& src, int64_t x, int64_t y, int64_t r, int64_t g, int64_t b, int64_t a) {
    ImageDrawImage(&im, src.im, (int)x, (int)y, col(r, g, b, a)); return *this;
  }
  // `src` turned `rot` degrees and scaled, its centre at (x, y).
  Image& blit_rot(const Image& src, double x, double y, double rot, double scale) {
    ImageDrawImageEx(&im, src.im, Vector2{(float)x, (float)y}, (float)rot, (float)scale, WHITE);
    return *this;
  }

  // --- whole-image passes ---
  Image& blur(int64_t radius) { ImageBlurGaussian(&im, (int)radius); return *this; }
  Image& tint(int64_t r, int64_t g, int64_t b) { ImageColorTint(&im, col(r, g, b)); return *this; }
  Image& invert() { ImageColorInvert(&im); return *this; }
  // raylib's grayscale pass is a reformat to 8bpp, the one whole-image call
  // that changes the layout. Everything here reads RGBA8 (get(), to_normal(),
  // the upload), so convert straight back.
  Image& grayscale() {
    ImageColorGrayscale(&im);
    ImageFormat(&im, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
    return *this;
  }
  Image& brightness(int64_t k) { ImageColorBrightness(&im, (int)k); return *this; }
  Image& flip_v() { ImageFlipVertical(&im); return *this; }
  Image& flip_h() { ImageFlipHorizontal(&im); return *this; }
  Image& rotate(int64_t degrees) {
    // The rotated size is raylib's, by its own formula; one more pixel each
    // way covers the float rounding of a copy compiled apart from it.
    const float rad = (int)degrees * PI / 180.0f;
    const float s = fabsf(sinf(rad)), c = fabsf(cosf(rad));
    culebra::PixelSize::checked((int64_t)(im.width * c + im.height * s) + 1,
                                (int64_t)(im.height * c + im.width * s) + 1,
                                "img.rotate", 0, 0);
    ImageRotate(&im, (int)degrees);
    return *this;
  }
  Image& resize(int64_t w, int64_t h) {
    auto size = culebra::PixelSize::checked(w, h, "img.resize", 0, 0);
    ImageResize(&im, size.w(), size.h());
    // raylib frees the old pixels before it knows the new ones failed.
    if (im.data == nullptr && im.width != 0 && im.height != 0) {
      im = ::Image{nullptr, 0, 0, 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8};
      size.refuse();
    }
    return *this;
  }
  Image& crop(int64_t x, int64_t y, int64_t w, int64_t h) {
    ImageCrop(&im, Rectangle{(float)x, (float)y, (float)w, (float)h}); return *this;
  }
  // Height (the red channel) -> a tangent-space normal map, OpenGL convention
  // (+Y up), edges wrapping so a tiled texture tiles its normals too.
  Image& to_normal(double strength) {
    const int w = im.width, h = im.height;
    auto* px = static_cast<unsigned char*>(im.data);
    std::vector<unsigned char> out((size_t)w * h * 4);
    auto height_at = [&](int x, int y) {
      x = (x + w) % w;
      y = (y + h) % h;
      return px[((size_t)y * w + x) * 4] / 255.0;
    };
    for (int y = 0; y < h; y++) {
      for (int x = 0; x < w; x++) {
        double dx = (height_at(x + 1, y) - height_at(x - 1, y)) * strength;
        double dy = (height_at(x, y + 1) - height_at(x, y - 1)) * strength;
        // Y follows +V (down the image), the axis the shader's bitangent runs along
        Vector3 n = Vector3Normalize(Vector3{(float)-dx, (float)-dy, 1.0f});
        auto* o = &out[((size_t)y * w + x) * 4];
        o[0] = (unsigned char)((n.x * 0.5 + 0.5) * 255.0 + 0.5);
        o[1] = (unsigned char)((n.y * 0.5 + 0.5) * 255.0 + 0.5);
        o[2] = (unsigned char)((n.z * 0.5 + 0.5) * 255.0 + 0.5);
        o[3] = 255;
      }
    }
    std::memcpy(px, out.data(), out.size());
    return *this;
  }

 private:
  // Composite a generated image over this one at `amount` alpha, consuming it.
  Image& over(::Image gen, int64_t amount) {
    ImageDrawImage(&im, gen, 0, 0, col(255, 255, 255, amount));
    UnloadImage(gen);
    return *this;
  }
};

// What the depth pass needs from the View: raylib's depth material and the
// cached primitive meshes. The lit pass does not draw through this — it
// collects DrawItems and emits them sorted (View::emit).
struct RenderCtx {
  // The depth pass's (raylib's, not gfx::Material); null in the lit pass,
  // which picks one a surface (View::draw_surface).
  ::Material* mat;
  const Mesh& cube;
  const Mesh& sphere;
  const Mesh& cyl;
  const Mesh& plane;
};

class Node;

// One draw of the lit pass, gathered from the scene graph and sorted before
// anything is emitted: by order, opaque before transparent, then front-to-back
// (early depth rejection) for opaque and back-to-front (correct blending) for
// transparent. A scene that sets no order and no opacity draws exactly as
// insertion order would — stable_sort keeps that as the tiebreak.
struct DrawItem {
  const Node* node;
  Matrix world;     // children inherit this
  Matrix draw;      // own mesh, shape dimensions folded in
  const Material* mat;   // may be null: the inline tint alone
  int64_t order;
  float depth;      // distance to the eye
  bool transparent;
  unsigned char opacity;   // node x material, 0..255
};

// The six planes of a view-projection, for culling a node's bounding sphere
// before it becomes a DrawItem. Gribb/Hartmann: each plane is a sum or
// difference of the matrix's fourth row with another. raymath names a
// Matrix's fields by column-major index but declares them in row order
// (m0, m4, m8, m12 is the first row), so rows are spelled by name — indexing
// from &m0 would hand back columns.
struct Frustum {
  Vector4 plane[6];
  static Frustum from(const Matrix& m) {
    Vector4 r0{m.m0, m.m4, m.m8, m.m12};
    Vector4 r1{m.m1, m.m5, m.m9, m.m13};
    Vector4 r2{m.m2, m.m6, m.m10, m.m14};
    Vector4 r3{m.m3, m.m7, m.m11, m.m15};
    auto add = [](Vector4 a, Vector4 b, float s) {
      Vector4 p{a.x + s * b.x, a.y + s * b.y, a.z + s * b.z, a.w + s * b.w};
      float len = std::sqrt(p.x * p.x + p.y * p.y + p.z * p.z);
      return Vector4{p.x / len, p.y / len, p.z / len, p.w / len};
    };
    Frustum f;
    f.plane[0] = add(r3, r0, 1);    // left
    f.plane[1] = add(r3, r0, -1);   // right
    f.plane[2] = add(r3, r1, 1);    // bottom
    f.plane[3] = add(r3, r1, -1);   // top
    f.plane[4] = add(r3, r2, 1);    // near
    f.plane[5] = add(r3, r2, -1);   // far
    return f;
  }
  bool visible(Vector3 c, float r) const {
    for (const Vector4& p : plane)
      if (p.x * c.x + p.y * c.y + p.z * c.z + p.w < -r) return false;
    return true;
  }
};

class Node : public std::enable_shared_from_this<Node> {
 public:
  Shape shape = Shape::Group;
  double w = 1, h = 1, d = 1, radius = 0.5;
  double px = 0, py = 0, pz = 0;
  double ex = 0, ey = 0, ez = 0;            // euler radians, ZYX
  double ax = 0, ay = 1, az = 0, ang = 0;   // axis-angle spin (radians)
  Quaternion quat_{0, 0, 0, 1};             // replaces the euler when set (quat())
  bool use_quat_ = false;
  bool billboard_ = false;                  // face the camera (collect)
  double cull_radius_ = 0;                  // 0 = from the shape
  bool cullable_ = true;                    // node.culling(false) opts out
  double scx = 1, scy = 1, scz = 1;
  std::weak_ptr<Node> parent_;              // set by push(); a root has none
  Color color = WHITE;
  std::shared_ptr<const Material> mat;   // null = the inline tint alone
  int64_t order = 0;          // draw order: lower first (SceneKit's renderingOrder)
  int64_t opacity_ = 255;     // multiplies the material's
  bool visible = true;
  std::string name;
  std::vector<std::shared_ptr<Node>> children;

  // custom-mesh accumulation (shape == Mesh)
  std::vector<float> mv;   // vertices xyz
  std::vector<float> mn;   // normals xyz
  std::vector<float> mt;   // texcoords uv
  std::vector<unsigned char> mc;   // vertex colours rgba, one per vertex
  Color cur_color_ = WHITE;        // what the next pushed vertex gets
  bool has_color_ = false;         // a colour was set: build() uploads mc
  std::vector<long> mi;    // indices (range-checked at build())
  bool mesh_built = false;
  ::Mesh mesh_{};   // GL ids + indices — see build(); the vertex data is ours
  uint64_t mesh_epoch_ = 0;   // the GL context mesh_ was uploaded under
  uint64_t mesh_upload_ = 0;  // which upload mesh_ is, of all: a GL id is used again
  float mesh_radius_ = 0;     // farthest vertex of the uploaded mesh, for culling (adopt())

  // 3D-line accumulation (shape == Lines): two ends' xyz and one rgba a
  // segment, kept apart from the mesh's arrays so neither builder can feed the other.
  std::vector<float> lv;
  std::vector<unsigned char> lc;
  // The facing of each segment (xyz, none: both sides), kept from the first
  // facing() call on, and the facing the next segment gets (facing()).
  std::vector<float> lf;
  float cur_facing_[3] = {0, 0, 0};
  bool facing_set_ = false;
  double line_width_ = 1;     // in the pass's output pixels (View::emit), or world units
  bool line_world_ = false;   // line_width_ is in world units
  double line_widest_ = 0;    // a world width's most, in pixels as line_width_'s (0: none)
  bool line_facing_ = false;  // the uploaded segments carry their facing (texcoords2)

  // local-transform cache: recomputed only when a setter dirties it, so a
  // static subtree's matrix is built once, not 3x/frame across the passes.
  mutable Matrix cached_local_{};
  mutable bool local_dirty_ = true;

  ~Node() {
    if (mesh_built) unload_mesh();
  }
  // The node owns GL ids and a raylib-side index array (see build()); a copy
  // would free them twice. Everything holds nodes by shared_ptr.
  Node() = default;
  Node(const Node&) = delete;
  Node& operator=(const Node&) = delete;

  // fluent setters (transform setters dirty the cached local matrix)
  Node& move(double x, double y, double z) { px = x; py = y; pz = z; local_dirty_ = true; return *this; }
  Node& euler(double x, double y, double z) { ex = x; ey = y; ez = z; local_dirty_ = true; return *this; }
  Node& yaw(double a) { ey = a; local_dirty_ = true; return *this; }
  Node& roll(double a) { ez = a; local_dirty_ = true; return *this; }
  Node& pitch(double a) { ex = a; local_dirty_ = true; return *this; }
  Node& spin(double x, double y, double z, double a) { ax = x; ay = y; az = z; ang = a; local_dirty_ = true; return *this; }
  Node& scale(double s) { scx = scy = scz = s; local_dirty_ = true; return *this; }
  Node& scale3(double x, double y, double z) { scx = x; scy = y; scz = z; local_dirty_ = true; return *this; }
  Node& tint(int64_t r, int64_t g, int64_t b) { color = col(r, g, b); return *this; }
  Node& material(const Material* m) { mat = m ? m->shared_from_this() : nullptr; return *this; }
  Node& set_order(int64_t n) { order = n; return *this; }
  Node& opacity(int64_t a) { opacity_ = chan(a); return *this; }
  Node& set_name(std::string n) { name = std::move(n); return *this; }
  Node& hide() { visible = false; return *this; }
  Node& show() { visible = true; return *this; }
  // A quaternion orientation — what an integrator hands over, and what a car
  // going over a crest needs where euler(ZYX) would gimbal-lock. Replaces the
  // euler angles; spin() still composes on top.
  Node& quat(double x, double y, double z, double w) {
    quat_ = QuaternionNormalize(Quaternion{(float)x, (float)y, (float)z, (float)w});
    use_quat_ = true;
    local_dirty_ = true;
    return *this;
  }
  Node& billboard(bool on) { billboard_ = on; return *this; }
  Node& cull_radius(double r) { cull_radius_ = r < 0 ? 0 : r; return *this; }
  // Out of frustum culling, for a shape whose bound is wrong (a vertex
  // shader that moves geometry, a node drawn in camera space). Spelled as
  // the View's own switch, not as a radius that means something else when
  // it is negative.
  Node& culling(bool on) { cullable_ = on; return *this; }

  // --- the graph as data: parents, children, names, size --------------------
  // Detach from the parent (a root is removed through view.remove()). The
  // handle stays valid; the node just draws nowhere until re-added.
  Node& remove() {
    if (auto p = parent_.lock()) p->remove_child(this);
    else TraceLog(LOG_ERROR, "Scene: node.remove() on a root — use view.remove(node).");
    return *this;
  }
  void remove_child(const Node* child) {
    for (auto it = children.begin(); it != children.end(); ++it)
      if (it->get() == child) {
        (*it)->parent_.reset();
        children.erase(it);
        return;
      }
  }
  int64_t child_count() const { return (int64_t)children.size(); }
  std::shared_ptr<Node> child_at(int64_t i) const {
    if (i < 0 || (size_t)i >= children.size())
      throw std::runtime_error("Scene: child_at(" + std::to_string(i) + ") — the node has " +
                               std::to_string(children.size()) + " children");
    return children[(size_t)i];
  }
  // Depth-first by name(), this node's subtree excluded of itself. A name
  // nothing carries is an error rather than a nil handle: has() is the test.
  std::shared_ptr<Node> find(std::string n) const {
    if (auto f = search(n)) return f;
    throw std::runtime_error("Scene: no node named '" + n + "'");
  }
  bool has(std::string n) const { return search(n) != nullptr; }
  std::shared_ptr<Node> search(const std::string& n) const {
    for (const auto& ch : children) {
      if (ch->name == n) return ch;
      if (auto f = ch->search(n)) return f;
    }
    return nullptr;
  }
  // Vertices a custom mesh holds (pushed, or uploaded) — so a builder can start
  // a new node before the 65535 cap.
  int64_t vertex_count() const {
    // A line's ends, two a segment, whatever the quads it is drawn as.
    if (shape == Shape::Lines) return mesh_built ? mesh_.vertexCount / kSegmentVertices * 2 : (int64_t)(lv.size() / 3);
    return mesh_built ? mesh_.vertexCount : (int64_t)(mv.size() / 3);
  }
  // Position after every ancestor's transform — where the node is in the world.
  Matrix world() const {
    auto p = parent_.lock();
    return p ? MatrixMultiply(local(), p->world()) : local();
  }
  double world_x() const { return world().m12; }
  double world_y() const { return world().m13; }
  double world_z() const { return world().m14; }

  // custom-mesh builders (scalar push — no array marshalling needed)
  Node& vertex(double x, double y, double z, double nx, double ny, double nz) {
    return vertex_uv(x, y, z, nx, ny, nz, 0.0, 0.0);   // the zero-UV case
  }
  Node& vertex_uv(double x, double y, double z, double nx, double ny, double nz,
                  double u, double v) {
    // A load() that build() refused (no View yet, too many vertices) keeps its
    // vertices, its absent normals / uvs empty: spell out the values the shared
    // buffers hold for them, so every array stays one entry a vertex.
    for (size_t i = mn.size(); i < mv.size(); i += 3) mn.insert(mn.end(), {0.0f, 1.0f, 0.0f});
    mt.resize(mv.size() / 3 * 2, 0.0f);
    mv.push_back((float)x); mv.push_back((float)y); mv.push_back((float)z);
    mn.push_back((float)nx); mn.push_back((float)ny); mn.push_back((float)nz);
    mt.push_back((float)u); mt.push_back((float)v);
    mc.push_back(cur_color_.r); mc.push_back(cur_color_.g);
    mc.push_back(cur_color_.b); mc.push_back(cur_color_.a);
    return *this;
  }
  // Colour of the vertices pushed from here on (sticky, like Godot's
  // SurfaceTool.set_color); vertices pushed before the first call stay white.
  Node& set_vertex_color(int64_t r, int64_t g, int64_t b) {
    cur_color_ = col(r, g, b);
    has_color_ = true;
    return *this;
  }
  Node& tri(int64_t a, int64_t b, int64_t c) {
    mi.push_back(a); mi.push_back(b); mi.push_back(c);
    return *this;
  }
  // One segment of a lines node, its ends in the colour color() last set.
  Node& segment(double x0, double y0, double z0, double x1, double y1, double z1) {
    if (shape != Shape::Lines) {
      TraceLog(LOG_ERROR, "Scene: segment() on a node add_lines() did not make — ignored.");
      return *this;
    }
    if (facing_set_) {
      lf.resize(lv.size() / 6 * 3, 0.0f);   // segments before the first facing(): both sides
      lf.insert(lf.end(), cur_facing_, cur_facing_ + 3);
    }
    lv.insert(lv.end(), {(float)x0, (float)y0, (float)z0, (float)x1, (float)y1, (float)z1});
    lc.insert(lc.end(), {cur_color_.r, cur_color_.g, cur_color_.b, cur_color_.a});
    return *this;
  }
  // Many segments at once from packed little-endian bytes (String.pack), added
  // after those before them as segment() adds each: `ends` f32 x0 y0 z0 x1 y1
  // z1, `colours` u8 rgba and `facings` f32 xyz a segment. An empty colours /
  // facings is the one color() / facing() last set, for all of them.
  Node& segments(std::string_view ends, std::string_view colours, std::string_view facings) {
    static_assert(std::endian::native == std::endian::little, "segments() reads little-endian bytes");
    if (shape != Shape::Lines) {
      TraceLog(LOG_ERROR, "Scene: segments() on a node add_lines() did not make — ignored.");
      return *this;
    }
    auto refuse = [](const char* what, size_t got, size_t unit, const char* of) {
      throw culebra::CulebraError("ValueError",
          culebra::format("lines.segments: {} is {} bytes, expected {} per segment ({})", what, got, unit, of), 0, 0);
    };
    if (ends.size() % 24) refuse("ends", ends.size(), 24, "6 x f32");
    const size_t n = ends.size() / 24, had = lv.size() / 6;
    if (!colours.empty() && colours.size() != n * 4) refuse("colours", colours.size(), 4, "rgba u8");
    if (!facings.empty() && facings.size() != n * 12) refuse("facings", facings.size(), 12, "3 x f32");
    // made whole before any of it is kept: a facing refused adds no segment
    std::vector<float> faced(facings.size() / 4);
    for (size_t i = 0; i < faced.size(); i += 3) {
      float f[3];
      std::memcpy(f, facings.data() + i * 4, sizeof f);
      unit_facing(f[0], f[1], f[2], &faced[i]);
    }
    if (n == 0) return *this;
    if (!faced.empty() || facing_set_) {
      lf.resize(had * 3, 0.0f);   // segments before the first facing: both sides
      if (faced.empty())
        for (size_t i = 0; i < n; i++) lf.insert(lf.end(), cur_facing_, cur_facing_ + 3);
      else
        lf.insert(lf.end(), faced.begin(), faced.end());
      facing_set_ = true;
    }
    lv.resize((had + n) * 6);
    std::memcpy(&lv[had * 6], ends.data(), ends.size());
    if (colours.empty()) {
      for (size_t i = 0; i < n; i++)
        lc.insert(lc.end(), {cur_color_.r, cur_color_.g, cur_color_.b, cur_color_.a});
    } else {
      lc.resize((had + n) * 4);
      std::memcpy(&lc[had * 4], colours.data(), colours.size());
    }
    return *this;
  }
  // The facing of the segments added from here on (sticky, as color(), and
  // both sides again once they are built): a segment is drawn only while the
  // eye is on the side (nx, ny, nz) points to of the plane through its start,
  // in the node's space; (0, 0, 0) is both sides again. Only the direction
  // counts: it is made a unit one before it is kept as floats, which a very
  // long or very short one would not survive.
  Node& set_line_facing(double nx, double ny, double nz) {
    if (shape != Shape::Lines) {
      TraceLog(LOG_ERROR, "Scene: facing() on a node add_lines() did not make — ignored.");
      return *this;
    }
    unit_facing(nx, ny, nz, cur_facing_);
    facing_set_ = true;
    return *this;
  }
  // (nx, ny, nz) as a unit vector, a zero one left zero (both sides)
  static void unit_facing(double nx, double ny, double nz, float* out) {
    if (!std::isfinite(nx) || !std::isfinite(ny) || !std::isfinite(nz))
      throw culebra::CulebraError("ValueError",
          culebra::format("lines.facing: a direction of finite numbers, got ({}, {}, {})", nx, ny, nz), 0, 0);
    double len = std::hypot(nx, std::hypot(ny, nz));
    double k = len > 0 ? 1.0 / len : 0.0;
    out[0] = (float)(nx * k);
    out[1] = (float)(ny * k);
    out[2] = (float)(nz * k);
  }
  // A facing as the two numbers the line shader reads (octahedral, as Cigolle
  // et al.'s "A Survey of Efficient Representations for Independent Unit
  // Vectors" has it): a unit vector folded onto the square -1..1; none (a
  // zero vector) is kNoFacing, outside it.
  static constexpr float kNoFacing = 2.0f;
  static void octahedral(const float* n, float* out) {
    float l1 = std::fabs(n[0]) + std::fabs(n[1]) + std::fabs(n[2]);
    if (!(l1 > 0)) { out[0] = out[1] = kNoFacing; return; }
    float x = n[0] / l1, y = n[1] / l1;
    if (n[2] < 0) {
      float fx = (1 - std::fabs(y)) * (x >= 0 ? 1 : -1);
      float fy = (1 - std::fabs(x)) * (y >= 0 ? 1 : -1);
      x = fx;
      y = fy;
    }
    out[0] = x;
    out[1] = y;
  }
  // The whole mesh from packed little-endian bytes (String.pack): positions and
  // normals f32 xyz, uvs f32 uv, colours u8 rgba, indices u16, three a triangle.
  // An empty normals / uvs / colours is the absent one: up-facing normals, zero
  // UVs, white. `positions_as` "i16" takes the positions as four i16 a vertex
  // instead (x, y, z and a spare), two thirds of the bytes, in whole units the
  // node's scale turns into its own (upload_short). A mesh build() would take
  // goes to the GPU from the caller's bytes, none of them copied on the way.
  // One it would refuse replaces the pushed arrays instead (i16 positions as
  // the f32 of the same units), and build() refuses it there as it does a
  // pushed one.
  Node& load(std::string_view positions, std::string_view indices,
             std::string_view normals, std::string_view uvs, std::string_view colours,
             std::string_view positions_as) {
    static_assert(std::endian::native == std::endian::little, "load() reads little-endian bytes");
    auto refuse = [](const char* what, size_t got, size_t unit, const char* of) {
      throw culebra::CulebraError("ValueError",
          culebra::format("node.load: {} is {} bytes, expected {} per {}", what, got, unit, of), 0, 0);
    };
    const bool shorts = positions_as == "i16";
    if (!shorts && positions_as != "f32")
      throw culebra::CulebraError("ValueError",
          culebra::format("node.load: positions_as is '{}', expected 'f32' or 'i16'", positions_as), 0, 0);
    const size_t stride = shorts ? kShortVertexBytes : 12;
    if (positions.size() % stride)
      refuse("positions", positions.size(), stride, shorts ? "vertex (4 x i16)" : "vertex (3 x f32)");
    if (indices.size() % 6) refuse("indices", indices.size(), 6, "triangle (3 x u16)");
    size_t n = positions.size() / stride;
    if (!normals.empty() && normals.size() != n * 12) refuse("normals", normals.size(), 12, "vertex (3 x f32)");
    if (!uvs.empty() && uvs.size() != n * 8) refuse("uvs", uvs.size(), 8, "vertex (2 x f32)");
    if (!colours.empty() && colours.size() != n * 4) refuse("colours", colours.size(), 4, "vertex (rgba u8)");
    if (shape == Shape::Mesh && n > 0 && n <= (size_t)kMeshMaxVertices && !indices.empty() &&
        IsWindowReady() && indices_within(indices, n)) {
      // raylib only hands these pointers to glBufferData, which reads bytes:
      // nothing reads through them as their types, wherever a view begins.
      auto at = [](std::string_view s) { return const_cast<char*>(s.data()); };
      ::Mesh m{};
      m.vertexCount = (int)n;
      m.triangleCount = (int)(indices.size() / 6);
      if (!normals.empty()) m.normals = reinterpret_cast<float*>(at(normals));
      if (!uvs.empty()) m.texcoords = reinterpret_cast<float*>(at(uvs));
      if (!colours.empty()) m.colors = reinterpret_cast<unsigned char*>(at(colours));   // else raylib feeds white
      m.indices = reinterpret_cast<unsigned short*>(at(indices));
      if (shorts) {
        upload_short(m, positions.data());
      } else {
        m.vertices = reinterpret_cast<float*>(at(positions));
        UploadMesh(&m, false);
      }
      share_absent(m, normals.empty(), uvs.empty());
      adopt(m, radius_of(positions.data(), n, shorts));
      clear_pushed();
      return *this;
    }
    mv.resize(n * 3);
    if (shorts) {
      for (size_t i = 0; i < n; i++) {
        int16_t p[3]; std::memcpy(p, positions.data() + stride * i, sizeof p);
        for (int k = 0; k < 3; k++) mv[3 * i + k] = p[k];
      }
    } else {
      std::memcpy(mv.data(), positions.data(), positions.size());
    }
    // An absent normals / uvs leaves its array empty, and build() points the
    // mesh at the context's shared up-facing normals / zero UVs (share_absent)
    // instead of uploading a buffer of those same values for each mesh.
    mn.resize(normals.size() / 4);
    if (!normals.empty()) std::memcpy(mn.data(), normals.data(), normals.size());
    mt.resize(uvs.size() / 4);
    if (!uvs.empty()) std::memcpy(mt.data(), uvs.data(), uvs.size());
    mc.assign(n * 4, 255);
    has_color_ = !colours.empty();
    if (has_color_) std::memcpy(mc.data(), colours.data(), colours.size());
    mi.resize(indices.size() / 2);
    for (size_t i = 0; i < mi.size(); i++) {
      uint16_t v; std::memcpy(&v, indices.data() + 2 * i, 2);
      mi[i] = v;
    }
    return build();
  }
  // An uploaded mesh's vertex colours again, u8 rgba a vertex as load() takes
  // them: the positions, indices and the rest stay on the GPU as they are. A
  // mesh uploaded without colours gets its colour array here.
  Node& load_colours(std::string_view colours) {
    if (shape != Shape::Mesh || !mesh_live() || !IsWindowReady())
      throw culebra::CulebraError("ValueError", "node.load_colours: the node has no uploaded mesh", 0, 0);
    const size_t bytes = (size_t)mesh_.vertexCount * 4;
    if (colours.size() != bytes)
      throw culebra::CulebraError("ValueError",
          culebra::format("node.load_colours: colours is {} bytes, expected {} (rgba u8 for {} vertices)",
                          colours.size(), bytes, mesh_.vertexCount), 0, 0);
    constexpr int loc = RL_DEFAULT_SHADER_ATTRIB_LOCATION_COLOR;
    if (mesh_.vboId[loc] != 0) {
      rlUpdateVertexBuffer(mesh_.vboId[loc], colours.data(), (int)bytes, 0);
    } else {
      assert(mesh_.vaoId != 0);   // GL33: DrawMesh draws a mesh through its VAO
      rlEnableVertexArray(mesh_.vaoId);
      mesh_.vboId[loc] = rlLoadVertexBuffer(colours.data(), (int)bytes, false);
      rlSetVertexAttribute(loc, 4, RL_UNSIGNED_BYTE, true, 0, 0);
      rlEnableVertexAttribute(loc);
      rlDisableVertexArray();
    }
    rlDisableVertexBuffer();
    return *this;
  }
  Node& build() {
    // nothing pushed → no-op (no GL upload)
    if (shape == Shape::Lines ? lv.empty() : mv.empty() || mi.empty()) return *this;
    if (!IsWindowReady()) {   // no context to upload into; the vectors keep
      TraceLog(LOG_ERROR, "Scene: build() needs an open View — not built.");
      return *this;
    }
    if (shape == Shape::Lines) return build_lines();
    if (mv.size() / 3 > kMeshMaxVertices) {
      TraceLog(LOG_ERROR,
               "Scene: mesh has %zu vertices; raylib's 16-bit index buffer "
               "caps at %d — split it across multiple nodes.", mv.size() / 3, kMeshMaxVertices);
      return *this;   // refuse rather than silently wrap indices into garbage
    }
    // Every index must name a vertex that was pushed. That subsumes the 16-bit
    // range check (the cap above bounds the count), so the narrowing cast below
    // is the only place a value can reach the GPU and it is provably in range.
    int64_t verts = (long)(mv.size() / 3);
    for (int64_t i : mi) {
      if (i < 0 || i >= verts) {
        TraceLog(LOG_ERROR,
                 "Scene: triangle index %ld names no vertex (%ld pushed) — "
                 "mesh not built.", i, verts);
        return *this;
      }
    }
    // Upload straight from the node's own vectors; UploadMesh reads them once
    // and they are freed below, the indices too: DrawMesh reads that pointer
    // only as its draw-indexed flag, so adopt() leaves a marker in its place.
    // The Mesh then keeps GL ids plus the plain-heap vboId array, so a node can
    // outlive its window (see unload_mesh). No Model: render() draws the Mesh.
    // (GL33-only: the GL 1.1 draw path reads mesh.vertices per frame — moot
    // while the lit shader is #version 330.)
    // Each array is one entry a vertex, or empty for an absent one (load()).
    assert(mn.empty() || mn.size() == mv.size());
    assert(mt.empty() || mt.size() / 2 == mv.size() / 3);
    assert(!has_color_ || mc.size() / 4 == mv.size() / 3);
    ::Mesh m{};
    m.vertexCount = (int)(mv.size() / 3);
    m.triangleCount = (int)(mi.size() / 3);
    m.vertices = mv.data();
    if (!mn.empty()) m.normals = mn.data();
    if (!mt.empty()) m.texcoords = mt.data();
    if (has_color_) m.colors = mc.data();   // else raylib feeds white
    std::vector<unsigned short> idx(mi.begin(), mi.end());   // range-checked above
    m.indices = idx.data();
    UploadMesh(&m, false);
    share_absent(m, mn.empty(), mt.empty());
    adopt(m, radius_of(reinterpret_cast<const char*>(mv.data()), mv.size() / 3, false));
    clear_pushed();
    return *this;
  }
  // The data now lives in the GPU mesh: release the CPU-side build buffers.
  void clear_pushed() {
    std::vector<float>().swap(mv);
    std::vector<float>().swap(mn);
    std::vector<float>().swap(mt);
    std::vector<unsigned char>().swap(mc);
    std::vector<long>().swap(mi);
    has_color_ = false;
  }
  // Whether every u16 of `indices` names one of `verts` vertices (build()'s
  // check of the pushed ones).
  static bool indices_within(std::string_view indices, size_t verts) {
    for (size_t i = 0; i + 1 < indices.size(); i += 2) {
      uint16_t v; std::memcpy(&v, indices.data() + i, 2);
      if (v >= verts) return false;
    }
    return true;
  }
  // The farthest of `count` packed positions from the origin, for culling:
  // f32 xyz, or with `shorts` four i16 a vertex (load()), in their units.
  static float radius_of(const char* xyz, size_t count, bool shorts) {
    float r2 = 0;
    for (size_t i = 0; i < count; i++) {
      float p[3];
      if (shorts) {
        int16_t s[3]; std::memcpy(s, xyz + kShortVertexBytes * i, sizeof s);
        for (int k = 0; k < 3; k++) p[k] = s[k];
      } else {
        std::memcpy(p, xyz + 12 * i, 12);
      }
      r2 = std::max(r2, p[0] * p[0] + p[1] * p[1] + p[2] * p[2]);
    }
    return std::sqrt(r2);
  }
  // A lines node's build(): one record a segment, which the draw spreads into
  // its quad (draw_segments).
  Node& build_lines() {
    assert(lc.size() / 4 == lv.size() / 6);
    const size_t segs = lv.size() / 6;
    // the facings only where one was set: a node of two-sided lines carries none
    const bool faced = facing_set_;
    if (faced) lf.resize(segs * 3, 0.0f);
    const size_t stride = kSegmentBytes + (faced ? kSegmentFacingBytes : 0);
    std::vector<char> records(segs * stride);
    for (size_t s = 0; s < segs; s++) {
      char* at = &records[s * stride];
      std::memcpy(at, &lv[s * 6], 24);
      std::memcpy(at + 24, &lc[s * 4], 4);
      if (faced) {
        float f[2];
        octahedral(&lf[s * 3], f);
        std::memcpy(at + kSegmentBytes, f, sizeof f);
      }
    }
    adopt(upload_segments(records.data(), (int)segs, faced),
          radius_of(reinterpret_cast<const char*>(lv.data()), segs * 2, false));
    line_facing_ = faced;
    std::vector<float>().swap(lv);
    std::vector<unsigned char>().swap(lc);
    std::vector<float>().swap(lf);
    // the next segments both sides, as adopt() makes them white
    cur_facing_[0] = cur_facing_[1] = cur_facing_[2] = 0.0f;
    facing_set_ = false;
    return *this;
  }

  // Shape factories — single source for each shape's defaults. Spheres and
  // cylinders use the View's fixed-tessellation meshes (no per-node segments).
  static std::shared_ptr<Node> make_box(double w, double h, double d) {
    auto n = std::make_shared<Node>(); n->shape = Shape::Box; n->w = w; n->h = h; n->d = d; return n;
  }
  static std::shared_ptr<Node> make_sphere(double r) {
    auto n = std::make_shared<Node>(); n->shape = Shape::Sphere; n->radius = r; return n;
  }
  static std::shared_ptr<Node> make_cylinder(double r, double h) {
    auto n = std::make_shared<Node>(); n->shape = Shape::Cylinder; n->radius = r; n->h = h; return n;
  }
  static std::shared_ptr<Node> make_plane(double w, double d) {
    auto n = std::make_shared<Node>(); n->shape = Shape::Plane; n->w = w; n->d = d; return n;
  }
  static std::shared_ptr<Node> make_mesh() {
    auto n = std::make_shared<Node>(); n->shape = Shape::Mesh; return n;
  }
  static std::shared_ptr<Node> make_lines(double width, bool world, double widest) {
    if (!std::isfinite(width) || width <= 0)
      throw culebra::CulebraError("ValueError",
          culebra::format("add_lines: width must be a positive number of {}, got {}",
                          world ? "world units" : "pixels", width), 0, 0);
    if (!std::isfinite(widest) || widest < 0)
      throw culebra::CulebraError("ValueError",
          culebra::format("add_lines: widest must be a number of pixels, 0 or more, got {}", widest), 0, 0);
    if (widest > 0 && !world)
      throw culebra::CulebraError("ValueError",
          "add_lines: widest bounds a width in world units (world: true)", 0, 0);
    auto n = std::make_shared<Node>();
    n->shape = Shape::Lines;
    n->line_width_ = width;
    n->line_world_ = world;
    n->line_widest_ = widest;
    return n;
  }

  std::shared_ptr<Node> child() { return push(std::make_shared<Node>()); }
  std::shared_ptr<Node> add_box(double w, double h, double d) { return push(make_box(w, h, d)); }
  std::shared_ptr<Node> add_sphere(double r) { return push(make_sphere(r)); }
  std::shared_ptr<Node> add_cylinder(double r, double h) { return push(make_cylinder(r, h)); }
  std::shared_ptr<Node> add_plane(double w, double d) { return push(make_plane(w, d)); }
  std::shared_ptr<Node> add_mesh() { return push(make_mesh()); }
  std::shared_ptr<Node> add_lines(double width, bool world, double widest) { return push(make_lines(width, world, widest)); }

  double x() const { return px; }
  double y() const { return py; }
  double z() const { return pz; }

  Matrix local() const {
    if (local_dirty_) {
      Matrix s = MatrixScale((float)scx, (float)scy, (float)scz);
      Matrix r = use_quat_ ? QuaternionToMatrix(quat_)
                           : MatrixRotateZYX(Vector3{(float)ex, (float)ey, (float)ez});
      Matrix t = MatrixTranslate((float)px, (float)py, (float)pz);
      Matrix m = MatrixMultiply(s, r);
      if (ang != 0) m = MatrixMultiply(m, MatrixRotate(Vector3{(float)ax, (float)ay, (float)az}, (float)ang));
      cached_local_ = MatrixMultiply(m, t);
      local_dirty_ = false;
    }
    return cached_local_;
  }

  // The primitive meshes are unit-sized; fold the node's shape dimensions in as
  // an innermost scale (applied to the vertex before the node transform).
  Matrix shape_scale() const {
    switch (shape) {
      case Shape::Box: return MatrixScale((float)w, (float)h, (float)d);
      case Shape::Sphere: return MatrixScale((float)radius, (float)radius, (float)radius);
      case Shape::Cylinder:  // GenMeshCylinder is base-at-origin; centre it on Y
        return MatrixMultiply(MatrixTranslate(0, -0.5f, 0),
                              MatrixScale((float)radius, (float)h, (float)radius));
      case Shape::Plane: return MatrixScale((float)w, 1.0f, (float)d);
      default: return MatrixIdentity();
    }
  }

  // Built by the script (vertices or segments), not a unit primitive scaled to the shape.
  bool own_mesh() const { return shape == Shape::Mesh || shape == Shape::Lines; }
  uint64_t mesh_upload() const { return mesh_upload_; }   // 0: a primitive's shared mesh
  // Drawn to a width on the screen (a line: in pixels, or worked out there
  // from world units), not as a surface in the world: no shadow, the
  // transparent pass, its own depth test (View::emit).
  bool screen_space() const { return shape == Shape::Lines; }

  // The mesh this node draws with, or null for a group / a mesh that has no
  // GL side (never built, or built under a View that is gone).
  const Mesh* mesh_for(const RenderCtx& ctx) const {
    switch (shape) {
      case Shape::Box: return &ctx.cube;
      case Shape::Sphere: return &ctx.sphere;
      case Shape::Cylinder: return &ctx.cyl;
      case Shape::Plane: return &ctx.plane;
      case Shape::Mesh:
      case Shape::Lines: return mesh_live() ? &mesh_ : nullptr;
      case Shape::Group: return nullptr;
    }
    return nullptr;
  }

  // The depth pass: draw the shadow casters, recursively, in the cheap order.
  // A material can opt out (a blob shadow, a mirror plate); a transparent one
  // casts nothing unless it is a cutout, whose shape is real.
  void render(const Matrix& parent, const RenderCtx& ctx) const {
    if (!visible) return;
    Matrix world = MatrixMultiply(local(), parent);          // children inherit this
    // A line has no surface to cast from (its width is worked out on the screen).
    bool casts = !screen_space() &&
                 (!mat || (mat->casts_shadow_ &&
                           (!mat->transparent(opacity_) || mat->cutoff > 0.0f)));
    if (casts)
      if (const Mesh* m = mesh_for(ctx))
        DrawMesh(*m, *ctx.mat, own_mesh() ? world : MatrixMultiply(shape_scale(), world));
    for (const auto& ch : children) ch->render(world, ctx);
  }

  // The bounding sphere's radius in local units, for culling: the shape's own
  // (a mesh's farthest vertex), unless cull_radius() says otherwise. The
  // script reads it as node.bound_radius().
  double bound_radius() const {
    if (cull_radius_ > 0) return cull_radius_;
    switch (shape) {
      case Shape::Box: return 0.5 * std::sqrt(w * w + h * h + d * d);
      case Shape::Sphere: return radius;
      case Shape::Cylinder: return std::sqrt(radius * radius + h * h * 0.25);
      case Shape::Plane: return 0.5 * std::sqrt(w * w + d * d);
      case Shape::Mesh:
      case Shape::Lines: return mesh_radius_;
      case Shape::Group: return 0;
    }
    return 0;
  }

  // The lit pass, first half: one DrawItem per drawable node, depth-first, so
  // View::emit can sort them (see DrawItem). `cam_rot` is the camera's rotation
  // for billboards; `fr` the frustum to cull against, or null for none.
  void collect(const Matrix& parent, const RenderCtx& ctx, const Camera3D& cam, const Matrix& cam_rot,
               const Frustum* fr, std::vector<DrawItem>& out) const {
    if (!visible) return;
    Matrix world = MatrixMultiply(local(), parent);
    if (billboard_) {   // the node's rotation replaced by the camera's, in the world
      Matrix s = MatrixScale((float)scx, (float)scy, (float)scz);
      Matrix t = MatrixTranslate(world.m12, world.m13, world.m14);
      world = MatrixMultiply(MatrixMultiply(s, cam_rot), t);
    }
    if (mesh_for(ctx)) {
      Vector3 pos{world.m12, world.m13, world.m14};
      bool culled = false;
      if (fr && cullable_) {
        // The world matrix's largest axis scale, so a scaled node's sphere grows.
        float sx = Vector3Length(Vector3{world.m0, world.m1, world.m2});
        float sy = Vector3Length(Vector3{world.m4, world.m5, world.m6});
        float sz = Vector3Length(Vector3{world.m8, world.m9, world.m10});
        culled = !fr->visible(pos, (float)bound_radius() * std::max({sx, sy, sz}));
      }
      if (!culled) {
        int64_t op = mat ? opacity_ * mat->opacity_ / 255 : opacity_;
        // A line blends its smoothed edges over what is behind it, so it is
        // always drawn with the transparent surfaces.
        bool transparent = screen_space() || (mat ? mat->transparent(opacity_) : op < 255);
        out.push_back(DrawItem{
            .node = this,
            .world = world,
            .draw = own_mesh() ? world : MatrixMultiply(shape_scale(), world),
            .mat = mat.get(),
            .order = order,
            .depth = Vector3Distance(pos, cam.position),
            .transparent = transparent,
            .opacity = (unsigned char)op});
      }
    }
    for (const auto& ch : children) ch->collect(world, ctx, cam, cam_rot, fr, out);
  }

 private:
  std::shared_ptr<Node> push(std::shared_ptr<Node> n) {
    n->parent_ = shared_from_this();
    children.push_back(n);
    return n;
  }

  // Take a just-uploaded mesh as this node's, replacing an earlier upload,
  // bounded by `radius`, the farthest of the positions it was uploaded from
  // (radius_of). raylib's pointers into the caller's arrays are cleared: the
  // data was never raylib's to free (unload_mesh). The
  // indices live in the VAO's element buffer, and GL 3.3's DrawMesh reads
  // `indices` only as whether to draw by them, so an indexed mesh points at
  // kIndexed instead of keeping a copy.
  void adopt(::Mesh m, float radius) {
    m.vertices = nullptr;
    m.normals = nullptr;
    m.texcoords = nullptr;
    m.texcoords2 = nullptr;
    m.colors = nullptr;
    m.indices = m.indices ? &kIndexed : nullptr;
    mesh_radius_ = radius;
    if (mesh_built) unload_mesh();   // rebuilt: drop the older upload
    mesh_ = m;
    mesh_epoch_ = gl_epoch();
    static uint64_t uploads = 0;
    mesh_upload_ = ++uploads;
    mesh_built = true;
    cur_color_ = WHITE;
  }

  // Has this mesh's GL side survived? It dies with the View that uploaded it
  // (see gl_epoch), and drawing with ids the current context reused would draw
  // some other node's geometry. A stale mesh draws nothing, like one whose
  // build() was refused.
  bool mesh_live() const { return mesh_built && mesh_epoch_ == gl_epoch(); }

  // Only the GL ids need the window — and only the context that made them, or
  // the delete lands on whatever the new one has since given those ids to. The
  // vboId array is plain heap and is reclaimed either way — the same split
  // ~View makes for a material's maps. No data was ever raylib's (build()
  // uploads from this node's own vectors, adopt() leaves kIndexed), so a node
  // outliving its View leaks nothing.
  void unload_mesh() {
    assert(mesh_.indices == nullptr || mesh_.indices == &kIndexed);
    mesh_.indices = nullptr;   // the marker is not raylib's to free
    if (mesh_live() && IsWindowReady()) {
      UnloadMesh(mesh_);
    } else {
      MemFree(mesh_.vboId);
    }
    mesh_ = ::Mesh{};
    mesh_built = false;
  }
};

// One texture contract for every surface: (0, 0) is an image's top-left, as
// in 2D, and a primitive shows the image upright with its top toward +Y.
// raylib's cube puts V = 0 at the geometric bottom (an image came out upside
// down); its par_shapes sphere and cylinder write (pole-to-pole, around) where
// a texture expects (around, top-down), the sphere also keeping its poles on
// Z; a plane already reads upright from +Z. GenMesh* has uploaded, so the
// changed buffers go back to the GPU (slot 0 vertices, 1 texcoords, 2 normals).
static Mesh push_buffer(Mesh m, int slot, float* data, int comps) {
  UpdateMeshBuffer(m, slot, data, m.vertexCount * comps * (int)sizeof(float), 0);
  return m;
}

static Mesh remap_uv(Mesh m, bool swap, bool flip_u, bool flip_v) {
  for (int i = 0; i < m.vertexCount; i++) {
    float* uv = &m.texcoords[i * 2];
    if (swap) std::swap(uv[0], uv[1]);
    if (flip_u) uv[0] = 1.0f - uv[0];
    if (flip_v) uv[1] = 1.0f - uv[1];
  }
  return push_buffer(m, 1, m.texcoords, 2);
}

static Mesh poles_to_y(Mesh m) {   // -90 degrees about X: (x, y, z) -> (x, z, -y)
  for (float* p : {m.vertices, m.normals})
    for (int i = 0; i < m.vertexCount; i++) {
      float y = p[i * 3 + 1];
      p[i * 3 + 1] = p[i * 3 + 2];
      p[i * 3 + 2] = -y;
    }
  push_buffer(m, 0, m.vertices, 3);
  return push_buffer(m, 2, m.normals, 3);
}

// One lit pass: its target, whether the post stack reads depth from the
// target's alpha (render_3d), and how many of the target's pixels a pixel of
// a line's width spans: its supersample factor, times a render target's
// line_scale.
struct Pass {
  const RenderTexture2D& rt;
  bool depth_in_alpha;
  float px_scale;
};

// The window has four samples a pixel, which smooth the edges of the 2D shapes
// drawn in it; the 3D passes have their own targets (supersample()). Where the
// display has no such framebuffer, the window opens without.
static void open_window(int w, int h, const char* title) {
  // the first try's FATAL is no news while a second follows
  SetTraceLogLevel(LOG_NONE);
  SetConfigFlags(FLAG_MSAA_4X_HINT);
  InitWindow(w, h, title);
  // Quiet raylib's INFO/WARNING chatter (verbose GL/asset logs, and the
  // per-call gamepad-vibration "not available" warning on backends without
  // haptics). Keep errors only.
  SetTraceLogLevel(LOG_ERROR);
  ClearWindowState(FLAG_MSAA_4X_HINT);  // not for the second try, nor a later window
  if (IsWindowReady()) return;
  // raylib leaves the window whose context failed; os_window::the() wants one
  SDL_Quit();
  InitWindow(w, h, title);
}

class View {
 public:
  View(int64_t w, int64_t h, std::string title) {
    SetTraceLogCallback(trace_log);  // keep a FATAL from exiting (see there)
    open_window((int)w, (int)h, title.c_str());
    // No window, no Scene: unlike Canvas (whose meaning lives in the CPU
    // framebuffer and which has a declared headless mode), every observable
    // thing a View does needs the GPU. wrap maps this to a RuntimeError the
    // script can catch — the Webview ctor's shape.
    if (!IsWindowReady())
      throw std::runtime_error(
          "Scene: cannot open a window (no usable display/GL)");
    // keys are polled; text is typed only between text_input(true) and (false)
    culebra::os_window::stop_text_input();
    culebra::os_window::typed_text().watch();
    ++gl_epoch();   // a fresh context: nothing an earlier View uploaded survives
    // raylib's own default: Esc alone force-closes the window, one frame too
    // late for a script to ask "are you sure?" — a pause menu cannot exist.
    // Esc is an ordinary key here (view.key("escape")); quit() is the exit.
    SetExitKey(KEY_NULL);
    cam_.up = Vector3{0, 1, 0};
    cam_.fovy = 55;
    cam_.projection = CAMERA_PERSPECTIVE;
    for (unsigned v = 0; v < kSurfVariants; v++) surf_[v].load(v);
    line_ = LoadShaderFromMemory(kVS_LINE, with_finish(kFS_LINE).c_str());
    line_fin_ = FinishLocs::of(line_);
    loc_line_target_ = GetShaderLocation(line_, "targetSize");
    loc_line_halfwidth_ = GetShaderLocation(line_, "halfWidth");
    loc_line_worldhalf_ = GetShaderLocation(line_, "worldHalf");
    loc_line_widest_ = GetShaderLocation(line_, "widest");
    loc_line_near_ = GetShaderLocation(line_, "nearPlane");
    loc_line_dtest_ = GetShaderLocation(line_, "depthTest");
    loc_line_dbias_ = GetShaderLocation(line_, "depthBias");
    loc_line_fade_ = GetShaderLocation(line_, "fade");
    loc_line_facing_ = GetShaderLocation(line_, "facingOn");
    sky_top_ = Color{135, 165, 205, 255};   // default reflected sky until sky() is called
    sky_bot_ = Color{182, 202, 224, 255};
    set_sky_uniform();
    set_fog_uniform();
    depth_ = LoadShaderFromMemory(kVS_DEPTH, kFS_DEPTH);
    post_ = LoadShaderFromMemory(0, with_lut(kFS_POST).c_str());   // default 2D VS + our composite FS
    post_lut_ = LutLocs::of(post_);
    box_ = LoadShaderFromMemory(0, kFS_BOX);
    sun_ = LoadShaderFromMemory(kVS_SUN, kFS_SUN);
    loc_sun_view_ = GetShaderLocation(sun_, "viewPos");
    sun_fade_.loc = GetShaderLocation(sun_, "fade");
    sun_mat_ = LoadMaterialDefault();
    sun_mat_.shader = sun_;
    sun_mat_.maps[MATERIAL_MAP_DIFFUSE].texture = {};   // read by none: not bound a draw
    size_sun_maps(1);
    loc_ssfactor_ = GetShaderLocation(box_, "ssFactor");
    loc_aascale_ = GetShaderLocation(post_, "aaScale");
    set_aa_uniform();
    set_post_uniforms();
    grade_ = LoadShaderFromMemory(0, with_lut(kFS_SPRITE_GRADE).c_str());
    grade_lut_ = LutLocs::of(grade_);
    loc_grade_box_ = GetShaderLocation(grade_, "boxSize");
    loc_grade_vignette_ = GetShaderLocation(grade_, "vignette");
    loc_grade_grain_ = GetShaderLocation(grade_, "grain");
    loc_grade_seed_ = GetShaderLocation(grade_, "seed");
    // The frame's own targets and the shadow cascades are render_3d's alone,
    // made by its first frame (sync_targets, make_shadowmaps): a View that only
    // renders into render_targets never holds them.
    white_ = surf_[0].mat.maps[MATERIAL_MAP_DIFFUSE].texture;   // default 1x1 white
    // Carry the cascades on the SPECULAR / NORMAL map slots (shader texture1 /
    // texture2) so raylib binds them through its working material path; white
    // until they are made, which no cascade's matrix reads before render_3d.
    set_cascades(white_, white_);
    depth_mat_ = LoadMaterialDefault();
    depth_mat_.shader = depth_;
    line_mat_ = LoadMaterialDefault();
    line_mat_.shader = line_;
    light_.up = Vector3{0, 1, 0};
    light_.projection = CAMERA_ORTHOGRAPHIC;
    cube_ = remap_uv(GenMeshCube(1, 1, 1), false, false, true);
    sphere_ = remap_uv(poles_to_y(GenMeshSphere(1, 16, 16)), true, false, false);
    cyl_ = remap_uv(GenMeshCylinder(1, 1, 16), true, true, true);
    plane_ = GenMeshPlane(1, 1, 1, 1);
    set_sun_uniform();
  }
  ~View() {
    if (IsWindowReady()) {
      if (open_canvas_) EndTextureMode();  // no frame to finish, just unbind
      open_canvas_.reset();
      // Drop the scene while the window is up: ~Node frees each mesh, and a
      // material's texture with it when nothing else holds the handle. One the
      // script still holds outlives this View, and its destructor then sees the
      // epoch change and frees nothing.
      roots_.clear();
      UnloadRenderTexture(shadowmap0_);
      UnloadRenderTexture(shadowmap1_);
      UnloadRenderTexture(scene_rt_);
      UnloadRenderTexture(post_rt_);
      UnloadMesh(cube_); UnloadMesh(sphere_); UnloadMesh(cyl_); UnloadMesh(plane_);
      for (SurfaceShader& s : surf_) UnloadShader(s.sh);
      UnloadShader(line_);
      UnloadShader(depth_);
      UnloadShader(post_);
      UnloadShader(grade_);
      UnloadShader(box_);
      UnloadShader(sun_);
      free_sun_maps();
      culebra::os_window::typed_text().unwatch();
      CloseWindow();
    }
    // Plain heap (raylib allocates one MaterialMap array per material), so it
    // is reclaimed even when the window is already gone. UnloadMaterial would
    // be wrong here: it also unloads the shader and every non-default texture,
    // including the shadowmaps parked in the SPECULAR/NORMAL slots that the
    // block above owns and has already unloaded.
    for (SurfaceShader& s : surf_) MemFree(s.mat.maps);
    MemFree(depth_mat_.maps);
    MemFree(sun_mat_.maps);
    MemFree(line_mat_.maps);
  }

  void target_fps(int64_t fps) { SetTargetFPS((int)fps); }
  // The close box, or the script's own quit() — Esc is no longer a third way.
  bool closing() const { return quit_ || WindowShouldClose(); }
  void quit() { quit_ = true; }
  double dt() const { return GetFrameTime(); }
  double width() const { return GetScreenWidth(); }
  double height() const { return GetScreenHeight(); }
  // The window's drawable is one pixel a point; the OS shows each point as
  // this many pixels each way on the display the window is on now.
  double display_density() const { return culebra::os_window::display_pixel_density(); }
  // The GPU drawing the window and its driver's version, in the driver's own
  // words.
  std::string gpu() const {
    auto text = [](GLenum name) {
      const auto* s = reinterpret_cast<const char*>(glGetString(name));
      return std::string(s ? s : "");
    };
    return text(GL_RENDERER) + ", " + text(GL_VERSION);
  }
  static double screen_scale() { return culebra::os_window::primary_screen().scale; }
  static int64_t screen_width() { return culebra::os_window::primary_screen().width; }
  static int64_t screen_height() { return culebra::os_window::primary_screen().height; }
  int64_t fps() const { return GetFPS(); }
  double time() const { return GetTime(); }

  // --- the window ---------------------------------------------------------
  // SDL applies these live; the render targets follow the new size at the next
  // render_3d() (sync_targets), so a fullscreen or dragged-out frame is drawn
  // at its own resolution rather than stretched from the old one.
  void fullscreen(bool on) { culebra::os_window::set_fullscreen(on); }
  bool is_fullscreen() const { return culebra::os_window::fullscreen(); }
  void resizable(bool on) {
    if (on) SetWindowState(FLAG_WINDOW_RESIZABLE); else ClearWindowState(FLAG_WINDOW_RESIZABLE);
  }
  bool resized() const { return IsWindowResized(); }   // one-frame edge
  void size(int64_t w, int64_t h) { SetWindowSize((int)w, (int)h); }
  void title(std::string s) { SetWindowTitle(s.c_str()); }
  void vsync(bool on) {
    if (on) SetWindowState(FLAG_VSYNC_HINT); else ClearWindowState(FLAG_VSYNC_HINT);
  }
  void cursor(bool on) { if (on) ShowCursor(); else HideCursor(); }
  // Captured: hidden and locked to the window, mouse_dx/dy still report motion
  // (a chase camera's mouse look).
  void mouse_capture(bool on) { if (on) DisableCursor(); else EnableCursor(); }
  std::string clipboard() const { const char* s = GetClipboardText(); return s ? s : ""; }
  // Typed text, for a line being entered: off when the window opens, since it
  // routes held keys through the platform's compose/IME (macOS's press-and-hold
  // accent picker on a key held to fly). SDL is told only of a change: starting
  // it again rebuilds its state and can bring an on-screen keyboard back.
  void text_input(bool on) {
    if (on == text_input_) return;
    text_input_ = on;
    if (on) {
      culebra::os_window::start_text_input();
    } else {
      culebra::os_window::stop_text_input();
      culebra::os_window::typed_text().take();  // what came before it stopped
      typed_.clear();
    }
  }
  // The text typed this frame, as key_pressed answers for the frame: the same
  // string however often it is asked.
  std::string typed() const { return typed_; }
  void set_clipboard(std::string s) { SetClipboardText(s.c_str()); }

  // --- the post stack: each pass's strength, and a colour-grading LUT ------
  // The defaults are the look the shader was tuned with; 0 turns a pass off.
  void post_process(bool on) { post_on_ = on; }
  void exposure(double k) { look_.exposure = (float)k; set_post_uniforms(); }
  void saturation(double k) { look_.saturation = (float)k; set_post_uniforms(); }
  void bloom(double threshold, double strength) {
    look_.bloom_threshold = (float)threshold; look_.bloom_strength = (float)strength; set_post_uniforms();
  }
  void dof(double strength, double range) {
    look_.dof_strength = (float)strength; look_.dof_range = (float)range; set_post_uniforms();
  }
  void ssao(double strength, double radius) {
    look_.ssao_strength = (float)strength; look_.ssao_radius = (float)radius; set_post_uniforms();
  }
  void vignette(double k) { look_.vignette = (float)k; set_post_uniforms(); }
  // A 3D LUT as a horizontal strip: n slices of n x n, n = the texture's
  // height (a 4096 x 64 strip is 64 slices). Blue picks the slice, red runs
  // across it, green down. Built with Scene.Image, uploaded with mipmaps off;
  // the post pass samples it with point filtering so a cell is a cell.
  // `amount` blends the graded colour in; nil turns grading off.
  void lut(const Texture* tex, double amount) {
    lut_ = tex ? tex->shared_from_this() : nullptr;
    look_.lut_amount = (float)amount;
    set_post_uniforms();
  }

  // Supersample factor (1 = off, 2 = default); the whole scene and post pass
  // render at this multiple of the window and box-filter down. The single
  // largest performance knob for a scene-heavy frame.
  void supersample(int64_t n) {
    ss_ = (int)(n < 1 ? 1 : n > kMaxSupersample ? kMaxSupersample : n);
    set_aa_uniform();   // the next render_3d re-fits its targets (sync_targets)
  }
  // Near / far clip planes of the 3D pass (metres). The near plane is far out
  // by default: depth precision is what keeps coplanar road layers from
  // z-fighting at range, and a chase camera never sits within metres of
  // geometry. A cockpit camera does, and pulls it in here.
  // `near` / `far` are macros in <windef.h> (the segmented-memory keywords),
  // and NOGDI / NOUSER above do not cut them, so the parameters carry the
  // member's spelling. The culebra-side keyword names stay `near` / `far`.
  void clip_planes(double near_plane, double far_plane) {
    near_ = (float)near_plane;
    far_ = (float)far_plane;
  }

  // --- the mouse: window points, buttons by name ----------------------------
  double mouse_x() const { return GetMousePosition().x; }
  double mouse_y() const { return GetMousePosition().y; }
  double mouse_dx() const { return GetMouseDelta().x; }
  double mouse_dy() const { return GetMouseDelta().y; }
  double mouse_wheel() const { return GetMouseWheelMove(); }
  bool mouse(std::string button) const {
    int b = culebra::keynames::mouse_button_of(button);
    return b >= 0 && IsMouseButtonDown(b);
  }
  bool mouse_pressed(std::string button) const {
    int b = culebra::keynames::mouse_button_of(button);
    return b >= 0 && IsMouseButtonPressed(b);
  }

  // Keys by name (stdlib/keynames.h — the vocabulary Canvas.key and
  // Term.read_key share); an unknown name is a key that is never pressed.
  bool key(std::string name) const {
    return culebra::keynames::key_state(name, culebra::keynames::KeyEdge::Held);
  }
  bool key_pressed(std::string name) const {
    return culebra::keynames::key_state(name, culebra::keynames::KeyEdge::Pressed);
  }
  bool key_released(std::string name) const {
    return culebra::keynames::key_state(name, culebra::keynames::KeyEdge::Released);
  }
  // Gamepads by slot (0-3), buttons and axes by name (keynames.h); SDL's
  // mapping DB normalizes Xbox / DualSense / others to one layout.
  bool pad_available(int64_t index) const { return IsGamepadAvailable((int)index); }
  double pad_axis(std::string name, int64_t index) const {
    int a = culebra::keynames::pad_axis_of(name);
    return a < 0 ? 0.0
                 : culebra::keynames::pad_axis_value(
                       a, GetGamepadAxisMovement((int)index, a));
  }
  bool pad(std::string name, int64_t index) const {
    int b = culebra::keynames::pad_button_of(name);
    return b != GAMEPAD_BUTTON_UNKNOWN && IsGamepadButtonDown((int)index, b);
  }
  bool pad_pressed(std::string name, int64_t index) const {
    int b = culebra::keynames::pad_button_of(name);
    return b != GAMEPAD_BUTTON_UNKNOWN && IsGamepadButtonPressed((int)index, b);
  }
  std::string pad_name(int64_t index) const {
    const char* n = GetGamepadName((int)index);
    return n ? n : "";
  }
  // Generic joysticks (culebra_joystick.h, shared with the Canvas backend):
  // every device SDL sees -- flight sticks, yokes, pedals, gamepads too -- by
  // raw axis / button / hat number, which raylib's gamepad slots cannot open.
  int64_t joy_count() const { return culebra::joystick::count(); }
  std::string joy_name(int64_t index) const { return culebra::joystick::name(index); }
  std::string joy_guid(int64_t index) const { return culebra::joystick::guid(index); }
  int64_t joy_axes(int64_t index) const { return culebra::joystick::axes(index); }
  int64_t joy_buttons(int64_t index) const { return culebra::joystick::buttons(index); }
  int64_t joy_hats(int64_t index) const { return culebra::joystick::hats(index); }
  double joy_axis(int64_t axis, int64_t index) const {
    return culebra::joystick::axis(index, axis);
  }
  bool joy(int64_t button, int64_t index) const {
    return culebra::joystick::button(index, button);
  }
  int64_t joy_hat(int64_t hat, int64_t index) const {
    return culebra::joystick::hat(index, hat);
  }
  // Load SDL_GameControllerDB mapping lines for pads the bundled DB lacks
  // (newer controllers). Returns 1 on success.
  int64_t gamepad_mappings(std::string db) { return SetGamepadMappings(db.c_str()); }
  // Rumble both motors at [0..1] for `sec` seconds. Works where the platform's
  // gamepad backend drives haptics (Windows/Linux XInput, Sony pads on macOS).
  // NOTE: Xbox controllers on macOS cannot rumble — no macOS API (SDL or Apple's
  // own GameController/CoreHaptics) drives their motors, so this is a no-op there.
  void rumble(double left, double right, double sec, int64_t index) {
    SetGamepadVibration((int)index, (float)left, (float)right, (float)sec);
  }
  void background(int64_t r, int64_t g, int64_t b) { bg_ = col(r, g, b); }
  // Vertical sky gradient (top -> horizon): what surfaces reflect, and,
  // with `backdrop`, drawn behind the 3D scene.
  void sky(int64_t tr, int64_t tg, int64_t tb, int64_t br, int64_t bg, int64_t bb, bool backdrop) {
    sky_top_ = col(tr, tg, tb);
    sky_bot_ = col(br, bg, bb);
    sky_backdrop_ = backdrop;
    set_sky_uniform();
  }
  // Distance fog: surfaces fade to (r,g,b) between `start` and `end` metres.
  void fog(double start, double end, int64_t r, int64_t g, int64_t b) {
    fogcol_ = rgb01(r, g, b);
    fogstart_ = (float)start;
    fogend_ = (float)end;
    height_density_ = 0.0f;
    set_fog_uniform();
  }
  // Height fog: density * exp(-falloff * y) per metre, y the world height (0 is
  // sea level), so it pools low and thins with altitude. The shader prefers it
  // over the distance term until fog() is called again.
  void height_fog(double density, double falloff, int64_t r, int64_t g, int64_t b) {
    auto ok = [](double x) { return std::isfinite(x) && x >= 0.0; };
    if (!ok(density) || !ok(falloff)) {
      TraceLog(LOG_ERROR, "Scene: height_fog() needs a density and a falloff that are finite and >= 0 — fog unchanged.");
      return;
    }
    fogcol_ = rgb01(r, g, b);
    height_density_ = (float)density;
    height_falloff_ = (float)falloff;
    set_fog_uniform();
  }
  // Save the frame being drawn: call it between render_3d() / begin_2d() and
  // present(). After present() the buffer that was shown is gone — swapped
  // out, and on a double- or triple-buffered display what glReadPixels then
  // sees is a frame or two behind (the first one black) — so a shot taken
  // there is stale, not the frame the script just drew. raylib resolves a
  // relative path against its own base directory (beside the binary); a script
  // means the working directory, as FS does.
  void screenshot(std::string path) {
    if (!frame_open_)
      TraceLog(LOG_ERROR,
               "Scene: screenshot() outside a frame saves a stale buffer — "
               "call it after render_3d() / begin_2d() and before present().");
    rlDrawRenderBatchActive();   // the overlay drawn so far is still batched
    TakeScreenshot(std::filesystem::absolute(path).string().c_str());
  }

  // lighting
  void sun(double dx, double dy, double dz, double intensity, int64_t r, int64_t g, int64_t b) {
    Vector3 d = Vector3Normalize(Vector3{(float)dx, (float)dy, (float)dz});
    // Vector3Normalize leaves a zero vector alone, but the shader normalizes
    // it again and 0/0 unlights the whole scene. Refuse the call rather than
    // hand the GPU a NaN.
    if (d.x == 0 && d.y == 0 && d.z == 0) {
      TraceLog(LOG_ERROR,
               "Scene: sun() needs a direction to shine from; (0, 0, 0) names "
               "none — sun unchanged.");
      return;
    }
    dir_ = d;
    lcol_ = rgb01(r, g, b, intensity);
    set_sun_uniform();
  }
  void ambient(double intensity, int64_t r, int64_t g, int64_t b) {
    amb_ = rgb01(r, g, b, intensity);
    set_sun_uniform();
  }

  // --- materials + procedural textures --------------------------------------
  // Both are handles the script owns (see Texture / Material): a View hands
  // them out and never keeps them, so nothing here has to be looked up by id.
  std::shared_ptr<Material> add_material() { return std::make_shared<Material>(); }

  // Upload a CPU image as a mipmapped, repeat-wrapped texture. Mipmaps +
  // trilinear keep tiled high-frequency textures (e.g. the checker) from
  // crawling/shimmering when minified under motion. Consumes `im`.
  std::shared_ptr<Texture> register_texture(::Image im) {
    auto t = std::make_shared<Texture>();
    t->tex = upload(std::move(im), true);
    return t;
  }
  // Upload a CPU image the script drew (Scene.Image). Mipmapped + repeating by
  // default, for a tiled material; a sprite or a LUT turns both off.
  std::shared_ptr<Texture> texture(const Image& img, bool mipmaps, bool repeat) {
    auto t = std::make_shared<Texture>();
    t->tex = configure(LoadTextureFromImage(img.im), mipmaps, repeat);
    return t;
  }
  // Upload mipmap levels the script made, `levels[0]` the full size and each
  // next one half of it (rounded down, never below 1) down to 1x1: the GPU
  // samples exactly these, where `texture` averages them itself. A chain that
  // stops short leaves the texture incomplete, so it is refused, not padded.
  std::shared_ptr<Texture> texture_mips(culebra::JitListArg levels, bool repeat) {
    namespace wd = culebra::wrap_detail;
    if (levels.v.tag != TAG_ARRAY)
      throw culebra::CulebraError("TypeError", "view.texture_mips: levels must be an Array of Scene.Image", 0, 0);
    auto* a = reinterpret_cast<JitArray*>(levels.v.data);
    std::vector<culebra::Held<Image>> im;
    for (size_t i = 0; i < a->size; i++) {
      if (!wd::jit_arg_matches<const Image&>(a->items[i]))
        throw culebra::CulebraError("TypeError",
            culebra::format("view.texture_mips: levels[{}] is {}, not a Scene.Image", i,
                            _culebra_tag_name(a->items[i].tag)), 0, 0);
      im.push_back(wd::jit_handle_self<Image>(a->items[i]));
    }
    if (im.empty())
      throw culebra::CulebraError("ValueError", "view.texture_mips: levels is empty", 0, 0);
    int w = im[0]->im.width, h = im[0]->im.height;
    size_t want = 1;
    for (int x = std::max(w, h); x > 1; x >>= 1) want++;
    if (im.size() != want)
      throw culebra::CulebraError("ValueError",
          culebra::format("view.texture_mips: a {}x{} texture has {} levels down to 1x1, got {}",
                          w, h, want, im.size()), 0, 0);
    std::vector<unsigned char> bytes;
    int lw = w, lh = h;
    for (size_t i = 0; i < im.size(); i++, lw = std::max(lw / 2, 1), lh = std::max(lh / 2, 1)) {
      if (im[i]->im.width != lw || im[i]->im.height != lh)
        throw culebra::CulebraError("ValueError",
            culebra::format("view.texture_mips: levels[{}] is {}x{}, expected {}x{}", i,
                            im[i]->im.width, im[i]->im.height, lw, lh), 0, 0);
      auto* p = static_cast<const unsigned char*>(im[i]->im.data);
      bytes.insert(bytes.end(), p, p + (size_t)lw * lh * 4);
    }
    ::Image all{bytes.data(), w, h, (int)im.size(), PIXELFORMAT_UNCOMPRESSED_R8G8B8A8};
    auto t = std::make_shared<Texture>();
    t->tex = configure(LoadTextureFromImage(all), true, repeat);
    return t;
  }
  // A PNG's bytes (FS.read, or an Dir.embedded asset) straight to a texture.
  std::shared_ptr<Texture> texture_png(std::string bytes) {
    return texture(*Image::from_png(std::move(bytes)), true, true);
  }
  // a checkerboard texture (px square, `checks` cells per side)
  std::shared_ptr<Texture> checker(int64_t px, int64_t checks, int64_t r1, int64_t g1, int64_t b1,
                                   int64_t r2, int64_t g2, int64_t b2) {
    auto size = culebra::PixelSize::checked(px, px, "view.checker", 0, 0);
    int64_t n = checks > 0 ? checks : 1;          // guard: avoid div-by-zero / 0-size cells
    int cell = (int)(px / n);
    if (cell < 1) cell = 1;
    return register_texture(GenImageChecked(size.w(), size.h(), cell, cell,
                                            col(r1, g1, b1), col(r2, g2, b2)));
  }
  // a flat colour with white-noise grain mixed in (asphalt / grass grain)
  std::shared_ptr<Texture> grain(int64_t px, int64_t r, int64_t g, int64_t b, int64_t amt) {
    auto size = culebra::PixelSize::checked(px, px, "view.grain", 0, 0);
    ::Image im = GenImageColor(size.w(), size.h(), col(r, g, b));
    ::Image noise = GenImageWhiteNoise(size.w(), size.h(), 0.5f);
    ImageColorTint(&noise, col(amt, amt, amt));
    ImageDrawImage(&im, noise, 0, 0, Color{255, 255, 255, 60});
    UnloadImage(noise);
    return register_texture(im);
  }

  // A texture the scene is rendered into (render_to): the same GL object a
  // canvas is, kept for as long as the handle lives, so a mirror redraws into
  // it every frame. Clamped, not repeating — a target's edge pixels have no
  // business wrapping round. With supersample n, render_to draws into a target
  // n times larger each way and averages it down into this one. A lines node
  // drawn into it is line_scale of its pixels wide a pixel of its width, so a
  // larger target of the same picture draws its lines as wide on screen.
  std::shared_ptr<Texture> render_target(int64_t w, int64_t h, int64_t supersample, double line_scale) {
    auto size = culebra::PixelSize::checked(w, h, "view.render_target", 0, 0);
    if (supersample < 1 || supersample > kMaxSupersample)
      throw culebra::CulebraError("ValueError",
          "view.render_target: supersample must be 1 to " + std::to_string(kMaxSupersample) +
              ", got " + std::to_string(supersample), 0, 0);
    if (!std::isfinite(line_scale) || line_scale <= 0)
      throw culebra::CulebraError("ValueError",
          culebra::format("view.render_target: line_scale must be a positive number, got {}", line_scale), 0, 0);
    auto big = culebra::PixelSize::checked(w * supersample, h * supersample, "view.render_target", 0, 0);
    auto t = make_target(size);
    SetTextureWrap(t->tex, TEXTURE_WRAP_CLAMP);
    t->line_scale = (float)line_scale;
    if (supersample > 1) {
      t->ss_rt = LoadLitTarget(big.w(), big.h());
      if (!IsRenderTextureValid(t->ss_rt)) big.refuse();
    }
    return t;
  }

  // Arbitrary texture drawn by the script with the 2D primitives: canvas(w,h)
  // opens an off-screen target (returns its texture); the following text/
  // rect/circle/line calls draw INTO it; canvas_end() finalises it. This is the
  // "generate a texture procedurally" path (liveries, signage) — like SceneKit
  // drawing textures with Core Graphics. One canvas at a time: a second one
  // would nest render targets, and there is no valid texture to hand back for
  // it, so it is the error the id era only logged.
  std::shared_ptr<Texture> canvas(int64_t w, int64_t h) {
    if (open_canvas_)
      throw std::runtime_error(
          "Scene: canvas() while a canvas is still open — call canvas_end() first");
    auto t = make_target(culebra::PixelSize::checked(w, h, "view.canvas", 0, 0));
    SetTextureWrap(t->tex, TEXTURE_WRAP_REPEAT);
    open_canvas_ = t;
    BeginTextureMode(t->rt);
    ClearBackground(WHITE);
    return t;
  }
  void canvas_end() {
    if (!open_canvas_) {
      TraceLog(LOG_ERROR, "Scene: canvas_end() with no canvas open. Ignored.");
      return;
    }
    EndTextureMode();
    open_canvas_.reset();   // the texture stays a target; its readers flip it (Texture::flip_v)
  }

  // Render the scene from another camera into a render_target — the lit pass
  // of render_3d() without the post stack, into `tex`. A rear-view mirror:
  // call it before render_3d() each frame, since the plate that samples the
  // texture is drawn there. Shadows are the cascades the last render_3d()
  // fitted around the main camera, which a mirror looking back down the same
  // road shares — its own two depth passes per frame would cost more than the
  // mirror is worth — but on the surfaces of mat.baked_sun, whose shadows are
  // view.sun_shadows' own, brought up to date here. `tex` is const: rendering into it changes GL state, not
  // the handle, and a mutable parameter would stale the caller's borrows.
  void render_to(const Texture& tex, double px, double py, double pz, double tx, double ty, double tz,
                 double ux, double uy, double uz, double fov, double shift_x, double shift_y) {
    if (!tex.is_rt || !tex.live()) {
      TraceLog(LOG_ERROR, "Scene: render_to() needs a render_target() of this view. Ignored.");
      return;
    }
    close_stray_canvas("render_to");
    if (frame_open_)
      TraceLog(LOG_ERROR,
               "Scene: render_to() inside a frame shows in the next one — call it before render_3d().");
    Camera3D cam{};
    cam.position = Vector3{(float)px, (float)py, (float)pz};
    cam.target = Vector3{(float)tx, (float)ty, (float)tz};
    cam.up = Vector3{(float)ux, (float)uy, (float)uz};
    cam.fovy = (float)fov;
    cam.projection = CAMERA_PERSPECTIVE;
    // The eye drives specular and fog in the lit shader; set for this pass,
    // put back for the main one (render_3d sets it too, belt and braces).
    set_view_pos(cam.position);
    // Alpha is coverage here, not depth: no post pass reads this target, and a
    // sprite() of it (or anything else blending by alpha) must see the image
    // as opaque, not as 0.4% of itself.
    int n = tex.supersample();
    sun_pass(cam);
    lit_target(Pass{tex.draw_target(), /*depth_in_alpha=*/false, (float)n * tex.line_scale}, cam,
               Vector2{(float)shift_x, (float)shift_y}, std::log2((float)n));
    if (n > 1) resolve(tex, n);
    set_view_pos(cam_.position);
  }

  // The sun's shadows on what mat.baked_sun says holds its light, for every
  // render_to that follows: to `reach` metres from the eye, four maps of
  // `size` texels a side, the sun's and the sky's light as the colours hold
  // them; reach 0 turns them off. The sun is view.sun's.
  void sun_shadows(double reach, int64_t size, double sr, double sg, double sb,
                   double kr, double kg, double kb) {
    if (!(reach >= 0.0 && std::isfinite(reach)))
      throw culebra::CulebraError("ValueError", "view.sun_shadows: reach must be 0 or more", 0, 0);
    GLint most = 0;
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &most);
    if (reach > 0.0 && (size < 1 || size > most))
      throw culebra::CulebraError("ValueError", "view.sun_shadows: size must be 1 to " + std::to_string(most), 0, 0);
    sun_reach_ = (float)reach;
    sun_keep_ = Vector3{(float)sr, (float)sg, (float)sb};
    sky_keep_ = Vector3{(float)kr, (float)kg, (float)kb};
    if (reach > 0.0) size_sun_maps((int)size);
  }
  // The sun's maps, `size` texels a side and empty, on their unit. A View has
  // them from the start, of one texel: a program that samples them wants a
  // texture there whether it reads it or not (macOS's driver says so).
  void size_sun_maps(int size) {
    if (size == sun_size_) return;
    free_sun_maps();
    sun_size_ = size;
    glGenTextures(1, &sun_tex_);
    bind_sun_maps();
    glActiveTexture(GL_TEXTURE0 + kSunUnit);
    glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_DEPTH_COMPONENT24, size, size, kSunSlices + 1, 0,
                 GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, nullptr);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
    glActiveTexture(GL_TEXTURE0);
    glGenFramebuffers(1, &sun_fbo_);
    for (int i = 0; i < kSunSlices; i++) sun_slices_[i] = {}, sun_slices_[i].layer = i;
    sun_draft_ = {};
    sun_draft_.slice.layer = kSunSlices;
  }
  void bind_sun_maps() const {
    glActiveTexture(GL_TEXTURE0 + kSunUnit);
    glBindTexture(GL_TEXTURE_2D_ARRAY, sun_tex_);
    glActiveTexture(GL_TEXTURE0);
  }
  void free_sun_maps() {
    if (sun_tex_) glDeleteTextures(1, &sun_tex_);
    if (sun_fbo_) glDeleteFramebuffers(1, &sun_fbo_);
    sun_tex_ = sun_fbo_ = 0;
  }
  // The triangles drawn into the sun's maps since the view opened.
  int64_t shadow_triangles() const { return sun_tris_; }

  // One of the sun's maps: a square of the light's plane round where the eye
  // was, kept as drawn until the eye nears its edge or its casters change.
  static constexpr int kSunSlices = 4;
  static constexpr double kSunShare[kSunSlices] = {0.05, 0.16, 0.45, 1.0};   // how far each reaches, of it all
  static constexpr double kSunMargin = 0.25;     // how far the eye goes from its centre, of its reach
  static constexpr int64_t kSunTriangles = 250000;   // drawn anew a frame, about
  // Casters are looked for this high over a slice, along no more than this much
  // of a low sun's way.
  static constexpr double kSunCasterRise = 700.0, kSunCasterWay = 6000.0;
  struct SunSlice {
    Matrix vp{};
    Vector3 eye{};         // where the eye was
    double reach = 0;      // 0: never drawn
    float texel = 0;       // metres
    int layer = 0;         // of sun_tex_
    std::unordered_set<uint64_t> casters;   // those drawn into it (caster_key)
  };
  // The slice being drawn anew, a share of its casters a frame: it takes slice
  // `of`'s place once whole. Its layer is always the one no slice is read from.
  struct SunDraft {
    int of = -1;   // -1: none
    SunSlice slice;
  };

  // What a caster's shadow hangs on: which mesh, as uploaded when, where, and
  // the distances it fades at.
  static uint64_t caster_key(const DrawItem& it, const Mesh& mesh) {
    struct Key {
      uint64_t upload;
      Matrix draw;
      Vector2 fade;
      uint64_t vao;
    } key{it.node->mesh_upload(), it.draw, it.mat->fade_, mesh.vaoId};
    static_assert(sizeof key == 88, "no padding to hash");
    return culebra::fixed_hash_bytes(reinterpret_cast<const uint8_t*>(&key), sizeof key);
  }
  // The casters inside `vp`, into items_. Those of Node::render but for a
  // cutout, whose texture this pass does not read, and a node of no material.
  void collect_sun_casters(const Matrix& vp, const Camera3D& cam) {
    Frustum fr = Frustum::from(vp);
    items_.clear();
    auto ctx = pass_ctx();
    for (const auto& n : roots_) n->collect(MatrixIdentity(), ctx, cam, MatrixIdentity(), &fr, items_);
    std::erase_if(items_, [](const DrawItem& it) {
      return !it.mat || !it.mat->casts_shadow_ || it.transparent;   // a line is transparent
    });
  }
  bool sun_casters_changed(const SunSlice& s, const Camera3D& cam) {
    collect_sun_casters(s.vp, cam);
    auto ctx = pass_ctx();
    std::unordered_set<uint64_t> now;
    now.reserve(items_.size());
    for (const DrawItem& it : items_) now.insert(caster_key(it, *it.node->mesh_for(ctx)));
    return now != s.casters;
  }

  // pass_triangles_: end the pass (glFlush) before the `tris` that would take
  // the `in_pass` drawn in it past the limit, bounding a tiler's memory (docs:
  // view.pass_triangles).
  void split_pass(int64_t& in_pass, int64_t tris) const {
    if (pass_triangles_ <= 0) return;
    if (in_pass > 0 && in_pass + tris > pass_triangles_) {
      rlDrawRenderBatchActive();
      glFlush();
      in_pass = 0;
    }
    in_pass += tris;
  }

  // An empty slice round the eye: `reach` metres and the margin each way.
  SunSlice sun_slice(double reach, Vector3 eye, int layer) const {
    // the light's axes, in doubles: the centre is snapped to whole texels tens
    // of kilometres from the origin
    struct D3 { double x, y, z; };
    auto dot = [](D3 a, D3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; };
    auto unit = [&](D3 a) { double l = std::sqrt(dot(a, a)); return D3{a.x / l, a.y / l, a.z / l}; };
    auto cross = [](D3 a, D3 b) {
      return D3{a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
    };
    D3 z = unit({-dir_.x, -dir_.y, -dir_.z});
    D3 x = unit(cross(std::abs(z.y) > 0.99 ? D3{1, 0, 0} : D3{0, 1, 0}, z));
    D3 y = cross(z, x);
    D3 c{eye.x, eye.y, eye.z};
    double rad = reach * (1.0 + kSunMargin), step = 2.0 * rad / sun_size_;
    double cx = std::round(dot(c, x) / step) * step, cy = std::round(dot(c, y) / step) * step, cz = dot(c, z);
    // casters toward the sun, up to a tower's height over the slice
    double up = rad + std::min(kSunCasterRise / std::max(z.y, 0.05), kSunCasterWay), down = rad;
    double sz = 2.0 / (up + down);
    // depth runs from the sun (-1) down: -(p.z - cz - up) * sz - 1
    Matrix m{};
    m.m0 = (float)(x.x / rad), m.m4 = (float)(x.y / rad), m.m8 = (float)(x.z / rad), m.m12 = (float)(-cx / rad);
    m.m1 = (float)(y.x / rad), m.m5 = (float)(y.y / rad), m.m9 = (float)(y.z / rad), m.m13 = (float)(-cy / rad);
    m.m2 = (float)(-z.x * sz), m.m6 = (float)(-z.y * sz), m.m10 = (float)(-z.z * sz), m.m14 = (float)((cz + up) * sz - 1.0);
    m.m15 = 1.0f;
    return SunSlice{m, eye, reach, (float)step, layer, {}};
  }

  // Draw into the draft the casters it still wants, `most` triangles or just
  // over; whole, it takes its slice's place.
  void draw_sun_draft(int64_t most, const Camera3D& cam) {
    SunSlice& to = sun_draft_.slice;
    collect_sun_casters(to.vp, cam);
    rlDrawRenderBatchActive();
    glBindFramebuffer(GL_FRAMEBUFFER, sun_fbo_);
    glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, sun_tex_, 0, to.layer);
    glDrawBuffer(GL_NONE);
    glReadBuffer(GL_NONE);
    rlViewport(0, 0, sun_size_, sun_size_);
    rlDisableColorBlend();
    rlEnableDepthTest();
    rlEnableDepthMask();
    rlDisableBackfaceCulling();
    set_depth_bias(Vector2{1.5f, 4.0f});
    if (to.casters.empty()) glClear(GL_DEPTH_BUFFER_BIT);
    rlSetMatrixProjection(to.vp);
    rlSetMatrixModelview(MatrixIdentity());
    // one eye a map, however many frames it takes
    SetShaderValue(sun_, loc_sun_view_, &to.eye, SHADER_UNIFORM_VEC3);
    auto ctx = pass_ctx();
    bool whole = true;
    int64_t in_pass = 0;
    for (const DrawItem& it : items_) {
      const Mesh* mesh = it.node->mesh_for(ctx);
      uint64_t key = caster_key(it, *mesh);
      if (to.casters.contains(key)) continue;
      if (most <= 0) { whole = false; break; }
      to.casters.insert(key);
      split_pass(in_pass, mesh->triangleCount);
      most -= mesh->triangleCount;
      sun_tris_ += mesh->triangleCount;
      sun_fade_.set(sun_, &it.mat->fade_.x);
      DrawMesh(*mesh, sun_mat_, it.draw);
    }
    set_depth_bias(Vector2{0, 0});
    rlEnableBackfaceCulling();
    rlDisableDepthTest();
    rlEnableColorBlend();
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    rlViewport(0, 0, rlGetFramebufferWidth(), rlGetFramebufferHeight());
    if (!whole) return;
    std::swap(sun_slices_[sun_draft_.of], to);
    sun_draft_.of = -1;
  }
  void start_sun_draft(int i, const Camera3D& cam) {
    sun_draft_ = {i, sun_slice(kSunShare[i] * sun_reach_, cam.position, sun_draft_.slice.layer)};
  }

  // The sun's maps brought up to date before a render_to. A slice the eye has
  // left, or that another sun drew, is drawn whole at once. Else one at a time
  // is drawn anew, a share a frame: the nearest whose margin the eye has used
  // up, or, looked at in turn, one whose casters have changed.
  void sun_pass(const Camera3D& cam) {
    Vector4 texel{0, 0, 0, 0}, layer{0, 0, 0, 0};
    std::array<Matrix, kSunSlices> vps{};
    if (sun_reach_ > 0.0f) {
      bool moved = dir_.x != sun_was_.x || dir_.y != sun_was_.y || dir_.z != sun_was_.z;
      sun_was_ = dir_;
      int worn = -1;
      for (int i = 0; i < kSunSlices; i++) {
        const SunSlice& s = sun_slices_[i];
        double reach = kSunShare[i] * sun_reach_, off = Vector3Distance(cam.position, s.eye) / reach;
        if (moved || s.reach != reach || off > 1.0) {
          start_sun_draft(i, cam);
          draw_sun_draft(std::numeric_limits<int64_t>::max(), cam);
        } else if (worn < 0 && off > kSunMargin) {
          worn = i;
        }
      }
      if (sun_draft_.of < 0) {
        if (worn < 0) {
          int i = (int)(sun_turn_++ % kSunSlices);
          if (sun_casters_changed(sun_slices_[i], cam)) worn = i;
        }
        if (worn >= 0) start_sun_draft(worn, cam);
      }
      if (sun_draft_.of >= 0) draw_sun_draft(kSunTriangles, cam);
      bind_sun_maps();   // another View's may be there
      for (int i = 0; i < kSunSlices; i++) {
        vps[i] = sun_slices_[i].vp;
        (&texel.x)[i] = sun_slices_[i].texel;
        (&layer.x)[i] = (float)sun_slices_[i].layer;
      }
    }
    for (SurfaceShader& s : surf_) {
      s.sun_texel.set(s.sh, &texel.x);
      if (s.sunvp < 0 || sun_reach_ <= 0.0f) continue;
      s.sun_layer.set(s.sh, &layer.x);
      s.sun_reach.set(s.sh, &sun_reach_);
      s.sun_keep.set(s.sh, &sun_keep_.x);
      s.sky_keep.set(s.sh, &sky_keep_.x);
      rlEnableShader(s.sh.id);
      // the array at once: where its later elements lie is the driver's to say
      rlSetUniformMatrices(s.sunvp, vps.data(), kSunSlices);
      rlDisableShader();
    }
  }

  // Average a supersampled target's n x n blocks into the texture it is read
  // through. Blending is off: alpha is coverage, averaged with the colour.
  void resolve(const Texture& t, int n) {
    BeginTextureMode(t.rt);
    rlDisableColorBlend();
    BeginShaderMode(box_);
    SetShaderValue(box_, loc_ssfactor_, &n, SHADER_UNIFORM_INT);
    DrawTexturePro(t.ss_rt.texture,
                   Rectangle{0, 0, (float)t.ss_rt.texture.width, (float)t.ss_rt.texture.height},
                   Rectangle{0, 0, (float)t.rt.texture.width, (float)t.rt.texture.height},
                   Vector2{0, 0}, 0.0f, WHITE);
    EndShaderMode();
    EndTextureMode();
    rlEnableColorBlend();
  }

  // --- fonts ------------------------------------------------------------------
  // A TTF/OTF at one pixel size. `chars` names the glyphs to rasterize ("" =
  // printable ASCII): a HUD that draws digits and a few words lists them and
  // gets a small atlas; one with Japanese lists the characters it uses. The
  // bytes form is for an embedded asset (Dir.embedded), so a one-binary game
  // ships its font inside itself.
  std::shared_ptr<Font> font(std::string path, int64_t size, std::string chars) {
    culebra::io_record(culebra::IoKind::Read, path);
    std::string data;   // a file that cannot be read stays empty, which font_from refuses
    if (std::ifstream in{path, std::ios::binary}) culebra::read_rest(in, data);
    return font_from(data, size, chars, "view.font", "font '" + path + "'");
  }
  std::shared_ptr<Font> font_bytes(std::string data, int64_t size, std::string chars) {
    return font_from(data, size, chars, "view.font_bytes", "font from bytes");
  }

  std::shared_ptr<Node> add_node() { return push(std::make_shared<Node>()); }
  // Take a node out of the scene — a root, or a child through its parent. The
  // handle stays valid; the node just draws nowhere until re-added.
  void remove(const Node& n) {
    for (auto it = roots_.begin(); it != roots_.end(); ++it)
      if (it->get() == &n) { roots_.erase(it); return; }
    if (auto p = n.parent_.lock()) { p->remove_child(&n); return; }
    TraceLog(LOG_ERROR, "Scene: view.remove(): the node is not in this scene. Ignored.");
  }
  // The forest's version of Node::search, and the same three steps built on
  // it: one walk order, so has() and find() cannot answer about different
  // nodes.
  std::shared_ptr<Node> search(const std::string& name) const {
    for (const auto& r : roots_) {
      if (r->name == name) return r;
      if (auto f = r->search(name)) return f;
    }
    return nullptr;
  }
  std::shared_ptr<Node> find(std::string name) const {
    if (auto f = search(name)) return f;
    throw std::runtime_error("Scene: no node named '" + name + "'");
  }
  bool has(std::string name) const { return search(name) != nullptr; }
  // Frustum culling of nodes whose bounding sphere is off screen (default
  // on). Off is for measuring what it saves, or a shape whose bound is wrong.
  void culling(bool on) { culling_ = on; }
  // The most triangles a lit pass draws before it is ended and the rest drawn
  // in another (0: never). See emit.
  void pass_triangles(int64_t n) {
    if (n < 0)
      throw culebra::CulebraError("ValueError",
          culebra::format("view.pass_triangles: n must be 0 (no limit) or more, got {}", n), 0, 0);
    pass_triangles_ = n;
  }
  std::shared_ptr<Node> add_box(double w, double h, double d) { return push(Node::make_box(w, h, d)); }
  std::shared_ptr<Node> add_sphere(double r) { return push(Node::make_sphere(r)); }
  std::shared_ptr<Node> add_cylinder(double r, double h) { return push(Node::make_cylinder(r, h)); }
  std::shared_ptr<Node> add_plane(double w, double d) { return push(Node::make_plane(w, d)); }
  std::shared_ptr<Node> add_mesh() { return push(Node::make_mesh()); }
  std::shared_ptr<Node> add_lines(double width, bool world, double widest) { return push(Node::make_lines(width, world, widest)); }

  void camera(double px, double py, double pz, double tx, double ty, double tz,
              double ux, double uy, double uz, double fov, double shift_x, double shift_y) {
    cam_.position = Vector3{(float)px, (float)py, (float)pz};
    cam_.target = Vector3{(float)tx, (float)ty, (float)tz};
    cam_.up = Vector3{(float)ux, (float)uy, (float)uz};
    cam_.fovy = (float)fov;
    cam_shift_ = Vector2{(float)shift_x, (float)shift_y};
  }

  // One shadow cascade: render scene depth from the sun over a square area
  // (metres) centred on `focus`, into `sm`. Returns the light view-projection.
  Matrix shadow_cascade(RenderTexture2D& sm, float area, Vector3 focus, Matrix id) {
    // Snap the cascade centre to whole shadow-texel steps. Without this the
    // ortho frustum slides by sub-texel amounts every frame as the camera
    // moves, and the shadow edges crawl/shimmer.
    float texel = area / (float)sm.texture.width;
    focus.x = roundf(focus.x / texel) * texel;
    focus.z = roundf(focus.z / texel) * texel;
    light_.fovy = area;
    light_.position = Vector3Subtract(focus, Vector3Scale(dir_, 300.0f));
    light_.target = focus;
    BeginTextureMode(sm);
    ClearBackground(WHITE);
    rlDisableColorBlend();   // the depth is packed over all four channels
    BeginMode3D(light_);
    Matrix lv = rlGetMatrixModelview();
    Matrix lp = rlGetMatrixProjection();
    auto ctx = pass_ctx(&depth_mat_);
    for (const auto& n : roots_) n->render(id, ctx);
    EndMode3D();
    rlEnableColorBlend();
    EndTextureMode();
    return MatrixMultiply(lv, lp);
  }

  // The middle of the main camera's picture (`aspect` wide for its height), as
  // deep as the target, which a lens shift leaves aside of it.
  Vector3 picture_middle(float aspect) const {
    if (cam_shift_.x == 0.0f && cam_shift_.y == 0.0f) return cam_.target;
    Vector3 ahead = Vector3Subtract(cam_.target, cam_.position);
    Vector3 right = Vector3Normalize(Vector3CrossProduct(ahead, cam_.up));
    Vector3 up = Vector3Normalize(Vector3CrossProduct(right, ahead));
    float height = 2.0f * Vector3Length(ahead) * std::tan(cam_.fovy * DEG2RAD / 2.0f);
    return Vector3Add(cam_.target,
                      Vector3Add(Vector3Scale(right, cam_shift_.x * height * aspect),
                                 Vector3Scale(up, cam_shift_.y * height)));
  }

  // The lens shift of the projection BeginMode3D installed: the picture is
  // what lies `shift` (of its width and height, right and up) off the line of
  // sight, its plane still square to it. Everything after reads the projection
  // back from rlgl, so the frustum follows.
  static void shift_lens(Vector2 shift) {
    if (shift.x == 0.0f && shift.y == 0.0f) return;
    Matrix p = rlGetMatrixProjection();
    p.m8 += 2.0f * shift.x;
    p.m9 += 2.0f * shift.y;
    rlSetMatrixProjection(p);
  }

  // The lit pass, inside a BeginMode3D: collect from the camera's point of
  // view, then emit. Shared by render_3d() (whose target the post pass reads,
  // so opaque alpha carries depth) and render_to() (whose target is an image,
  // so alpha is coverage). The frustum and the camera's rotation come from the
  // matrices rlgl holds, a lens shift included.
  void lit_pass(const Camera3D& cam, const Pass& pass) {
    items_.clear();
    auto ctx = pass_ctx();
    Matrix id = MatrixIdentity();
    Matrix view = rlGetMatrixModelview();
    Frustum fr = Frustum::from(MatrixMultiply(view, rlGetMatrixProjection()));
    // The view's rotation, transposed: what a billboard turns by to face the eye.
    Matrix cam_rot = MatrixTranspose(view);
    cam_rot.m12 = cam_rot.m13 = cam_rot.m14 = 0;
    cam_rot.m3 = cam_rot.m7 = cam_rot.m11 = 0;
    for (const auto& n : roots_) n->collect(id, ctx, cam, cam_rot, culling_ ? &fr : nullptr, items_);
    emit(items_, pass);
  }

  // The lit pass, second half: sort the collected items (see DrawItem) and
  // draw them, setting only the GL state and uniforms that change between one
  // item and the next. DrawMesh is unbatched on GL 3.3, so a state change
  // between two draws lands exactly between them.
  void emit(std::vector<DrawItem>& items, const Pass& pass) {
    std::stable_sort(items.begin(), items.end(), [](const DrawItem& a, const DrawItem& b) {
      if (a.order != b.order) return a.order < b.order;
      if (a.transparent != b.transparent) return !a.transparent;
      return a.transparent ? a.depth > b.depth : a.depth < b.depth;
    });
    auto ctx = pass_ctx();
    // The state the pass starts in (BeginMode3D's defaults + our blend-off).
    bool blending = false, depth_write = true, depth_test = true, culling = true;
    Vector2 depth_bias{0, 0};
    // Which mode the custom factors currently hold, and whether they hold any.
    // Both are the pass's, not the View's: the restore below puts GL back to
    // RL_BLEND_ALPHA, which blends destination alpha too, so a later pass that
    // trusted a View-wide "already programmed" flag would draw its first
    // `over` surface through it and eat the depth the post stack reads.
    bool blend_set = false;
    Blend blend = Blend::Over;
    // The pass's depth is off its target, in the line shader's hands
    // (read_depth): from the first line that tests depth to the next surface.
    bool depth_read = false;
    int64_t in_pass = 0;
    for (const DrawItem& it : items) {
      const Material* m = it.mat;
      split_pass(in_pass, it.node->mesh_for(ctx)->triangleCount);   // collect keeps only nodes with one
      // A line tests depth in its shader, never below its axis, and writes none; its
      // quad faces the eye whichever way its segment runs.
      bool surface = !it.node->screen_space();
      bool want_dw = surface && (m ? m->depth_write_ : true);
      bool want_dt = surface && (m ? m->depth_test_ : true);
      bool want_cull = surface && !(m && m->double_sided_);
      Vector2 want_bias = surface && m ? m->depth_bias_ : Vector2{0, 0};
      Blend want_blend = m ? m->blend_ : Blend::Over;
      // a line with depth_test(false) reads none, and leaves it where it is
      bool want_read = !surface && (depth_read || !(m && !m->depth_test_));
      if (it.transparent != blending) {
        if (it.transparent) rlEnableColorBlend(); else rlDisableColorBlend();
        blending = it.transparent;
      }
      if (blending && (!blend_set || want_blend != blend)) {
        set_blend(want_blend);
        blend = want_blend;
        blend_set = true;
      }
      if (want_dw != depth_write) { if (want_dw) rlEnableDepthMask(); else rlDisableDepthMask(); depth_write = want_dw; }
      if (want_dt != depth_test) { if (want_dt) rlEnableDepthTest(); else rlDisableDepthTest(); depth_test = want_dt; }
      if (want_cull != culling) { if (want_cull) rlEnableBackfaceCulling(); else rlDisableBackfaceCulling(); culling = want_cull; }
      if (want_bias.x != depth_bias.x || want_bias.y != depth_bias.y) {
        set_depth_bias(want_bias);
        depth_bias = want_bias;
      }
      const Ending end{
          m && !m->fog_ ? 0.0f : 1.0f,
          it.transparent ? 1.0f : pass.depth_in_alpha ? 0.0f : 2.0f,
          blend_rule(want_blend).fog_to};
      if (want_read != depth_read) { read_depth(pass.rt, want_read); depth_read = want_read; }
      if (surface) draw_surface(it, ctx, end);
      else draw_lines(it, ctx, pass, end);
    }
    // Leave the state as the pass found it, for the 2D overlay and the next pass.
    if (depth_read) read_depth(pass.rt, false);
    if (!depth_write) rlEnableDepthMask();
    if (!depth_test) rlEnableDepthTest();
    if (!culling) rlEnableBackfaceCulling();
    if (depth_bias.x != 0 || depth_bias.y != 0) set_depth_bias(Vector2{0, 0});
    if (blending) { rlSetBlendMode(RL_BLEND_ALPHA); rlDisableColorBlend(); }
  }
  // One surface's uniforms and draw. A texture from a closed View samples as
  // white, the way a stale mesh draws nothing (see Texture).
  void draw_surface(const DrawItem& it, const RenderCtx& ctx, const Ending& end) {
    const Material* m = it.mat;
    const Texture* t = m && m->tex && m->tex->live() ? m->tex.get() : nullptr;
    float metallic = m ? m->metallic : 0.0f, roughness = m ? m->roughness : 0.85f;
    float cutoff = m ? m->cutoff : 0.0f;
    Vector2 fade = m ? m->fade_ : Vector2{0, 0};
    float texfilter = t ? float(t->texel_filter) : 0.0f;
    float texbias = t ? t->mip_bias_ : 0.0f;
    float texaniso = t ? t->anisotropy_ : 1.0f;
    Vector3 emissive = m ? m->emissive_ : Vector3{0, 0, 0};
    Vector4 uv = m ? m->uv_ : Vector4{1, 1, 0, 0};
    if (t) uv = t->upright(uv);
    bool lit = !(m && m->unlit_);
    bool shaded = !lit && Vector3LengthSqr(m->shade_to_) > 0.0f;
    Vector3 edge = m ? m->edge_ : Vector3{0, 0, 0};
    float alpha_cover = m && m->alpha_cover_ ? 1.0f : 0.0f;
    bool drops = cutoff > 0.0f || fade.x != fade.y || edge.x != edge.y || alpha_cover > 0.0f;
    SurfaceShader& s = surf_[(lit ? kSurfLit : shaded ? kSurfShade : 0u) | (drops ? kSurfDiscard : 0u)];
    s.mat.maps[MATERIAL_MAP_DIFFUSE].color = m ? m->color : it.node->color;
    s.mat.maps[MATERIAL_MAP_DIFFUSE].texture = t ? t->tex : white_;
    if (lit) {
      // No normal map: its map is left empty (OptionalMap), as the detail
      // texture's below.
      bool nm = m && m->normal && m->normal->live();
      float nstrength = nm ? m->normal_strength : 0.0f;
      s.mat.maps[MATERIAL_MAP_ROUGHNESS].texture = nm ? m->normal->tex : Texture2D{};
      s.normal_map.use(s.sh, nm);
      s.nstrength.set(s.sh, &nstrength);
      s.metallic.set(s.sh, &metallic);
      s.rough.set(s.sh, &roughness);
    }
    Texture2D dtex{};
    float dstrength = 0.0f, dmasked = 0.0f, doutside = 0.0f, dfilter = 0.0f, dbias = 0.0f, daniso = 1.0f;
    Vector4 duv{1, 1, 0, 0};
    if (m && m->detail_tex && m->detail_tex->live()) {
      dtex = m->detail_tex->tex;
      dstrength = m->detail_strength;
      dmasked = m->detail_masked ? 1.0f : 0.0f;
      doutside = m->detail_outside;
      dfilter = float(m->detail_tex->texel_filter);
      dbias = m->detail_tex->mip_bias_;
      daniso = m->detail_tex->anisotropy_;
      duv = m->detail_tex->upright(m->detail_uv);
    }
    s.mat.maps[MATERIAL_MAP_OCCLUSION].texture = dtex;
    s.detail_map.use(s.sh, dtex.id != 0);
    s.detail_k.set(s.sh, &dstrength);
    s.detail_masked.set(s.sh, &dmasked);
    s.detail_outside.set(s.sh, &doutside);
    Vector3 sky_reflect = m ? m->sky_reflect_ : Vector3{0, 0, 0};
    s.sky_reflect.set(s.sh, &sky_reflect.x);
    Vector3 sky_sun = m ? m->sky_sun_ : Vector3{0, 0, 0};
    s.sky_sun.set(s.sh, &sky_sun.x);
    Vector4 baked = m ? m->baked_sun_ : Vector4{0, 0, 1, 0};
    s.baked_sun.set(s.sh, &baked.x);
    float smoothed = m && m->smooth_ ? 1.0f : 0.0f;
    s.smoothed.set(s.sh, &smoothed);
    if (shaded) {
      s.shade_to.set(s.sh, &m->shade_to_.x);
      s.shade_low.set(s.sh, &m->shade_low_.x);
      s.shade_high.set(s.sh, &m->shade_high_.x);
    }
    s.detail_filter.set(s.sh, &dfilter);
    s.detail_bias.set(s.sh, &dbias);
    s.detail_aniso.set(s.sh, &daniso);
    s.detail_uv.set(s.sh, &duv.x);
    if (drops) {
      s.cutoff.set(s.sh, &cutoff);
      s.alpha_cover.set(s.sh, &alpha_cover);
      s.fade.set(s.sh, &fade.x);
    }
    // every program reads these (the alpha's meaning, the rim), so every draw
    // sends them, or a surface would keep the last one's
    Vector4 rim_dir = m ? Vector4{m->rim_dir_.x, m->rim_dir_.y, m->rim_dir_.z, m->rim_k_}
                        : Vector4{0, -1, 0, 0};
    Vector3 rim_color = m ? m->rim_color_ : Vector3{0, 0, 0};
    s.edge_fade.set(s.sh, &edge.x);
    s.rim_dir.set(s.sh, &rim_dir.x);
    s.rim_color.set(s.sh, &rim_color.x);
    s.emissive.set(s.sh, &emissive.x);
    s.texfilter.set(s.sh, &texfilter);
    s.texbias.set(s.sh, &texbias);
    s.texaniso.set(s.sh, &texaniso);
    float opacity = it.opacity / 255.0f;
    s.fogon.set(s.sh, &end.fog_on);
    s.fogto.set(s.sh, &end.fog_to.x);
    s.alphamode.set(s.sh, &end.alpha_mode);
    s.opacity.set(s.sh, &opacity);
    s.uv.set(s.sh, &uv.x);
    DrawMesh(*it.node->mesh_for(ctx), s.mat, it.draw);
  }
  // One lines node: unlit and untextured — the segments' colours times the
  // material's or the node's colour, the opacity, its distance fade and the
  // fog. Thinner than a target pixel, it is drawn one pixel wide and as much
  // fainter, which keeps what it adds to the picture and keeps it from
  // breaking into dashes. The
  // depth it tests against is line_mat_'s diffuse map (read_depth).
  void draw_lines(const DrawItem& it, const RenderCtx& ctx, const Pass& pass, const Ending& end) {
    const Material* m = it.mat;
    // A width in world units is worked out at each end in the shader, which
    // thins it there; one in pixels is the pass's, thinned here.
    bool world = it.node->line_world_;
    float w = world ? 1.0f : (float)it.node->line_width_ * pass.px_scale;
    float half_width = 0.5f * std::max(w, 1.0f);
    float world_half = world ? 0.5f * (float)it.node->line_width_ : 0.0f;
    // a world width's most counts pixels as a width in pixels does
    float widest = world ? (float)it.node->line_widest_ * pass.px_scale : 0.0f;
    SetShaderValue(line_, loc_line_worldhalf_, &world_half, SHADER_UNIFORM_FLOAT);
    SetShaderValue(line_, loc_line_widest_, &widest, SHADER_UNIFORM_FLOAT);
    float dtest = m && !m->depth_test_ ? 0.0f : 1.0f;
    // units in steps of a 24-bit depth buffer, as glPolygonOffset counts them
    Vector2 dbias = m ? Vector2{m->depth_bias_.x, m->depth_bias_.y / 16777216.0f} : Vector2{0, 0};
    SetShaderValue(line_, loc_line_halfwidth_, &half_width, SHADER_UNIFORM_FLOAT);
    SetShaderValue(line_, loc_line_dtest_, &dtest, SHADER_UNIFORM_FLOAT);
    SetShaderValue(line_, loc_line_dbias_, &dbias, SHADER_UNIFORM_VEC2);
    Vector2 fade = m ? m->fade_ : Vector2{0, 0};
    SetShaderValue(line_, loc_line_fade_, &fade, SHADER_UNIFORM_VEC2);
    float facing_on = it.node->line_facing_ ? 1.0f : 0.0f;
    SetShaderValue(line_, loc_line_facing_, &facing_on, SHADER_UNIFORM_FLOAT);
    set_finish(line_, line_fin_, end, it.opacity / 255.0f * std::min(w, 1.0f));
    line_mat_.maps[MATERIAL_MAP_DIFFUSE].color = m ? m->color : it.node->color;
    draw_segments(*it.node->mesh_for(ctx), line_mat_, it.draw);
  }
  // Hand the depth drawn into `rt` so far, the pass's bound target (a
  // LoadLitTarget), to the line shader, or put it back for the surfaces that
  // follow. A texture cannot be read while a target draws into it, so it is
  // taken off the target for as long as lines are drawn, which test depth in
  // their shader and write none. A surface between two lines costs taking it
  // off again: a change of attachments each way, where a copy of the depth
  // cost a second buffer of the target's size and the copying of it.
  void read_depth(const RenderTexture2D& rt, bool read) {
    rlDrawRenderBatchActive();   // what is queued was drawn before the change
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, read ? 0 : rt.depth.id, 0);
    line_mat_.maps[MATERIAL_MAP_DIFFUSE].texture = read ? rt.depth : white_;
  }
  // glPolygonOffset for the fills that follow; (0, 0) turns it off.
  static void set_depth_bias(Vector2 b) {
    if (b.x == 0 && b.y == 0) { glDisable(GL_POLYGON_OFFSET_FILL); return; }
    glEnable(GL_POLYGON_OFFSET_FILL);
    glPolygonOffset(b.x, b.y);
  }
  // RGB blend factors for a mode; alpha always (ZERO, ONE) — see Blend.
  void set_blend(Blend b) {
    BlendRule rule = blend_rule(b);
    rlSetBlendFactorsSeparate(rule.src, rule.dst, RL_ZERO, RL_ONE, RL_FUNC_ADD, RL_FUNC_ADD);
    rlSetBlendMode(RL_BLEND_CUSTOM_SEPARATE);
  }

  // One lit pass into `rt` from `cam`. Both callers (the frame's own target and
  // render_to's) need the whole run in this order, so it lives once: a sky
  // drawn in one and not the other is a picture bug nothing else would catch.
  //
  // The near plane sits far out by default (see clip_planes): raylib's 0.01
  // crushes depth precision so coplanar layers (road / white lines / kerbs /
  // gravel) z-fight and flicker at range.
  //
  // The lit shader writes linear depth into alpha; with alpha blending on,
  // near (low-alpha) fragments would blend away. Opaque items draw with no
  // blend; the transparent ones re-enable it with factors that leave the
  // destination's alpha alone (emit / set_blend).
  //
  // `lod_bias` is log2 of a render target's supersample factor: drawn n times
  // larger, the GPU would pick finer mip levels than the output's own size does.
  void lit_target(const Pass& pass, const Camera3D& cam, Vector2 shift, float lod_bias = 0.0f) {
    const RenderTexture2D& rt = pass.rt;
    if (lod_bias != 0.0f) set_lod_bias(lod_bias);
    rlSetClipPlanes(near_, far_);
    Vector2 target{(float)rt.texture.width, (float)rt.texture.height};
    SetShaderValue(line_, loc_line_target_, &target, SHADER_UNIFORM_VEC2);
    SetShaderValue(line_, loc_line_near_, &near_, SHADER_UNIFORM_FLOAT);
    BeginTextureMode(rt);
    ClearBackground(bg_);
    if (sky_backdrop_)   // gradient sky behind the scene (3D draws over it via depth)
      DrawRectangleGradientV(0, 0, rt.texture.width, rt.texture.height,
                             sky_top_, sky_bot_);
    rlDisableColorBlend();
    BeginMode3D(cam);
    shift_lens(shift);
    lit_pass(cam, pass);
    EndMode3D();
    rlEnableColorBlend();
    EndTextureMode();
    if (lod_bias != 0.0f) set_lod_bias(0.0f);
  }

  void render_3d() {
    close_stray_canvas("render_3d");
    sync_targets();
    make_shadowmaps();
    Matrix id = MatrixIdentity();
    Vector3 focus = picture_middle((float)scene_rt_.texture.width / scene_rt_.texture.height);

    // --- shadow passes: two cascades (near crisp, far wide) ----------------
    // Tight ortho clip range — the light sits ~300 m back and the scene fits
    // within a few hundred metres, so keep the depth range small for precision.
    rlSetClipPlanes(1.0, 1200.0);
    Matrix vp0 = shadow_cascade(shadowmap0_, 90.0f, focus, id);
    Matrix vp1 = shadow_cascade(shadowmap1_, 420.0f, focus, id);
    for (SurfaceShader& s : surf_) {
      SetShaderValueMatrix(s.sh, s.lvp0, vp0);
      SetShaderValueMatrix(s.sh, s.lvp1, vp1);
    }

    // camera position drives specular + fog distance in the lit shader
    set_view_pos(cam_.position);

    // --- lit pass: render the scene into an off-screen target -------------
    // cascades are bound automatically via the lit materials' maps (set_cascades)
    lit_target(Pass{scene_rt_, /*depth_in_alpha=*/true, (float)ss_}, cam_, cam_shift_);

    // --- post pass at supersample resolution (SSAO/DoF/bloom/tonemap/LUT) ---
    int sw = scene_rt_.texture.width, sh = scene_rt_.texture.height;
    if (post_on_) {
      BeginTextureMode(post_rt_);
      BeginShaderMode(post_);
      set_lut(post_, post_lut_, lut_.get(), look_.lut_amount);
      // RenderTextures are y-flipped; a negative source height flips it upright.
      DrawTextureRec(scene_rt_.texture, Rectangle{0, 0, (float)sw, -(float)sh},
                     Vector2{0, 0}, WHITE);
      EndShaderMode();
      EndTextureMode();
    }

    // --- downsample the supersampled result to the window (the AA step) -----
    // The 2D overlay (HUD) is drawn by the caller AFTER this, so it stays crisp.
    BeginDrawing();
    frame_open_ = true;
    // With the post pass off the scene target is shown as is — with blending
    // off, since its alpha is depth, not coverage. The batch is flushed before
    // blending comes back so the state change lands after this draw.
    // post_rt_ is bilinear, which makes this blit the average of the
    // supersampled pixels; scene_rt_ is point-sampled (the post stack reads
    // it by taps of its own), so it takes the filter for this blit alone.
    if (!post_on_) {
      rlDisableColorBlend();
      SetTextureFilter(scene_rt_.texture, TEXTURE_FILTER_BILINEAR);
    }
    DrawTexturePro((post_on_ ? post_rt_ : scene_rt_).texture,
                   Rectangle{0, 0, (float)sw, -(float)sh},
                   Rectangle{0, 0, (float)GetScreenWidth(), (float)GetScreenHeight()},
                   Vector2{0, 0}, 0.0f, WHITE);
    if (!post_on_) {
      rlDrawRenderBatchActive();
      SetTextureFilter(scene_rt_.texture, TEXTURE_FILTER_POINT);
      rlEnableColorBlend();
    }
  }
  // Open a frame for 2D-only screens (menus / pause), with no 3D or shadow
  // passes — pair with present(). (render_3d() opens the frame for 3D scenes.)
  void begin_2d() {
    close_stray_canvas("begin_2d");
    BeginDrawing();
    frame_open_ = true;
    ClearBackground(bg_);
  }
  void present() {
    EndDrawing();
    frame_open_ = false;
    typed_ = culebra::os_window::typed_text().take();
  }

  // --- 2D: the overlay after render_3d(), a whole frame after begin_2d(), or
  // a canvas() texture ---------------------------------------------------------
  // Alpha for subsequent 2D draws (0..255). The RGBA contract: 2D colours take
  // r,g,b and this shared alpha, so HUD fades / translucent panels are possible
  // without a 4-arg variant of every draw call. Reset to 255 when done.
  void alpha(int64_t a) { alpha_ = chan(a); }

  // Text in a Font, or raylib's built-in bitmap font when `font` is nil. The
  // no-font, no-spacing, no-rotation call draws by DrawText's rule, so what a
  // script drew before fonts existed still lands on the same pixels.
  void text(std::string s, double x, double y, int64_t size, int64_t r, int64_t g, int64_t b,
            const Font* font, double spacing, double rot) {
    Color c = col(r, g, b, alpha_);
    if (is_draw_text(font, spacing) && rot == 0.0) {
      auto [px, gap] = draw_text_size(size);
      DrawTextEx(GetFontDefault(), s.c_str(), Vector2{(float)(int)x, (float)(int)y}, px, gap, c);
      return;
    }
    DrawTextPro(font_of(font), s.c_str(), Vector2{(float)x, (float)y}, Vector2{0, 0},
                (float)rot, (float)size, (float)spacing, c);
  }
  // The box `text` would cover — for right-aligning and centring a HUD.
  double text_width(std::string s, int64_t size, const Font* font, double spacing) const {
    return measure(s, size, font, spacing).x;
  }
  double text_height(std::string s, int64_t size, const Font* font, double spacing) const {
    return measure(s, size, font, spacing).y;
  }
  // Where the baseline falls below the y `text` is given, and the em square's
  // height, for text drawn at `size`: what lets fonts of different designs
  // share a baseline and be sized by their em. The built-in font's em is its
  // whole cell.
  double text_baseline(int64_t size, const Font* font, double spacing) const {
    if (!font_live(font)) return builtin_baseline() * builtin_px(size, font, spacing) / GetFontDefault().baseSize;
    return font->baseline * (double)size / font->font.baseSize;
  }
  double text_em(int64_t size, const Font* font, double spacing) const {
    if (!font_live(font)) return builtin_px(size, font, spacing);
    return font->em * (double)size / font->font.baseSize;
  }

  void rect(double x, double y, double w, double h, int64_t r, int64_t g, int64_t b) {
    DrawRectangle((int)x, (int)y, (int)w, (int)h, col(r, g, b, alpha_));
  }
  void rect_line(double x, double y, double w, double h, double thick, int64_t r, int64_t g, int64_t b) {
    DrawRectangleLinesEx(rec(x, y, w, h), (float)thick, col(r, g, b, alpha_));
  }
  // `roundness` is 0 (square) .. 1 (the short side fully rounded).
  void rect_round(double x, double y, double w, double h, double roundness, int64_t r, int64_t g, int64_t b) {
    DrawRectangleRounded(rec(x, y, w, h), (float)roundness, 8, col(r, g, b, alpha_));
  }
  void rect_round_line(double x, double y, double w, double h, double roundness, double thick,
                       int64_t r, int64_t g, int64_t b) {
    DrawRectangleRoundedLinesEx(rec(x, y, w, h), (float)roundness, 8, (float)thick, col(r, g, b, alpha_));
  }
  // top -> bottom, or left -> right with `horizontal`.
  void rect_gradient(double x, double y, double w, double h, int64_t r1, int64_t g1, int64_t b1,
                     int64_t r2, int64_t g2, int64_t b2, bool horizontal) {
    Color a = col(r1, g1, b1, alpha_), z = col(r2, g2, b2, alpha_);
    if (horizontal) DrawRectangleGradientH((int)x, (int)y, (int)w, (int)h, a, z);
    else DrawRectangleGradientV((int)x, (int)y, (int)w, (int)h, a, z);
  }
  void circle(double x, double y, double radius, int64_t r, int64_t g, int64_t b) {
    DrawCircle((int)x, (int)y, (float)radius, col(r, g, b, alpha_));
  }
  void circle_line(double x, double y, double radius, int64_t r, int64_t g, int64_t b) {
    DrawCircleLines((int)x, (int)y, (float)radius, col(r, g, b, alpha_));
  }
  // centre -> rim: the radial gradient a lamp or a bulb texture is made of.
  void circle_gradient(double x, double y, double radius, int64_t r1, int64_t g1, int64_t b1,
                       int64_t r2, int64_t g2, int64_t b2) {
    DrawCircleGradient(Vector2{(float)x, (float)y}, (float)radius, col(r1, g1, b1, alpha_),
                       col(r2, g2, b2, alpha_));
  }
  // An arc band between two radii, from angle a0 to a1 in degrees (0 = +x,
  // clockwise on screen) — a tachometer sweep, a lap-progress dial.
  void ring(double x, double y, double r_in, double r_out, double a0, double a1,
            int64_t r, int64_t g, int64_t b) {
    DrawRing(Vector2{(float)x, (float)y}, (float)r_in, (float)r_out, (float)a0, (float)a1, 36,
             col(r, g, b, alpha_));
  }
  void line(double x0, double y0, double x1, double y1, double thick, int64_t r, int64_t g, int64_t b) {
    DrawLineEx(Vector2{(float)x0, (float)y0}, Vector2{(float)x1, (float)y1}, (float)thick, col(r, g, b, alpha_));
  }
  void triangle(double x0, double y0, double x1, double y1, double x2, double y2,
                int64_t r, int64_t g, int64_t b) {
    fill_triangle(Vector2{(float)x0, (float)y0}, Vector2{(float)x1, (float)y1},
                  Vector2{(float)x2, (float)y2}, col(r, g, b, alpha_));
  }
  // A regular polygon: `sides` around (x, y), `rot` in degrees.
  void poly(double x, double y, int64_t sides, double radius, double rot, int64_t r, int64_t g, int64_t b) {
    DrawPoly(Vector2{(float)x, (float)y}, (int)sides, (float)radius, (float)rot, col(r, g, b, alpha_));
  }

  // A texture as a 2D image: the whole of it into a w x h box placed so that
  // its point (ox, oy) lands on (x, y) -- the box starts at (x - ox, y - oy),
  // as DrawTexturePro places it -- turned `rot` degrees about that point,
  // tinted (white = as is); or a sub-rectangle of it, for an atlas. Both take the shared alpha.
  // A sprite can be graded as render_3d's post pass grades a frame (a LUT
  // blended in by lut_amount, a vignette) and given a film grain varied by
  // seed: for a render_to picture, which no post pass sees. Only this draw is
  // graded.
  void sprite(const Texture& tex, double x, double y, double w, double h, double rot,
              double ox, double oy, int64_t r, int64_t g, int64_t b, const Texture* lut,
              double lut_amount, double vignette, double grain, int64_t seed) {
    if (!tex.live()) return;
    auto draw = [&] {
      DrawTexturePro(tex.tex, source_rec(tex, 0, 0, tex.tex.width, tex.tex.height), rec(x, y, w, h),
                     Vector2{(float)ox, (float)oy}, (float)rot, col(r, g, b, alpha_));
    };
    if (!lut && vignette == 0.0 && grain == 0.0) return draw();
    BeginShaderMode(grade_);   // flushes the draws before it, which stay ungraded
    set_lut(grade_, grade_lut_, lut, (float)lut_amount);
    float box[2] = {(float)w, (float)h}, vig = (float)vignette, gr = (float)grain;
    int s = (int)(uint32_t)seed;   // the hash reads it as 32 bits
    SetShaderValue(grade_, loc_grade_box_, box, SHADER_UNIFORM_VEC2);
    SetShaderValue(grade_, loc_grade_vignette_, &vig, SHADER_UNIFORM_FLOAT);
    SetShaderValue(grade_, loc_grade_grain_, &gr, SHADER_UNIFORM_FLOAT);
    SetShaderValue(grade_, loc_grade_seed_, &s, SHADER_UNIFORM_INT);
    draw();
    EndShaderMode();           // draws it graded, and the ones after it not
  }
  void sprite_rec(const Texture& tex, double sx, double sy, double sw, double sh,
                  double x, double y, double w, double h, double rot, double ox, double oy) {
    if (!tex.live()) return;
    DrawTexturePro(tex.tex, source_rec(tex, sx, sy, sw, sh), rec(x, y, w, h),
                   Vector2{(float)ox, (float)oy}, (float)rot, col(255, 255, 255, alpha_));
  }

  // Clip subsequent 2D draws to a rectangle (a scrolling list, a minimap
  // window) until clip_end().
  void clip(double x, double y, double w, double h) { BeginScissorMode((int)x, (int)y, (int)w, (int)h); }
  void clip_end() { EndScissorMode(); }

  // Paths by scalar push (wrap marshals no arrays): path_begin(), then path_to
  // per vertex, then one terminal call that draws and keeps the points for
  // another. path_fill is a fan from the first vertex, so it fills convex
  // shapes; a ribbon (a minimap's track, laid out as left/right pairs) is
  // path_strip; an outline is path_stroke; a smooth curve through the points is
  // path_spline.
  void path_begin() { path_.clear(); }
  void path_to(double x, double y) { path_.push_back(Vector2{(float)x, (float)y}); }
  void path_close() { if (!path_.empty()) path_.push_back(path_.front()); }
  void path_fill(int64_t r, int64_t g, int64_t b) {
    const Color c = col(r, g, b, alpha_);
    for (size_t i = 2; i < path_.size(); i++) fill_triangle(path_[0], path_[i - 1], path_[i], c);
  }
  void path_strip(int64_t r, int64_t g, int64_t b) {
    const Color c = col(r, g, b, alpha_);
    for (size_t i = 2; i < path_.size(); i++) fill_triangle(path_[i - 2], path_[i - 1], path_[i], c);
  }
  void path_stroke(double thick, int64_t r, int64_t g, int64_t b) {
    Color c = col(r, g, b, alpha_);
    for (size_t i = 1; i < path_.size(); i++) DrawLineEx(path_[i - 1], path_[i], (float)thick, c);
  }
  void path_spline(double thick, int64_t r, int64_t g, int64_t b) {
    if (path_.size() < 4) return;   // Catmull-Rom needs a point past each end
    DrawSplineCatmullRom(path_.data(), (int)path_.size(), (float)thick, col(r, g, b, alpha_));
  }

 private:
  // A canvas left open would nest render targets: the frame would be drawn
  // into the canvas instead of the screen, with nothing said about it. Finish
  // the canvas — it is the frame the caller is asking for that must proceed.
  void close_stray_canvas(const char* opener) {
    if (!open_canvas_) return;
    TraceLog(LOG_ERROR,
             "Scene: %s() with a canvas still open — ending the canvas first. "
             "Call canvas_end() when the texture is drawn.", opener);
    canvas_end();
  }
  std::shared_ptr<Node> push(std::shared_ptr<Node> n) { roots_.push_back(n); return n; }

  static Rectangle rec(double x, double y, double w, double h) {
    return Rectangle{(float)x, (float)y, (float)w, (float)h};
  }
  // A sprite's source rectangle in the texture's own storage: for a bottom-up
  // one, the region the caller means from the top sits at height - y - h
  // from the bottom, and a negative height tells DrawTexturePro to flip it.
  static Rectangle source_rec(const Texture& tex, double x, double y, double w, double h) {
    if (!tex.flip_v) return rec(x, y, w, h);
    return rec(x, tex.tex.height - y - h, w, -h);
  }
  // A render target sized w x h: colour + depth, bilinear, bottom-up (flip_v).
  static std::shared_ptr<Texture> make_target(culebra::PixelSize size) {
    auto t = std::make_shared<Texture>();
    t->rt = LoadLitTarget(size.w(), size.h());
    t->tex = t->rt.texture;
    t->is_rt = true;
    t->flip_v = true;
    SetTextureFilter(t->tex, TEXTURE_FILTER_BILINEAR);
    return t;
  }
  // A 2D fill of either winding: rlgl culls back faces, so a triangle that is
  // clockwise on screen (y down) is turned round here. Culling is not switched
  // off for it instead, as that takes a flush of the batch before and after,
  // two draws' worth of upload for every shape.
  static void fill_triangle(Vector2 a, Vector2 b, Vector2 c, Color color) {
    // in double, so that a sliver's sign is not rounding's
    const double area = (double)(b.x - a.x) * (c.y - a.y) - (double)(b.y - a.y) * (c.x - a.x);
    if (area > 0) std::swap(b, c);
    DrawTriangle(a, b, c, color);
  }
  static bool font_live(const Font* f) { return f && f->live(); }
  static ::Font font_of(const Font* f) { return font_live(f) ? f->font : GetFontDefault(); }
  // Whether text() draws by DrawText's rule: the built-in font, no spacing.
  static bool is_draw_text(const Font* font, double spacing) {
    return !font_live(font) && spacing == 0.0;
  }
  // DrawText's rule for the built-in font (rtext.c): a size under 10 is drawn
  // at 10, and the spacing is the size's whole tenths. text() draws by it and
  // measure() measures by it, so the box is the one drawn.
  struct DrawTextSize { float size, spacing; };
  static DrawTextSize draw_text_size(int64_t size) {
    const int px = std::max((int)size, 10);
    return {(float)px, (float)(px / 10)};
  }
  // The size the built-in font is drawn at, and its baseline in its cell at
  // its base size: the row under its capital H (raylib keeps no ascent for it).
  static double builtin_px(int64_t size, const Font* font, double spacing) {
    return is_draw_text(font, spacing) ? draw_text_size(size).size : (double)size;
  }
  static double builtin_baseline() {
    static const double row = [] {
      const Rectangle ink = GetImageAlphaBorder(GetGlyphInfo(GetFontDefault(), 'H').image, 0.0f);
      return (double)(ink.y + ink.height);
    }();
    return row;
  }
  static Vector2 measure(const std::string& s, int64_t size, const Font* font, double spacing) {
    if (is_draw_text(font, spacing)) {
      auto [px, gap] = draw_text_size(size);
      return MeasureTextEx(GetFontDefault(), s.c_str(), px, gap);
    }
    return MeasureTextEx(font_of(font), s.c_str(), (float)size, (float)spacing);
  }
  // raylib's defaults, from rtext.c (its macros are not in a header).
  static constexpr int kRaylibAsciiGlyphs = 95;  // FONT_TTF_DEFAULT_NUMCHARS
  static constexpr int kRaylibGlyphPadding = 4;  // FONT_TTF_DEFAULT_CHARS_PADDING
  static constexpr double kRaylibPackSlack = 1.2;  // GenImageFontAtlas's area estimate
  // Not PixelSize's limit: the atlas is 8-bit, raylib may double its height
  // and then widens it to gray+alpha, all in int — this side leaves room for
  // that and for glyphs up to four times wider than `size`.
  static constexpr double kFontAtlasSide = 8192;
  // raylib packs a font's glyphs into one atlas it sizes and counts in int, so
  // past some size times glyph count that count wraps — and rasterizing the
  // glyphs first is where the memory goes. Before either, each glyph is taken
  // as a padded square of `size`.
  static bool atlas_fits(int64_t size, int glyphs) {
    const double side = (double)std::max<int64_t>(size, 0) + 2 * kRaylibGlyphPadding;
    return side * side * kRaylibPackSlack * glyphs <= kFontAtlasSide * kFontAtlasSide;
  }
  // A TTF/OTF's bytes at `size`, with the metrics view.text_baseline and
  // view.text_em read: `chars` empty = raylib's printable-ASCII default. A
  // failed load in raylib is not an error but a font that is not the one
  // asked for — the built-in one, or an empty struct — which would silently
  // give a HUD the wrong metrics. So both shapes of "not ours" are the error
  // here.
  std::shared_ptr<Font> font_from(std::string_view data, int64_t size, const std::string& chars,
                                  std::string_view ctx, const std::string& what) {
    const int glyphs = chars.empty() ? kRaylibAsciiGlyphs : GetCodepointCount(chars.c_str());
    if (!atlas_fits(size, glyphs))
      culebra::throw_too_large(
          culebra::format("{}: {} glyphs at size {}", ctx, glyphs, size), 0, 0);
    // stb_truetype reads a header's worth of bytes with no bounds check of its
    // own (as Canvas's font loader, font_ttf.h's kTtfMinBytes); raylib only
    // checks the pointer, so a shorter buffer — an unreadable file's — would
    // be read past.
    if (data.size() < 12) throw std::runtime_error("Scene: cannot load " + what);
    int n = 0;
    int* cps = chars.empty() ? nullptr : LoadCodepoints(chars.c_str(), &n);
    auto f = std::make_shared<Font>();
    f->font = LoadFontFromMemory(".ttf", reinterpret_cast<const unsigned char*>(data.data()),
                                 (int)data.size(), (int)size, cps, n);
    if (cps) UnloadCodepoints(cps);
    if (f->font.texture.id == 0 || f->font.glyphCount == 0 ||
        f->font.texture.id == GetFontDefault().texture.id) {
      f->font = ::Font{};   // not ours to unload
      throw std::runtime_error("Scene: cannot load " + what);
    }
    FontMetrics::of(data).place(*f, size);
    return f;
  }
  // Supersampled targets: the scene + post render at ss_x the window, then
  // box-downsample to it for cheap, high-quality antialiasing.
  void alloc_targets(int w, int h) {
    scene_rt_ = LoadLitTarget(w, h);
    post_rt_ = LoadRenderTexture(w, h);
    SetTextureFilter(post_rt_.texture, TEXTURE_FILTER_BILINEAR);   // averages on downscale
  }
  // Make the targets on render_3d's first frame, and re-fit them when the
  // window (or ss_) has changed since they were made — the frame after a
  // resize or a fullscreen toggle.
  void sync_targets() {
    int w = GetScreenWidth() * ss_, h = GetScreenHeight() * ss_;
    if (w == scene_rt_.texture.width && h == scene_rt_.texture.height) return;
    UnloadRenderTexture(scene_rt_);
    UnloadRenderTexture(post_rt_);
    alloc_targets(w, h);
  }
  // The two cascades, made once by render_3d's first frame: only its shadow
  // passes draw them, and render_to reads the ones the last render_3d fitted.
  void make_shadowmaps() {
    if (shadowmap0_.id) return;
    shadowmap0_ = LoadShadowmap(2048, 2048);
    shadowmap1_ = LoadShadowmap(2048, 2048);
    set_cascades(shadowmap0_.texture, shadowmap1_.texture);
  }
  void set_aa_uniform() {
    float aa = (float)ss_;
    SetShaderValue(post_, loc_aascale_, &aa, SHADER_UNIFORM_FLOAT);
  }
  // The post knobs are set on change, not per frame: they are uniforms of one
  // shader that nothing else touches. The LUT sampler is the exception (bound
  // in render_3d, while the shader is active).
  void set_post_uniforms() {
    auto set = [&](const char* name, float v) {
      SetShaderValue(post_, GetShaderLocation(post_, name), &v, SHADER_UNIFORM_FLOAT);
    };
    set("dofStrength", look_.dof_strength);
    set("dofRange", look_.dof_range);
    set("ssaoStrength", look_.ssao_strength);
    set("ssaoRadius", look_.ssao_radius);
    set("bloomThreshold", look_.bloom_threshold);
    set("bloomStrength", look_.bloom_strength);
    set("exposure", look_.exposure);
    set("saturation", look_.saturation);
    set("vignette", look_.vignette);
  }
  // The LUT rides a second sampler: set while `sh` is the active shader, before
  // the draw that reads it. `lut` nil (or unloaded) turns grading off.
  static void set_lut(const Shader& sh, const LutLocs& at, const Texture* lut, float amount) {
    bool live = lut && lut->live();
    float size = live ? (float)lut->tex.height : 0.0f;
    SetShaderValue(sh, at.size, &size, SHADER_UNIFORM_FLOAT);
    SetShaderValue(sh, at.amount, &amount, SHADER_UNIFORM_FLOAT);
    if (live) SetShaderValueTexture(sh, at.tex, lut->tex);
  }
  // Bind one pass's invariants. `m` is the depth pass's material.
  RenderCtx pass_ctx(::Material* m = nullptr) {
    return RenderCtx{.mat = m, .cube = cube_, .sphere = sphere_, .cyl = cyl_, .plane = plane_};
  }
  void set_sun_uniform() {
    for (SurfaceShader& s : surf_) {
      SetShaderValue(s.sh, s.dir, &dir_, SHADER_UNIFORM_VEC3);
      SetShaderValue(s.sh, s.lcol, &lcol_, SHADER_UNIFORM_VEC3);
      SetShaderValue(s.sh, s.amb, &amb_, SHADER_UNIFORM_VEC3);
    }
  }
  // The shadow cascades, on the map slots the lit programs sample them from.
  void set_cascades(Texture2D near_cascade, Texture2D far_cascade) {
    for (unsigned v = 0; v < kSurfVariants; v++) {
      if (!(v & kSurfLit)) continue;
      surf_[v].mat.maps[MATERIAL_MAP_SPECULAR].texture = near_cascade;
      surf_[v].mat.maps[MATERIAL_MAP_NORMAL].texture = far_cascade;
    }
  }
  void set_lod_bias(float bias) {
    for (SurfaceShader& s : surf_) SetShaderValue(s.sh, s.lodbias, &bias, SHADER_UNIFORM_FLOAT);
  }
  void set_fog_uniform() {
    float hf[2] = {height_density_, height_falloff_};
    for (auto [sh, at] : finishers()) {
      SetShaderValue(sh, at.fogcol, &fogcol_, SHADER_UNIFORM_VEC3);
      SetShaderValue(sh, at.fogstart, &fogstart_, SHADER_UNIFORM_FLOAT);
      SetShaderValue(sh, at.fogend, &fogend_, SHADER_UNIFORM_FLOAT);
      SetShaderValue(sh, at.heightfog, hf, SHADER_UNIFORM_VEC2);
    }
  }
  // The eye, for the fog distance (and the lit shader's specular).
  void set_view_pos(Vector3 p) {
    for (auto [sh, at] : finishers()) SetShaderValue(sh, at.viewpos, &p, SHADER_UNIFORM_VEC3);
  }
  // A draw's ending and its opacity, on a shader whose uniforms are not cached.
  static void set_finish(const Shader& sh, const FinishLocs& at, const Ending& end, float opacity) {
    SetShaderValue(sh, at.fogon, &end.fog_on, SHADER_UNIFORM_FLOAT);
    SetShaderValue(sh, at.fogto, &end.fog_to, SHADER_UNIFORM_VEC2);
    SetShaderValue(sh, at.alphamode, &end.alpha_mode, SHADER_UNIFORM_FLOAT);
    SetShaderValue(sh, at.opacity, &opacity, SHADER_UNIFORM_FLOAT);
  }
  std::array<std::pair<Shader, FinishLocs>, kSurfVariants + 1> finishers() const {
    std::array<std::pair<Shader, FinishLocs>, kSurfVariants + 1> all;
    for (unsigned v = 0; v < kSurfVariants; v++) all[v] = {surf_[v].sh, surf_[v].fin};
    all[kSurfVariants] = {line_, line_fin_};
    return all;
  }
  void set_sky_uniform() {
    Vector3 t{sky_top_.r / 255.0f, sky_top_.g / 255.0f, sky_top_.b / 255.0f};
    Vector3 b{sky_bot_.r / 255.0f, sky_bot_.g / 255.0f, sky_bot_.b / 255.0f};
    for (SurfaceShader& s : surf_) {
      SetShaderValue(s.sh, s.skytop, &t, SHADER_UNIFORM_VEC3);
      SetShaderValue(s.sh, s.skybot, &b, SHADER_UNIFORM_VEC3);
    }
  }

  Camera3D cam_{};
  Vector2 cam_shift_{};   // shift_lens
  Color bg_ = SKYBLUE;
  Color sky_top_{}, sky_bot_{};
  bool sky_backdrop_ = false;   // view.sky's gradient drawn behind the scene
  int64_t alpha_ = 255;        // shared alpha for 2D draws
  std::vector<std::shared_ptr<Node>> roots_;
  std::shared_ptr<Texture> open_canvas_;   // the canvas being drawn into, while open
  bool frame_open_ = false;   // between render_3d()/begin_2d() and present()
  bool quit_ = false;
  bool text_input_ = false;   // text_input(on)
  std::string typed_;         // this frame's typed text, taken at present()
  std::vector<Vector2> path_;   // the 2D path being built (path_begin / path_to)
  Texture2D white_{};
  std::array<SurfaceShader, kSurfVariants> surf_;   // the surface shader's programs
  Shader depth_{}, post_{};
  Shader line_{};   // 3D lines (kVS_LINE), drawn in the lit pass
  FinishLocs line_fin_{};
  int loc_line_target_ = 0, loc_line_halfwidth_ = 0, loc_line_worldhalf_ = 0, loc_line_widest_ = 0, loc_line_near_ = 0;
  int loc_line_dtest_ = 0, loc_line_dbias_ = 0, loc_line_fade_ = 0;
  int loc_line_facing_ = 0;
  Shader sun_{};   // view.sun_shadows' depth pass
  int loc_sun_view_ = -1, sun_size_ = 0;
  Uniform<2> sun_fade_;
  ::Material sun_mat_{};
  unsigned sun_tex_ = 0, sun_fbo_ = 0;
  float sun_reach_ = 0.0f;
  int64_t sun_tris_ = 0, sun_turn_ = 0;
  std::array<SunSlice, kSunSlices> sun_slices_{};
  SunDraft sun_draft_;
  Vector3 sun_was_{0, 0, 0};
  Vector3 sun_keep_{1, 1, 1}, sky_keep_{1, 1, 1};
  Shader box_{};   // the supersampled-target resolve
  int loc_ssfactor_ = 0;
  ::Material depth_mat_{}, line_mat_{};   // raylib's (gfx::Material is the script's)
  RenderTexture2D shadowmap0_{}, shadowmap1_{}, scene_rt_{}, post_rt_{};
  int ss_ = 2;              // supersample factor for antialiasing
  static constexpr int kMaxSupersample = 4;   // cost and memory grow with its square
  float near_ = 2.0f, far_ = 8000.0f;   // 3D clip planes, metres
  int loc_aascale_ = 0;
  LutLocs post_lut_{};
  Shader grade_{};   // a graded sprite (kFS_SPRITE_GRADE)
  LutLocs grade_lut_{};
  int loc_grade_box_ = 0, loc_grade_vignette_ = 0, loc_grade_grain_ = 0, loc_grade_seed_ = 0;
  bool post_on_ = true;
  struct Post {   // the look's tuned defaults (see kFS_POST)
    float dof_strength = 0.85f, dof_range = 3.5f;
    float ssao_strength = 0.45f, ssao_radius = 3.0f;
    float bloom_threshold = 0.7f, bloom_strength = 1.5f;
    float exposure = 1.35f, saturation = 1.10f, vignette = 0.0f;
    float lut_amount = 0.0f;
  } look_;
  std::shared_ptr<const Texture> lut_;
  Camera3D light_{};
  Mesh cube_{}, sphere_{}, cyl_{}, plane_{};
  bool culling_ = true;
  int64_t pass_triangles_ = 0;
  std::vector<DrawItem> items_;   // the lit pass's draw list, reused each frame
  Vector3 dir_ = Vector3{0.4f, -0.8f, -0.48f};   // unit length, like sun() stores
  Vector3 lcol_ = Vector3{1.0f, 0.98f, 0.94f};
  Vector3 amb_ = Vector3{0.35f, 0.38f, 0.42f};
  Vector3 fogcol_ = Vector3{0.7f, 0.8f, 0.9f};
  float fogstart_ = 1.0e9f;   // fog off until fog() is called
  float fogend_ = 2.0e9f;
  float height_density_ = 0.0f, height_falloff_ = 0.0f;   // 0 density: height fog off
};

}  // namespace gfx

namespace {
const bool registered = [] {
  // raylib logs to stdout by default, and Scene.Image runs before any View has
  // had the chance to redirect it — an INFO line from a PNG decode would land
  // in a script's output. Route it from the start: errors only, to stderr.
  SetTraceLogLevel(LOG_ERROR);
  SetTraceLogCallback(gfx::trace_log);

  culebra::wrap<gfx::Texture>("Scene", "Texture")
      .method<&gfx::Texture::width>("width")
      .method<&gfx::Texture::height>("height")
      .borrowed_method<&gfx::Texture::filter>("filter", {"name"})
      .borrowed_method<&gfx::Texture::wrap>("wrap", {"name"})
      .borrowed_method<&gfx::Texture::mip_bias>("mip_bias", {"levels"})
      .borrowed_method<&gfx::Texture::anisotropy>("anisotropy", {"n"});

  culebra::wrap<gfx::Image>("Scene", "Image")
      .ctor<long, long>({"w", "h"})
      .static_method<&gfx::Image::from_png>("from_png", {"bytes"})
      .method<&gfx::Image::width>("width")
      .method<&gfx::Image::height>("height")
      .method<&gfx::Image::get>("get", {"x", "y"})
      .method<&gfx::Image::copy>("copy")
      .method<&gfx::Image::save_png>("save_png", {"path"})
      .method<&gfx::Image::to_png>("to_png")
      .borrowed_method<&gfx::Image::fill>("fill", {"r", "g", "b", {"a", 255}})
      .borrowed_method<&gfx::Image::pixel>("pixel", {"x", "y", "r", "g", "b", {"a", 255}})
      .borrowed_method<&gfx::Image::rect>("rect", {"x", "y", "w", "h", "r", "g", "b", {"a", 255}})
      .borrowed_method<&gfx::Image::rect_line>("rect_line", {"x", "y", "w", "h", "r", "g", "b", {"a", 255}})
      .borrowed_method<&gfx::Image::circle>("circle", {"x", "y", "radius", "r", "g", "b", {"a", 255}})
      .borrowed_method<&gfx::Image::circle_line>("circle_line", {"x", "y", "radius", "r", "g", "b", {"a", 255}})
      .borrowed_method<&gfx::Image::line>("line", {"x0", "y0", "x1", "y1", "thick", "r", "g", "b", {"a", 255}})
      .borrowed_method<&gfx::Image::triangle>("triangle",
                                              {"x0", "y0", "x1", "y1", "x2", "y2", "r", "g", "b", {"a", 255}})
      .borrowed_method<&gfx::Image::text>("text", {"s", "x", "y", "size", "r", "g", "b", {"a", 255},
                                                   {"font", nullptr}, {"spacing", 0.0}})
      .borrowed_method<&gfx::Image::gradient>("gradient", {"r1", "g1", "b1", "r2", "g2", "b2", {"direction", 0}})
      .borrowed_method<&gfx::Image::gradient_radial>("gradient_radial",
                                                     {"density", "r1", "g1", "b1", "r2", "g2", "b2"})
      .borrowed_method<&gfx::Image::noise>("noise", {"seed", "scale", {"amount", 255}})
      .borrowed_method<&gfx::Image::cellular>("cellular", {"tile", {"amount", 255}})
      .borrowed_method<&gfx::Image::blit>("blit", {"src", "x", "y", {"r", 255}, {"g", 255}, {"b", 255}, {"a", 255}})
      .borrowed_method<&gfx::Image::blit_rot>("blit_rot", {"src", "x", "y", {"rot", 0.0}, {"scale", 1.0}})
      .borrowed_method<&gfx::Image::blur>("blur", {"radius"})
      .borrowed_method<&gfx::Image::tint>("tint", {"r", "g", "b"})
      .borrowed_method<&gfx::Image::invert>("invert")
      .borrowed_method<&gfx::Image::grayscale>("grayscale")
      .borrowed_method<&gfx::Image::brightness>("brightness", {"k"})
      .borrowed_method<&gfx::Image::flip_v>("flip_v")
      .borrowed_method<&gfx::Image::flip_h>("flip_h")
      .borrowed_method<&gfx::Image::rotate>("rotate", {"degrees"})
      .borrowed_method<&gfx::Image::resize>("resize", {"w", "h"})
      .borrowed_method<&gfx::Image::crop>("crop", {"x", "y", "w", "h"})
      .borrowed_method<&gfx::Image::to_normal>("to_normal", {{"strength", 1.0}});

  culebra::wrap<gfx::Font>("Scene", "Font")
      .method<&gfx::Font::size>("size")
      .method<&gfx::Font::glyphs>("glyphs");

  culebra::wrap<gfx::Material>("Scene", "Material")
      .borrowed_method<&gfx::Material::rgb>("rgb", {"r", "g", "b"})
      .borrowed_method<&gfx::Material::pbr>("pbr", {"metallic", "roughness"})
      .borrowed_method<&gfx::Material::texture>("texture", {"tex"})
      .borrowed_method<&gfx::Material::opacity>("opacity", {"a"})
      .borrowed_method<&gfx::Material::cutout>("cutout", {"threshold"})
      .borrowed_method<&gfx::Material::alpha_to_coverage>("alpha_to_coverage", {{"on", true}})
      .borrowed_method<&gfx::Material::distance_fade>("distance_fade", {"gone", "whole"})
      .borrowed_method<&gfx::Material::edge_fade>("edge_fade", {"gone", "whole", {"alpha", false}, {"inset", false}})
      .borrowed_method<&gfx::Material::rim>("rim", {"dx", "dy", "dz", "r", "g", "b", {"k", 1.0}})
      .borrowed_method<&gfx::Material::emissive>("emissive", {"r", "g", "b", {"k", 1.0}})
      .borrowed_method<&gfx::Material::unlit>("unlit", {{"on", true}})
      .borrowed_method<&gfx::Material::double_sided>("double_sided", {{"on", true}})
      .borrowed_method<&gfx::Material::depth_write>("depth_write", {"on"})
      .borrowed_method<&gfx::Material::depth_test>("depth_test", {"on"})
      .borrowed_method<&gfx::Material::depth_bias>("depth_bias", {"slope", "units"})
      .borrowed_method<&gfx::Material::casts_shadow>("casts_shadow", {"on"})
      .borrowed_method<&gfx::Material::fog>("fog", {"on"})
      .borrowed_method<&gfx::Material::blend>("blend", {"name"})
      .borrowed_method<&gfx::Material::uv>("uv", {"us", "vs", {"uo", 0.0}, {"vo", 0.0}})
      .borrowed_method<&gfx::Material::normal_map>("normal_map", {"tex", {"strength", 1.0}})
      .borrowed_method<&gfx::Material::detail>("detail", {"tex", "us", "vs", {"strength", 1.0}, {"masked", false}, {"outside", 0.0}})
      .borrowed_method<&gfx::Material::reflect_sky>("reflect_sky", {{"f0", 0.02}, {"strength", 1.0}, {"masked", false}, {"sun", 0.0}, {"waves", 0.02}, {"ripple", 0.0}})
      .borrowed_method<&gfx::Material::baked_sun>("baked_sun", {"floor", "lo", "hi", {"deep", 0.0}})
      .borrowed_method<&gfx::Material::shade>("shade", {"dx", "dy", "dz", "lo", "hi", "kr", "kg", "kb", "sr", "sg", "sb"})
      .borrowed_method<&gfx::Material::smooth>("smooth", {{"on", true}});

  culebra::wrap<gfx::Node>("Scene", "Node")
      .borrowed_method<&gfx::Node::move>("move", {"x", "y", "z"})
      .borrowed_method<&gfx::Node::euler>("euler", {"x", "y", "z"})
      .borrowed_method<&gfx::Node::yaw>("yaw", {"a"})
      .borrowed_method<&gfx::Node::roll>("roll", {"a"})
      .borrowed_method<&gfx::Node::pitch>("pitch", {"a"})
      .borrowed_method<&gfx::Node::spin>("spin", {"x", "y", "z", "a"})
      .borrowed_method<&gfx::Node::scale>("scale", {"s"})
      .borrowed_method<&gfx::Node::scale3>("scale3", {"x", "y", "z"})
      .borrowed_method<&gfx::Node::tint>("tint", {"r", "g", "b"})
      .borrowed_method<&gfx::Node::material>("material", {"m"})
      .borrowed_method<&gfx::Node::set_order>("order", {"n"})
      .borrowed_method<&gfx::Node::opacity>("opacity", {"a"})
      .borrowed_method<&gfx::Node::quat>("quat", {"x", "y", "z", "w"})
      .borrowed_method<&gfx::Node::billboard>("billboard", {{"on", true}})
      .borrowed_method<&gfx::Node::cull_radius>("cull_radius", {"r"})
      .method<&gfx::Node::bound_radius>("bound_radius")
      .borrowed_method<&gfx::Node::culling>("culling", {"on"})
      .borrowed_method<&gfx::Node::remove>("remove")
      .method<&gfx::Node::child_count>("child_count")
      .method<&gfx::Node::child_at>("child_at", {"i"})
      .method<&gfx::Node::find>("find", {"name"})
      .method<&gfx::Node::has>("has", {"name"})
      .method<&gfx::Node::vertex_count>("vertex_count")
      .method<&gfx::Node::world_x>("world_x")
      .method<&gfx::Node::world_y>("world_y")
      .method<&gfx::Node::world_z>("world_z")
      .borrowed_method<&gfx::Node::set_name>("name", {"n"})
      .borrowed_method<&gfx::Node::hide>("hide")
      .borrowed_method<&gfx::Node::show>("show")
      .borrowed_method<&gfx::Node::vertex>("vertex", {"x", "y", "z", "nx", "ny", "nz"})
      .borrowed_method<&gfx::Node::vertex_uv>("vertex_uv", {"x", "y", "z", "nx", "ny", "nz", "u", "v"})
      .borrowed_method<&gfx::Node::set_vertex_color>("color", {"r", "g", "b"})
      .borrowed_method<&gfx::Node::tri>("tri", {"a", "b", "c"})
      .borrowed_method<&gfx::Node::segment>("segment", {"x0", "y0", "z0", "x1", "y1", "z1"})
      .borrowed_method<&gfx::Node::segments>("segments", {"ends", {"colours", ""}, {"facings", ""}})
      .borrowed_method<&gfx::Node::set_line_facing>("facing", {"nx", "ny", "nz"})
      .borrowed_method<&gfx::Node::load>("load", {"positions", "indices", {"normals", ""}, {"uvs", ""}, {"colours", ""}, {"positions_as", "f32"}})
      .borrowed_method<&gfx::Node::load_colours>("load_colours", {"colours"})
      .borrowed_method<&gfx::Node::build>("build")
      .method<&gfx::Node::child>("add_node")
      .method<&gfx::Node::add_box>("add_box", {"w", "h", "d"})
      .method<&gfx::Node::add_sphere>("add_sphere", {"r"})
      .method<&gfx::Node::add_cylinder>("add_cylinder", {"r", "h"})
      .method<&gfx::Node::add_plane>("add_plane", {"w", "d"})
      .method<&gfx::Node::add_mesh>("add_mesh")
      .method<&gfx::Node::add_lines>("add_lines", {{"width", 1.0}, {"world", false}, {"widest", 0.0}})
      .method<&gfx::Node::x>("x")
      .method<&gfx::Node::y>("y")
      .method<&gfx::Node::z>("z");

  culebra::wrap<gfx::View>("Scene", "View")
      .ctor<long, long, std::string>({"w", "h", "title"})
      .method<&gfx::View::target_fps>("target_fps", {"fps"})
      .method<&gfx::View::closing>("closing")
      .method<&gfx::View::dt>("dt")
      .method<&gfx::View::width>("width")
      .method<&gfx::View::height>("height")
      .method<&gfx::View::display_density>("display_density")
      .method<&gfx::View::gpu>("gpu")
      .static_method<&gfx::View::screen_scale>("screen_scale")
      .static_method<&gfx::View::screen_width>("screen_width")
      .static_method<&gfx::View::screen_height>("screen_height")
      .method<&gfx::View::fps>("fps")
      .method<&gfx::View::time>("time")
      .method<&gfx::View::fullscreen>("fullscreen", {"on"})
      .method<&gfx::View::is_fullscreen>("is_fullscreen")
      .method<&gfx::View::resizable>("resizable", {"on"})
      .method<&gfx::View::resized>("resized")
      .method<&gfx::View::size>("size", {"w", "h"})
      .method<&gfx::View::title>("title", {"s"})
      .method<&gfx::View::vsync>("vsync", {"on"})
      .method<&gfx::View::cursor>("cursor", {"on"})
      .method<&gfx::View::mouse_capture>("mouse_capture", {"on"})
      .method<&gfx::View::clipboard>("clipboard")
      .method<&gfx::View::set_clipboard>("set_clipboard", {"s"})
      .method<&gfx::View::text_input>("text_input", {"on"})
      .method<&gfx::View::typed>("typed")
      .method<&gfx::View::post_process>("post_process", {"on"})
      .method<&gfx::View::exposure>("exposure", {"k"})
      .method<&gfx::View::saturation>("saturation", {"k"})
      .method<&gfx::View::bloom>("bloom", {"threshold", "strength"})
      .method<&gfx::View::dof>("dof", {"strength", "range"})
      .method<&gfx::View::ssao>("ssao", {"strength", "radius"})
      .method<&gfx::View::vignette>("vignette", {"k"})
      .method<&gfx::View::lut>("lut", {"tex", {"amount", 1.0}})
      .method<&gfx::View::supersample>("supersample", {"n"})
      .method<&gfx::View::clip_planes>("clip_planes", {"near", "far"})
      .method<&gfx::View::mouse_x>("mouse_x")
      .method<&gfx::View::mouse_y>("mouse_y")
      .method<&gfx::View::mouse_dx>("mouse_dx")
      .method<&gfx::View::mouse_dy>("mouse_dy")
      .method<&gfx::View::mouse_wheel>("mouse_wheel")
      .method<&gfx::View::mouse>("mouse", {"button"})
      .method<&gfx::View::mouse_pressed>("mouse_pressed", {"button"})
      .method<&gfx::View::quit>("quit")
      .method<&gfx::View::key>("key", {"name"})
      .method<&gfx::View::key_pressed>("key_pressed", {"name"})
      .method<&gfx::View::key_released>("key_released", {"name"})
      .method<&gfx::View::pad_available>("pad_available", {{"index", 0}})
      .method<&gfx::View::pad_axis>("pad_axis", {"name", {"index", 0}})
      .method<&gfx::View::pad>("pad", {"name", {"index", 0}})
      .method<&gfx::View::pad_pressed>("pad_pressed", {"name", {"index", 0}})
      .method<&gfx::View::pad_name>("pad_name", {{"index", 0}})
      .method<&gfx::View::gamepad_mappings>("gamepad_mappings", {"db"})
      .method<&gfx::View::rumble>("rumble", {"left", "right", "sec", {"index", 0}})
      .method<&gfx::View::joy_count>("joy_count")
      .method<&gfx::View::joy_name>("joy_name", {{"index", 0}})
      .method<&gfx::View::joy_guid>("joy_guid", {{"index", 0}})
      .method<&gfx::View::joy_axes>("joy_axes", {{"index", 0}})
      .method<&gfx::View::joy_buttons>("joy_buttons", {{"index", 0}})
      .method<&gfx::View::joy_hats>("joy_hats", {{"index", 0}})
      .method<&gfx::View::joy_axis>("joy_axis", {"axis", {"index", 0}})
      .method<&gfx::View::joy>("joy", {"button", {"index", 0}})
      .method<&gfx::View::joy_hat>("joy_hat", {"hat", {"index", 0}})
      .method<&gfx::View::background>("background", {"r", "g", "b"})
      .method<&gfx::View::sky>("sky", {"tr", "tg", "tb", "br", "bg", "bb", {"backdrop", true}})
      .method<&gfx::View::fog>("fog", {"start", "end", "r", "g", "b"})
      .method<&gfx::View::height_fog>("height_fog", {"density", "falloff", "r", "g", "b"})
      .method<&gfx::View::screenshot>("screenshot", {"path"})
      .method<&gfx::View::sun>("sun", {"dx", "dy", "dz", "intensity", "r", "g", "b"})
      .method<&gfx::View::ambient>("ambient", {"intensity", "r", "g", "b"})
      .method<&gfx::View::sun_shadows>("sun_shadows", {"reach", "size", "sr", "sg", "sb", "kr", "kg", "kb"})
      .method<&gfx::View::shadow_triangles>("shadow_triangles")
      .method<&gfx::View::add_material>("add_material")
      .method<&gfx::View::texture>("texture", {"img", {"mipmaps", true}, {"repeat", true}})
      .method<&gfx::View::texture_mips>("texture_mips", {"levels", {"repeat", true}})
      .method<&gfx::View::texture_png>("texture_png", {"bytes"})
      .method<&gfx::View::checker>("checker", {"px", "checks", "r1", "g1", "b1", "r2", "g2", "b2"})
      .method<&gfx::View::grain>("grain", {"px", "r", "g", "b", "amt"})
      .method<&gfx::View::canvas>("canvas", {"w", "h"})
      .method<&gfx::View::canvas_end>("canvas_end")
      .method<&gfx::View::render_target>("render_target", {"w", "h", {"supersample", 1}, {"line_scale", 1.0}})
      .method<&gfx::View::render_to>(
          "render_to", {"tex", "px", "py", "pz", "tx", "ty", "tz", "ux", "uy", "uz", "fov",
                        {"shift_x", 0.0}, {"shift_y", 0.0}})
      .method<&gfx::View::font>("font", {"path", "size", {"chars", ""}})
      .method<&gfx::View::font_bytes>("font_bytes", {"data", "size", {"chars", ""}})
      .method<&gfx::View::add_node>("add_node")
      .method<&gfx::View::remove>("remove", {"node"})
      .method<&gfx::View::find>("find", {"name"})
      .method<&gfx::View::has>("has", {"name"})
      .method<&gfx::View::culling>("culling", {"on"})
      .method<&gfx::View::pass_triangles>("pass_triangles", {"n"})
      .method<&gfx::View::add_box>("add_box", {"w", "h", "d"})
      .method<&gfx::View::add_sphere>("add_sphere", {"r"})
      .method<&gfx::View::add_cylinder>("add_cylinder", {"r", "h"})
      .method<&gfx::View::add_plane>("add_plane", {"w", "d"})
      .method<&gfx::View::add_mesh>("add_mesh")
      .method<&gfx::View::add_lines>("add_lines", {{"width", 1.0}, {"world", false}, {"widest", 0.0}})
      .method<&gfx::View::camera>(
          "camera", {"px", "py", "pz", "tx", "ty", "tz", "ux", "uy", "uz", "fov",
                     {"shift_x", 0.0}, {"shift_y", 0.0}})
      .method<&gfx::View::render_3d>("render_3d")
      .method<&gfx::View::begin_2d>("begin_2d")
      .method<&gfx::View::present>("present")
      .method<&gfx::View::alpha>("alpha", {"a"})
      .method<&gfx::View::text>("text", {"s", "x", "y", "size", "r", "g", "b", {"font", nullptr},
                                         {"spacing", 0.0}, {"rot", 0.0}})
      .method<&gfx::View::text_width>("text_width", {"s", "size", {"font", nullptr}, {"spacing", 0.0}})
      .method<&gfx::View::text_height>("text_height", {"s", "size", {"font", nullptr}, {"spacing", 0.0}})
      .method<&gfx::View::text_baseline>("text_baseline", {"size", {"font", nullptr}, {"spacing", 0.0}})
      .method<&gfx::View::text_em>("text_em", {"size", {"font", nullptr}, {"spacing", 0.0}})
      .method<&gfx::View::rect>("rect", {"x", "y", "w", "h", "r", "g", "b"})
      .method<&gfx::View::rect_line>("rect_line", {"x", "y", "w", "h", "thick", "r", "g", "b"})
      .method<&gfx::View::rect_round>("rect_round", {"x", "y", "w", "h", "roundness", "r", "g", "b"})
      .method<&gfx::View::rect_round_line>("rect_round_line",
                                           {"x", "y", "w", "h", "roundness", "thick", "r", "g", "b"})
      .method<&gfx::View::rect_gradient>("rect_gradient", {"x", "y", "w", "h", "r1", "g1", "b1", "r2", "g2", "b2",
                                                           {"horizontal", false}})
      .method<&gfx::View::circle>("circle", {"x", "y", "radius", "r", "g", "b"})
      .method<&gfx::View::circle_line>("circle_line", {"x", "y", "radius", "r", "g", "b"})
      .method<&gfx::View::circle_gradient>("circle_gradient", {"x", "y", "radius", "r1", "g1", "b1", "r2", "g2", "b2"})
      .method<&gfx::View::ring>("ring", {"x", "y", "r_in", "r_out", "a0", "a1", "r", "g", "b"})
      .method<&gfx::View::line>("line", {"x0", "y0", "x1", "y1", "thick", "r", "g", "b"})
      .method<&gfx::View::triangle>("triangle", {"x0", "y0", "x1", "y1", "x2", "y2", "r", "g", "b"})
      .method<&gfx::View::poly>("poly", {"x", "y", "sides", "radius", "rot", "r", "g", "b"})
      .method<&gfx::View::sprite>("sprite", {"tex", "x", "y", "w", "h", {"rot", 0.0}, {"ox", 0.0}, {"oy", 0.0},
                                             {"r", 255}, {"g", 255}, {"b", 255}, {"lut", nullptr},
                                             {"lut_amount", 1.0}, {"vignette", 0.0}, {"grain", 0.0},
                                             {"seed", 0}})
      .method<&gfx::View::sprite_rec>("sprite_rec", {"tex", "sx", "sy", "sw", "sh", "x", "y", "w", "h",
                                                     {"rot", 0.0}, {"ox", 0.0}, {"oy", 0.0}})
      .method<&gfx::View::clip>("clip", {"x", "y", "w", "h"})
      .method<&gfx::View::clip_end>("clip_end")
      .method<&gfx::View::path_begin>("path_begin")
      .method<&gfx::View::path_to>("path_to", {"x", "y"})
      .method<&gfx::View::path_close>("path_close")
      .method<&gfx::View::path_fill>("path_fill", {"r", "g", "b"})
      .method<&gfx::View::path_strip>("path_strip", {"r", "g", "b"})
      .method<&gfx::View::path_stroke>("path_stroke", {"thick", "r", "g", "b"})
      .method<&gfx::View::path_spline>("path_spline", {"thick", "r", "g", "b"});
  return true;
}();
}  // namespace

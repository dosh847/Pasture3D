#include "pasture_3d_graph_gpu.h"
#include "pasture_3d_mask_feather.h"
#include "pasture_3d_data.h"
#include "pasture_3d_leveler.h"
#include "pasture_3d_math_ops.h"
#include "pasture_3d_measure.h"
#include "pasture_3d_path_carve.h"
#include "pasture_3d_strata.h"

#include <godot_cpp/classes/fast_noise_lite.hpp>
#include <godot_cpp/classes/project_settings.hpp>
#include <godot_cpp/classes/rd_shader_source.hpp>
#include <godot_cpp/classes/rd_shader_spirv.hpp>
#include <godot_cpp/classes/rd_uniform.hpp>
#include <godot_cpp/classes/rendering_server.hpp>
#include <godot_cpp/classes/thread.hpp>
#include <godot_cpp/core/memory.hpp>
#include <godot_cpp/variant/packed_byte_array.hpp>
#include <godot_cpp/variant/typed_array.hpp>
#include <godot_cpp/variant/utility_functions.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <vector>

using namespace godot;

// The kernel-mode id space, declared exactly once. Every shader branch and every dispatch site names a
// constant from this list; the GLSL `#define`s below are generated FROM it, so the shader and the C++ that
// feeds it cannot drift. Two ops sharing an id was a real bug (the mudslide mobile-pool pass was numbered
// 22, which the Contrast min/max reduction already owned, and the pool pass therefore never ran), and a
// bare integer literal in an 800-line shader string is what made that invisible. Ids are permanent: the
// gaps at 24 and 25 are retired ids, not free ones -- append at the end.
enum GraphKernelMode {
	GKM_COPY = 0,
	GKM_BLEND = 1,
	GKM_SMOOTH_H = 2,
	GKM_SMOOTH_V = 3,
	GKM_FALLOFF = 4,
	GKM_CONTRAST = 5,
	GKM_DT_SEED = 6,
	GKM_DT_JFA = 7,
	GKM_DT_RESOLVE = 8,
	GKM_DT_FINALIZE = 9,
	GKM_MORPH = 10,
	GKM_MORPH_BLEND = 11,
	GKM_BLUR_H = 12,
	GKM_BLUR_V = 13,
	GKM_REL_ELEV = 14,
	GKM_SMOOTH_FILL = 15,
	GKM_RECAST_CLIFF = 16,
	GKM_WARP_DOWNSLOPE = 17,
	GKM_GAVORONOISE = 18,
	GKM_FLOOD_LEVEL = 19,
	GKM_MUDSLIDE_INIT = 20,
	GKM_MUDSLIDE_HEIGHT = 21,
	GKM_MINMAX_PARTIAL = 22,
	GKM_MINMAX_FINAL = 23,
	GKM_PATH_DISTANCE = 26,
	GKM_PATH_MASK = 27,
	GKM_MUDSLIDE_POOL = 28,
	// S3b. Two modes, because the carve needs the terrain sampled AT EACH PATH VERTEX before any cell
	// can be solved, and one dispatch cannot both write that array and read it.
	GKM_PATH_VERTEX_GROUND = 29,
	GKM_PATH_CARVE = 30,
	// The Leveler (PASTURE3D_GRAPH_LEVELER_SPEC.md §5.2): the area weight, the per-cell inputs to its
	// reductions, an 8x8 block sum the host folds in double, and the apply pass.
	GKM_LEVELER_AREA = 31,
	GKM_LEVELER_PREP = 32,
	GKM_BLOCK_SUM = 33,
	GKM_LEVELER_APPLY = 34,
	// PASTURE3D_GRADIENT_AND_COLOR_RAMP_SPEC.md Phase 2a: a transfer curve read from the per-node LUT at `c`.
	GKM_CURVE = 35,
	// Phase 2b: Strata, with its terrace profile on the same LUT binding and the break noise host-filled.
	GKM_STRATA = 36,
	// Phase 2c: Gradient. CURVE profile on the LUT binding; f8 carries the warp scale.
	GKM_GRADIENT = 37,
	// Phase 3: Value Ramp. The stop table rides the LUT binding.
	GKM_VALUE_RAMP = 38,
	// Displace (Hesiod's Warp), Recast Canyon, and Gavoronoise's base-input form.
	GKM_DISPLACE = 39,
	GKM_RECAST_CANYON = 40,
	GKM_GAVORONOISE_BASE = 41,
	// Mask Feather's ramp from the two resolved JFA fields, and Water Mask's channel 0.
	GKM_MASK_FEATHER = 42,
	GKM_WATER_MASK = 43,
};

struct GraphKernelModeName {
	const char *name;
	int id;
};

// The generator's input. Adding a mode means adding a line here AND to the enum; _graph_kernel_defines()
// asserts at startup that no two ids collide, which is the check that the bare literals could not have.
static const GraphKernelModeName GRAPH_KERNEL_MODES[] = {
	{ "GKM_COPY", GKM_COPY },
	{ "GKM_BLEND", GKM_BLEND },
	{ "GKM_SMOOTH_H", GKM_SMOOTH_H },
	{ "GKM_SMOOTH_V", GKM_SMOOTH_V },
	{ "GKM_FALLOFF", GKM_FALLOFF },
	{ "GKM_CONTRAST", GKM_CONTRAST },
	{ "GKM_DT_SEED", GKM_DT_SEED },
	{ "GKM_DT_JFA", GKM_DT_JFA },
	{ "GKM_DT_RESOLVE", GKM_DT_RESOLVE },
	{ "GKM_DT_FINALIZE", GKM_DT_FINALIZE },
	{ "GKM_MORPH", GKM_MORPH },
	{ "GKM_MORPH_BLEND", GKM_MORPH_BLEND },
	{ "GKM_BLUR_H", GKM_BLUR_H },
	{ "GKM_BLUR_V", GKM_BLUR_V },
	{ "GKM_REL_ELEV", GKM_REL_ELEV },
	{ "GKM_SMOOTH_FILL", GKM_SMOOTH_FILL },
	{ "GKM_RECAST_CLIFF", GKM_RECAST_CLIFF },
	{ "GKM_WARP_DOWNSLOPE", GKM_WARP_DOWNSLOPE },
	{ "GKM_GAVORONOISE", GKM_GAVORONOISE },
	{ "GKM_FLOOD_LEVEL", GKM_FLOOD_LEVEL },
	{ "GKM_MUDSLIDE_INIT", GKM_MUDSLIDE_INIT },
	{ "GKM_MUDSLIDE_HEIGHT", GKM_MUDSLIDE_HEIGHT },
	{ "GKM_MINMAX_PARTIAL", GKM_MINMAX_PARTIAL },
	{ "GKM_MINMAX_FINAL", GKM_MINMAX_FINAL },
	{ "GKM_PATH_DISTANCE", GKM_PATH_DISTANCE },
	{ "GKM_PATH_MASK", GKM_PATH_MASK },
	{ "GKM_MUDSLIDE_POOL", GKM_MUDSLIDE_POOL },
	{ "GKM_PATH_VERTEX_GROUND", GKM_PATH_VERTEX_GROUND },
	{ "GKM_PATH_CARVE", GKM_PATH_CARVE },
	{ "GKM_LEVELER_AREA", GKM_LEVELER_AREA },
	{ "GKM_LEVELER_PREP", GKM_LEVELER_PREP },
	{ "GKM_BLOCK_SUM", GKM_BLOCK_SUM },
	{ "GKM_LEVELER_APPLY", GKM_LEVELER_APPLY },
	{ "GKM_CURVE", GKM_CURVE },
	{ "GKM_STRATA", GKM_STRATA },
	{ "GKM_GRADIENT", GKM_GRADIENT },
	{ "GKM_VALUE_RAMP", GKM_VALUE_RAMP },
	{ "GKM_DISPLACE", GKM_DISPLACE },
	{ "GKM_RECAST_CANYON", GKM_RECAST_CANYON },
	{ "GKM_GAVORONOISE_BASE", GKM_GAVORONOISE_BASE },
	{ "GKM_MASK_FEATHER", GKM_MASK_FEATHER },
	{ "GKM_WATER_MASK", GKM_WATER_MASK },
};

// `#version` has to be the first line of the source, so it is prepended here rather than living in the
// shader string. Returns the empty string if two modes share an id, which the caller treats as a compile
// failure -- loudly, because a silent collision is exactly the bug this exists to prevent.
static String _graph_kernel_defines() {
	const int n = (int)(sizeof(GRAPH_KERNEL_MODES) / sizeof(GRAPH_KERNEL_MODES[0]));
	for (int i = 0; i < n; i++) {
		for (int j = i + 1; j < n; j++) {
			if (GRAPH_KERNEL_MODES[i].id == GRAPH_KERNEL_MODES[j].id) {
				UtilityFunctions::push_error(String("Graph GPU: kernel modes ") + GRAPH_KERNEL_MODES[i].name +
						" and " + GRAPH_KERNEL_MODES[j].name + " share id " +
						String::num_int64(GRAPH_KERNEL_MODES[i].id) + "; refusing to build the shader.");
				return String();
			}
		}
	}
	String out = "#version 450\n";
	for (int i = 0; i < n; i++) {
		out += String("#define ") + GRAPH_KERNEL_MODES[i].name + " " +
				String::num_int64(GRAPH_KERNEL_MODES[i].id) + "\n";
	}
	return out;
}

// One compute shader, dispatched once per GRID node with a `mode` selecting the op. Reads up to two input
// buffers (A, B) and writes one output buffer (OUT), all std430 float arrays over the gw*gh grid.
// NOTE: no `#version` here -- _graph_kernel_defines() supplies it along with the GKM_* constants.
// The Gavoronoise stages (src/pasture_3d_gavoronoise.h defines them; this is their float32 twin). A MACRO
// for the same reason as GRAPH_DISTANCE_METRIC_GLSL below: it must sit before main(), inside GRAPH_GRID_GLSL.
// Erosion stage after Clay John (MIT), base after Inigo Quilez (MIT); notices in the kernel header.
#define GRAPH_GAV_GLSL R"(
const float GAV_TAU = 6.283185307179586;
float gavSmooth(float lo, float hi, float x) {
	if (hi - lo <= 1e-9) { return x >= hi ? 1.0 : 0.0; }
	float t = clamp((x - lo) / (hi - lo), 0.0, 1.0);
	return t * t * (3.0 - 2.0 * t);
}
float gavGabor(vec2 q, vec2 k, float spread, uint sd) {
	vec2 fl = floor(q);
	ivec2 bc = ivec2(fl);
	vec2 f = q - fl;
	float av = 0.0;
	float at = 0.0;
	for (int j = -2; j <= 2; j++) {
		for (int i = -2; i <= 2; i++) {
			int cx = bc.x + i;
			int cz = bc.y + j;
			vec2 r = f - (vec2(float(i), float(j)) + vec2(gavRnd01(gavHashCell(cx, cz, sd, 1u)), gavRnd01(gavHashCell(cx, cz, sd, 2u))));
			vec2 kk = k + spread * (2.0 * vec2(gavRnd01(gavHashCell(cx, cz, sd, 3u)), gavRnd01(gavHashCell(cx, cz, sd, 4u))) - 1.0);
			float kl = length(kk);
			kk = (kl > 1e-9) ? kk / kl : k;
			float w = exp(-4.0 * dot(r, r));
			av += w * cos(GAV_TAU * dot(r, kk));
			at += w;
		}
	}
	return av / at;
}
float gavBase(vec2 q, vec2 k, float spread, uint sd) {
	float n = 0.0;
	float nf = 1.0;
	float na = 0.6;
	for (int o = 0; o < 8; o++) {
		float v = gavGabor(q * nf, k, spread, sd + uint(o) * 7919u);
		n += v * na;
		na *= min(v + 1.0, 2.0) * 0.5;
		na *= 0.5;
		nf *= 2.0;
	}
	return n;
}
vec3 gavEroder(vec2 q, vec2 d, uint sd) {
	vec2 fl = floor(q);
	ivec2 bc = ivec2(fl);
	vec2 f = q - fl;
	vec3 va = vec3(0.0);
	float wt = 0.0;
	for (int j = -2; j <= 2; j++) {
		for (int i = -2; i <= 2; i++) {
			int cx = bc.x + i;
			int cz = bc.y + j;
			vec2 r = f - (vec2(float(i), float(j)) + 0.5 * vec2(gavRnd01(gavHashCell(cx, cz, sd, 5u)), gavRnd01(gavHashCell(cx, cz, sd, 6u))));
			float w = exp(-2.0 * dot(r, r));
			float ph = GAV_TAU * dot(r, d);
			va += vec3(cos(ph), -sin(ph) * d) * w;
			wt += w;
		}
	}
	return va / wt;
}
float gavErosion(vec2 q, float bn, vec2 d, int oct, uint sd, float branch, float zlo, float zhi, float efreq) {
	vec3 h = vec3(0.0); // value, x slope, z slope
	float a = 0.6 * gavSmooth(zlo, zhi, bn * 0.5 + 0.5);
	float f = 1.0;
	for (int o = 0; o < oct; o++) {
		vec3 e = gavEroder(q * efreq * f, d + branch * vec2(h.z, -h.y), 0x9e3779b9u + sd + uint(o) * 7919u);
		h += a * vec3(e.x, f * e.y, f * e.z);
		a *= 0.4;
		f *= 2.0;
	}
	return h.x;
}
// xy: the moved coordinate, z: the gully-depth gain. See apply_variation in the kernel.
vec3 gavVary(vec2 q, float amount, uint sd) {
	if (amount <= 0.0) { return vec3(q, 1.0); }
	float nx = gavGabor(q * 0.5, vec2(1.0, 0.0), 1.0, sd + 101u);
	float nz = gavGabor(q * 0.5, vec2(0.0, 1.0), 1.0, sd + 211u);
	float ns = gavGabor(q * 0.25, vec2(1.0, 0.0), 1.0, sd + 307u);
	return vec3(q + amount * vec2(nx, nz), max(0.0, 1.0 + 2.0 * amount * ns));
}
)"

// The GLSL twin of pasture_3d_distance_metric.h (PASTURE3D_GRADIENT_AND_COLOR_RAMP_SPEC.md §3). A MACRO, not a
// `static const char *`, so it can be spliced into GRAPH_GRID_GLSL's preamble by literal concatenation: it
// has to sit before main(), and main() lives inside that one literal. It is spliced in exactly once.
// Metric and repeat numbers are the C++ enums' numbers; keep the three copies in step.
#define GRAPH_DISTANCE_METRIC_GLSL R"(
float p3d_distance_metric(int m, float wx, float wz, float ax, float az, float ux, float uz) {
	float dx = wx - ax;
	float dz = wz - az;
	if (m == 2) { return abs(dx); }
	if (m == 3) { return abs(dz); }
	if (m == 1 || (m >= 4 && m <= 7)) {
		float px = dx * ux + dz * uz;
		float pz = dz * ux - dx * uz;
		if (m == 1) { return max(abs(px), abs(pz)); }
		if (m == 4) { return px; }
		if (m == 5) { return abs(px); }
		if (m == 6) { return abs(px) + abs(pz); }
		float ang = atan(pz, px);
		if (ang < 0.0) { ang += 6.283185307179586; }
		return ang;
	}
	return sqrt(dx * dx + dz * dz);
}

float p3d_repeat(int mode, float t) {
	if (isnan(t) || isinf(t)) { return t; }
	if (mode == 1) { return t - floor(t); }
	if (mode == 2) { float h = t * 0.5; return 1.0 - abs((h - floor(h)) * 2.0 - 1.0); }
	return clamp(t, 0.0, 1.0);
}
)"

// THE LUT BINDING (spec Phase 2a). A node that lowers a `lut` gets it uploaded per node and bound at `c`
// (binding 3) -- see lut_buf_of() in eval_grid. This is the ONE sampler over it, with the CPU kernels'
// indexing: x clamped to [0, 1], the lower index capped at n - 2, linear between neighbours. The caller
// guarantees n >= 2; a shorter table is a host-side pass-through, never a shader case. A macro spliced
// after the `c` declaration, for the same literal-cap reason as the distance metric above.
#define GRAPH_LUT_GLSL R"(
float p3d_lut(int n, float x) {
	float f = clamp(x, 0.0, 1.0) * float(n - 1);
	int i0 = min(int(f), n - 2);
	return mix(c[i0], c[i0 + 1], f - float(i0));
}

// GRAPH_RAMP_EVAL_GLSL (spec §5.3): the GLSL twin of src/pasture_3d_ramp_eval.h, which cites the pinned engine
// lines. Stops on `c` as [offset, r, g, b, a] x n. Kept in this macro because it reads `c` too.
float p3d_ramp_off(int k) { return c[k * 5]; }
vec4 p3d_ramp_stop(int k) { return vec4(c[k * 5 + 1], c[k * 5 + 2], c[k * 5 + 3], c[k * 5 + 4]); }
float p3d_ramp_s2l(float x) { return x < 0.04045 ? x * (1.0 / 12.92) : pow((x + 0.055) * (1.0 / 1.055), 2.4); }
float p3d_ramp_l2s(float x) { return x < 0.0031308 ? 12.92 * x : 1.055 * pow(x, 1.0 / 2.4) - 0.055; }
float p3d_ramp_cbrt(float x) { return sign(x) * pow(abs(x), 1.0 / 3.0); }
vec4 p3d_ramp_to_space(vec4 k, int sp) {
	if (sp != 1 && sp != 2) { return k; }
	vec3 l = vec3(p3d_ramp_s2l(k.r), p3d_ramp_s2l(k.g), p3d_ramp_s2l(k.b));
	if (sp == 1) { return vec4(l, k.a); }
	float L = p3d_ramp_cbrt(0.4122214708 * l.r + 0.5363325363 * l.g + 0.0514459929 * l.b);
	float M = p3d_ramp_cbrt(0.2119034982 * l.r + 0.6806995451 * l.g + 0.1073969566 * l.b);
	float S = p3d_ramp_cbrt(0.0883024619 * l.r + 0.2817188376 * l.g + 0.6299787005 * l.b);
	return vec4(0.2104542553 * L + 0.7936177850 * M - 0.0040720468 * S,
			1.9779984951 * L - 2.4285922050 * M + 0.4505937099 * S,
			0.0259040371 * L + 0.7827717662 * M - 0.8086757660 * S, k.a);
}
vec4 p3d_ramp_from_space(vec4 k, int sp) {
	if (sp == 1) { return vec4(p3d_ramp_l2s(k.r), p3d_ramp_l2s(k.g), p3d_ramp_l2s(k.b), k.a); }
	if (sp != 2) { return k; }
	float l_ = k.r + 0.3963377774 * k.g + 0.2158037573 * k.b;
	float m_ = k.r - 0.1055613458 * k.g - 0.0638541728 * k.b;
	float s_ = k.r - 0.0894841775 * k.g - 1.2914855480 * k.b;
	float l = l_ * l_ * l_; float m = m_ * m_ * m_; float s = s_ * s_ * s_;
	return vec4(p3d_ramp_l2s(4.0767416621 * l - 3.3077115913 * m + 0.2309699292 * s),
			p3d_ramp_l2s(-1.2684380046 * l + 2.6097574011 * m - 0.3413193965 * s),
			p3d_ramp_l2s(-0.0041960863 * l - 0.7034186147 * m + 1.7076147010 * s), k.a);
}
vec4 p3d_ramp_cubic(vec4 from, vec4 to, vec4 pre, vec4 post, float w) {
	return 0.5 * ((from * 2.0) + (-pre + to) * w + (2.0 * pre - 5.0 * from + 4.0 * to - post) * (w * w)
			+ (-pre + 3.0 * from - 3.0 * to + post) * (w * w * w));
}
vec4 p3d_ramp_sample(int n, int mode, int sp, float t) {
	if (n <= 0) { return vec4(0.0, 0.0, 0.0, 1.0); }
	int low = 0; int high = n - 1; int mid = 0;
	// The exact-hit test takes a few ulp: a round-number window (-20 .. 80, x = 60) puts t exactly on a stop in
	// double on the CPU, and this device's float division lands one ulp short, flipping a CONSTANT band. Treating
	// the near-hit as the hit reproduces the CPU; a CPU t that is within 4e-7 of a stop but not on it is the rarer
	// case, and the gate's B criterion measures the round-number one.
	while (low <= high) {
		mid = (low + high) / 2;
		float off = p3d_ramp_off(mid);
		if (abs(off - t) <= 4.0e-7) { return p3d_ramp_stop(mid); }
		if (off > t) { high = mid - 1; } else { low = mid + 1; }
	}
	if (p3d_ramp_off(mid) > t) { mid--; }
	int first = mid; int second = mid + 1;
	if (second >= n) { return p3d_ramp_stop(n - 1); }
	if (first < 0) { return p3d_ramp_stop(0); }
	float w = (t - p3d_ramp_off(first)) / (p3d_ramp_off(second) - p3d_ramp_off(first));
	if (mode == 1) { return p3d_ramp_stop(first); }
	vec4 c1 = p3d_ramp_to_space(p3d_ramp_stop(first), sp);
	vec4 c2 = p3d_ramp_to_space(p3d_ramp_stop(second), sp);
	if (mode == 2) {
		int p0 = first - 1 < 0 ? first : first - 1;
		int p3 = second + 1 >= n ? second : second + 1;
		return p3d_ramp_from_space(p3d_ramp_cubic(c1, c2, p3d_ramp_to_space(p3d_ramp_stop(p0), sp),
				p3d_ramp_to_space(p3d_ramp_stop(p3), sp), w), sp);
	}
	return p3d_ramp_from_space(c1 + w * (c2 - c1), sp);
}
)"

static const char *GRAPH_GRID_GLSL = R"(

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(set = 0, binding = 0, std430) restrict writeonly buffer OutBuf { float o[]; };
layout(set = 0, binding = 1, std430) restrict readonly buffer ABuf { float a[]; };
layout(set = 0, binding = 2, std430) restrict readonly buffer BBuf { float b[]; };
// A THIRD input. Two was enough while every op was pointwise, but ExpandShrink needs input, result and
// mask at once to do its masked cross-fade, and splitting that across dispatches would need a scratch
// buffer per node anyway. Unused bindings get the shared zero buffer.
layout(set = 0, binding = 3, std430) restrict readonly buffer CBuf { float c[]; };
// THE GEOMETRY OPERAND (P2d). One flat float array holding the single path this dispatch reads: a
// two-float header, then the ring's vertices as x,z pairs, then a half-width per vertex, then the
// prefix-summed arc length per vertex, then (S3b) the DRAWN HEIGHT per vertex -- NaN throughout when the
// path carries none, so the shader has one case rather than two and "no height" cannot read as sea level.
// The height stripe is APPENDED so every offset above it is unchanged: Path Distance and Path Mask were
// compiled against this layout before it existed. Packed as floats rather than as a struct array because std430
// alignment rules on a vec2 array differ between drivers, and a layout that is right on one machine and
// padded on another is the worst kind of GPU bug: it produces a plausible road.
//
// Dispatches that read no geometry bind a one-float dummy here. An unbound binding is a validation
// error, not an optional slot.
layout(set = 0, binding = 4, std430) restrict readonly buffer GeoBuf { float g[]; };

layout(push_constant, std430) uniform Params {
	int mode; // 0 COPY, 1 BLEND, 2 SMOOTH_H, 3 SMOOTH_V, 4 FALLOFF, 5 CONTRAST,
	          // 6 DT_SEED, 7 DT_JFA, 8 DT_RESOLVE, 9 DT_FINALIZE, 10 MORPH, 11 MORPH_BLEND,
	          // 12 BOXMEAN_H, 13 BOXMEAN_V, 14 REL_ELEV, 15 SMOOTH_FILL, 16 RECAST_CLIFF,
	          // 17 WARP_DOWNSLOPE, 18 GAVORONOISE, 22 MINMAX_PARTIAL, 23 MINMAX_FINAL
	int gw;
	int gh;
	int ip;   // BLEND: blend mode 0..4 | FALLOFF: shape 0..3 | CONTRAST: mode 0..1
	          // DT_JFA/DT_RESOLVE: metric 0..2 | MORPH: bit0 kernel, bit1 is_max
	// Op-specific scalars. FALLOFF uses f0..f6; CONTRAST uses f0..f3. The cell-centre world mapping
	// (ox, oz, dx, dz) is PASSED IN rather than recomputed here, so the shader cannot drift from
	// Pasture3DTerrainGraph.cell_to_world.
	float f0; float f1; float f2; float f3;
	float f4; float f5; float f6; float f7;
	float ox; float oz; float dx; float dz;
	// GAVORONOISE needs one integer beyond `ip` (octaves) — the seed — and the eight float slots are
	// exactly full. Appended rather than packed into `ip`, because packing a 32-bit seed into spare bits
	// would silently truncate it and two seeds would start producing the same terrain.
	// PATH_CARVE packs its five enums and flags into ip2 rather than spending five float slots on values
	// that are 0 or 1: bit0 cross_section, bit1 flank_mode, bit2 width_source, bit3 follow_path_height,
	// bits 4-5 blend. `ip` carries the vertex count, as it does for the other two path modes.
	// f8 / f9 were two pad ints; GRADIENT ran the eight float slots out. Same 4-byte offsets, and an
	// unset float encodes as the zero bits the pads always sent.
	int ip2; float f8; float f9; float f10;
} p;

// The Gavoronoise hash. INTEGER arithmetic, matching hash_u32/hash_cell in pasture_3d_gavoronoise.cpp
// exactly. A sin/fract hash would be shorter and would not agree with the CPU in its low bits.
uint gavHashU32(uint x) {
	x ^= x >> 16;
	x *= 0x7feb352du;
	x ^= x >> 15;
	x *= 0x846ca68bu;
	x ^= x >> 16;
	return x;
}

uint gavHashCell(int cx, int cz, uint sd, uint salt) {
	uint h = gavHashU32(uint(cx) * 0x9e3779b1u);
	h = gavHashU32(h ^ (uint(cz) * 0x85ebca6bu));
	h = gavHashU32(h ^ sd);
	return gavHashU32(h ^ salt);
}

// 24 bits into [0,1) — exact in a 32-bit float.
)" GRAPH_DISTANCE_METRIC_GLSL GRAPH_LUT_GLSL R"(
float gavRnd01(uint h) {
	return float(h & 0x00ffffffu) / 16777216.0;
}
)" GRAPH_GAV_GLSL R"(
// The half-width at arc length `s`, interpolated between the vertices either side — a transcription of
// Pasture3DPathGeom::half_width_at, including its `vertex_before` scan. The CPU's two shortcuts (an
// empty width array meaning 1.0, a single width meaning constant) are not repeated here: the upload
// expands both into a full per-vertex array, so this function has one case instead of three and the two
// sides cannot disagree about which case a path is in.
float pathHalfWidth(int gn, int GW0, int GC0, float s) {
	int i = max(gn - 2, 0);
	for (int k = 0; k < gn - 1; k++) {
		if (s <= g[GC0 + k + 1]) { i = k; break; }
	}
	float w0 = g[GW0 + min(i, gn - 1)];
	float w1 = g[GW0 + min(i + 1, gn - 1)];
	float seg = g[GC0 + i + 1] - g[GC0 + i];
	float f = (seg <= 0.0) ? 0.0 : clamp((s - g[GC0 + i]) / seg, 0.0, 1.0);
	return w0 + (w1 - w0) * f;
}

// Interpolate a per-vertex stripe of the GEOMETRY buffer at arc length `s`. A transcription of
// Pasture3DPathGeom::lerp_vertex, which is the single interpolation rule the CPU kernel and its oracle
// both go through -- so the width, the drawn height and the ground reference cannot drift apart here by
// being written out three times. `B0` is the stripe's base offset; `GC0` the cumulative-length stripe's.
float pathLerpStripe(int gn, int B0, int GC0, float s) {
	int i = max(gn - 2, 0);
	for (int k = 0; k < gn - 1; k++) {
		if (s <= g[GC0 + k + 1]) { i = k; break; }
	}
	int last = gn - 1;
	float v0 = g[B0 + min(i, last)];
	float v1 = g[B0 + min(i + 1, last)];
	float seg = g[GC0 + i + 1] - g[GC0 + i];
	float f = (seg <= 0.0) ? 0.0 : clamp((s - g[GC0 + i]) / seg, 0.0, 1.0);
	return v0 + (v1 - v0) * f;
}

// The same rule again, over the VERTEX-GROUND array, which lives in buffer `b` because it is produced by
// a dispatch rather than uploaded. Two functions rather than one with a flag: GLSL has no pointer to an
// SSBO, and a branch inside the inner interpolation would cost more than the duplication.
float pathLerpGround(int gn, int GC0, float s) {
	int i = max(gn - 2, 0);
	for (int k = 0; k < gn - 1; k++) {
		if (s <= g[GC0 + k + 1]) { i = k; break; }
	}
	int last = gn - 1;
	float v0 = b[min(i, last)];
	float v1 = b[min(i + 1, last)];
	float seg = g[GC0 + i + 1] - g[GC0 + i];
	float f = (seg <= 0.0) ? 0.0 : clamp((s - g[GC0 + i]) / seg, 0.0, 1.0);
	return v0 + (v1 - v0) * f;
}

// Bilinear sample of the input surface at a WORLD position, NaN-aware and edge-clamped -- a transcription
// of sample_surface() in pasture_3d_path_carve.cpp, including both of its unobvious choices. Clamped
// rather than refused, because a path vertex a little outside the evaluated rect is normal and a NaN
// there would step the crest at the tile boundary; and weighted over only the FINITE corners, because one
// missing corner would otherwise notch the ground reference the whole crest is hung from.
float carveSampleSurface(float wx, float wz) {
	float fx = ((wx - p.ox) / p.dx) - 0.5;
	float fz = ((wz - p.oz) / p.dz) - 0.5;
	int x0 = int(floor(fx));
	int z0 = int(floor(fz));
	float tx = fx - float(x0);
	float tz = fz - float(z0);
	float sum = 0.0;
	float wt = 0.0;
	for (int k = 0; k < 4; k++) {
		int cx = clamp(x0 + (k & 1), 0, p.gw - 1);
		int cz = clamp(z0 + (k >> 1), 0, p.gh - 1);
		float w = ((k & 1) == 0 ? (1.0 - tx) : tx) * ((k >> 1) == 0 ? (1.0 - tz) : tz);
		float v = a[cz * p.gw + cx];
		if (!isnan(v) && !isinf(v)) { sum += v * w; wt += w; }
	}
	return (wt > 0.0) ? (sum / wt) : (0.0 / 0.0);
}

// The profile ramp, reading the LUT bound at `c`. A transcription of raster_ramp in
// pasture_3d_brush_raster.cpp, fallback included: an EMPTY LUT is smoothstep, not zero, and a carve that
// answered zero for a missing curve would silently stop carving.
float carveRamp(float x) {
	x = clamp(x, 0.0, 1.0);
	int n = int(p.f6);
	if (n <= 0) { return x * x * (3.0 - 2.0 * x); }
	if (n == 1) { return c[0]; }
	float f = x * float(n - 1);
	int i0 = int(f);
	if (i0 >= n - 1) { return c[n - 1]; }
	return mix(c[i0], c[i0 + 1], f - float(i0));
}

// Contrast's AUTO height window needs the input's min/max over the WHOLE grid, which no pointwise
// kernel can see. Reduced in two passes: mode 22 reduces each 8x8 workgroup to one pair via shared
// memory, mode 23 folds those pairs into a single pair. Both run at the graph's normal dispatch size --
// mode 23 simply idles every workgroup but the first, which is cheaper than plumbing a second dispatch
// size through a plan that assumes one.
shared float sMin[64];
shared float sMax[64];

void main() {
	int ix = int(gl_GlobalInvocationID.x);
	int iz = int(gl_GlobalInvocationID.y);

	// These two run BEFORE the bounds guard below. barrier() must be reached by every invocation in the
	// workgroup, and an edge workgroup has invocations outside the grid -- letting those return early
	// would hang the ones that remain.
	int lane = int(gl_LocalInvocationIndex);
	if (p.mode == GKM_MINMAX_PARTIAL) { // PARTIAL MIN/MAX: one pair per workgroup. f0 = workgroup count.
		bool inside = (ix < p.gw && iz < p.gh);
		float v = inside ? a[iz * p.gw + ix] : 0.0;
		bool ok = inside && !isnan(v) && !isinf(v);
		sMin[lane] = ok ? v : 1.0e30;
		sMax[lane] = ok ? v : -1.0e30;
		barrier();
		for (int stride = 32; stride > 0; stride >>= 1) {
			if (lane < stride) {
				sMin[lane] = min(sMin[lane], sMin[lane + stride]);
				sMax[lane] = max(sMax[lane], sMax[lane + stride]);
			}
			barrier();
		}
		if (lane == 0) {
			int wg = int(gl_WorkGroupID.y) * int(gl_NumWorkGroups.x) + int(gl_WorkGroupID.x);
			int nwg = int(p.f0);
			o[wg] = sMin[0];
			o[nwg + wg] = sMax[0];
		}
		return;
	}
	if (p.mode == GKM_MINMAX_FINAL) { // FINAL MIN/MAX: fold the pairs into o[0], o[1]. f0 = workgroup count.
		int nwg = int(p.f0);
		if (gl_WorkGroupID.x != 0u || gl_WorkGroupID.y != 0u) { return; }
		float lo = 1.0e30;
		float hi = -1.0e30;
		for (int k = lane; k < nwg; k += 64) {
			lo = min(lo, a[k]);
			hi = max(hi, a[nwg + k]);
		}
		sMin[lane] = lo;
		sMax[lane] = hi;
		barrier();
		for (int stride = 32; stride > 0; stride >>= 1) {
			if (lane < stride) {
				sMin[lane] = min(sMin[lane], sMin[lane + stride]);
				sMax[lane] = max(sMax[lane], sMax[lane + stride]);
			}
			barrier();
		}
		if (lane == 0) {
			// Nothing finite in the whole grid: hand back an empty window, which the shaping pass reads
			// as span <= 0 and passes through, exactly as the CPU kernel does.
			if (sMin[0] > sMax[0]) { o[0] = 0.0; o[1] = 0.0; }
			else { o[0] = sMin[0]; o[1] = sMax[0]; }
		}
		return;
	}

	if (ix >= p.gw || iz >= p.gh) { return; }
	int i = iz * p.gw + ix;

	if (p.mode == GKM_COPY) { // COPY (Output, or a zero-pass Smooth)
		o[i] = a[i];
		return;
	}
	if (p.mode == GKM_BLEND) { // BLEND: a, b, c mask. ip = mode 0..10, f0 = is a mask wired.
		float av = a[i];
		float bv = b[i];
		float r;
		if (p.ip == 0) { r = av + bv; }
		else if (p.ip == 1) { r = av - bv; }
		else if (p.ip == 2) { r = av * bv; }
		else if (p.ip == 3) { r = (av > bv) ? av : bv; }
		else if (p.ip == 4) { r = (av < bv) ? av : bv; }
		// MIX is `b`, and the mask fold below makes it lerp(a, b, mask) — which IS the mode. An
		// unwired mask leaves it as plain b, matching the CPU op and the GDScript node.
		else if (p.ip == 5) { r = bv; }
		// The generic operators (P-V8). Degenerate cases are DEFINED here exactly as they are in
		// GraphBlendMode's header comment -- an inf or a NaN from this shader is a hole in the terrain,
		// and a GPU-only divergence is invisible until someone diffs the two routes.
		else if (p.ip == 6) { r = (bv != 0.0) ? av / bv : 0.0; }
		else if (p.ip == 7) { r = (av > 0.0) ? pow(av, bv) : 0.0; }
		else if (p.ip == 8) { r = abs(av - bv); }
		else if (p.ip == 9) { r = 1.0 - (1.0 - av) * (1.0 - bv); }
		else if (p.ip == 10) { r = (av < 0.5) ? 2.0 * av * bv : 1.0 - 2.0 * (1.0 - av) * (1.0 - bv); }
		else { r = av; }
		// THE MASK PORT, which this shader used not to read at all: a Blend with a mask wired ran on the
		// GPU and ignored it, silently, for every mode. Harmless-looking until MIX, where the mask is the
		// entire operation.
		// A non-finite mask cell is "no opinion", which means 1.0 -- the same answer an unwired port
		// gives -- so `r` is left fully blended. The CPU kernel and the GDScript node now agree; they
		// used to produce NaN here. See PASTURE3D_NODE_VOCABULARY.md.
		if (p.f0 > 0.5) { float mv = c[i]; if (!isnan(mv) && !isinf(mv)) { r = av + (r - av) * clamp(mv, 0.0, 1.0); } }
		o[i] = r;
		return;
	}
	if (p.mode == GKM_SMOOTH_H) { // SMOOTH horizontal
		float v = a[i];
		if (isnan(v)) { o[i] = v; return; }
		float s = 0.5 * v;
		float w = 0.5;
		if (ix > 0) { float l = a[i - 1]; if (!isnan(l)) { s += 0.25 * l; w += 0.25; } }
		if (ix < p.gw - 1) { float rr = a[i + 1]; if (!isnan(rr)) { s += 0.25 * rr; w += 0.25; } }
		o[i] = s / w;
		return;
	}
	if (p.mode == GKM_SMOOTH_V) { // SMOOTH vertical
		float v = a[i];
		if (isnan(v)) { o[i] = v; return; }
		float s = 0.5 * v;
		float w = 0.5;
		if (iz > 0) { float u = a[i - p.gw]; if (!isnan(u)) { s += 0.25 * u; w += 0.25; } }
		if (iz < p.gh - 1) { float d = a[i + p.gw]; if (!isnan(d)) { s += 0.25 * d; w += 0.25; } }
		o[i] = s / w;
		return;
	}
)";

static const char *GRAPH_GRID_GLSL_1B = R"(	if (p.mode == GKM_FALLOFF) { // FALLOFF: f0 centre_x, f1 centre_z, f2 radius, f3 feather,
	                   //          f4 strength, f5 invert, f6 distance_noise. b = the noise grid.
		float v = a[i];
		if (isnan(v)) { o[i] = v; return; }
		float wx = p.ox + (float(ix) + 0.5) * p.dx;
		float wz = p.oz + (float(iz) + 0.5) * p.dz;
		// The shared metric, axis-aligned (+X frame). Shapes past 3 are RADIAL, as the old chain's else was.
		int fm = (p.ip >= 0 && p.ip <= 3) ? p.ip : 0;
		float d = p3d_distance_metric(fm, wx, wz, p.f0, p.f1, 1.0, 0.0);
		float nv = b[i];
		if (!isnan(nv)) { d += p.f6 * nv; }
		float t;
		if (p.f3 <= 0.0) { t = (d <= p.f2) ? 0.0 : 1.0; }
		else { float u = clamp((d - p.f2) / p.f3, 0.0, 1.0); t = u * u * (3.0 - 2.0 * u); }
		float at = 1.0 - t;
		if (p.f5 > 0.5) { at = 1.0 - at; }
		o[i] = v * (1.0 + (at - 1.0) * p.f4);
		return;
	}
	if (p.mode == GKM_CONTRAST) { // CONTRAST: f0 amount, f1 range_min, f2 range_max. No mask: the graph's
	                   // Blend slot applies the standard one (ports spec P5).
	                   // f6 = 0 means AUTO: the window was reduced into cbuf[0], cbuf[1] by modes 22/23
	                   // and f1/f2 are ignored. f6 = 1 means the authored metres are used verbatim.
		float v = a[i];
		if (isnan(v)) { o[i] = v; return; }
		float lo = (p.f6 > 0.5) ? p.f1 : c[0];
		float hi = (p.f6 > 0.5) ? p.f2 : c[1];
		float span = hi - lo;
		// A degenerate window, and heights outside the window, pass through. Clamping into the window
		// would flatten every peak above it into a plateau.
		if (span <= 0.0 || v <= lo || v >= hi) { o[i] = v; return; }
		float t = (v - lo) / span;
		float cv;
		if (p.ip == 1) { cv = pow(t, p.f0); }
		else if (t < 0.5) { cv = 0.5 * pow(2.0 * t, p.f0); }
		else { cv = 1.0 - 0.5 * pow(2.0 - 2.0 * t, p.f0); }
		o[i] = lo + cv * span;
		return;
	}

	// ---- DistanceTransform (spec §5.1) ------------------------------------------------------------
	// The seed field carries the FLAT CELL INDEX of the nearest inside cell found so far, stored in a
	// float, with -1 for "nothing adopted yet". A float holds an integer exactly up to 2^24, and the
	// host refuses the GPU path above that many cells rather than silently losing sites.
	if (p.mode == GKM_DT_SEED) { // DT_SEED: f0 threshold, f1 want (1 = seed the inside, 0 = seed the outside)
		float m = a[i];
		// NaN is the brush loop mask: neither inside nor outside, so it never seeds either field.
		if (isnan(m)) { o[i] = -1.0; return; }
		bool inside = m > p.f0;
		bool want = p.f1 > 0.5;
		o[i] = (inside == want) ? float(i) : -1.0;
		return;
	}
	if (p.mode == GKM_DT_JFA || p.mode == GKM_DT_RESOLVE) {
		float dxm = p.dx;
		float dzm = p.dz;
		if (p.mode == GKM_DT_JFA) { // DT_JFA: one flooding sweep at step f0
			int k = int(p.f0);
			float bestSite = a[i];
			float bestD = 3.4e38;
			if (bestSite >= 0.0) {
				int bi = int(bestSite);
				float ax = abs(float(ix - (bi % p.gw))) * dxm;
				float az = abs(float(iz - (bi / p.gw))) * dzm;
				bestD = (p.ip == 1) ? (ax + az) : ((p.ip == 2) ? max(ax, az) : sqrt(ax * ax + az * az));
			}
			for (int oz = -1; oz <= 1; oz++) {
				for (int ox = -1; ox <= 1; ox++) {
					if (ox == 0 && oz == 0) { continue; }
					int nx = ix + ox * k;
					int nz = iz + oz * k;
					if (nx < 0 || nx >= p.gw || nz < 0 || nz >= p.gh) { continue; }
					float cand = a[nz * p.gw + nx];
					if (cand < 0.0) { continue; }
					int ci = int(cand);
					float ax = abs(float(ix - (ci % p.gw))) * dxm;
					float az = abs(float(iz - (ci / p.gw))) * dzm;
					float d = (p.ip == 1) ? (ax + az) : ((p.ip == 2) ? max(ax, az) : sqrt(ax * ax + az * az));
					if (d < bestD) { bestD = d; bestSite = cand; }
				}
			}
			o[i] = bestSite;
			return;
		}
		// DT_RESOLVE: turn adopted sites into metric distances.
		float site = a[i];
		if (site < 0.0) {
			// No seed anywhere in the field. The diagonal is a finite stand-in for infinity; 0 would
			// read as "every cell is on the boundary", which is the opposite of the truth.
			float fw = float(p.gw) * dxm;
			float fh = float(p.gh) * dzm;
			o[i] = sqrt(fw * fw + fh * fh);
			return;
		}
		int si = int(site);
		float ax = abs(float(ix - (si % p.gw))) * dxm;
		float az = abs(float(iz - (si / p.gw))) * dzm;
		o[i] = (p.ip == 1) ? (ax + az) : ((p.ip == 2) ? max(ax, az) : sqrt(ax * ax + az * az));
		return;
	}
	if (p.mode == GKM_DT_FINALIZE) { // DT_FINALIZE: clamp to f0 (0 = unbounded), divide by f1. b = the ORIGINAL mask.
		float mv = b[i];
		if (isnan(mv)) { o[i] = mv; return; } // NaN in, NaN out
		float d = a[i];
		if (p.f0 > 0.0) { d = clamp(d, -p.f0, p.f0); }
		o[i] = d / p.f1;
		return;
	}

	// ---- ExpandShrink (spec §5.2) -----------------------------------------------------------------
	if (p.mode == GKM_MORPH) { // MORPH: f0 wx, f1 wz cells. ip bit0 = square kernel, bit1 = take the maximum.
		int wx = int(p.f0);
		int wz = int(p.f1);
		bool square = (p.ip & 1) != 0;
		bool isMax = (p.ip & 2) != 0;
		float best = 0.0;
		bool any = false;
		float rx = float(max(wx, 1));
		float rz = float(max(wz, 1));
		for (int oz = -wz; oz <= wz; oz++) {
			int nz = iz + oz;
			if (nz < 0 || nz >= p.gh) { continue; }
			for (int ox = -wx; ox <= wx; ox++) {
				int nx = ix + ox;
				if (nx < 0 || nx >= p.gw) { continue; }
				if (!square) {
					// The disc is defined ONCE, here and in the CPU kernel and in the oracle, as the
					// offsets inside the unit ellipse in cell space. Elliptical in cells is what keeps
					// it circular in metres when the cells are not square.
					float fx = float(ox) / rx;
					float fz = float(oz) / rz;
					if (fx * fx + fz * fz > 1.0) { continue; }
				}
				float v = a[nz * p.gw + nx];
				if (isnan(v)) { continue; } // skipped, never folded in as an identity
				if (!any) { best = v; any = true; }
				else if (isMax ? (v > best) : (v < best)) { best = v; }
			}
		}
		o[i] = any ? best : (0.0 / 0.0);
		return;
	}
	// ---- Phase 3 shared: the separable box mean (spec §6) -----------------------------------------
	// Two 1D passes of DIRECT gathers, matching the CPU kernel tap for tap. An incremental running sum
	// would be cheaper on the CPU and would accumulate in a different order here, and the two would then
	// disagree by more than float32 rounding at large radii.
	if (p.mode == GKM_BLUR_H || p.mode == GKM_BLUR_V) {
		bool horiz = (p.mode == GKM_BLUR_H);
		int w = int(horiz ? p.f0 : p.f1);
		float sum = 0.0;
		int count = 0;
		for (int o = -w; o <= w; o++) {
			int nx = horiz ? (ix + o) : ix;
			int nz = horiz ? iz : (iz + o);
			if (nx < 0 || nx >= p.gw || nz < 0 || nz >= p.gh) { continue; }
			float v = a[nz * p.gw + nx];
			if (isnan(v)) { continue; } // skipped, not counted
			sum += v;
			count += 1;
		}
		// A fully masked window keeps the cell's own value rather than inventing a mean.
		o[i] = (count > 0) ? (sum / float(count)) : a[i];
		return;
	}
	if (p.mode == GKM_REL_ELEV) { // REL_ELEV: a = z, b = local min, c = local max. f0 units (1 = metres).
		float z = a[i];
		if (isnan(z)) { o[i] = z; return; }
		float zlo = b[i];
		float zhi = c[i];
		if (p.f0 > 0.5) { o[i] = z - zlo; return; }
		float span = zhi - zlo;
		// A flat neighbourhood is neither basin nor crest: 0.5 is the honest midpoint. Returning 0
		// would paint every plain as basin floor.
		o[i] = (span > 1e-9) ? ((z - zlo) / span) : 0.5;
		return;
	}
	if (p.mode == GKM_SMOOTH_FILL) { // SMOOTH_FILL: a = z, b = blurred z, c = mask.
	                    // f0 k, f1 amount, f2 mask wired, ip = mode.
		float z = a[i];
		if (isnan(z)) { o[i] = z; return; }
		float zb = b[i];
		float k = max(p.f0, 0.0);
		float h = z;
		bool apply = true;
		if (p.ip == 1) { // FILL_HOLES — a pit is concave along BOTH axes; a valley is not.
			int xm = max(ix - 1, 0);
			int xp = min(ix + 1, p.gw - 1);
			int zm = max(iz - 1, 0);
			int zp = min(iz + 1, p.gh - 1);
			float zxm = a[iz * p.gw + xm];
			float zxp = a[iz * p.gw + xp];
			float zzm = a[zm * p.gw + ix];
			float zzp = a[zp * p.gw + ix];
			if (isnan(zxm) || isnan(zxp) || isnan(zzm) || isnan(zzp)) { apply = false; }
			else {
				float d2x = (zxp - 2.0 * z + zxm) / (p.dx * p.dx);
				float d2z = (zzp - 2.0 * z + zzm) / (p.dz * p.dz);
				apply = (d2x > 0.0 && d2z > 0.0);
			}
		}
		if (p.ip == 2) { // SMEAR_PEAKS — the mirror: smooth-min instead of smooth-max.
			if (k <= 1e-9) { h = min(z, zb); }
			else {
				float hh = clamp(0.5 + 0.5 * (zb - z) / k, 0.0, 1.0);
				h = (zb * (1.0 - hh) + z * hh) - k * hh * (1.0 - hh);
			}
		} else if (apply) {
			if (k <= 1e-9) { h = max(z, zb); }
			else {
				// smax(a,b,k) = -smin(-a,-b,k), written out so the arithmetic matches the CPU exactly.
				float na = -z;
				float nb = -zb;
				float hh = clamp(0.5 + 0.5 * (nb - na) / k, 0.0, 1.0);
				h = -((nb * (1.0 - hh) + na * hh) - k * hh * (1.0 - hh));
			}
		}
		float w = p.f1;
		if (p.f2 > 0.5) { float mv = c[i]; if (!isnan(mv)) { w *= clamp(mv, 0.0, 1.0); } }
		w = clamp(w, 0.0, 1.0);
		o[i] = z + (h - z) * w;
		return;
	}
	if (p.mode == GKM_RECAST_CLIFF) { // RECAST_CLIFF: a = z, b = blurred z.
	                    // f0 tan(talus), f1 amplitude, f2 gain, f3 direction rad (<0 = omni),
	                    // f4 spread rad, f5 amount.
		float z = a[i];
		if (isnan(z)) { o[i] = z; return; }
		int xm = max(ix - 1, 0);
		int xp = min(ix + 1, p.gw - 1);
		int zm = max(iz - 1, 0);
		int zp = min(iz + 1, p.gh - 1);
		float zxm = a[iz * p.gw + xm];
		float zxp = a[iz * p.gw + xp];
		float zzm = a[zm * p.gw + ix];
		float zzp = a[zp * p.gw + ix];
		if (isnan(zxm) || isnan(zxp) || isnan(zzm) || isnan(zzp)) { o[i] = z; return; }

		// A METRIC gradient — rise over run in metres. The per-cell rise would move the cliff
		// threshold every time the bake resolution changed.
		float gx = (zxp - zxm) / (float(xp - xm) * p.dx);
		float gz = (zzp - zzm) / (float(zp - zm) * p.dz);
		float slope = sqrt(gx * gx + gz * gz);

		float loG = p.f0 * 0.75;
		float hiG = p.f0 * 1.25;
		float gate;
		if (hiG <= loG) { gate = (slope >= p.f0) ? 1.0 : 0.0; }
		else { float u = clamp((slope - loG) / (hiG - loG), 0.0, 1.0); gate = u * u * (3.0 - 2.0 * u); }

		if (p.f3 >= 0.0 && gate > 0.0) {
			if (slope <= 1e-12) { gate = 0.0; }
			else {
				float face = atan(-gz, -gx); // the bearing the ground FACES is downhill
				float diff = face - p.f3;
				const float TAU = 6.28318530717958647692;
				const float PIF = 3.14159265358979323846;
				diff = diff - TAU * floor((diff + PIF) / TAU);
				float ang = abs(diff);
				if (p.f4 <= 0.0 || ang >= p.f4) { gate = 0.0; }
				else { float u = 1.0 - (ang / p.f4); gate *= u * u * (3.0 - 2.0 * u); }
			}
		}

		float w = p.f5 * gate;
		if (w <= 0.0) { o[i] = z; return; }
		float dev = z - b[i];
		float sg = 1.0 / (1.0 + exp(-p.f2 * dev / p.f1));
		o[i] = z + p.f1 * (sg - 0.5) * w;
		return;
	}
)";

// MSVC caps a single string literal at 16380 bytes and this shader crossed it. The source is SPLIT, not
// shortened: the two halves are concatenated at pipeline-creation time and the GLSL is unchanged.
static const char *GRAPH_GRID_GLSL_2 = R"(	if (p.mode == GKM_GAVORONOISE) { // GAVORONOISE, generator form: no input buffers are read.
	                    // ip = erosion octaves, ip2 = seed. f0 amplitude, f1 frequency, f2 strike radians,
	                    // f3 angle spread, f4 slope strength, f5 branch strength, f6/f7 z-cut window,
	                    // f8 erosion strength, f9 erosion frequency, f10 variation, c[0]/c[1] height range.
	                    // Defined in src/pasture_3d_gavoronoise.h.
		float hr = c[1] - c[0];
		if (abs(hr) <= 1e-7) { o[i] = c[0]; return; }
		vec2 q = vec2(p.ox + (float(ix) + 0.5) * p.dx, p.oz + (float(iz) + 0.5) * p.dz) * p.f1;
		vec3 vy = gavVary(q, p.f10, uint(p.ip2));
		q = vy.xy;
		vec2 k = vec2(-sin(p.f2), cos(p.f2));
		float sp = clamp(p.f3, 0.0, 1.0);
		uint sd = uint(p.ip2);
		float bv = gavBase(q, k, sp, sd);
		float mx = gavBase(q + vec2(0.1, 0.0), k, sp, sd) - gavBase(q - vec2(0.1, 0.0), k, sp, sd);
		float mz = gavBase(q + vec2(0.0, 0.1), k, sp, sd) - gavBase(q - vec2(0.0, 0.1), k, sp, sd);
		vec2 d = vec2(mz, -mx) / 0.1 * 0.5 * p.f4;
		float v = bv + p.f8 * vy.z * gavErosion(q, bv, d, p.ip, sd, p.f5, p.f6, p.f7, p.f9);
		o[i] = c[0] + hr * (0.5 * v + 0.5);
		return;
	}
	if (p.mode == GKM_WARP_DOWNSLOPE) { // WARP_DOWNSLOPE: a = z, b = z smoothed at radius, c = mask.
	                    // f0 displacement metres (already signed by `reverse`), f1 amount, f2 mask wired.
		float z = a[i];
		if (isnan(z)) { o[i] = z; return; } // NaN is the brush-loop mask: it stays put and stays NaN.
		int xm = max(ix - 1, 0);
		int xp = min(ix + 1, p.gw - 1);
		int zm = max(iz - 1, 0);
		int zp = min(iz + 1, p.gh - 1);
		float sxm = b[iz * p.gw + xm];
		float sxp = b[iz * p.gw + xp];
		float szm = b[zm * p.gw + ix];
		float szp = b[zp * p.gw + ix];
		if (isnan(sxm) || isnan(sxp) || isnan(szm) || isnan(szp)) { o[i] = z; return; }

		float gx = (sxp - sxm) / (float(xp - xm) * p.dx);
		float gz = (szp - szm) / (float(zp - zm) * p.dz);
		float mag = sqrt(gx * gx + gz * gz);
		// The SAME epsilon as GRADIENT_EPSILON in pasture_3d_warp_downslope.cpp. Below it the downhill
		// direction is numerical noise, and moving a cell along it is moving it at random.
		if (mag <= 1.0e-4) { o[i] = z; return; }

		float w = p.f1;
		if (p.f2 > 0.5) { float mv = c[i]; if (!isnan(mv)) { w *= clamp(mv, 0.0, 1.0); } else { w = 0.0; } }
		if (w <= 0.0) { o[i] = z; return; }

		// Displace in METRES, then convert to cells. Doing it in cells would make the warp strengthen
		// every time the bake resolution rose.
		float step = p.f0 * w;
		float fx = float(ix) + (gx / mag) * step / p.dx;
		float fz = float(iz) + (gz / mag) * step / p.dz;

		// Bilinear tap, CLAMP edges, NaN taps DROPPED rather than averaged — tap for tap the same rule as
		// transform_sample_bilinear, which is the CPU path's sampler.
		int x0 = int(floor(fx));
		int z0 = int(floor(fz));
		float tx = fx - float(x0);
		float tz = fz - float(z0);
		float acc = 0.0;
		float wsum = 0.0;
		for (int k = 0; k < 4; k++) {
			int sx = clamp(x0 + (k & 1), 0, p.gw - 1);
			int sz = clamp(z0 + (k >> 1), 0, p.gh - 1);
			float wx = ((k & 1) == 1) ? tx : (1.0 - tx);
			float wz = ((k >> 1) == 1) ? tz : (1.0 - tz);
			float ww = wx * wz;
			if (ww <= 0.0) { continue; }
			float v = a[sz * p.gw + sx];
			if (isnan(v)) { continue; }
			acc += ww * v;
			wsum += ww;
		}
		o[i] = (wsum <= 0.0) ? 0.0 : (acc / wsum);
		return;
	}
	if (p.mode == GKM_DISPLACE) { // DISPLACE: a = z, b = dx metres, c = dz metres, g = mask.
	                    // f0 scale, f1 amount; ip bit0 dx wired, bit1 dz wired, bit2 mask wired. The GEOMETRY
	                    // binding carries the mask: four field operands and three general bindings.
		float z = a[i];
		if (isnan(z)) { o[i] = z; return; }
		float w = p.f1;
		if ((p.ip & 4) != 0) { float mv = g[i]; w = isnan(mv) ? 0.0 : w * clamp(mv, 0.0, 1.0); }
		float ux = ((p.ip & 1) != 0) ? b[i] : 0.0;
		float uz = ((p.ip & 2) != 0) ? c[i] : 0.0;
		if (w <= 0.0 || isnan(ux) || isnan(uz) || isinf(ux) || isinf(uz)) { o[i] = z; return; }
		if ((p.ip & 8) != 0) { // SLOPE: dx along the uphill direction, dy across it -- displace_solve's frame.
			int xm = max(ix - 1, 0);
			int xp = min(ix + 1, p.gw - 1);
			int zm = max(iz - 1, 0);
			int zp = min(iz + 1, p.gh - 1);
			float sxm = a[iz * p.gw + xm];
			float sxp = a[iz * p.gw + xp];
			float szm = a[zm * p.gw + ix];
			float szp = a[zp * p.gw + ix];
			if (isnan(sxm) || isnan(sxp) || isnan(szm) || isnan(szp)) { o[i] = z; return; }
			float gx = (xp > xm) ? (sxp - sxm) / (float(xp - xm) * p.dx) : 0.0;
			float gz = (zp > zm) ? (szp - szm) / (float(zp - zm) * p.dz) : 0.0;
			float mag = sqrt(gx * gx + gz * gz);
			if (mag <= 1.0e-4) { o[i] = z; return; }
			float tx = gx / mag;
			float tz = gz / mag;
			float along = ux;
			float across = uz;
			ux = along * tx - across * tz;
			uz = along * tz + across * tx;
		}
		// Metres to cells, as displace_solve does: the same field must push the same distance at any
		// bake resolution.
		float fx = float(ix) + ux * p.f0 * w / p.dx;
		float fz = float(iz) + uz * p.f0 * w / p.dz;
		// Bilinear tap, CLAMP edges, NaN taps DROPPED — transform_sample_bilinear, tap for tap.
		int x0 = int(floor(fx));
		int z0 = int(floor(fz));
		float tx = fx - float(x0);
		float tz = fz - float(z0);
		float acc = 0.0;
		float wsum = 0.0;
		for (int k = 0; k < 4; k++) {
			int sx = clamp(x0 + (k & 1), 0, p.gw - 1);
			int sz = clamp(z0 + (k >> 1), 0, p.gh - 1);
			float wx = ((k & 1) == 1) ? tx : (1.0 - tx);
			float wz = ((k >> 1) == 1) ? tz : (1.0 - tz);
			float ww = wx * wz;
			if (ww <= 0.0) { continue; }
			float v = a[sz * p.gw + sx];
			if (isnan(v)) { continue; }
			acc += ww * v;
			wsum += ww;
		}
		o[i] = (wsum <= 0.0) ? 0.0 : (acc / wsum);
		return;
	}
	if (p.mode == GKM_RECAST_CANYON) { // RECAST_CANYON: a = z, b = cut noise.
	                    // f0 cut, f1 floor, f2 gamma, f3 amount; ip bit0 noise wired.
		float z = a[i];
		if (isnan(z)) { o[i] = z; return; }
		float cut = p.f0;
		if ((p.ip & 1) != 0) { float nv = b[i]; if (!isnan(nv) && !isinf(nv)) { cut += nv; } }
		float span = cut - p.f1;
		if (span <= 1.0e-6 || z >= cut || z <= p.f1) { o[i] = z; return; }
		float w = p.f3;
		if (w <= 0.0) { o[i] = z; return; }
		float t = (z - p.f1) / span;
		float recast = p.f1 + span * pow(t, p.f2);
		o[i] = z + (recast - z) * w;
		return;
	}
	if (p.mode == GKM_GAVORONOISE_BASE) { // Gavoronoise, base-input form: b = the base surface (metres),
	                    // a = that surface smoothed for its slope. Push constants as GAVORONOISE.
		float z = b[i];
		if (isnan(z) || isinf(z)) { o[i] = z; return; }
		float hr = c[1] - c[0]; // the height range: measured or uploaded, see the plan
		if (abs(hr) <= 1e-7) { o[i] = z; return; }
		int xm = max(ix - 1, 0);
		int xp = min(ix + 1, p.gw - 1);
		int zm = max(iz - 1, 0);
		int zp = min(iz + 1, p.gh - 1);
		float a0 = a[iz * p.gw + xm];
		float a1 = a[iz * p.gw + xp];
		float b0 = a[zm * p.gw + ix];
		float b1 = a[zp * p.gw + ix];
		vec2 gr = vec2(0.0);
		if (!isnan(a0) && !isnan(a1) && !isnan(b0) && !isnan(b1) && !isinf(a0) && !isinf(a1) && !isinf(b0) && !isinf(b1)) {
			gr = vec2((a1 - a0) / (float(xp - xm) * p.dx), (b1 - b0) / (float(zp - zm) * p.dz)) * (2.0 / (hr * p.f1));
		}
		vec2 q = vec2(p.ox + (float(ix) + 0.5) * p.dx, p.oz + (float(iz) + 0.5) * p.dz) * p.f1;
		float bn = 2.0 * (z - c[0]) / hr - 1.0;
		vec3 vy = gavVary(q, p.f10, uint(p.ip2));
		float e = gavErosion(vy.xy, bn, vec2(gr.y, -gr.x) * p.f4, p.ip, uint(p.ip2), p.f5, p.f6, p.f7, p.f9);
		o[i] = z + p.f8 * vy.z * e * hr * 0.5;
		return;
	}
	if (p.mode == GKM_MORPH_BLEND) { // MORPH_BLEND: a input, b morphed, c mask. f0 amount, f1 = is a mask wired.
		float vin = a[i];
		if (isnan(vin)) { o[i] = vin; return; }
		float vout = b[i];
		// Everything in the structuring element was masked out; leave the input rather than writing a
		// NaN it never had.
		if (isnan(vout)) { o[i] = vin; return; }
		float w = p.f0;
		if (p.f1 > 0.5) { float mv = c[i]; if (!isnan(mv)) { w *= clamp(mv, 0.0, 1.0); } }
		w = clamp(w, 0.0, 1.0);
		o[i] = vin + (vout - vin) * w;
		return;
	}
)";

static const char *GRAPH_GRID_GLSL_3 = R"(	if (p.mode == GKM_FLOOD_LEVEL) { // FLOODING UNIFORM LEVEL (spec §8.1). f0 level, f1 clamp-terrain flag.
		float z = a[i];
		// NaN is the brush-loop mask: a masked-out cell is absent, not dry land at 0 m. max() with a NaN
		// is undefined in GLSL, so the test comes first rather than trusting the builtin.
		o[i] = isnan(z) ? z : ((p.f1 > 0.5) ? max(z, p.f0) : z);
	}
	if (p.mode == GKM_WATER_MASK) { // WATER MASK channel 0: f0 depth threshold. NaN in, NaN out.
		float d = a[i];
		o[i] = isnan(d) ? d : ((d > p.f0) ? 1.0 : 0.0);
	}

	// MASK FEATHER (src/pasture_3d_mask_feather.cpp). a = distance TO the inside, b = distance TO the outside
	// (both resolved JFA fields), c = the original mask. f0 feather m, f1 threshold, f2 half a cell (m),
	// ip = side, ip2 bit 0 smooth, bit 1 invert.
	//
	// NO EDGE needs no reduction. The CPU returns a flat 0 or 1 when the mask has no inside or no outside
	// cell; here a field with no seed resolves to the full diagonal at EVERY cell, and no real distance
	// between two cell centres reaches it, so each cell can tell on its own.
	if (p.mode == GKM_MASK_FEATHER) {
		float mv = c[i];
		if (isnan(mv)) { o[i] = mv; return; }
		float fw = float(p.gw) * p.dx;
		float fh = float(p.gh) * p.dz;
		float diag = sqrt(fw * fw + fh * fh);
		bool inside = mv > p.f1;
		float dOut = a[i];
		float dIn = b[i];
		float F = p.f0;
		float m;
		if (dOut >= diag) { m = 0.0; } // nothing inside
		else if (dIn >= diag) { m = 1.0; } // nothing outside
		else {
			float e = inside ? min(-dIn + p.f2, 0.0) : max(dOut - p.f2, 0.0);
			if (p.ip == 1) { m = inside ? ((F <= 0.0) ? 1.0 : -e / F) : 0.0; }
			else if (p.ip == 2) { m = (F <= 0.0) ? (inside ? 1.0 : 0.0) : 0.5 - e / F; }
			else { m = inside ? 1.0 : ((F <= 0.0) ? 0.0 : 1.0 - e / F); }
		}
		float t = clamp(m, 0.0, 1.0);
		float v = ((p.ip2 & 1) != 0) ? t * t * (3.0 - 2.0 * t) : t;
		o[i] = ((p.ip2 & 2) != 0) ? 1.0 - v : v;
	}

	// ---- PATH QUERY and PATH MASK (P2d) --------------------------------------------------------------
	//
	// BRUTE FORCE over every segment, where the CPU walks a bucket index. That is not a corner cut. The
	// index is an ACCELERATION whose entire justification is that it returns the same answer as brute
	// force — the CPU keeps `nearest_brute` in production for exactly that reason — and on the GPU the
	// per-pixel loop is already parallel while a bucket walk is a divergent gather with a ring-stopping
	// rule to get wrong. Here the definition is both cheaper and safer than the optimisation of it.
	//
	// ip = the ring's vertex count. A road of 41 points costs 40 iterations per cell; a path of several
	// thousand would want the index, and that is the day to write it, not before.
	if (p.mode == GKM_PATH_DISTANCE || p.mode == GKM_PATH_MASK) {
		int gn = p.ip;
		if (gn < 2) {
			// THE EMPTY PATH, and its answer is not free choice (spec §4.3): far away, or a mask of
			// nothing. Zero distance would mean every cell is on the road, and a grade downstream would
			// flatten the terrain to the crown and report success.
			o[i] = (p.mode == GKM_PATH_DISTANCE) ? p.f0 : ((p.f2 > 0.5) ? 1.0 : 0.0);
			return;
		}
		int GW0 = 2 + 2 * gn; // half-widths
		int GC0 = 2 + 3 * gn; // cumulative arc length
		// Cell CENTRES, from the mapping passed in the push constants rather than re-derived here, so the
		// shader cannot drift from graph_cell_to_world by half a cell.
		float qx = p.ox + (float(ix) + 0.5) * p.dx;
		float qz = p.oz + (float(iz) + 0.5) * p.dz;
		float best = 1.0e30;
		int bseg = 0;
		float bf = 0.0;
		for (int si = 0; si < gn - 1; si++) {
			float ax = g[2 + 2 * si];
			float az = g[3 + 2 * si];
			float abx = g[4 + 2 * si] - ax;
			float abz = g[5 + 2 * si] - az;
			float len2 = abx * abx + abz * abz;
			float f = (len2 <= 0.0) ? 0.0 : clamp(((qx - ax) * abx + (qz - az) * abz) / len2, 0.0, 1.0);
			float ddx = qx - (ax + abx * f);
			float ddz = qz - (az + abz * f);
			float d = sqrt(ddx * ddx + ddz * ddz);
			// STRICTLY less-than, so the FIRST segment wins a tie — the rule Pasture3DPathGeom::resolve
			// uses. On a path that doubles back, a tie broken the other way gives a distance that looks
			// perfectly reasonable and an `s` half a road out.
			if (d < best) { best = d; bseg = si; bf = f; }
		}
		if (p.mode == GKM_PATH_DISTANCE) { // DISTANCE. f0 unreachable (empty path only), f1 max_distance, 0 = no clamp.
			o[i] = (p.f1 > 0.0) ? min(best, p.f1) : best;
			return;
		}
		// CORRIDOR MASK. f0 width_scale, f1 feather metres, f2 invert. Back from the edge to metres via
		// the half-width AT THIS s, so the feather is a real distance wherever the road is wide and
		// wherever it is narrow. A CLOSED path is a region and is refused on the CPU side rather than
		// approximated here.
		float sarc = g[GC0 + bseg] + (g[GC0 + bseg + 1] - g[GC0 + bseg]) * bf;
		float hw = max(pathHalfWidth(gn, GW0, GC0, sarc) * p.f0, 1.0e-6);
		float edge = best - hw;
		float m = 1.0;
		if (edge > 0.0) { m = (p.f1 <= 0.0) ? 0.0 : clamp(1.0 - edge / p.f1, 0.0, 1.0); }
		o[i] = (p.f2 > 0.5) ? (1.0 - m) : m;
		return;
	}

	// ---- PATH CARVE (spec S3b, §7.7) ---------------------------------------------------------------
	//
	// TWO dispatches. This one samples the terrain under each path VERTEX and writes one float per vertex;
	// the carve below reads them back. That indirection is not an optimisation -- it is the two-reference
	// rule: the crest's SHAPE is anchored to a few dozen samples taken along the path, while the flank
	// descends to each cell's actual ground. Sampling per cell instead scallops the crest wherever the
	// flank crosses a bump, which looks like noise in the terrain and is not.
	//
	// Dispatched at the grid's own size and indexed LINEARLY, so vertex v is written by cell v and every
	// invocation past the vertex count idles. The same trick GKM_MINMAX_FINAL uses, for the same reason:
	// a second dispatch size would have to be threaded through a plan that assumes one.
	if (p.mode == GKM_PATH_VERTEX_GROUND) {
		int gn = p.ip;
		if (i >= gn) { return; }
		o[i] = carveSampleSurface(g[2 + 2 * i], g[3 + 2 * i]);
		return;
	}

	if (p.mode == GKM_PATH_CARVE) {
		// a = the incoming surface, b = the per-vertex ground from the dispatch above, c = the profile
		// LUT, g = the path. ip = vertex count, ip2 = the packed enums, f0..f6 the scalars.
		int gn = p.ip;
		float ground = a[i];
		// An empty path carves nothing, and NaN is "no data" in a HEIGHT grid -- a carve is not entitled
		// to invent ground. Both pass the surface through, exactly as the CPU kernel does.
		if (gn < 2 || isnan(ground) || isinf(ground)) { o[i] = ground; return; }

		int GW0 = 2 + 2 * gn; // half-widths
		int GC0 = 2 + 3 * gn; // cumulative arc length
		int GH0 = 2 + 4 * gn; // drawn heights (NaN throughout when the path carries none)

		bool isBed      = (p.ip2 & 1) != 0;
		bool byAngle    = (p.ip2 & 2) != 0;
		bool fromPath   = (p.ip2 & 4) == 0; // bit CLEAR = PATH, matching PATH_CARVE_WIDTH_PATH == 0
		bool follow     = (p.ip2 & 8) != 0;
		int  blendMode  = (p.ip2 >> 4) & 3;

		float flatHw   = max(p.f1, 0.0);
		float slopeTan = p.f2;      // pre-clamped and pre-tanned on the CPU side
		float falloff  = max(p.f5, 0.0);
		float falloffD = max(falloff, 1.0e-3);
		float edgeVal  = carveRamp(1.0);
		float signedOffset = isBed ? -p.f0 : p.f0;

		float qx = p.ox + (float(ix) + 0.5) * p.dx;
		float qz = p.oz + (float(iz) + 0.5) * p.dz;

		// Nearest point on the ring, brute force over the segments -- the same definition, and the same
		// STRICTLY-less-than tie rule, the two path modes above use. See their note: on a path that
		// doubles back, the other tie order gives a plausible distance and an `s` half a spline out.
		float best = 1.0e30;
		int bseg = 0;
		float bf = 0.0;
		for (int si = 0; si < gn - 1; si++) {
			float ax = g[2 + 2 * si];
			float az = g[3 + 2 * si];
			float abx = g[4 + 2 * si] - ax;
			float abz = g[5 + 2 * si] - az;
			float len2 = abx * abx + abz * abz;
			float f = (len2 <= 0.0) ? 0.0 : clamp(((qx - ax) * abx + (qz - az) * abz) / len2, 0.0, 1.0);
			float ddx = qx - (ax + abx * f);
			float ddz = qz - (az + abz * f);
			float d = sqrt(ddx * ddx + ddz * ddz);
			if (d < best) { best = d; bseg = si; bf = f; }
		}
		float lat = best;
		float sarc = g[GC0 + bseg] + (g[GC0 + bseg + 1] - g[GC0 + bseg]) * bf;

		float reach = fromPath ? max(pathLerpStripe(gn, GW0, GC0, sarc) * p.f3, 0.0) : max(p.f4, 0.0);
		float span = flatHw + reach;
		if (lat > span + falloff) { o[i] = ground; return; }

		// Reference 1: the ground UNDER THE PATH. Falls back to this cell's own ground where the path
		// crossed a hole, which keeps a carve over a gap continuous rather than NaN-poisoned.
		float gs = pathLerpGround(gn, GC0, sarc);
		float groundRef = (isnan(gs) || isinf(gs)) ? ground : gs;

		// Reference 2: the crest or floor. A path carrying no heights answers NaN and falls back to the
		// ground reference, which is what makes an unelevated spline behave as "offset from the terrain"
		// rather than as a carve to sea level.
		float top = groundRef;
		if (follow) {
			float py = pathLerpStripe(gn, GH0, GC0, sarc);
			if (!isnan(py) && !isinf(py)) { top = py; }
		}
		top += signedOffset;
		float diff = top - groundRef;

		float wEff = span;
		if (byAngle) { wEff = clamp(flatHw + abs(diff) / slopeTan, flatHw, span); }
		if (lat > wEff + falloff) { o[i] = ground; return; }

		float pr;
		if (lat <= flatHw) { pr = 1.0; }
		else if (lat <= wEff) { pr = carveRamp((lat - flatHw) / max(wEff - flatHw, 1.0e-3)); }
		else { pr = edgeVal * (1.0 - clamp((lat - wEff) / falloffD, 0.0, 1.0)); }
		if (pr <= 0.0) { o[i] = ground; return; }

		// The drape. `ground`, not `groundRef`: the flank meets the terrain WHERE IT ACTUALLY IS, while
		// only the shape -- `diff` and `wEff` -- is anchored to the vertex reference. That split is the
		// whole two-reference rule in one line, and it is the line most likely to be "simplified".
		float carved = ground + diff * pr;
		float result = carved;
		if (blendMode == 1) { result = max(carved, ground); }
		else if (blendMode == 2) { result = min(carved, ground); }
		o[i] = result;
		return;
	}

	// ---- MUDSLIDE (spec §8.3) ------------------------------------------------------------------------
	// A GATHER, where the CPU kernel accumulates deltas. The two are the same algorithm: a dispatch has no
	// defined cell order and no atomics here, so instead of scattering material out of a cell, every cell
	// recomputes what each of its eight neighbours would give it. Nine reductions per cell instead of one,
	// and no ordering assumption anywhere.
	if (p.mode == GKM_MUDSLIDE_INIT || p.mode == GKM_MUDSLIDE_HEIGHT || p.mode == GKM_MUDSLIDE_POOL) {
		int MOX[8] = int[8](-1, 1, 0, 0, -1, 1, -1, 1);
		int MOZ[8] = int[8](0, 0, -1, 1, -1, -1, 1, 1);
		// The neighbour that gives BACK along each direction: (0,1) (2,3) (4,7) (5,6).
		int MOPP[8] = int[8](1, 0, 3, 2, 7, 6, 5, 4);
		float MDIST[8];
		float mdiag = sqrt(p.dx * p.dx + p.dz * p.dz);
		MDIST[0] = p.dx; MDIST[1] = p.dx; MDIST[2] = p.dz; MDIST[3] = p.dz;
		MDIST[4] = mdiag; MDIST[5] = mdiag; MDIST[6] = mdiag; MDIST[7] = mdiag;

		if (p.mode == GKM_MUDSLIDE_INIT) { // INIT the mobile pool. f0 tan(repose), f1 depth, f2 have-mask flag.
			float h0 = a[i];
			float mob = 0.0;
			if (!isnan(h0)) {
				if (p.f2 > 0.5) {
					float mv = b[i];
					mob = p.f1 * (isnan(mv) ? 0.0 : clamp(mv, 0.0, 1.0));
				} else {
					int xm = max(ix - 1, 0);
					int xp = min(ix + 1, p.gw - 1);
					int zm = max(iz - 1, 0);
					int zp = min(iz + 1, p.gh - 1);
					float hxm = a[iz * p.gw + xm];
					float hxp = a[iz * p.gw + xp];
					float hzm = a[zm * p.gw + ix];
					float hzp = a[zp * p.gw + ix];
					if (!isnan(hxm) && !isnan(hxp) && !isnan(hzm) && !isnan(hzp)) {
						float gx = (hxp - hxm) / (float(xp - xm) * p.dx);
						float gz = (hzp - hzm) / (float(zp - zm) * p.dz);
						if (sqrt(gx * gx + gz * gz) > p.f0) {
							mob = p.f1;
						}
					}
				}
			}
			o[i] = mob;
		} else { // 21 = advance the height, 22 = advance the mobile pool. Both read the OLD h and pool.
			// f0 tan(repose), f1 depth, f2 depth exponent, f3 viscosity power, f4 amount.
			float given = 0.0;
			float received = 0.0;
			for (int src = 0; src < 9; src++) {
				int sx = ix;
				int sz = iz;
				if (src < 8) {
					sx = ix + MOX[src];
					sz = iz + MOZ[src];
					if (sx < 0 || sx >= p.gw || sz < 0 || sz >= p.gh) { continue; }
				}
				int si = sz * p.gw + sx;
				float m = b[si];
				float hs = a[si];
				if (!(m > 1e-9) || isnan(hs)) { continue; }
				float frac = clamp(pow(clamp(m / max(p.f1, 1e-12), 0.0, 1.0), p.f2), 0.0, 1.0);
				float budget = m * frac * p.f4;
				if (budget <= 1e-12) { continue; }

				float w[8];
				float dr[8];
				float wsum = 0.0;
				int lower = 0;
				for (int k = 0; k < 8; k++) {
					w[k] = 0.0;
					dr[k] = 0.0;
					int nx = sx + MOX[k];
					int nz = sz + MOZ[k];
					if (nx < 0 || nx >= p.gw || nz < 0 || nz >= p.gh) { continue; }
					float hn = a[nz * p.gw + nx];
					if (isnan(hn)) { continue; } // material does not flow into a hole in the world
					float excess = (hs - hn) - MDIST[k] * p.f0;
					if (excess <= 0.0) { continue; }
					w[k] = pow(excess / MDIST[k], p.f3);
					wsum += w[k];
					dr[k] = hs - hn;
					lower++;
				}
				if (lower == 0 || wsum <= 0.0) { continue; }
				// f5 is the per-sweep transport fraction, computed host-side from TRANSPORT_GAIN and the
				// cell size (src/pasture_3d_mudslide.cpp). The transfer is driven by the POOL; the
				// per-neighbour half-drop below is only a no-inversion safety net.
				float mt = budget * p.f5;
				if (mt <= 1e-12) { continue; }

				if (src == 8) {
					// This cell itself: everything it hands out.
					for (int k = 0; k < 8; k++) {
						if (w[k] <= 0.0) { continue; }
						given += max(min(mt * (w[k] / wsum), 0.5 * dr[k]), 0.0);
					}
				} else {
					int kb = MOPP[src];
					if (w[kb] > 0.0) {
						received += max(min(mt * (w[kb] / wsum), 0.5 * dr[kb]), 0.0);
					}
				}
			}
			float h0 = a[i];
			if (p.mode == GKM_MUDSLIDE_HEIGHT) {
				o[i] = isnan(h0) ? h0 : (h0 + received - given);
			} else {
				o[i] = isnan(h0) ? b[i] : max(0.0, b[i] + received - given);
			}
		}
	}
)";

// A fourth chunk because the third is near MSVC's 16380-byte literal cap. It closes main().
static const char *GRAPH_GRID_GLSL_4 = R"(
	// ---- LEVELER (PASTURE3D_GRAPH_LEVELER_SPEC.md §5.2) ----------------------------------------------
	//
	// Height only: the four masks are channels 1-4, which this evaluator refuses graph-wide. The rules are
	// src/pasture_3d_leveler.cpp's, in float32; the reductions are summed per 8x8 block here and folded in
	// double on the host, so a count is exact and a mean differs from the CPU's only in the block sums.

	// BLOCK SUM: the block's ORIGIN cell sums its 8x8 block of finite a[] into o[block index]. A gather
	// rather than shared memory, so it needs no barrier and can sit after the bounds guard.
	if (p.mode == GKM_BLOCK_SUM) {
		if ((ix & 7) != 0 || (iz & 7) != 0) { return; }
		float sum = 0.0;
		for (int oz = 0; oz < 8; oz++) {
			int z = iz + oz;
			if (z >= p.gh) { break; }
			for (int ox = 0; ox < 8; ox++) {
				int x = ix + ox;
				if (x >= p.gw) { break; }
				float v = a[z * p.gw + x];
				if (!isnan(v) && !isinf(v)) { sum += v; }
			}
		}
		o[(iz / 8) * ((p.gw + 7) / 8) + (ix / 8)] = sum;
		return;
	}

	// AREA: A = the clamped mask (f0 > 0.5 = wired, else 1), zeroed outside the loop and on non-finite
	// height. ip = loop vertex count, 0 = no loop. The even-odd rule is Pasture3DPathGeom::inside's,
	// half-open y comparison included.
	if (p.mode == GKM_LEVELER_AREA) {
		float hv = a[i];
		if (isnan(hv) || isinf(hv)) { o[i] = 0.0; return; }
		float m = 1.0;
		if (p.f0 > 0.5) {
			float mv = b[i];
			m = (isnan(mv) || isinf(mv)) ? 0.0 : clamp(mv, 0.0, 1.0);
		}
		int gn = p.ip;
		if (gn >= 4 && m > 0.0) {
			float qx = p.ox + (float(ix) + 0.5) * p.dx;
			float qz = p.oz + (float(iz) + 0.5) * p.dz;
			bool odd = false;
			for (int k = 0; k < gn - 1; k++) {
				float ay = g[3 + 2 * k];
				float by = g[5 + 2 * k];
				if ((ay > qz) != (by > qz)) {
					float dy = by - ay;
					if (dy != 0.0) {
						float xc = g[2 + 2 * k] + (qz - ay) / dy * (g[4 + 2 * k] - g[2 + 2 * k]);
						if (qx < xc) { odd = !odd; }
					}
				}
			}
			if (!odd) { m = 0.0; }
		}
		o[i] = m;
		return;
	}

	// PREP: a = height, b = area (or the mask for kind 3). ip = kind, f1 = the core threshold (the
	// smallest float32 at or above 1 - 1e-6, chosen on the host so the test is the CPU's exactly).
	//   1 core height, NaN elsewhere      2 core indicator 1/0
	//   3 mask over finite cells, NaN elsewhere (the trivial-mask test)
	//   4 core AND height < f0 (a median rank count; f0 is an exact float32 bin cut from the host)
	//   5 finite-height indicator 1/0 (does a footprint edge exist? the inward exact-route test)
	if (p.mode == GKM_LEVELER_PREP) {
		float hv = a[i];
		bool fin = !isnan(hv) && !isinf(hv);
		if (p.ip == 5) { o[i] = fin ? 1.0 : 0.0; return; }
		if (p.ip == 3) {
			if (!fin) { o[i] = 0.0 / 0.0; return; }
			float mv = b[i];
			o[i] = (isnan(mv) || isinf(mv)) ? 0.0 : clamp(mv, 0.0, 1.0);
			return;
		}
		bool core = fin && b[i] >= p.f1;
		if (p.ip == 1) { o[i] = core ? hv : 0.0 / 0.0; }
		else if (p.ip == 2) { o[i] = core ? 1.0 : 0.0; }
		else { o[i] = (core && hv < p.f0) ? 1.0 : 0.0; }
		return;
	}

	// APPLY: a = height, b = area, c = raster distance (read only off the exact route: from the core when
	// outward, to the non-core set when inward), g = the loop's stripes followed by the falloff LUT at
	// 2 + 5*ip. ip = vertex count; ip2 bit0 exact route, bit1 width from path, bits 2-3 cut/fill, bit4
	// INSIDE. f0 level, f1 feather, f2 path width scale, f3 core threshold, f4 LUT size.
	if (p.mode == GKM_LEVELER_APPLY) {
		float hv = a[i];
		if (isnan(hv) || isinf(hv)) { o[i] = hv; return; }
		float av = b[i];
		float w = 1.0;
		bool isCore = av >= p.f3;
		bool inward = (p.ip2 & 16) != 0;
		if (inward && !isCore) {
			w = av;
			if (w <= 0.0) { o[i] = hv; return; }
		} else if (inward || !isCore) {
			int gn = p.ip;
			bool exact = (p.ip2 & 1) != 0;
			bool useW = (p.ip2 & 2) != 0;
			float d = c[i];
			float fw = p.f1;
			if ((exact || useW) && gn >= 2) {
				float qx = p.ox + (float(ix) + 0.5) * p.dx;
				float qz = p.oz + (float(iz) + 0.5) * p.dz;
				float best = 1.0e30;
				int bseg = 0;
				float bf = 0.0;
				for (int si = 0; si < gn - 1; si++) {
					float ax = g[2 + 2 * si];
					float az = g[3 + 2 * si];
					float abx = g[4 + 2 * si] - ax;
					float abz = g[5 + 2 * si] - az;
					float len2 = abx * abx + abz * abz;
					float f = (len2 <= 0.0) ? 0.0 : clamp(((qx - ax) * abx + (qz - az) * abz) / len2, 0.0, 1.0);
					float ddx = qx - (ax + abx * f);
					float ddz = qz - (az + abz * f);
					float dd = sqrt(ddx * ddx + ddz * ddz);
					if (dd < best) { best = dd; bseg = si; bf = f; } // strictly less: the first segment wins a tie
				}
				if (exact) { d = best; }
				if (useW) {
					int GC0 = 2 + 3 * gn;
					float sarc = g[GC0 + bseg] + (g[GC0 + bseg + 1] - g[GC0 + bseg]) * bf;
					fw = p.f2 * pathHalfWidth(gn, 2 + 2 * gn, GC0, sarc);
				}
			}
			if (inward) {
				// The grid border is an edge: the cell one past it, centre to centre.
				d = min(d, min(min(float(ix + 1) * p.dx, float(p.gw - ix) * p.dx),
						min(float(iz + 1) * p.dz, float(p.gh - iz) * p.dz)));
			}
			if (fw > 0.0 && d < fw) {
				int nl = int(p.f4);
				int L0 = 2 + 5 * gn;
				float fl = clamp(inward ? 1.0 - d / fw : d / fw, 0.0, 1.0) * float(nl - 1);
				int i0 = int(fl);
				float lv = (i0 >= nl - 1) ? g[L0 + nl - 1] : mix(g[L0 + i0], g[L0 + i0 + 1], fl - float(i0));
				w = inward ? lv : max(av, lv);
			} else {
				w = inward ? 1.0 : av;
			}
			if (w <= 0.0) { o[i] = hv; return; }
		}
		float target = hv + (p.f0 - hv) * w;
		int cf = (p.ip2 >> 2) & 3;
		if (cf == 1) { target = min(hv, target); }
		else if (cf == 2) { target = max(hv, target); }
		o[i] = target;
		return;
	}

	// ---- CURVE (spec Phase 2a) -------------------------------------------------------------------------
	// a = the input, c = the LUT (ip entries, >= 2). f0 input_min, f1 input_max, f2 output_min, f3 output_max,
	// f4 amount. src/pasture_3d_math_ops.cpp curve_grid, in float32. An absent LUT and a zero amount never
	// reach here: the host plans a COPY for both, as the CPU kernel returns its input.
	if (p.mode == GKM_CURVE) {
		float x = a[i];
		if (isnan(x)) { o[i] = x; return; }
		float span = p.f1 - p.f0;
		float u = (abs(span) > 1.0e-9) ? clamp((x - p.f0) / span, 0.0, 1.0) : 0.0;
		float r = p.f2 + p3d_lut(p.ip, u) * (p.f3 - p.f2);
		o[i] = x + (r - x) * p.f4;
		return;
	}

	// ---- STRATA (spec Phase 2b) ------------------------------------------------------------------------
	// a = the input, b = [raw break noise in [-1, 1] | outcrop factor | mask_low, mask_high], c = the
	// terrace profile LUT (ip entries; fewer than 2 = the built-in profile). f0 band height (floored at
	// 1 mm on the host), f1 the profile gamma, f2 amount, f3 dip, f4 / f5 cos / sin of the dip direction,
	// f6 break_amount, f7 hardness variation, ip2 the StrataFlags (bit 0 SMOOTH, bit 1 elevation mask), f8 octaves, f9
	// lacunarity. Octave k bands octave k-1's output at f0 / f9^k with the break wander shrunk to match.
	// src/pasture_3d_strata.h strata_profile, in float32. A zero amount is a host-side COPY.
	if (p.mode == GKM_STRATA) {
		float x = a[i];
		if (isnan(x)) { o[i] = x; return; }
		float wx = p.ox + (float(ix) + 0.5) * p.dx;
		float wz = p.oz + (float(iz) + 0.5) * p.dz;
		float nv = b[i];
		float dip_tilt = p.f3 * (wx * p.f4 + wz * p.f5) * 0.01;
		float g = clamp(pow(p.f1, 1.0 + p.f7 * nv), 0.05, 10.0);
		float val = x;
		float scale = 1.0;
		int octaves = int(p.f8 + 0.5);
		for (int k = 0; k < octaves; k++) {
			float bh = p.f0 / scale;
			float tilt = dip_tilt + nv * p.f6 / scale;
			float t = (val + tilt) / bh;
			float q = floor(t);
			float fr = t - q;
			float pv;
			if (p.ip >= 2) {
				pv = p3d_lut(p.ip, fr);
			} else {
				float u = clamp(fr, 0.0, 1.0);
				if ((p.ip2 & 1) != 0) {
					pv = pow(u, g) * (1.0 - exp(-(50.0 / g) * u));
				} else if (abs(g - 1.0) < 1.0e-3) {
					pv = u;
				} else {
					float ka = pow(1.0 / g, 1.0 / (g - 1.0));
					float kb = pow(g, -g / (g - 1.0));
					pv = (u < ka) ? u * kb / ka : kb + (1.0 - kb) * (u - ka) / (1.0 - ka);
				}
			}
			val = (q + pv) * bh - tilt;
			scale *= p.f9;
		}
		// Where the strata show: the elevation window on the input height (ip2 bit 1), then the host-filled
		// outcrop factor. strata_elevation_mask / strata_outcrop in src/pasture_3d_strata.h.
		int n_cells = p.gw * p.gh;
		float amt = p.f2;
		if ((p.ip2 & 2) != 0) {
			float lo = b[2 * n_cells];
			float hi = b[2 * n_cells + 1];
			amt *= (hi <= lo) ? (x >= lo ? 1.0 : 0.0) : clamp((x - lo) / (hi - lo), 0.0, 1.0);
		}
		amt *= b[n_cells + i];
		o[i] = x + (val - x) * amt;
		return;
	}

	// ---- GRADIENT (spec §4) ----------------------------------------------------------------------------
	// a = warp (zero buffer when unwired), c = the CURVE LUT (ip entries; < 2 = LINEAR). The world frame is
	// placed on the host in double: f0 / f1 origin, f2 / f3 unit direction, f4 L. f5 / f6 height min / max,
	// f7 hardness (clamped), f8 warp scale (distance_noise, / L for ANGULAR). ip2: bits 0-3 shape, 4-7
	// profile, 8-9 repeat, bit 12 invert, bit 13 HEIGHT. src/pasture_3d_math_ops.cpp gradient_grid.
	if (p.mode == GKM_GRADIENT) {
		float wx = p.ox + (float(ix) + 0.5) * p.dx;
		float wz = p.oz + (float(iz) + 0.5) * p.dz;
		int sh = p.ip2 & 15;
		int prof = (p.ip2 >> 4) & 15;
		int metric = 0;
		if (sh == 0) { metric = 4; } else if (sh == 1) { metric = 5; } else if (sh == 4) { metric = 1; }
		else if (sh == 5) { metric = 6; } else if (sh == 6) { metric = 7; }
		float d = p3d_distance_metric(metric, wx, wz, p.f0, p.f1, p.f2, p.f3);
		float wv = a[i];
		if (!isnan(wv) && !isinf(wv)) { d += p.f8 * wv; }
		float t;
		if (sh <= 1 || sh == 3) { t = d / p.f4; }
		else if (sh == 6) { t = d / 6.283185307179586; }
		else { t = 1.0 - d / p.f4; }
		t = p3d_repeat((p.ip2 >> 8) & 3, t);
		if (sh == 3) { t = sqrt(max(0.0, 1.0 - t * t)); }
		if (prof == 1) { t = t * t * (3.0 - 2.0 * t); }
		else if (prof == 2) { t = t * t; }
		else if (prof == 3) { t = 1.0 - (1.0 - t) * (1.0 - t); }
		else if (prof == 4) { t = pow(max(t, 0.0), p.f7); }
		else if (prof == 5 && p.ip >= 2) { t = p3d_lut(p.ip, t); }
		if ((p.ip2 & 4096) != 0) { t = 1.0 - t; }
		o[i] = ((p.ip2 & 8192) != 0) ? p.f5 + (p.f6 - p.f5) * t : t;
		return;
	}

	// ---- VALUE RAMP (spec §6) --------------------------------------------------------------------------
	// a = in, c = stops (ip of them; 0 = no gradient, output t). f0 / f1 input window, f2 / f3 height min /
	// max, f4 amount. ip2: bits 0-1 mode, 2-3 colour space, 4-7 channel, 8-9 repeat, bit 10 HEIGHT.
	if (p.mode == GKM_VALUE_RAMP) {
		float x = a[i];
		if (isnan(x)) { o[i] = x; return; }
		float span = p.f1 - p.f0;
		float t = abs(span) > 1.0e-9 ? (x - p.f0) / span : 0.0;
		t = p3d_repeat((p.ip2 >> 8) & 3, t);
		float v = t;
		if (p.ip > 0) {
			vec4 k = p3d_ramp_sample(p.ip, p.ip2 & 3, (p.ip2 >> 2) & 3, t);
			int ch = (p.ip2 >> 4) & 15;
			if (ch == 1) { v = 0.2126 * k.r + 0.7152 * k.g + 0.0722 * k.b; }
			else if (ch == 2) { v = k.r; } else if (ch == 3) { v = k.g; } else if (ch == 4) { v = k.b; }
			else if (ch == 5) { v = k.a; } else { v = (k.r + k.g + k.b) / 3.0; }
		}
		v = t + p.f4 * (v - t);
		o[i] = ((p.ip2 & 1024) != 0) ? p.f2 + (p.f3 - p.f2) * v : clamp(v, 0.0, 1.0);
		return;
	}
}
)";

static const char *GRAPH_HYDRAULIC_GLSL =
#include "shaders/graph_solver_hydraulic.glsl"
;

static const char *GRAPH_GEO_GLSL =
#include "shaders/graph_geo_primitives.glsl"
;

Pasture3DGraphGPU::~Pasture3DGraphGPU() {
	if (_rd) {
		if (_pipeline.is_valid()) {
			_rd->free_rid(_pipeline);
		}
		if (_shader.is_valid()) {
			_rd->free_rid(_shader);
		}
		if (_pipeline_hydraulic.is_valid()) {
			_rd->free_rid(_pipeline_hydraulic);
		}
		if (_shader_hydraulic.is_valid()) {
			_rd->free_rid(_shader_hydraulic);
		}
		if (_pipeline_geo.is_valid()) {
			_rd->free_rid(_pipeline_geo);
		}
		if (_shader_geo.is_valid()) {
			_rd->free_rid(_shader_geo);
		}
		memdelete(_rd);
		_rd = nullptr;
	}
}

bool Pasture3DGraphGPU::_ensure_init() {
	if (!Thread::is_main_thread()) {
		return false;
	}
	if (_rd && _pipeline.is_valid()) {
		return true;
	}
	if (_init_failed) {
		return false;
	}
	RenderingServer *rs = RenderingServer::get_singleton();
	if (!rs) {
		_init_failed = true;
		return false;
	}
	if (!_rd) {
		_rd = rs->create_local_rendering_device();
		if (!_rd) {
			UtilityFunctions::push_warning("Graph GPU: no local RenderingDevice; falling back to the CPU evaluator.");
			_init_failed = true;
			return false;
		}
	}
	const String defines = _graph_kernel_defines();
	if (defines.is_empty()) {
		// Two modes share an id. _graph_kernel_defines() has already said which; building the shader anyway
		// would reproduce the exact class of bug this check exists to catch.
		memdelete(_rd);
		_rd = nullptr;
		_init_failed = true;
		return false;
	}
	Ref<RDShaderSource> src;
	src.instantiate();
	src->set_stage_source(RenderingDevice::SHADER_STAGE_COMPUTE, defines + String(GRAPH_GRID_GLSL) + String(GRAPH_GRID_GLSL_1B) + String(GRAPH_GRID_GLSL_2) + String(GRAPH_GRID_GLSL_3) + String(GRAPH_GRID_GLSL_4));
	Ref<RDShaderSPIRV> spirv = _rd->shader_compile_spirv_from_source(src);
	if (spirv.is_null() || !spirv->get_stage_compile_error(RenderingDevice::SHADER_STAGE_COMPUTE).is_empty()) {
		// The compile log goes into the warning. Without it a shader typo is indistinguishable from "no
		// RenderingDevice", and the gate reports NO-SIGNAL for what is actually a broken kernel.
		UtilityFunctions::push_warning(String("Graph GPU: compute shader compile failed; falling back to "
				"the CPU evaluator. ") + (spirv.is_null()
						? String("(no SPIR-V returned)")
						: spirv->get_stage_compile_error(RenderingDevice::SHADER_STAGE_COMPUTE)));
		memdelete(_rd);
		_rd = nullptr;
		_init_failed = true;
		return false;
	}
	_shader = _rd->shader_create_from_spirv(spirv);
	if (!_shader.is_valid()) {
		memdelete(_rd);
		_rd = nullptr;
		_init_failed = true;
		return false;
	}
	_pipeline = _rd->compute_pipeline_create(_shader);
	if (!_pipeline.is_valid()) {
		_rd->free_rid(_shader);
		memdelete(_rd);
		_rd = nullptr;
		_init_failed = true;
		return false;
	}
	return true;
}

bool Pasture3DGraphGPU::_ensure_init_hydraulic() {
	if (!Thread::is_main_thread()) {
		return false;
	}
	if (_rd && _pipeline_hydraulic.is_valid()) {
		return true;
	}
	if (_init_hydraulic_failed) {
		return false;
	}
	if (!_ensure_init()) {
		_init_hydraulic_failed = true;
		return false;
	}

	Ref<RDShaderSource> src;
	src.instantiate();
	src->set_stage_source(RenderingDevice::SHADER_STAGE_COMPUTE, String(GRAPH_HYDRAULIC_GLSL));
	Ref<RDShaderSPIRV> spirv = _rd->shader_compile_spirv_from_source(src);
	if (spirv.is_null() || !spirv->get_stage_compile_error(RenderingDevice::SHADER_STAGE_COMPUTE).is_empty()) {
		UtilityFunctions::push_warning("Graph GPU: hydraulic compute shader compile failed; falling back to the CPU evaluator.");
		_init_hydraulic_failed = true;
		return false;
	}
	_shader_hydraulic = _rd->shader_create_from_spirv(spirv);
	if (!_shader_hydraulic.is_valid()) {
		_init_hydraulic_failed = true;
		return false;
	}
	_pipeline_hydraulic = _rd->compute_pipeline_create(_shader_hydraulic);
	if (!_pipeline_hydraulic.is_valid()) {
		_rd->free_rid(_shader_hydraulic);
		_init_hydraulic_failed = true;
		return false;
	}
	return true;
}

bool Pasture3DGraphGPU::_ensure_init_geo() {
	if (!Thread::is_main_thread()) {
		return false;
	}
	if (_rd && _pipeline_geo.is_valid()) {
		return true;
	}
	if (_init_geo_failed) {
		return false;
	}
	if (!_ensure_init()) {
		_init_geo_failed = true;
		return false;
	}

	Ref<RDShaderSource> src;
	src.instantiate();
	src->set_stage_source(RenderingDevice::SHADER_STAGE_COMPUTE, String(GRAPH_GEO_GLSL));
	Ref<RDShaderSPIRV> spirv = _rd->shader_compile_spirv_from_source(src);
	if (spirv.is_null() || !spirv->get_stage_compile_error(RenderingDevice::SHADER_STAGE_COMPUTE).is_empty()) {
		UtilityFunctions::push_warning("Graph GPU: geo-primitives compute shader compile failed; falling back to the CPU solver.");
		_init_geo_failed = true;
		return false;
	}
	_shader_geo = _rd->shader_create_from_spirv(spirv);
	if (!_shader_geo.is_valid()) {
		_init_geo_failed = true;
		return false;
	}
	_pipeline_geo = _rd->compute_pipeline_create(_shader_geo);
	if (!_pipeline_geo.is_valid()) {
		_rd->free_rid(_shader_geo);
		_init_geo_failed = true;
		return false;
	}
	return true;
}

bool Pasture3DGraphGPU::available() {
	return _ensure_init();
}

namespace {
struct GraphDispatch {
	RID out;
	RID a;
	RID b;
	RID c;
	int mode = 0;
	int ip = 0;
	// Op-specific scalars, mirroring the shader's push-constant block. All zero for COPY/BLEND/SMOOTH.
	float f0 = 0, f1 = 0, f2 = 0, f3 = 0, f4 = 0, f5 = 0, f6 = 0, f7 = 0;
	int ip2 = 0; // GAVORONOISE: the seed. See the push-constant block.
	float f8 = 0, f9 = 0, f10 = 0;
	// The geometry SSBO this dispatch reads, or invalid for the dispatches that read none (all of them
	// but the two path modes). Bound at binding 4 either way.
	RID geo;
};
} // namespace

bool Pasture3DGraphGPU::eval_grid(const godot::GraphProgram &p_prog, int p_gw, int p_gh, const Rect2 &p_rect,
		const PackedFloat32Array &p_input, PackedFloat32Array &r_out) {
	if (!_ensure_init()) {
		return false;
	}
	if (p_prog.is_empty() || p_gw < 1 || p_gh < 1) {
		return false;
	}
	// The shader's path query brute-forces every uploaded segment with no dead flag, so a multi-part
	// PATH would read as one joined line. Decline; the caller's CPU route handles parts.
	if (p_prog.has_parts) {
		return false;
	}
	const int n = p_gw * p_gh;
	const int bytes = n * (int)sizeof(float);
	const bool have_input = p_input.size() == n;

	std::vector<RID> to_free;
	auto free_bufs = [&]() {
		for (RID rid : to_free) {
			if (rid.is_valid()) {
				_rd->free_rid(rid);
			}
		}
	};
	auto fail = [&]() -> bool {
		free_bufs();
		return false;
	};
	auto buf_from = [&](const void *p_data) -> RID {
		PackedByteArray pb;
		pb.resize(bytes);
		std::memcpy(pb.ptrw(), p_data, bytes);
		RID b = _rd->storage_buffer_create(bytes, pb);
		if (b.is_valid()) {
			to_free.push_back(b);
		}
		return b;
	};
	auto empty_buf = [&]() -> RID {
		PackedByteArray pb;
		pb.resize(bytes);
		RID b = _rd->storage_buffer_create(bytes, pb);
		if (b.is_valid()) {
			to_free.push_back(b);
		}
		return b;
	};

	const RID zero_buf = empty_buf();
	if (!zero_buf.is_valid()) {
		return fail();
	}

	// ---- CHANNELS ARE NOT IMPLEMENTED HERE, SO A GRAPH THAT USES THEM MUST REFUSE ----
	//
	// The plan below holds ONE buffer per slot. P2b gave the CPU evaluator per-slot channels, and this
	// path silently gained the ability to be handed such a program and serve channel 0 for every port —
	// an eroded height where a flow field was asked for, plausible and wrong. Refusing costs the graph
	// its GPU pass; answering costs a terrain nobody can explain (spec §6.1).
	{
		const PackedInt32Array *ports[4] = { &p_prog.in0_port, &p_prog.in1_port, &p_prog.in2_port,
			&p_prog.in3_port };
		const PackedInt32Array *srcs[4] = { &p_prog.in0, &p_prog.in1, &p_prog.in2, &p_prog.in3 };
		const PackedInt32Array *pmaps[4] = { &p_prog.pmap0, &p_prog.pmap1, &p_prog.pmap2, &p_prog.pmap3 };
		// The one exception: a Measure's channel 1 read as a SCALAR. It is a single number this plan holds
		// on the host (measure_b below), so serving it needs no second buffer. Read as a grid it would, and
		// still refuses.
		auto measure_scalar = [&](int p_src, int p_chan) -> bool {
			return p_src >= 0 && p_src < p_prog.count && p_prog.ops[p_src] == GRAPH_OP_MEASURE && p_chan == 1;
		};
		for (int k = 0; k < 4; k++) {
			if (ports[k]->size() != p_prog.count || srcs[k]->size() != p_prog.count) {
				continue;
			}
			for (int s = 0; s < p_prog.count; s++) {
				const int src = (*srcs[k])[s];
				const int port = (*ports[k])[s];
				if (src >= 0 && port > 0) {
					const bool as_scalar = pmaps[k]->size() == p_prog.count && (*pmaps[k])[s] >= 0;
					if (!(as_scalar && measure_scalar(src, port))) {
						return fail();
					}
				}
			}
		}
		if (p_prog.pdrv_chan.size() == p_prog.pdrv_node.size()) {
			for (int k = 0; k < p_prog.pdrv_chan.size(); k++) {
				if (p_prog.pdrv_chan[k] > 0 && !measure_scalar(p_prog.pdrv_src[k], p_prog.pdrv_chan[k])) {
					return fail();
				}
			}
		}
		// A grid operand past in3 reading a secondary channel: the same one-buffer-per-slot limit.
		if (p_prog.in_aux_port.size() == p_prog.count) {
			for (int s = 0; s < p_prog.count; s++) {
				if (p_prog.in_aux_port[s] > 0) {
					return fail();
				}
			}
		}
	}

	// A one-float buffer for every dispatch that reads no geometry. Bound rather than skipped: an
	// unbound binding is a validation error.
	RID geo_zero;
	{
		PackedByteArray pb;
		pb.resize(4);
		geo_zero = _rd->storage_buffer_create(4, pb);
		if (!geo_zero.is_valid()) {
			return fail();
		}
		to_free.push_back(geo_zero);
	}

	// The geometry table, uploaded ONCE per entry and shared by every dispatch naming it — the same
	// fanout property the CPU side has, for the same reason: nothing here transforms a path.
	//
	// The layout flattens Pasture3DPathGeom's already-built ring, so the closing edge of a closed path is
	// already a segment and no shader has to remember that a path can be closed. The two CPU shortcuts
	// (an empty width array meaning 1.0, a single width meaning constant) are expanded here into a full
	// per-vertex array so the shader has one case rather than three.
	std::vector<RID> geo_buf(p_prog.geom.size());
	// The flat layout, separate from the upload so the Leveler can append its LUT to a copy of it -- every
	// binding is taken, and a second copy of this layout written out by hand would drift from this one.
	auto geo_flat = [&](const Pasture3DPathGeom &pg) -> std::vector<float> {
		const int gn = (int)pg.px.size();
		// FIVE stripes since S3b: x/z pairs, half-width, cumulative arc length, drawn height.
		std::vector<float> flat((size_t)(2 + 5 * std::max(gn, 1)), 0.f);
		flat[0] = (float)gn;
		flat[1] = pg.closed ? 1.f : 0.f;
		// A path with no drawn heights uploads a stripe of NaN rather than being omitted or zeroed. NaN is
		// "no data" in a HEIGHT grid (PASTURE3D_NODE_VOCABULARY.md §1) and the shader tests for it exactly
		// as the CPU tests `height_at`'s NaN; a zero stripe would read as sea level and drag a ridge drawn
		// at 400 m down to the water.
		const float nan_v = std::numeric_limits<float>::quiet_NaN();
		const bool has_h = !pg.height.empty();
		for (int v = 0; v < gn; v++) {
			flat[(size_t)(2 + 2 * v)] = pg.px[(size_t)v];
			flat[(size_t)(3 + 2 * v)] = pg.pz[(size_t)v];
			const double w = pg.width.empty() ? 1.0
											  : (pg.width.size() == 1 ? pg.width[0]
																	  : pg.width[(size_t)std::min(v, (int)pg.width.size() - 1)]);
			flat[(size_t)(2 + 2 * gn + v)] = (float)w;
			flat[(size_t)(2 + 3 * gn + v)] = (float)(v < (int)pg.cum.size() ? pg.cum[(size_t)v] : 0.0);
			// Clamped to the last entry for the ring-closing vertex, which `path_close_ring` appends
			// without extending the height array -- and whose height IS the first vertex's, because a
			// closed ring's last point is its first. The same clamp `lerp_vertex` makes on the CPU.
			flat[(size_t)(2 + 4 * gn + v)] = has_h
					? pg.height[(size_t)std::min(v, (int)pg.height.size() - 1)]
					: nan_v;
		}
		return flat;
	};
	auto upload_floats = [&](const std::vector<float> &p_flat) -> RID {
		const int fb = (int)(p_flat.size() * sizeof(float));
		PackedByteArray pb;
		pb.resize(fb);
		std::memcpy(pb.ptrw(), p_flat.data(), (size_t)fb);
		RID b = _rd->storage_buffer_create(fb, pb);
		if (b.is_valid()) {
			to_free.push_back(b);
		}
		return b;
	};
	// THE LUT BINDING (spec Phase 2a): a slot's lowered `lut`, uploaded for that node alone and bound at `c`.
	// Per node rather than shared, because two nodes in one graph legitimately carry different tables.
	// Returns the zero buffer for an empty table and an invalid RID when the upload fails.
	auto lut_buf_of = [&](int p_slot) -> RID {
		const PackedFloat32Array &l = p_prog.luts[(size_t)p_slot];
		if (l.size() == 0) {
			return zero_buf;
		}
		return upload_floats(std::vector<float>(l.ptr(), l.ptr() + l.size()));
	};
	auto geo_of = [&](int p_slot) -> RID {
		if (p_prog.in_g.size() != p_prog.count) {
			return RID();
		}
		const int gi = p_prog.in_g[p_slot];
		if (gi < 0 || gi >= (int)p_prog.geom.size()) {
			return RID();
		}
		if (geo_buf[(size_t)gi].is_valid()) {
			return geo_buf[(size_t)gi];
		}
		const std::vector<float> flat = geo_flat(p_prog.geom[(size_t)gi].geom);
		const int gb = (int)(flat.size() * sizeof(float));
		PackedByteArray pb;
		pb.resize(gb);
		std::memcpy(pb.ptrw(), flat.data(), (size_t)gb);
		RID b = _rd->storage_buffer_create(gb, pb);
		if (b.is_valid()) {
			to_free.push_back(b);
			geo_buf[(size_t)gi] = b;
		}
		return b;
	};

	const int32_t *ops = p_prog.ops.ptr();
	const int32_t *in0 = p_prog.in0.ptr();
	const int32_t *in1 = p_prog.in1.ptr();
	// The mask port. Nullptr on a program compiled before in2 existed, which reads as "no mask wired"
	// — the same answer that program got before, rather than an out-of-bounds read.
	const int32_t *in2 = p_prog.in2.size() == p_prog.count ? p_prog.in2.ptr() : nullptr;
	const int32_t *in3 = p_prog.in3.size() == p_prog.count ? p_prog.in3.ptr() : nullptr;
	const int32_t *aux_port = p_prog.aux_port.size() == p_prog.count ? p_prog.aux_port.ptr() : nullptr;
	// This slot's secondary GRID operand (mask / noise / per-cell weight), read from the port the NODE
	// declares rather than from a hardcoded `in1`. Six ops used to take it from in1, which is a SCALAR
	// port on five of them -- so a Const driving Contrast's amount was bound as a per-cell mask while the
	// real mask on port 2 went unread. -1 means the op has no secondary grid, or the wire is absent.
	auto aux_src = [&](int p_slot) -> int {
		if (aux_port == nullptr) {
			return -1;
		}
		const int port = aux_port[p_slot];
		if (port >= 4) {
			return p_prog.in_aux.size() == p_prog.count ? (int)p_prog.in_aux[p_slot] : -1;
		}
		if (port < 1) {
			return -1;
		}
		const int32_t *srcs[4] = { in0, in1, in2, in3 };
		const int32_t *arr = srcs[port];
		return (arr != nullptr && arr[p_slot] >= 0) ? (int)arr[p_slot] : -1;
	};

	std::vector<RID> slot_buf(p_prog.count);
	std::vector<GraphDispatch> plan;

	// The separable box mean, as a two-dispatch sub-plan. Shared by SmoothFill and RecastCliff so the
	// blur they measure against is the same blur, produced the same way.
	auto blur_plan = [&](RID p_src, double p_radius_m) -> RID {
		const double bdx = (double)p_rect.size.x / (double)std::max(p_gw, 1);
		const double bdz = (double)p_rect.size.y / (double)std::max(p_gh, 1);
		const int bwx = (bdx > 0.0) ? (int)std::lround(p_radius_m / bdx) : 0;
		const int bwz = (bdz > 0.0) ? (int)std::lround(p_radius_m / bdz) : 0;
		if (bwx <= 0 && bwz <= 0) {
			return p_src;
		}
		const RID mid = empty_buf();
		GraphDispatch h{ mid, p_src, zero_buf, zero_buf, GKM_BLUR_H, 0 };
		h.f0 = (float)bwx;
		h.f1 = (float)bwz;
		plan.push_back(h);
		const RID out = empty_buf();
		GraphDispatch v{ out, mid, zero_buf, zero_buf, GKM_BLUR_V, 0 };
		v.f0 = (float)bwx;
		v.f1 = (float)bwz;
		plan.push_back(v);
		return out;
	};

	// ---- EXECUTING THE PLAN IN PIECES --------------------------------------------------------------
	//
	// The plan used to be built whole and then run whole. It cannot be any more: a DRIVEN parameter is
	// cell 0 of another slot's grid, and that grid does not exist until the dispatches producing it have
	// run. Slots are built in topological order, so everything a driven parameter can read is already in
	// `plan` by the time it is needed -- run what has been built, sync, read the one float, keep building.
	//
	// The cost is one submit/sync per driven-parameter slot, and only for graphs that use them. A graph
	// with no driven parameters runs exactly one list, as before.
	const int gx = (p_gw + 7) / 8;
	const int gy = (p_gh + 7) / 8;
	size_t executed = 0;
	auto run_pending = [&]() -> bool {
		if (executed >= plan.size()) {
			return true;
		}
		std::vector<RID> sets;
		sets.reserve(plan.size() - executed);
		for (size_t k = executed; k < plan.size(); k++) {
			const GraphDispatch &d = plan[k];
			Ref<RDUniform> uo;
			uo.instantiate();
			uo->set_uniform_type(RenderingDevice::UNIFORM_TYPE_STORAGE_BUFFER);
			uo->set_binding(0);
			uo->add_id(d.out);
			Ref<RDUniform> ua;
			ua.instantiate();
			ua->set_uniform_type(RenderingDevice::UNIFORM_TYPE_STORAGE_BUFFER);
			ua->set_binding(1);
			ua->add_id(d.a);
			Ref<RDUniform> ub;
			ub.instantiate();
			ub->set_uniform_type(RenderingDevice::UNIFORM_TYPE_STORAGE_BUFFER);
			ub->set_binding(2);
			ub->add_id(d.b);
			Ref<RDUniform> uc;
			uc.instantiate();
			uc->set_uniform_type(RenderingDevice::UNIFORM_TYPE_STORAGE_BUFFER);
			uc->set_binding(3);
			// Every dispatch binds all four buffers whether or not its mode reads them -- an unbound
			// binding is a validation error, not an optional slot.
			uc->add_id(d.c.is_valid() ? d.c : d.b);
			Ref<RDUniform> ug;
			ug.instantiate();
			ug->set_uniform_type(RenderingDevice::UNIFORM_TYPE_STORAGE_BUFFER);
			ug->set_binding(4);
			ug->add_id(d.geo.is_valid() ? d.geo : geo_zero);
			TypedArray<RDUniform> us;
			us.push_back(uo);
			us.push_back(ua);
			us.push_back(ub);
			us.push_back(uc);
			us.push_back(ug);
			const RID set = _rd->uniform_set_create(us, _shader, 0);
			if (!set.is_valid()) {
				for (RID s2 : sets) {
					_rd->free_rid(s2);
				}
				return false;
			}
			sets.push_back(set);
		}

		const int64_t cl = _rd->compute_list_begin();
		_rd->compute_list_bind_compute_pipeline(cl, _pipeline);
		for (size_t k = executed; k < plan.size(); k++) {
			// 16 bytes of ints + 8 op scalars + the 4 world-mapping floats + ip2 and its padding = 80
			// bytes. The mapping is computed here, once, from the same expressions as
			// Pasture3DTerrainGraph.cell_to_world (dx divides by gw, NOT gw-1) rather than being
			// re-derived inside the shader.
			PackedByteArray push;
			push.resize(80);
			push.encode_s32(0, plan[k].mode);
			push.encode_s32(4, p_gw);
			push.encode_s32(8, p_gh);
			push.encode_s32(12, plan[k].ip);
			push.encode_float(16, plan[k].f0);
			push.encode_float(20, plan[k].f1);
			push.encode_float(24, plan[k].f2);
			push.encode_float(28, plan[k].f3);
			push.encode_float(32, plan[k].f4);
			push.encode_float(36, plan[k].f5);
			push.encode_float(40, plan[k].f6);
			push.encode_float(44, plan[k].f7);
			push.encode_float(48, (float)p_rect.position.x);
			push.encode_float(52, (float)p_rect.position.y);
			push.encode_float(56, (float)((double)p_rect.size.x / (double)std::max(p_gw, 1)));
			push.encode_float(60, (float)((double)p_rect.size.y / (double)std::max(p_gh, 1)));
			push.encode_s32(64, plan[k].ip2);
			push.encode_float(68, plan[k].f8);
			push.encode_float(72, plan[k].f9);
			push.encode_float(76, plan[k].f10);
			_rd->compute_list_bind_uniform_set(cl, sets[k - executed], 0);
			_rd->compute_list_set_push_constant(cl, push, push.size());
			_rd->compute_list_dispatch(cl, gx, gy, 1);
			if (k + 1 < plan.size()) {
				_rd->compute_list_add_barrier(cl);
			}
		}
		_rd->compute_list_end();
		_rd->submit();
		_rd->sync();
		for (RID s2 : sets) {
			_rd->free_rid(s2);
		}
		executed = plan.size();
		return true;
	};

	// This slot's sixteen parameters, with every driven parameter applied -- resolved through the SAME
	// walk the CPU evaluator uses (graph_resolve_op_params), so the two cannot disagree about which
	// parameter a wire overrides. Every case below reads P[]/PH[] and never p_prog.params*[s].
	float P[16];
	bool PH[16];
	bool param_fetch_failed = false;
	// Each Measure slot's channel 1, kept on the host: the guard above lets it be read only as a scalar.
	std::vector<float> measure_b((size_t)p_prog.count, 0.f);
	auto resolve_params = [&](int p_slot) {
		param_fetch_failed = false;
		graph_resolve_op_params(p_prog, p_slot, P, PH, [&](int p_src, int p_chan, float &r_value) -> bool {
			if (p_chan == 1 && p_src >= 0 && p_src < p_prog.count && p_prog.ops[p_src] == GRAPH_OP_MEASURE) {
				r_value = measure_b[(size_t)p_src];
				return true;
			}
			// Channels above 0 are already refused for this whole evaluator by the guard near the top of
			// eval_grid, so a non-zero channel here means the guard has been weakened and the plan holds
			// one buffer per slot regardless. Fail the fetch rather than serve channel 0's value.
			if (p_chan != 0 || p_src < 0 || p_src >= (int)slot_buf.size() || !slot_buf[p_src].is_valid()) {
				return false;
			}
			if (!run_pending()) {
				param_fetch_failed = true;
				return false;
			}
			const PackedByteArray bytes_out = _rd->buffer_get_data(slot_buf[p_src], 0, (uint32_t)sizeof(float));
			if (bytes_out.size() < (int)sizeof(float)) {
				param_fetch_failed = true;
				return false;
			}
			r_value = bytes_out.decode_float(0);
			return true;
		});
	};

	std::vector<float> host((size_t)n);
	for (int s = 0; s < p_prog.count; s++) {
		resolve_params(s);
		if (param_fetch_failed) {
			return fail();
		}
		switch (ops[s]) {
			case GRAPH_OP_INPUT: {
				if (have_input) {
					slot_buf[s] = buf_from(p_input.ptr());
				} else {
					std::fill(host.begin(), host.end(), 0.f);
					slot_buf[s] = buf_from(host.data());
				}
			} break;
			case GRAPH_OP_NOISE: {
				const Ref<FastNoiseLite> &nz = p_prog.noise[s];
				if (nz.is_valid()) {
					const double amp = (double)P[0];
					for (int iz = 0; iz < p_gh; iz++) {
						const int row = iz * p_gw;
						for (int ix = 0; ix < p_gw; ix++) {
							double wx, wz;
							graph_cell_to_world(ix, iz, p_gw, p_gh, p_rect, wx, wz);
							host[row + ix] = (float)(amp * (double)nz->get_noise_2d(wx, wz));
						}
					}
				} else {
					std::fill(host.begin(), host.end(), 0.f);
				}
				slot_buf[s] = buf_from(host.data());
			} break;
			case GRAPH_OP_CONST: {
				std::fill(host.begin(), host.end(), P[0]);
				slot_buf[s] = buf_from(host.data());
			} break;
			case GRAPH_OP_BLEND: {
				const RID out = empty_buf();
				const bool has_mask = in2 != nullptr && in2[s] >= 0;
				GraphDispatch d{ out, in0[s] >= 0 ? slot_buf[in0[s]] : zero_buf,
						in1[s] >= 0 ? slot_buf[in1[s]] : zero_buf,
						has_mask ? slot_buf[in2[s]] : zero_buf, GKM_BLEND, (int)P[0] };
				d.f0 = has_mask ? 1.f : 0.f;
				plan.push_back(d);
				slot_buf[s] = out;
			} break;
			case GRAPH_OP_SMOOTH: {
				const RID src = in0[s] >= 0 ? slot_buf[in0[s]] : zero_buf;
				const int passes = (int)P[0];
				if (passes <= 0) {
					const RID out = empty_buf();
					plan.push_back({ out, src, zero_buf, zero_buf, GKM_COPY, 0 });
					slot_buf[s] = out;
				} else {
					const RID ta = empty_buf();
					const RID tb = empty_buf();
					RID cur = src;
					for (int pass = 0; pass < passes; pass++) {
						plan.push_back({ tb, cur, zero_buf, zero_buf, GKM_SMOOTH_H, 0 });
						plan.push_back({ ta, tb, zero_buf, zero_buf, GKM_SMOOTH_V, 0 });
						cur = ta;
					}
					slot_buf[s] = ta;
				}
			} break;
			case GRAPH_OP_FALLOFF: {
				// Spec §4.2. An unwired noise port binds the zero buffer, which reads as no
				// perturbation — the same defined 0 the CPU kernel uses for a missing grid.
				const RID out = empty_buf();
				GraphDispatch d{ out, in0[s] >= 0 ? slot_buf[in0[s]] : zero_buf,
					aux_src(s) >= 0 ? slot_buf[aux_src(s)] : zero_buf, zero_buf, GKM_FALLOFF, (int)P[0] };
				d.f0 = P[1]; // centre x
				d.f1 = P[2]; // centre z
				d.f2 = P[3]; // radius
				d.f3 = P[4]; // feather
				d.f4 = std::clamp(P[5], 0.0f, 1.0f); // strength
				d.f5 = P[6]; // invert
				d.f6 = P[7]; // distance_noise
				plan.push_back(d);
				slot_buf[s] = out;
			} break;
			case GRAPH_OP_VALUE_RAMP: {
				// Spec §6. A stop table that does not match its count is no table, as in value_ramp_grid.
				const RID src = in0[s] >= 0 ? slot_buf[in0[s]] : zero_buf;
				int stops = std::max((int)P[0], 0);
				if (stops * 5 != (int)p_prog.luts[(size_t)s].size()) {
					stops = 0;
				}
				RID lut_buf = zero_buf;
				if (stops > 0) {
					lut_buf = lut_buf_of(s);
					if (!lut_buf.is_valid()) {
						return fail();
					}
				}
				const RID out = empty_buf();
				GraphDispatch d{ out, src, zero_buf, lut_buf, GKM_VALUE_RAMP, stops };
				const bool follow = P[11] > 0.5f; // Output Range SAME_AS_INPUT
				d.f0 = P[4];
				d.f1 = P[5];
				d.f2 = follow ? P[4] : P[8];
				d.f3 = follow ? P[5] : P[9];
				d.f4 = P[10];
				d.ip2 = (std::clamp((int)P[1], 0, 3)) | (std::clamp((int)P[2], 0, 3) << 2) |
						(std::clamp((int)P[3], 0, 15) << 4) | (std::clamp((int)P[6], 0, 3) << 8) |
						(P[7] > 0.5f ? 1024 : 0);
				plan.push_back(d);
				slot_buf[s] = out;
			} break;
			case GRAPH_OP_GRADIENT: {
				// Spec §4. The frame is placed once, in double, by the CPU kernel's own helper, so the two
				// cannot disagree about where a HOST-space start lands. Only the per-cell arithmetic is float32.
				const GradientFrame fr = gradient_frame(&P[0]);
				const int shape = std::clamp((int)P[0], 0, 6);
				const int profile = std::clamp((int)P[7], 0, 15);
				int lut_n = 0;
				RID lut_buf = zero_buf;
				if (profile == 5 && (int)p_prog.luts[(size_t)s].size() >= 2) {
					lut_n = (int)p_prog.luts[(size_t)s].size();
					lut_buf = lut_buf_of(s);
					if (!lut_buf.is_valid()) {
						return fail();
					}
				}
				const RID out = empty_buf();
				GraphDispatch d{ out, in0[s] >= 0 ? slot_buf[in0[s]] : zero_buf, zero_buf, lut_buf, GKM_GRADIENT, lut_n };
				d.f0 = (float)fr.ax;
				d.f1 = (float)fr.az;
				d.f2 = (float)fr.ux;
				d.f3 = (float)fr.uz;
				d.f4 = (float)fr.len;
				d.f5 = P[5];
				d.f6 = P[6];
				d.f7 = (float)std::clamp((double)P[8], 0.05, 16.0);
				d.f8 = (float)(shape == 6 ? (double)P[12] / fr.len : (double)P[12]);
				d.ip2 = shape | (profile << 4) | ((std::clamp((int)P[9], 0, 3)) << 8) | (P[10] > 0.5f ? 4096 : 0) |
						(P[11] > 0.5f ? 8192 : 0);
				plan.push_back(d);
				slot_buf[s] = out;
			} break;
			case GRAPH_OP_CURVE: {
				// Spec Phase 2a. P is already resolved, so a wired in_min .. amount reaches the push constants.
				// curve_grid returns its input for a table shorter than 2 or a near-zero amount; so does this,
				// as a COPY, so the shader never sees a table it cannot index.
				const RID src = in0[s] >= 0 ? slot_buf[in0[s]] : zero_buf;
				const int lut_n = (int)p_prog.luts[(size_t)s].size();
				const RID out = empty_buf();
				if (lut_n < 2 || std::abs(P[4]) <= 1e-7f) {
					plan.push_back({ out, src, zero_buf, zero_buf, GKM_COPY, 0 });
				} else {
					const RID lut_buf = lut_buf_of(s);
					if (!lut_buf.is_valid()) {
						return fail();
					}
					GraphDispatch d{ out, src, zero_buf, lut_buf, GKM_CURVE, lut_n };
					d.f0 = P[0]; // input_min
					d.f1 = P[1]; // input_max
					const bool follow = P[5] > 0.5f; // Output Range SAME_AS_INPUT
					d.f2 = follow ? P[0] : P[2]; // output_min
					d.f3 = follow ? P[1] : P[3]; // output_max
					d.f4 = P[4]; // amount
					plan.push_back(d);
				}
				slot_buf[s] = out;
			} break;
			case GRAPH_OP_STRATA: {
				// Spec Phase 2b. P: 0 band_height, 1 hardness, 2 amount, 3 dip, 4 dip direction deg,
				// 5 break_amount, 6 break_size, 7 seed, 8 profile mode, 9 hardness variation, 10 octaves, 11 lacunarity. The break noise is
				// FastNoiseLite, which no shader runs, so it is filled here RAW with strata_grid's exact
				// configuration: the kernel scales it by break_amount for the tilt and by the variation for
				// the local gamma, so one field serves both.
				const RID src = in0[s] >= 0 ? slot_buf[in0[s]] : zero_buf;
				const RID out = empty_buf();
				if (std::abs(P[2]) <= 1e-7f) {
					plan.push_back({ out, src, zero_buf, zero_buf, GKM_COPY, 0 });
					slot_buf[s] = out;
					break;
				}
				// b = [n raw break noise | n outcrop factor | mask_low, mask_high]. The noise is FastNoiseLite
				// and the outcrop a Voronoi walk, neither of which a shader runs, and both depend only on
				// position — so both are filled here with strata_grid's exact configuration. Always built,
				// even with no noise: the kernel reads the outcrop half unconditionally.
				const double variation = std::clamp((double)P[9], 0.0, 1.0);
				const double dipdir_h = (double)P[4] * (Math::PI / 180.0);
				const double cos_h = std::cos(dipdir_h);
				const double sin_h = std::sin(dipdir_h);
				std::vector<float> ext((size_t)(2 * n + 2), 0.0f);
				{
					Ref<FastNoiseLite> nz;
					if (P[5] > 0.0f || variation > 0.0) {
						nz.instantiate();
						nz->set_noise_type(FastNoiseLite::TYPE_SIMPLEX_SMOOTH);
						nz->set_fractal_type(FastNoiseLite::FRACTAL_FBM);
						nz->set_fractal_octaves(3);
						nz->set_frequency((real_t)(1.0 / std::max((double)P[6], 0.01)));
						nz->set_seed((int)P[7]);
					}
					for (int iz = 0; iz < p_gh; iz++) {
						const int row = iz * p_gw;
						for (int ix = 0; ix < p_gw; ix++) {
							double wx, wz;
							graph_cell_to_world(ix, iz, p_gw, p_gh, p_rect, wx, wz);
							const double nv = nz.is_valid() ? (double)nz->get_noise_2d((real_t)wx, (real_t)wz) : 0.0;
							ext[(size_t)(row + ix)] = (float)nv;
							ext[(size_t)(n + row + ix)] = (float)strata_outcrop(wx, wz, cos_h, sin_h, nv,
									(double)P[15], std::clamp((double)P[14], 0.0, 1.0), (int)P[7]);
						}
					}
					ext[(size_t)(2 * n)] = P[12];
					ext[(size_t)(2 * n + 1)] = P[13];
				}
				RID brk;
				{
					const int ext_bytes = (2 * n + 2) * (int)sizeof(float);
					PackedByteArray pb;
					pb.resize(ext_bytes);
					std::memcpy(pb.ptrw(), ext.data(), ext_bytes);
					brk = _rd->storage_buffer_create(ext_bytes, pb);
					if (!brk.is_valid()) {
						return fail();
					}
					to_free.push_back(brk);
				}
				const int lut_n = (int)p_prog.luts[(size_t)s].size();
				RID lut_buf = zero_buf;
				if (lut_n >= 2) {
					lut_buf = lut_buf_of(s);
					if (!lut_buf.is_valid()) {
						return fail();
					}
				}
				const double dipdir = (double)P[4] * (Math::PI / 180.0);
				GraphDispatch d{ out, src, brk, lut_buf, GKM_STRATA, lut_n >= 2 ? lut_n : 0 };
				d.f0 = (float)std::max((double)P[0], 0.001);
				d.f1 = (float)strata_hardness_to_gamma((double)P[1]);
				d.f2 = P[2];
				d.f3 = P[3];
				d.f4 = (float)std::cos(dipdir);
				d.f5 = (float)std::sin(dipdir);
				d.f6 = P[5]; // break_amount
				d.f7 = (float)variation;
				d.ip2 = (int)P[8]; // profile mode | StrataFlags
				d.f8 = (float)std::clamp((int)P[10], 1, 8); // octaves
				d.f9 = (float)std::max((double)P[11], 1.0); // lacunarity
				plan.push_back(d);
				slot_buf[s] = out;
			} break;
			case GRAPH_OP_MEASURE: {
				// Reduced on the HOST with the CPU's own measure_field, so the two routes cannot disagree about
				// a percentile's rank or a sum's order. The cost is one sync and one readback per live Measure,
				// which is the price of a statistic no pointwise kernel can see.
				float va = P[4];
				float vb = P[5];
				if (P[3] <= 0.5f) {
					if (!run_pending()) {
						return fail();
					}
					std::vector<float> hv((size_t)n, 0.f);
					if (in0[s] >= 0) {
						const PackedByteArray hb = _rd->buffer_get_data(slot_buf[in0[s]]);
						if (hb.size() < (int64_t)bytes) {
							return fail();
						}
						std::memcpy(hv.data(), hb.ptr(), (size_t)bytes);
					}
					std::vector<float> sv;
					const int sel = aux_src(s);
					if (sel >= 0) {
						const PackedByteArray sb = _rd->buffer_get_data(slot_buf[sel]);
						if (sb.size() < (int64_t)bytes) {
							return fail();
						}
						sv.resize((size_t)n);
						std::memcpy(sv.data(), sb.ptr(), (size_t)bytes);
					}
					const MeasureResult r = measure_field(hv.data(), sv.empty() ? nullptr : sv.data(), n, (int)P[0],
							(double)P[1], (double)P[2]);
					va = (float)r.a;
					vb = (float)r.b;
				}
				std::fill(host.begin(), host.end(), va);
				slot_buf[s] = buf_from(host.data());
				measure_b[(size_t)s] = vb;
			} break;
			case GRAPH_OP_CONTRAST: {
				// Spec §4.3. The node has no mask of its own: the graph's Blend slot applies the standard one.
				const RID src = in0[s] >= 0 ? slot_buf[in0[s]] : zero_buf;
				const bool explicit_window = P[5] > 0.5f;

				// AUTO window (the default): two reduction dispatches ahead of the shaping pass, whose
				// result the shaping pass reads from binding 3. The alternative -- declining the GPU for
				// an auto-windowed Contrast -- would drop the WHOLE graph to the CPU on a default
				// setting, because a bail here is graph-wide.
				RID window = zero_buf;
				if (!explicit_window) {
					const int nwg = ((p_gw + 7) / 8) * ((p_gh + 7) / 8);
					// The partials are 2 floats per workgroup and a workgroup covers 64 cells, so they
					// always fit inside a grid-sized buffer.
					const RID partials = empty_buf();
					window = empty_buf();
					if (!partials.is_valid() || !window.is_valid()) {
						return fail();
					}
					GraphDispatch r1{ partials, src, zero_buf, zero_buf, GKM_MINMAX_PARTIAL, 0 };
					r1.f0 = (float)nwg;
					plan.push_back(r1);
					GraphDispatch r2{ window, partials, zero_buf, zero_buf, GKM_MINMAX_FINAL, 0 };
					r2.f0 = (float)nwg;
					plan.push_back(r2);
				}

				const RID out = empty_buf();
				GraphDispatch d{ out, src, zero_buf, window, GKM_CONTRAST, (int)P[0] };
				d.f0 = std::max(P[1], 0.001f); // amount
				d.f1 = P[2]; // range_min
				d.f2 = P[3]; // range_max
				d.f6 = explicit_window ? 1.0f : 0.0f;
				plan.push_back(d);
				slot_buf[s] = out;
			} break;
			case GRAPH_OP_DISTANCE_TRANSFORM: {
				// Spec §5.1, run as a JFA plan: seed, log2(n) flooding sweeps plus a repair sweep,
				// resolve to metres, then clamp/normalise. Multi-dispatch is already how SMOOTH works,
				// so this needs no new machinery beyond the barriers the plan loop already inserts.
				const RID src = in0[s] >= 0 ? slot_buf[in0[s]] : zero_buf;
				const int units = (int)P[3];
				const double max_d = (double)P[4];

				// A site is a cell index carried in a float, which is exact only to 2^24. Refusing here
				// is the honest failure: past this size the GPU would quietly adopt the wrong seeds.
				if (n > (1 << 24)) {
					return fail();
				}
				// NORMALISED with no Max Distance divides by the field's own maximum, and a maximum is a
				// reduction this single-pass kernel cannot do. Rather than compute a DIFFERENT divisor
				// here and hand back a field that disagrees with the CPU, decline the whole graph — the
				// node already warns that this configuration is content-dependent.
				if (units == 1 && max_d <= 0.0) {
					return fail();
				}

				const int direction = (int)P[1];
				const int metric = (int)P[2];
				const float threshold = P[0];

				int max_step = 1;
				while (max_step < std::max(p_gw, p_gh)) {
					max_step <<= 1;
				}

				// One distance field: seed with `want`, flood, resolve. Returns the resolved buffer.
				auto build_field = [&](float want) -> RID {
					const RID seed_a = empty_buf();
					GraphDispatch sd{ seed_a, src, zero_buf, zero_buf, GKM_DT_SEED, 0 };
					sd.f0 = threshold;
					sd.f1 = want;
					plan.push_back(sd);

					RID cur = seed_a;
					RID other = empty_buf();
					for (int k = max_step / 2; k >= 1; k >>= 1) {
						GraphDispatch jd{ other, cur, zero_buf, zero_buf, GKM_DT_JFA, metric };
						jd.f0 = (float)k;
						plan.push_back(jd);
						std::swap(cur, other);
					}
					// JFA+1: the repair sweep at step 1, matching the CPU kernel and the oracle exactly.
					GraphDispatch jd{ other, cur, zero_buf, zero_buf, GKM_DT_JFA, metric };
					jd.f0 = 1.0f;
					plan.push_back(jd);
					std::swap(cur, other);

					const RID resolved = empty_buf();
					plan.push_back({ resolved, cur, zero_buf, zero_buf, GKM_DT_RESOLVE, metric });
					return resolved;
				};

				RID dist;
				if (direction == 2) { // SIGNED
					// d_out is already 0 inside the mask and d_in is already 0 outside it, so the signed
					// field is just their difference — no inside/outside test needed on either side.
					const RID d_out = build_field(1.0f);
					const RID d_in = build_field(0.0f);
					const RID diff = empty_buf();
					plan.push_back({ diff, d_out, d_in, zero_buf, GKM_BLEND, 1 }); // BLEND subtract
					dist = diff;
				} else {
					dist = build_field(direction == 1 ? 0.0f : 1.0f);
				}

				const RID out = empty_buf();
				GraphDispatch fd{ out, dist, src, zero_buf, GKM_DT_FINALIZE, 0 };
				fd.f0 = (float)std::max(max_d, 0.0);
				fd.f1 = (units == 1 && max_d > 0.0) ? (float)max_d : 1.0f;
				plan.push_back(fd);
				slot_buf[s] = out;
			} break;
			case GRAPH_OP_MASK_FEATHER: {
				// The same JFA plan as the distance transform's SIGNED direction (both fields, seeded on
				// either side of the threshold), then one pointwise ramp. Params unpack through the CPU's
				// own mask_feather_params_from so the two cannot read the block differently.
				const RID src = in0[s] >= 0 ? slot_buf[in0[s]] : zero_buf;
				if (n > (1 << 24)) {
					return fail();
				}
				const MaskFeatherParams mp = mask_feather_params_from(P, 16);
				int max_step = 1;
				while (max_step < std::max(p_gw, p_gh)) {
					max_step <<= 1;
				}
				auto build_field = [&](float want) -> RID {
					const RID seed_a = empty_buf();
					GraphDispatch sd{ seed_a, src, zero_buf, zero_buf, GKM_DT_SEED, 0 };
					sd.f0 = (float)mp.threshold;
					sd.f1 = want;
					plan.push_back(sd);
					RID cur = seed_a;
					RID other = empty_buf();
					for (int k = max_step / 2; k >= 1; k >>= 1) {
						GraphDispatch jd{ other, cur, zero_buf, zero_buf, GKM_DT_JFA, 0 };
						jd.f0 = (float)k;
						plan.push_back(jd);
						std::swap(cur, other);
					}
					GraphDispatch jd{ other, cur, zero_buf, zero_buf, GKM_DT_JFA, 0 };
					jd.f0 = 1.0f;
					plan.push_back(jd);
					std::swap(cur, other);
					const RID resolved = empty_buf();
					plan.push_back({ resolved, cur, zero_buf, zero_buf, GKM_DT_RESOLVE, 0 });
					return resolved;
				};
				const RID d_out = build_field(1.0f);
				const RID d_in = build_field(0.0f);
				const double fdx = (double)p_rect.size.x / (double)std::max(p_gw, 1);
				const double fdz = (double)p_rect.size.y / (double)std::max(p_gh, 1);
				const RID out = empty_buf();
				GraphDispatch fd{ out, d_out, d_in, src, GKM_MASK_FEATHER, mp.side };
				fd.f0 = (float)mp.feather;
				fd.f1 = (float)mp.threshold;
				fd.f2 = (float)(0.5 * std::min(fdx, fdz));
				fd.ip2 = (mp.falloff == MASK_FEATHER_SMOOTH ? 1 : 0) | (mp.invert ? 2 : 0);
				plan.push_back(fd);
				slot_buf[s] = out;
			} break;
			case GRAPH_OP_WATER_MASK: {
				// Channel 0 only, which is pointwise. The shore band is channel 1, and a graph that reads it
				// never gets here: this plan holds one buffer per slot and the guard above refuses any wire
				// off a secondary channel.
				const RID src = in0[s] >= 0 ? slot_buf[in0[s]] : zero_buf;
				const RID out = empty_buf();
				GraphDispatch d{ out, src, zero_buf, zero_buf, GKM_WATER_MASK, 0 };
				d.f0 = P[0]; // depth threshold, metres
				plan.push_back(d);
				slot_buf[s] = out;
			} break;
			case GRAPH_OP_EXPAND_SHRINK: {
				// Spec §5.2. A direct 2D gather per cell rather than the CPU's separable decomposition:
				// the decomposition exists to avoid O(r^2) work on a CPU, and a GPU has the lanes to just
				// do it. Both walk the SAME structuring element — the unit ellipse in cell space — so
				// they agree on shape, which is the part that has to match.
				const RID src = in0[s] >= 0 ? slot_buf[in0[s]] : zero_buf;
				const int mode = (int)P[0];
				const double radius_m = (double)P[1];
				const int kernel = (int)P[2];
				const int iterations = std::clamp((int)P[3], 0, 64);
				const float amount = std::clamp(P[4], 0.0f, 1.0f);

				const double dx = (double)p_rect.size.x / (double)std::max(p_gw, 1);
				const double dz = (double)p_rect.size.y / (double)std::max(p_gh, 1);
				const int wx = (dx > 0.0) ? (int)std::lround(radius_m / dx) : 0;
				const int wz = (dz > 0.0) ? (int)std::lround(radius_m / dz) : 0;

				if (amount <= 0.0f || iterations <= 0 || (wx <= 0 && wz <= 0)) {
					const RID out = empty_buf();
					plan.push_back({ out, src, zero_buf, zero_buf, GKM_COPY, 0 });
					slot_buf[s] = out;
					break;
				}

				const int ip_base = (kernel == 1) ? 1 : 0;
				auto morph = [&](RID in_buf, bool is_max) -> RID {
					const RID out = empty_buf();
					GraphDispatch d{ out, in_buf, zero_buf, zero_buf, GKM_MORPH, ip_base | (is_max ? 2 : 0) };
					d.f0 = (float)wx;
					d.f1 = (float)wz;
					plan.push_back(d);
					return out;
				};

				RID cur = src;
				for (int it = 0; it < iterations; it++) {
					switch (mode) {
						case 1: cur = morph(cur, false); break; // SHRINK
						case 2: cur = morph(morph(cur, false), true); break; // OPEN
						case 3: cur = morph(morph(cur, true), false); break; // CLOSE
						case 4: { // GRADIENT
							const RID hi = morph(cur, true);
							const RID lo = morph(cur, false);
							const RID diff = empty_buf();
							plan.push_back({ diff, hi, lo, zero_buf, GKM_BLEND, 1 }); // BLEND subtract
							cur = diff;
						} break;
						default: cur = morph(cur, true); break; // EXPAND
					}
				}

				const RID out = empty_buf();
				// ExpandShrink has NO mask port -- in / radius / amount, both of the latter scalars. This
				// used to bind in1, the RADIUS grid, as the blend mask. aux_src answers -1 for this op.
				GraphDispatch bd{ out, src, cur, aux_src(s) >= 0 ? slot_buf[aux_src(s)] : zero_buf,
						GKM_MORPH_BLEND, 0 };
				bd.f0 = amount;
				bd.f1 = (aux_src(s) >= 0) ? 1.0f : 0.0f; // is a mask actually wired?
				plan.push_back(bd);
				slot_buf[s] = out;
			} break;
			case GRAPH_OP_RELATIVE_ELEVATION: {
				// Spec §6.1. The local min and max reuse the SAME morphology mode the ExpandShrink gate
				// already pins down, so this node's disc is provably that disc.
				const RID src = in0[s] >= 0 ? slot_buf[in0[s]] : zero_buf;
				const double radius_m = (double)P[0];
				const double dx = (double)p_rect.size.x / (double)std::max(p_gw, 1);
				const double dz = (double)p_rect.size.y / (double)std::max(p_gh, 1);
				const int wx = (dx > 0.0) ? (int)std::lround(radius_m / dx) : 0;
				const int wz = (dz > 0.0) ? (int)std::lround(radius_m / dz) : 0;

				const RID lo = empty_buf();
				GraphDispatch dlo{ lo, src, zero_buf, zero_buf, GKM_MORPH, 0 }; // disc, minimum
				dlo.f0 = (float)wx;
				dlo.f1 = (float)wz;
				plan.push_back(dlo);

				const RID hi = empty_buf();
				GraphDispatch dhi{ hi, src, zero_buf, zero_buf, GKM_MORPH, 2 }; // disc, maximum
				dhi.f0 = (float)wx;
				dhi.f1 = (float)wz;
				plan.push_back(dhi);

				const RID out = empty_buf();
				GraphDispatch d{ out, src, lo, hi, GKM_REL_ELEV, 0 };
				d.f0 = (float)(int)P[1]; // units
				plan.push_back(d);
				slot_buf[s] = out;
			} break;
			case GRAPH_OP_SMOOTH_FILL: {
				// Spec §6.2. The deposition channel is not produced here; a graph that wires it uses a
				// secondary port, which native_supported() already routes to the multi-channel path.
				const RID src = in0[s] >= 0 ? slot_buf[in0[s]] : zero_buf;
				const double radius_m = (double)P[1];
				const float amount = std::clamp(P[3], 0.0f, 1.0f);
				if (amount <= 0.0f || radius_m <= 0.0) {
					const RID out = empty_buf();
					plan.push_back({ out, src, zero_buf, zero_buf, GKM_COPY, 0 });
					slot_buf[s] = out;
					break;
				}
				const RID blurred = blur_plan(src, radius_m);
				const RID out = empty_buf();
				GraphDispatch d{ out, src, blurred, aux_src(s) >= 0 ? slot_buf[aux_src(s)] : zero_buf, GKM_SMOOTH_FILL,
					(int)P[0] };
				d.f0 = std::max(P[2], 0.0f); // k
				d.f1 = amount;
				d.f2 = (aux_src(s) >= 0) ? 1.0f : 0.0f;
				plan.push_back(d);
				slot_buf[s] = out;
			} break;
			case GRAPH_OP_RECAST_CLIFF: {
				// Spec §6.3.
				const RID src = in0[s] >= 0 ? slot_buf[in0[s]] : zero_buf;
				const float amount = std::clamp(P[6], 0.0f, 1.0f);
				const float amplitude = P[2];
				if (amount <= 0.0f || amplitude == 0.0f) {
					const RID out = empty_buf();
					plan.push_back({ out, src, zero_buf, zero_buf, GKM_COPY, 0 });
					slot_buf[s] = out;
					break;
				}
				const RID blurred = blur_plan(src, (double)P[1]);
				const RID out = empty_buf();
				GraphDispatch d{ out, src, blurred, zero_buf, GKM_RECAST_CLIFF, 0 };
				const double kPi = 3.14159265358979323846;
				d.f0 = (float)std::tan((double)P[0] * kPi / 180.0); // tan(talus)
				d.f1 = amplitude;
				d.f2 = std::max(P[3], 1e-6f); // gain
				d.f3 = (P[4] >= 0.0f)
						? (float)((double)P[4] * kPi / 180.0)
						: -1.0f; // direction, or omnidirectional
				d.f4 = (float)(std::max((double)P[5], 0.0) * kPi / 180.0); // spread
				d.f5 = amount;
				plan.push_back(d);
				slot_buf[s] = out;
			} break;
			case GRAPH_OP_DISPLACE: {
				// params: 0 scale, b amount, c direction (1 = SLOPE, ip bit3). Three field operands and the
				// node's own mask (its aux port), which rides the geometry binding.
				const RID src = in0[s] >= 0 ? slot_buf[in0[s]] : zero_buf;
				const int s_dx = in1[s];
				const int s_dy = in2 ? in2[s] : -1;
				const int s_mk = aux_src(s);
				const float amount = std::clamp(P[1], 0.0f, 1.0f);
				if (amount <= 0.0f || P[0] == 0.0f || (s_dx < 0 && s_dy < 0)) {
					const RID out = empty_buf();
					plan.push_back({ out, src, zero_buf, zero_buf, GKM_COPY, 0 });
					slot_buf[s] = out;
					break;
				}
				const RID out = empty_buf();
				GraphDispatch d{ out, src, s_dx >= 0 ? slot_buf[s_dx] : zero_buf, s_dy >= 0 ? slot_buf[s_dy] : zero_buf,
					GKM_DISPLACE, (s_dx >= 0 ? 1 : 0) | (s_dy >= 0 ? 2 : 0) | (s_mk >= 0 ? 4 : 0) | (P[2] > 0.5f ? 8 : 0) };
				if (s_mk >= 0) {
					d.geo = slot_buf[s_mk];
				}
				d.f0 = P[0];
				d.f1 = amount;
				plan.push_back(d);
				slot_buf[s] = out;
			} break;
			case GRAPH_OP_RECAST_CANYON: {
				// params: 0 cut, b floor, c gamma, d amount. Pointwise.
				const RID src = in0[s] >= 0 ? slot_buf[in0[s]] : zero_buf;
				const int s_nz = in1[s];
				const float amount = std::clamp(P[3], 0.0f, 1.0f);
				if (amount <= 0.0f || P[2] <= 0.0f) {
					const RID out = empty_buf();
					plan.push_back({ out, src, zero_buf, zero_buf, GKM_COPY, 0 });
					slot_buf[s] = out;
					break;
				}
				const RID out = empty_buf();
				GraphDispatch d{ out, src, s_nz >= 0 ? slot_buf[s_nz] : zero_buf, zero_buf,
					GKM_RECAST_CANYON, s_nz >= 0 ? 1 : 0 };
				d.f0 = P[0];
				d.f1 = P[1];
				d.f2 = P[2];
				d.f3 = amount;
				plan.push_back(d);
				slot_buf[s] = out;
			} break;
			case GRAPH_OP_WARP_DOWNSLOPE: {
				// Spec §7.1. params: 0 displacement_m, b radius_m, c reverse, d amount.
				const RID src = in0[s] >= 0 ? slot_buf[in0[s]] : zero_buf;
				const float amount = std::clamp(P[3], 0.0f, 1.0f);
				const float disp = P[0];
				if (amount <= 0.0f || disp == 0.0f) {
					const RID out = empty_buf();
					plan.push_back({ out, src, zero_buf, zero_buf, GKM_COPY, 0 });
					slot_buf[s] = out;
					break;
				}
				// The gradient is read off the SMOOTHED copy, through the same blur_plan SmoothFill and
				// RecastCliff use, so "radius" means one thing across all three.
				const RID smoothed = blur_plan(src, (double)P[1]);
				const RID out = empty_buf();
				GraphDispatch d{ out, src, smoothed, aux_src(s) >= 0 ? slot_buf[aux_src(s)] : zero_buf, GKM_WARP_DOWNSLOPE, 0 };
				// Sample UPHILL so the surface moves downhill — a resample is a backward map. Matches the
				// `sign` in warp_downslope_solve; flipping one without the other is a silent CPU/GPU split.
				d.f0 = (P[2] > 0.5f) ? -disp : disp;
				d.f1 = amount;
				d.f2 = (aux_src(s) >= 0) ? 1.0f : 0.0f;
				plan.push_back(d);
				slot_buf[s] = out;
			} break;
			case GRAPH_OP_GAVORONOISE: {
				// Spec §7.2. Unwired, a generator: it reads no input buffer and only the push constants carry
				// its parameters. With port 3 (`base`) wired it erodes that surface, reading its slope from it
				// smoothed through blur_plan -- the CPU kernel's box_mean_solve, so "smoothing" means one thing.
				const RID out = empty_buf();
				const double kPi = 3.14159265358979323846;
				const int base_src = in3 ? in3[s] : -1;
				const float amp = P[0];
				const float freq = P[1];
				const float es = PH[12] ? P[12] : 0.1f;
				if (freq <= 0.0f || (base_src >= 0 && es == 0.0f)) {
					// The kernel's early-outs that need no height range. A flat range is the shader's.
					plan.push_back({ out, base_src >= 0 ? slot_buf[base_src] : zero_buf, zero_buf, zero_buf, GKM_COPY, 0 });
					slot_buf[s] = out;
					break;
				}
				const RID base_buf = (base_src >= 0) ? slot_buf[base_src] : zero_buf;
				const RID base_sm = (base_src >= 0) ? blur_plan(base_buf, (double)(PH[11] ? P[11] : 0.0f)) : zero_buf;
				// The height range rides binding 3 as c[0], c[1]: measured by the reduction Contrast uses, or
				// uploaded. A range measured on one side only would need both, so it declines the GPU; only a
				// half-wired Min/Max pays for that.
				const float lo_p = PH[14] ? P[14] : -INFINITY;
				const float hi_p = PH[15] ? P[15] : -INFINITY;
				const bool lo_m = std::isnan(lo_p) || lo_p == INFINITY;
				const bool hi_m = std::isnan(hi_p) || hi_p == INFINITY;
				const bool measure = base_src >= 0 && (lo_m || hi_m);
				if (measure && lo_m != hi_m) {
					return fail();
				}
				RID range_buf;
				if (measure) {
					const int nwg = ((p_gw + 7) / 8) * ((p_gh + 7) / 8);
					const RID partials = empty_buf();
					range_buf = empty_buf();
					if (!partials.is_valid() || !range_buf.is_valid()) {
						return fail();
					}
					GraphDispatch r1{ partials, base_buf, zero_buf, zero_buf, GKM_MINMAX_PARTIAL, 0 };
					r1.f0 = (float)nwg;
					plan.push_back(r1);
					GraphDispatch r2{ range_buf, partials, zero_buf, zero_buf, GKM_MINMAX_FINAL, 0 };
					r2.f0 = (float)nwg;
					plan.push_back(r2);
				} else {
					const float lo = std::isfinite(lo_p) ? lo_p : 0.0f;
					const float hi = std::isfinite(hi_p) ? hi_p : lo + amp;
					PackedByteArray pb;
					pb.resize(std::max(bytes, 16));
					pb.encode_float(0, lo);
					pb.encode_float(4, hi);
					range_buf = _rd->storage_buffer_create(pb.size(), pb);
					if (!range_buf.is_valid()) {
						return fail();
					}
					to_free.push_back(range_buf);
				}
				GraphDispatch d{ out, base_sm, base_buf, range_buf,
					(base_src >= 0) ? GKM_GAVORONOISE_BASE : GKM_GAVORONOISE,
					std::clamp((int)P[2], 1, 12) };
				d.ip2 = (int)P[3]; // seed
				d.f0 = amp; // amplitude, metres
				d.f1 = freq; // frequency, cycles per metre
				d.f2 = (float)((double)P[4] * kPi / 180.0); // strike
				d.f3 = std::clamp(P[5], 0.0f, 1.0f); // angle spread
				d.f4 = P[6]; // slope strength
				d.f5 = P[7]; // branch strength
				d.f6 = PH[9] ? P[9] : 0.2f; // z cut min
				d.f7 = PH[10] ? P[10] : 1.0f; // z cut max
				d.f8 = es; // erosion strength
				d.f9 = PH[13] ? P[13] : 4.0f; // erosion frequency
				d.f10 = PH[8] ? P[8] : 0.0f; // variation
				plan.push_back(d);
				slot_buf[s] = out;
			} break;
			case GRAPH_OP_FLOODING_UNIFORM_LEVEL: {
				// Spec §8.1. Pointwise; only the primary height channel travels through the program.
				const RID src = in0[s] >= 0 ? slot_buf[in0[s]] : zero_buf;
				const RID out = empty_buf();
				GraphDispatch d{ out, src, zero_buf, zero_buf, GKM_FLOOD_LEVEL, 0 };
				d.f0 = P[0]; // level, world metres
				d.f1 = P[1]; // clamp terrain
				plan.push_back(d);
				slot_buf[s] = out;
			} break;
			case GRAPH_OP_MUDSLIDE: {
				// Spec §8.3. The sweep count IS the travel distance over the cell size — the same line as
				// mudslide_solve, because that line is what makes the node resolution-invariant and two
				// copies of it would be two chances to disagree.
				const RID src = in0[s] >= 0 ? slot_buf[in0[s]] : zero_buf;
				const float amount = std::clamp(P[5], 0.0f, 1.0f);
				const double mdx = (double)p_rect.size.x / (double)std::max(p_gw, 1);
				const double mdz = (double)p_rect.size.y / (double)std::max(p_gh, 1);
				const double mcell = std::min(mdx, mdz);
				const double depth_m = (double)P[1];
				const double travel = (double)P[2];
				if (amount <= 0.0f || depth_m <= 0.0 || travel <= 0.0 || mcell <= 0.0) {
					const RID out = empty_buf();
					plan.push_back({ out, src, zero_buf, zero_buf, GKM_COPY, 0 });
					slot_buf[s] = out;
					break;
				}
				const int sweeps = (int)std::clamp((long)std::lround(travel / mcell), 1L, 4096L);
				// Two dispatches per sweep. Past this the plan is longer than a GPU round trip is worth,
				// and the native kernel is the better route — so hand the graph back rather than build it.
				if (sweeps > 512) {
					return fail();
				}
				const double kPi = 3.14159265358979323846;
				const float tan_repose =
						(float)std::tan(std::clamp((double)P[0], 0.0, 89.0) * kPi / 180.0);
				// A wired mask goes to the native CPU kernel instead. The kernel reads an ALL-ZERO mask as
				// no mask at all (the graph gives an unwired port a grid of zeros, so the two are the same
				// bytes), and deciding that needs a reduction over the whole buffer that this single-pass
				// plan cannot do — a per-cell test would mean something different. Declining is honest;
				// silently disagreeing with the CPU on a mask that happens to be blank is not.
				if (aux_src(s) >= 0) {
					return fail();
				}
				const RID mask = zero_buf;

				RID cur_h = src;
				RID cur_m = empty_buf();
				{
					GraphDispatch init{ cur_m, src, mask, zero_buf, GKM_MUDSLIDE_INIT, 0 };
					init.f0 = tan_repose;
					init.f1 = (float)depth_m;
					init.f2 = (aux_src(s) >= 0) ? 1.0f : 0.0f;
					plan.push_back(init);
				}
				for (int sw = 0; sw < sweeps; sw++) {
					const RID nh = empty_buf();
					const RID nm = empty_buf();
					GraphDispatch dh{ nh, cur_h, cur_m, zero_buf, GKM_MUDSLIDE_HEIGHT, 0 };
					dh.f0 = tan_repose;
					dh.f1 = (float)depth_m;
					dh.f2 = std::max(P[3], 1e-6f);
					dh.f3 = std::max(P[4], 1e-6f);
					dh.f4 = amount;
					dh.f5 = 0.25f; // TRANSPORT_GAIN
					GraphDispatch dm = dh;
					dm.out = nm;
					dm.mode = GKM_MUDSLIDE_POOL;
					plan.push_back(dh);
					plan.push_back(dm);
					cur_h = nh;
					cur_m = nm;
				}
				const RID out = empty_buf();
				plan.push_back({ out, cur_h, zero_buf, zero_buf, GKM_COPY, 0 });
				slot_buf[s] = out;
			} break;
			case GRAPH_OP_OUTPUT: {
				const RID out = empty_buf();
				plan.push_back({ out, in0[s] >= 0 ? slot_buf[in0[s]] : zero_buf, zero_buf, zero_buf, GKM_COPY, 0 });
				slot_buf[s] = out;
			} break;
			case GRAPH_OP_PATH_QUERY: {
				// Channel 0 only — `s` and `t` are channels 1 and 2, and the guard above has already
				// refused any program that reads them. So this case answers DISTANCE or nothing.
				const RID out = empty_buf();
				GraphDispatch d{ out, zero_buf, zero_buf, zero_buf, GKM_PATH_DISTANCE, 0 };
				const RID gb = geo_of(s);
				d.geo = gb;
				d.ip = gb.is_valid() ? (int)p_prog.geom[(size_t)p_prog.in_g[s]].geom.px.size() : 0;
				d.f0 = P[0]; // unreachable_distance, for the empty path
				d.f1 = PH[1] ? P[1] : 0.f; // max_distance
				plan.push_back(d);
				slot_buf[s] = out;
			} break;
			case GRAPH_OP_PATH_MASK: {
				// A CLOSED path is a REGION, by even-odd winding, and that rule is not in the shader.
				// Approximating it with the corridor rule would give two ribbons along the boundary with
				// a hole down the middle — correct for a road, absurd for a lake — so refuse instead and
				// let the whole graph take the CPU evaluator.
				const int gi = p_prog.in_g.size() == p_prog.count ? p_prog.in_g[s] : -1;
				if (gi >= 0 && gi < (int)p_prog.geom.size() && p_prog.geom[(size_t)gi].geom.closed) {
					return fail();
				}
				const RID out = empty_buf();
				GraphDispatch d{ out, zero_buf, zero_buf, zero_buf, GKM_PATH_MASK, 0 };
				const RID gb = geo_of(s);
				d.geo = gb;
				d.ip = gb.is_valid() ? (int)p_prog.geom[(size_t)gi].geom.px.size() : 0;
				d.f0 = P[0]; // width_scale
				d.f1 = PH[1] ? P[1] : 0.f; // feather
				d.f2 = PH[2] ? P[2] : 0.f; // invert
				plan.push_back(d);
				slot_buf[s] = out;
			} break;
			case GRAPH_OP_PATH_CARVE: {
				// S3b, spec §7.7. HEIGHT ONLY: `bed` / `flank` / `cut` / `fill` are channels 1-4 and the
				// guard at the top of this function has already refused any program whose wires read them,
				// so reaching here means channel 0 and nothing else. A graph that wants a mask keeps the
				// CPU evaluator, correctly.
				const RID gb = geo_of(s);
				const int gn = gb.is_valid() && p_prog.in_g.size() == p_prog.count
						? (int)p_prog.geom[(size_t)p_prog.in_g[s]].geom.px.size()
						: 0;
				// An unwired `surface` binds the shared zero buffer, which is what every other op here does
				// and what the lowered CPU evaluator's get_grid_packed answers for an unwired operand.
				const RID src = in0[s] >= 0 ? slot_buf[in0[s]] : zero_buf;
				if (gn < 2) {
					// No path is not a failure -- an unresolved Spline Source is a normal state while one
					// is being renamed. Pass the surface through, the same answer the CPU kernel gives.
					const RID out = empty_buf();
					plan.push_back({ out, src, zero_buf, zero_buf, GKM_COPY, 0 });
					slot_buf[s] = out;
					break;
				}
				// The per-vertex ground array is written by a dispatch indexed LINEARLY over the grid, so
				// it needs at least one cell per vertex. A spline with more vertices than the bake has
				// cells is pathological, but silently truncating it would bend the crest, so refuse.
				if (gn > n) {
					return fail();
				}
				// THE PROFILE LUT, on the shared LUT binding at `c`. carveRamp keeps its own sampler: an
				// empty table means smoothstep there, not a pass-through.
				const PackedFloat32Array &lut = p_prog.luts[(size_t)s];
				const RID lut_buf = lut_buf_of(s);
				if (!lut_buf.is_valid()) {
					return fail();
				}

				// PASS 1: the terrain under each path vertex. Reads the SAME surface the carve reads, so
				// the two references come from one grid by construction rather than by agreement.
				const RID gvb = empty_buf();
				GraphDispatch dv{ gvb, src, zero_buf, zero_buf, GKM_PATH_VERTEX_GROUND, gn };
				dv.geo = gb;
				plan.push_back(dv);

				// PASS 2: the carve itself.
				const Pasture3DPathCarveParams cp = path_carve_params_from(P, 16);
				const RID out = empty_buf();
				GraphDispatch d{ out, src, gvb, lut_buf, GKM_PATH_CARVE, gn };
				d.geo = gb;
				// The enums and flags, packed the way the push-constant block documents. Spending a float
				// slot each on five values that are 0 or 1 would have run the block out.
				d.ip2 = (cp.cross_section == PATH_CARVE_BED ? 1 : 0)
						| (cp.flank_mode == PATH_CARVE_SLOPE_ANGLE ? 2 : 0)
						| (cp.width_source == PATH_CARVE_WIDTH_CONST ? 4 : 0)
						| (cp.follow_path_height ? 8 : 0)
						| ((cp.blend & 3) << 4);
				d.f0 = (float)cp.offset;
				d.f1 = (float)std::max(cp.flat_width, 0.0);
				// tan() is taken HERE, with the CPU kernel's own clamp and floor, so the shader cannot
				// reach an infinite flank from a zero angle and the two sides cannot disagree about where
				// the clamp sits.
				d.f2 = (float)std::max(std::tan(std::clamp(cp.slope_angle, 0.5, 89.5) * Math::PI / 180.0), 1.0e-4);
				d.f3 = (float)cp.width_scale;
				d.f4 = (float)cp.width;
				d.f5 = (float)std::max(cp.falloff, 0.0);
				d.f6 = (float)lut.size();
				plan.push_back(d);
				slot_buf[s] = out;
			} break;
			case GRAPH_OP_LEVELER: {
				// PASTURE3D_GRAPH_LEVELER_SPEC.md §5.2, HEIGHT ONLY -- channels 1-4 are refused at the top.
				// The plan runs in stages with small readbacks between them, the way a driven parameter
				// does: the core count decides pass-through, the mask decides the distance route, and the
				// statistic is a scalar the apply pass takes as a push constant.
				const RID src = in0[s] >= 0 ? slot_buf[in0[s]] : zero_buf;
				const Pasture3DLevelerParams lp = leveler_params_from(P, 16);
				const bool inward = lp.feather_side == LEVELER_INSIDE;
				// Counts are summed as floats, exact only to 2^24, and JFA sites are cell indices in floats.
				if (n > (1 << 24)) {
					return fail();
				}
				const int mask_slot = aux_src(s);
				const bool have_mask = mask_slot >= 0;
				const RID mask_buf = have_mask ? slot_buf[mask_slot] : zero_buf;

				// The loop counts only when closed and non-empty -- the kernel's rule, and the geometry
				// table's closing rule upstream of both.
				const int gi = p_prog.in_g.size() == p_prog.count ? p_prog.in_g[s] : -1;
				const Pasture3DPathGeom *lg = nullptr;
				if (gi >= 0 && gi < (int)p_prog.geom.size() && p_prog.geom[(size_t)gi].geom.closed &&
						!p_prog.geom[(size_t)gi].geom.is_empty()) {
					lg = &p_prog.geom[(size_t)gi].geom;
				}
				const int gn = lg ? (int)lg->px.size() : 0;

				// Geometry + LUT in one buffer. An absent or short LUT bakes 1 - smoothstep, as the kernel does.
				std::vector<float> flat = lg ? geo_flat(*lg) : std::vector<float>(2, 0.f);
				flat.resize((size_t)(2 + 5 * gn));
				const PackedFloat32Array &lut_in = p_prog.luts[(size_t)s];
				int lut_n = (int)lut_in.size();
				if (lut_n >= 2) {
					flat.insert(flat.end(), lut_in.ptr(), lut_in.ptr() + lut_n);
				} else {
					lut_n = 256;
					for (int k = 0; k < lut_n; k++) {
						const double x = (double)k / (double)(lut_n - 1);
						flat.push_back((float)(1.0 - x * x * (3.0 - 2.0 * x)));
					}
				}
				const RID lvl_geo = upload_floats(flat);
				if (!lvl_geo.is_valid()) {
					return fail();
				}

				// The core threshold as the smallest float32 whose double is >= 1 - eps, so `A >= f` on the
				// GPU is exactly the kernel's `(double)A >= 1 - eps`.
				const double core_d = 1.0 - LEVELER_CORE_EPS;
				float core_thr = (float)core_d;
				while ((double)core_thr < core_d) {
					core_thr = std::nextafter(core_thr, 2.0f);
				}
				while ((double)std::nextafter(core_thr, 0.0f) >= core_d) {
					core_thr = std::nextafter(core_thr, 0.0f);
				}

				const int nwg = gx * gy;
				auto prep = [&](int p_kind, RID p_b, float p_f0) -> RID {
					const RID o = empty_buf();
					GraphDispatch d{ o, src, p_b, zero_buf, GKM_LEVELER_PREP, p_kind };
					d.f0 = p_f0;
					d.f1 = core_thr;
					plan.push_back(d);
					return o;
				};
				// Block sums on the GPU, folded in double here in block order.
				auto sum_of = [&](RID p_in, double &r_sum) -> bool {
					const RID sums = empty_buf();
					plan.push_back({ sums, p_in, zero_buf, zero_buf, GKM_BLOCK_SUM, 0 });
					if (!run_pending()) {
						return false;
					}
					const PackedByteArray pb = _rd->buffer_get_data(sums, 0, (uint32_t)(nwg * sizeof(float)));
					if (pb.size() < nwg * (int)sizeof(float)) {
						return false;
					}
					const float *f = (const float *)pb.ptr();
					double t = 0.0;
					for (int k = 0; k < nwg; k++) {
						t += (double)f[k];
					}
					r_sum = t;
					return true;
				};
				// Contrast's reduction pair, read back. Non-finite cells are skipped by mode 22.
				auto minmax_of = [&](RID p_in, double &r_lo, double &r_hi) -> bool {
					const RID partials = empty_buf();
					const RID window = empty_buf();
					GraphDispatch r1{ partials, p_in, zero_buf, zero_buf, GKM_MINMAX_PARTIAL, 0 };
					r1.f0 = (float)nwg;
					plan.push_back(r1);
					GraphDispatch r2{ window, partials, zero_buf, zero_buf, GKM_MINMAX_FINAL, 0 };
					r2.f0 = (float)nwg;
					plan.push_back(r2);
					if (!run_pending()) {
						return false;
					}
					const PackedByteArray pb = _rd->buffer_get_data(window, 0, 2 * sizeof(float));
					if (pb.size() < 2 * (int)sizeof(float)) {
						return false;
					}
					r_lo = (double)pb.decode_float(0);
					r_hi = (double)pb.decode_float(4);
					return true;
				};

				// ---- 1. AREA, CORE COUNT, TRIVIAL MASK ----
				const RID area = empty_buf();
				GraphDispatch da{ area, src, mask_buf, zero_buf, GKM_LEVELER_AREA, gn };
				da.f0 = have_mask ? 1.f : 0.f;
				da.geo = lvl_geo;
				plan.push_back(da);
				const RID core_ind = prep(2, area, 0.f);
				double count_d = 0.0;
				if (!sum_of(core_ind, count_d)) {
					return fail();
				}
				const int64_t core_count = (int64_t)std::llround(count_d);
				if (core_count == 0) {
					const RID out = empty_buf();
					plan.push_back({ out, src, zero_buf, zero_buf, GKM_COPY, 0 });
					slot_buf[s] = out;
					break;
				}
				bool mask_trivial = true;
				if (have_mask) {
					double mlo = 0.0, mhi = 0.0;
					if (!minmax_of(prep(3, mask_buf, 0.f), mlo, mhi)) {
						return fail();
					}
					mask_trivial = mlo >= core_d;
				}

				// ---- 2. LEVEL ----
				double level = lp.target_height;
				if (lp.mode != LEVELER_LEVEL_AT_HEIGHT) {
					const RID core_h = prep(1, area, 0.f);
					if (lp.statistic == LEVELER_MEAN) {
						double sum = 0.0;
						if (!sum_of(core_h, sum)) {
							return fail();
						}
						level = sum / (double)core_count;
					} else {
						double lo = 0.0, hi = 0.0;
						if (!minmax_of(core_h, lo, hi)) {
							return fail();
						}
						if (lp.statistic == LEVELER_MIN) {
							level = lo;
						} else if (lp.statistic == LEVELER_MAX) {
							level = hi;
						} else if (hi <= lo) {
							level = lo;
						} else {
							// MEDIAN by binary search over the kernel's bins. count_le(b) counts core cells whose
							// bin is <= b, by a float32 cut chosen HERE so `h < cut` is exactly `bin(h) <= b`
							// under the kernel's double-precision bin rule.
							const int bins = lp.median_bins;
							const double span = hi - lo;
							auto bin_of = [&](float h) -> int {
								return std::min((int)(((double)h - lo) / span * (double)bins), bins - 1);
							};
							std::vector<int64_t> memo((size_t)bins, -1);
							bool count_failed = false;
							auto count_le = [&](int b) -> int64_t {
								if (b < 0) {
									return 0;
								}
								if (b >= bins - 1) {
									return core_count;
								}
								if (memo[(size_t)b] >= 0) {
									return memo[(size_t)b];
								}
								float cut = (float)(lo + (double)(b + 1) * span / (double)bins);
								for (int guard = 0; guard < 64 && bin_of(cut) <= b; guard++) {
									cut = std::nextafter(cut, std::numeric_limits<float>::infinity());
								}
								for (int guard = 0; guard < 64 && bin_of(std::nextafter(cut, -std::numeric_limits<float>::infinity())) > b; guard++) {
									cut = std::nextafter(cut, -std::numeric_limits<float>::infinity());
								}
								double c = 0.0;
								if (!sum_of(prep(4, area, cut), c)) {
									count_failed = true;
									return 0;
								}
								memo[(size_t)b] = (int64_t)std::llround(c);
								return memo[(size_t)b];
							};
							const double k = 0.5 * (double)core_count;
							int b_lo = 0;
							int b_hi = bins - 1;
							while (b_lo < b_hi && !count_failed) {
								const int mid = (b_lo + b_hi) / 2;
								if ((double)count_le(mid) >= k) {
									b_hi = mid;
								} else {
									b_lo = mid + 1;
								}
							}
							const int64_t cum = count_le(b_lo - 1);
							const int64_t c = count_le(b_lo) - cum;
							if (count_failed) {
								return fail();
							}
							level = c > 0 ? lo + ((double)b_lo + (k - (double)cum) / (double)c) * span / (double)bins : hi;
						}
					}
				}

				// ---- 3. DISTANCE ----
				// Inward, a non-finite cell is an edge the polygon does not know about: the kernel's rule, so
				// count finite cells (only when it can change the route).
				bool any_nonfinite = false;
				if (inward && lg != nullptr && mask_trivial) {
					double finite_d = 0.0;
					if (!sum_of(prep(5, zero_buf, 0.f), finite_d)) {
						return fail();
					}
					any_nonfinite = std::llround(finite_d) != (int64_t)n;
				}
				const bool exact = lg != nullptr && mask_trivial && !(inward && any_nonfinite);
				RID dist = zero_buf;
				if (!exact) {
					// The Distance Transform's own JFA+1 plan over the core indicator, EUCLIDEAN, metres:
					// seeded from the core (OUTSIDE) or from every non-core cell (INSIDE).
					int max_step = 1;
					while (max_step < std::max(p_gw, p_gh)) {
						max_step <<= 1;
					}
					const RID seed = empty_buf();
					GraphDispatch sd{ seed, core_ind, zero_buf, zero_buf, GKM_DT_SEED, 0 };
					sd.f0 = 0.5f;
					sd.f1 = inward ? 0.0f : 1.0f;
					plan.push_back(sd);
					RID cur = seed;
					RID other = empty_buf();
					for (int kstep = max_step / 2; kstep >= 1; kstep >>= 1) {
						GraphDispatch jd{ other, cur, zero_buf, zero_buf, GKM_DT_JFA, 0 };
						jd.f0 = (float)kstep;
						plan.push_back(jd);
						std::swap(cur, other);
					}
					GraphDispatch jd{ other, cur, zero_buf, zero_buf, GKM_DT_JFA, 0 };
					jd.f0 = 1.0f;
					plan.push_back(jd);
					std::swap(cur, other);
					dist = empty_buf();
					plan.push_back({ dist, cur, zero_buf, zero_buf, GKM_DT_RESOLVE, 0 });
				}

				// ---- 4. APPLY ----
				const RID out = empty_buf();
				GraphDispatch d{ out, src, area, dist, GKM_LEVELER_APPLY, gn };
				d.geo = lvl_geo;
				d.ip2 = (exact ? 1 : 0) | ((lp.feather_from_path_width && lg != nullptr) ? 2 : 0) | ((lp.cut_fill & 3) << 2) | (inward ? 16 : 0);
				d.f0 = (float)level;
				d.f1 = (float)lp.feather;
				d.f2 = (float)lp.path_width_scale;
				d.f3 = core_thr;
				d.f4 = (float)lut_n;
				plan.push_back(d);
				slot_buf[s] = out;
			} break;
			default:
				// GRAPH_OP_ROAD_GRADE lands here deliberately, alongside GRAPH_OP_TRANSFORM: the grader
				// reads a per-sample profile as well as the ring, writes six channels, and this plan
				// holds one buffer per slot. It is P2d's remainder, not an oversight — and until it is
				// written, a graph containing a Road Grade takes the CPU evaluator entire.
				//
				// GRAPH_OP_TRANSFORM: an affine resample is a gather, not the
				// pointwise map this kernel expresses, and it needs its own shader (spec §3.7). Falling
				// back costs the WHOLE graph its GPU path, which is why every op above is handled here
				// rather than left to this branch.
				return fail();
		}
		if (!slot_buf[s].is_valid()) {
			return fail();
		}
	}
	if (!slot_buf[p_prog.output].is_valid()) {
		return fail();
	}

	if (!run_pending()) {
		return fail();
	}

	PackedByteArray out_bytes = _rd->buffer_get_data(slot_buf[p_prog.output]);

	free_bufs();

	if (out_bytes.size() != bytes) {
		UtilityFunctions::push_warning("Graph GPU: unexpected readback size; falling back to the CPU evaluator.");
		return false;
	}
	r_out.resize(n);
	std::memcpy(r_out.ptrw(), out_bytes.ptr(), bytes);
	return true;
}

bool Pasture3DGraphGPU::eval_hydraulic(const PackedFloat32Array &p_surface, int p_gw, int p_gh, const Rect2 &p_rect,
		const ErosionHydraulicParams &p_params, ErosionHydraulicResult &r_out) {
	// The GPU kernel is the Musgrave model only. Declining here sends PIPE to the CPU solver for this op
	// alone (erosion_hydraulic_solve_best); nothing else in the graph changes route.
	if (p_params.model != ErosionHydraulicParams::MODEL_MUSGRAVE) {
		return false;
	}
	if (!_ensure_init_hydraulic()) {
		return false;
	}
	if (p_gw < 1 || p_gh < 1) {
		return false;
	}
	const int n = p_gw * p_gh;
	if (p_surface.size() != n) {
		return false;
	}

	const int bytes = n * (int)sizeof(float);
	const int vec4_bytes = n * (int)sizeof(float) * 4;

	std::vector<RID> to_free;
	auto free_bufs = [&]() {
		for (RID rid : to_free) {
			if (rid.is_valid()) {
				_rd->free_rid(rid);
			}
		}
	};
	auto fail = [&]() -> bool {
		free_bufs();
		return false;
	};

	// 1. Storage buffers
	PackedByteArray pb_height;
	pb_height.resize(bytes);
	std::memcpy(pb_height.ptrw(), p_surface.ptr(), bytes);
	const RID height_buf = _rd->storage_buffer_create(bytes, pb_height);
	if (!height_buf.is_valid()) return fail();
	to_free.push_back(height_buf);

	PackedByteArray pb_zero;
	pb_zero.resize(bytes);
	const RID water_buf = _rd->storage_buffer_create(bytes, pb_zero);
	if (!water_buf.is_valid()) return fail();
	to_free.push_back(water_buf);

	const RID sediment_buf = _rd->storage_buffer_create(bytes, pb_zero);
	if (!sediment_buf.is_valid()) return fail();
	to_free.push_back(sediment_buf);

	const RID flow_buf = _rd->storage_buffer_create(bytes, pb_zero);
	if (!flow_buf.is_valid()) return fail();
	to_free.push_back(flow_buf);

	PackedByteArray pb_vec4_zero;
	pb_vec4_zero.resize(vec4_bytes);
	const RID flux_w_buf = _rd->storage_buffer_create(vec4_bytes, pb_vec4_zero);
	if (!flux_w_buf.is_valid()) return fail();
	to_free.push_back(flux_w_buf);

	const RID flux_s_buf = _rd->storage_buffer_create(vec4_bytes, pb_vec4_zero);
	if (!flux_s_buf.is_valid()) return fail();
	to_free.push_back(flux_s_buf);

	// Phase 0 stages its height/water/sediment edits into these and phase 1 folds them back, so no
	// invocation reads an array another invocation is concurrently writing. See the shader's binding 6-8
	// comment. Seeded with the same contents as the live arrays: phase 0 writes every cell it visits,
	// including the early-return paths, so the seed only has to be well-formed floats.
	const RID next_height_buf = _rd->storage_buffer_create(bytes, pb_height);
	if (!next_height_buf.is_valid()) return fail();
	to_free.push_back(next_height_buf);

	const RID next_water_buf = _rd->storage_buffer_create(bytes, pb_zero);
	if (!next_water_buf.is_valid()) return fail();
	to_free.push_back(next_water_buf);

	const RID next_sediment_buf = _rd->storage_buffer_create(bytes, pb_zero);
	if (!next_sediment_buf.is_valid()) return fail();
	to_free.push_back(next_sediment_buf);

	// The input surface, for the OUTLETS base level. Never written.
	const RID input_height_buf = _rd->storage_buffer_create(bytes, pb_height);
	if (!input_height_buf.is_valid()) return fail();
	to_free.push_back(input_height_buf);

	// Uniform set
	TypedArray<RDUniform> uniforms;
	const RID bufs[10] = { height_buf, water_buf, sediment_buf, flow_buf, flux_w_buf, flux_s_buf,
		next_height_buf, next_water_buf, next_sediment_buf, input_height_buf };
	for (int i = 0; i < 10; i++) {
		Ref<RDUniform> u;
		u.instantiate();
		u->set_uniform_type(RenderingDevice::UNIFORM_TYPE_STORAGE_BUFFER);
		u->set_binding(i);
		u->add_id(bufs[i]);
		uniforms.push_back(u);
	}
	const RID uniform_set = _rd->uniform_set_create(uniforms, _shader_hydraulic, 0);
	if (!uniform_set.is_valid()) {
		return fail();
	}

	const float dx = p_rect.size.x / (float)std::max(p_gw, 1);
	const float dz = p_rect.size.y / (float)std::max(p_gh, 1);
	const float cell_dist = std::sqrt(std::max(dx * dz, 1e-6f));
	const int gx = (p_gw + 7) / 8;
	const int gy = (p_gh + 7) / 8;

	PackedByteArray push;
	push.resize(64);
	push.encode_s32(4, p_gw);
	push.encode_s32(8, p_gh);
	push.encode_s32(12, p_params.edge_mode);
	push.encode_float(16, dx);
	push.encode_float(20, dz);
	push.encode_float(24, cell_dist);
	push.encode_float(28, (float)p_params.rain_rate);
	push.encode_float(32, (float)p_params.evaporation_rate);
	push.encode_float(36, (float)p_params.sediment_capacity);
	push.encode_float(40, (float)p_params.erosion_speed);
	push.encode_float(44, (float)p_params.deposition_speed);
	push.encode_float(48, (float)p_params.min_slope);
	push.encode_float(52, 0.0f); // unused
	push.encode_float(56, 0.0f); // unused
	push.encode_float(60, (float)p_params.outlet_level);

	// Simulation passes
	int64_t cl = _rd->compute_list_begin();
	_rd->compute_list_bind_compute_pipeline(cl, _pipeline_hydraulic);
	_rd->compute_list_bind_uniform_set(cl, uniform_set, 0);

	for (int pass = 0; pass < p_params.iterations; pass++) {
		// Phase 0: Rain, Stream Power Incision & Outbound Flux
		push.encode_s32(0, 0);
		_rd->compute_list_set_push_constant(cl, push, push.size());
		_rd->compute_list_dispatch(cl, gx, gy, 1);
		_rd->compute_list_add_barrier(cl);

		// Phase 1: Gather Inbound Flux & Evaporate
		push.encode_s32(0, 1);
		_rd->compute_list_set_push_constant(cl, push, push.size());
		_rd->compute_list_dispatch(cl, gx, gy, 1);
		_rd->compute_list_add_barrier(cl);
	}
	_rd->compute_list_end();
	_rd->submit();
	_rd->sync();

	// Readback: the raw state, exactly what the CPU solver holds when its passes end. The channels are
	// derived from it by the SHARED finish, so the two routes cannot disagree about what a channel means.
	// (There used to be a third GPU phase here that normalised flow and sediment by their own maxima.)
	PackedByteArray height_bytes = _rd->buffer_get_data(height_buf);
	PackedByteArray sed_bytes = _rd->buffer_get_data(sediment_buf);
	PackedByteArray flow_bytes = _rd->buffer_get_data(flow_buf);

	_rd->free_rid(uniform_set);
	free_bufs();

	if (height_bytes.size() != bytes || sed_bytes.size() != bytes || flow_bytes.size() != bytes) {
		return false;
	}

	PackedFloat32Array h;
	PackedFloat32Array sed;
	PackedFloat32Array fl;
	h.resize(n);
	sed.resize(n);
	fl.resize(n);
	std::memcpy(h.ptrw(), height_bytes.ptr(), bytes);
	std::memcpy(sed.ptrw(), sed_bytes.ptr(), bytes);
	std::memcpy(fl.ptrw(), flow_bytes.ptr(), bytes);
	r_out = erosion_hydraulic_finish(p_surface, h, sed, fl, p_gw, p_gh, p_rect, p_params);
	return r_out.ok;
}

bool Pasture3DGraphGPU::eval_geo(const GeoGpuParams &p_gp, int p_gw, int p_gh,
		const PackedFloat32Array &p_in_a, const PackedFloat32Array &p_in_b, const PackedFloat32Array &p_in_c,
		PackedFloat32Array &r_out, PackedFloat32Array &r_out2) {
	if (!_ensure_init_geo()) {
		return false;
	}
	if (p_gw < 1 || p_gh < 1) {
		return false;
	}
	const int n = p_gw * p_gh;
	const int bytes = n * (int)sizeof(float);

	std::vector<RID> to_free;
	auto free_bufs = [&]() {
		for (RID rid : to_free) {
			if (rid.is_valid()) {
				_rd->free_rid(rid);
			}
		}
	};
	auto fail = [&]() -> bool {
		free_bufs();
		return false;
	};
	auto empty_buf = [&]() -> RID {
		PackedByteArray pb;
		pb.resize(bytes);
		RID b = _rd->storage_buffer_create(bytes, pb);
		if (b.is_valid()) {
			to_free.push_back(b);
		}
		return b;
	};
	// A wired input feeds its own buffer; an unwired one still needs SOME buffer bound (the shader gates the
	// read on p.flags), so it gets a zero buffer. The router sets p_gp.flags to match which are wired.
	auto input_buf = [&](const PackedFloat32Array &p_in) -> RID {
		PackedByteArray pb;
		pb.resize(bytes);
		if (p_in.size() == n) {
			std::memcpy(pb.ptrw(), p_in.ptr(), bytes);
		}
		RID b = _rd->storage_buffer_create(bytes, pb);
		if (b.is_valid()) {
			to_free.push_back(b);
		}
		return b;
	};

	const RID out_buf = empty_buf();
	const RID out2_buf = empty_buf();
	const RID a_buf = input_buf(p_in_a);
	const RID b_buf = input_buf(p_in_b);
	const RID c_buf = input_buf(p_in_c);
	if (!out_buf.is_valid() || !out2_buf.is_valid() || !a_buf.is_valid() || !b_buf.is_valid() || !c_buf.is_valid()) {
		return fail();
	}

	// Param SSBO: memcpy the host mirror 1:1 (std430, all 4-byte scalars). op/gw/gh are authoritative here.
	GeoGpuParams gp = p_gp;
	gp.gw = p_gw;
	gp.gh = p_gh;
	PackedByteArray pb_params;
	pb_params.resize((int)sizeof(GeoGpuParams));
	std::memcpy(pb_params.ptrw(), &gp, sizeof(GeoGpuParams));
	const RID param_buf = _rd->storage_buffer_create((int)sizeof(GeoGpuParams), pb_params);
	if (!param_buf.is_valid()) {
		return fail();
	}
	to_free.push_back(param_buf);

	TypedArray<RDUniform> uniforms;
	const RID bufs[6] = { out_buf, out2_buf, a_buf, b_buf, c_buf, param_buf };
	for (int i = 0; i < 6; i++) {
		Ref<RDUniform> u;
		u.instantiate();
		u->set_uniform_type(RenderingDevice::UNIFORM_TYPE_STORAGE_BUFFER);
		u->set_binding(i);
		u->add_id(bufs[i]);
		uniforms.push_back(u);
	}
	const RID uniform_set = _rd->uniform_set_create(uniforms, _shader_geo, 0);
	if (!uniform_set.is_valid()) {
		return fail();
	}

	const int gx = (p_gw + 7) / 8;
	const int gy = (p_gh + 7) / 8;

	int64_t cl = _rd->compute_list_begin();
	_rd->compute_list_bind_compute_pipeline(cl, _pipeline_geo);
	_rd->compute_list_bind_uniform_set(cl, uniform_set, 0);
	_rd->compute_list_dispatch(cl, gx, gy, 1);
	_rd->compute_list_end();
	_rd->submit();
	_rd->sync();

	PackedByteArray out_bytes = _rd->buffer_get_data(out_buf);
	PackedByteArray out2_bytes = _rd->buffer_get_data(out2_buf);

	_rd->free_rid(uniform_set);
	free_bufs();

	if (out_bytes.size() != bytes || out2_bytes.size() != bytes) {
		return false;
	}

	r_out.resize(n);
	r_out2.resize(n);
	std::memcpy(r_out.ptrw(), out_bytes.ptr(), bytes);
	std::memcpy(r_out2.ptrw(), out2_bytes.ptr(), bytes);
	return true;
}

namespace godot {

int graph_gpu_threshold() {
	if (!Thread::is_main_thread()) {
		return 0; // GPU compute (RenderingDevice) cannot run on worker threads
	}
	// Pasture3DData registers this key with the SAME constant, so the value the UI shows and the value
	// this reader falls back to are one number in one place.
	const int dflt = Pasture3DData::GRAPH_GPU_THRESHOLD_DEFAULT;
	ProjectSettings *ps = ProjectSettings::get_singleton();
	if (!ps) {
		return dflt;
	}
	return (int)ps->get_setting("pasture_3d/performance/graph_gpu_threshold", dflt);
}

// One device, one shader compile, for every GPU-backed solver in this file.
//
// Every dispatch site below used to hold its own `static Pasture3DGraphGPU s_gpu`, so a scene touching
// the seven geo primitives plus hydraulic plus the graph paid NINE `create_local_rendering_device()`
// calls and nine full grid-shader compiles - seven of them never dispatched, each holding its own VRAM
// until static destruction, which runs after `RenderingServer` may already be gone. The class is lazily
// initialised and carries no state between calls, so sharing one changes nothing but the count.
static Pasture3DGraphGPU &graph_gpu() {
	static Pasture3DGraphGPU s_gpu;
	return s_gpu;
}

// The "try GPU above the threshold, else CPU" policy, once. It used to be written out nine times, so a
// new bail condition was a nine-site edit and a site missed out of that nine was silent.
template <typename T, typename TGpu, typename TCpu>
static T dispatch_or_cpu(int p_gw, int p_gh, TGpu p_gpu, TCpu p_cpu) {
	const int threshold = graph_gpu_threshold();
	if (threshold > 0 && (int64_t)p_gw * p_gh >= (int64_t)threshold) {
		T out;
		if (p_gpu(out)) {
			return out;
		}
	}
	return p_cpu();
}

PackedFloat32Array graph_eval_grid_best(const GraphProgram &p_prog, int p_gw, int p_gh, const Rect2 &p_rect,
		const PackedFloat32Array &p_input) {
	if (p_prog.has_frozen || p_prog.has_parts) {
		// The GPU evaluator has no freeze table: it would re-solve a FROZEN slot rather than serve it. Nor
		// a dead-segment flag: it would join the parts of a multi-part PATH.
		return graph_eval_grid(p_prog, p_gw, p_gh, p_rect, p_input);
	}
	return dispatch_or_cpu<PackedFloat32Array>(
			p_gw, p_gh,
			[&](PackedFloat32Array &r_out) { return graph_gpu().eval_grid(p_prog, p_gw, p_gh, p_rect, p_input, r_out); },
			[&]() { return graph_eval_grid(p_prog, p_gw, p_gh, p_rect, p_input); });
}

ErosionHydraulicResult erosion_hydraulic_solve_best(const PackedFloat32Array &p_surface,
		int p_gw, int p_gh, const Rect2 &p_rect, const ErosionHydraulicParams &p_params) {
	return dispatch_or_cpu<ErosionHydraulicResult>(
			p_gw, p_gh,
			[&](ErosionHydraulicResult &r_res) { return graph_gpu().eval_hydraulic(p_surface, p_gw, p_gh, p_rect, p_params, r_res); },
			[&]() { return erosion_hydraulic_solve(p_surface, p_gw, p_gh, p_rect, p_params); });
}

bool mountain_cone_eval_gpu(int p_gw, int p_gh, const Rect2 &p_rect, const MountainConeParams &p_params,
		PackedFloat32Array &r_out) {
	if (p_gw < 1 || p_gh < 1) {
		return false;
	}
	Pasture3DGraphGPU &s_gpu = graph_gpu();

	// Fill the GPU param block exactly as mountain_cone_solve derives its host-side constants, so the two
	// paths agree to GPU-float tolerance. octaves is Nyquist-capped identically (shared header helper).
	const float scale = p_params.scale;
	const float kw = p_params.peak_kw / scale;
	const float lacunarity = 2.0f;
	const float alpha = p_params.angle * 0.0174532925f;
	const int n = p_gw * p_gh;

	GeoGpuParams gp;
	gp.op = 0; // MountainCone
	gp.octaves = nyquist_octave_cap(p_params.octaves, kw, lacunarity, std::min(p_gw, p_gh));
	gp.seed_u = wang_hash((uint32_t)p_params.seed);
	gp.flags = (p_params.dx.size() == n ? 1 : 0) |
			(p_params.dy.size() == n ? 2 : 0) |
			(p_params.envelope.size() == n ? 4 : 0);
	gp.elevation = p_params.elevation;
	gp.scale = scale;
	gp.kw = kw;
	gp.cos_alpha = std::cos(alpha);
	gp.sin_alpha = std::sin(alpha);
	gp.gamma = p_params.gamma;
	gp.persistence = 0.5f;
	gp.lacunarity = lacunarity;
	gp.base_noise_amp = p_params.base_noise_amp;
	gp.cone_alpha = p_params.cone_alpha;
	gp.ridge_amp = p_params.ridge_amp;
	gp.center_x = p_params.center.x;
	gp.center_y = p_params.center.y;

	PackedFloat32Array out2;
	return s_gpu.eval_geo(gp, p_gw, p_gh, p_params.dx, p_params.dy, p_params.envelope, r_out, out2);
}

PackedFloat32Array mountain_cone_solve_best(int p_gw, int p_gh, const Rect2 &p_rect,
		const MountainConeParams &p_params) {
	return dispatch_or_cpu<PackedFloat32Array>(
			p_gw, p_gh,
			[&](PackedFloat32Array &r_out) { return mountain_cone_eval_gpu(p_gw, p_gh, p_rect, p_params, r_out); },
			[&]() { return mountain_cone_solve(p_gw, p_gh, p_rect, p_params); });
}

bool mountain_inselberg_eval_gpu(int p_gw, int p_gh, const Rect2 &p_rect, const MountainInselbergParams &p_params,
		PackedFloat32Array &r_out) {
	if (p_gw < 1 || p_gh < 1) return false;
	Pasture3DGraphGPU &s_gpu = graph_gpu();

	const float scale = p_params.scale;
	const float kw = 2.6f / scale;
	const float lacunarity = 2.0f;
	const float alpha = p_params.angle * 0.0174532925f;
	const int n = p_gw * p_gh;

	GeoGpuParams gp;
	gp.op = 1; // MountainInselberg
	gp.octaves = nyquist_octave_cap(p_params.octaves, kw, lacunarity, std::min(p_gw, p_gh));
	gp.seed_u = wang_hash((uint32_t)p_params.seed);
	gp.flags = (p_params.dx.size() == n ? 1 : 0) |
			(p_params.dy.size() == n ? 2 : 0);
	gp.elevation = p_params.elevation;
	gp.scale = scale;
	gp.kw = kw;
	gp.cos_alpha = std::cos(alpha);
	gp.sin_alpha = std::sin(alpha);
	gp.gamma = p_params.gamma;
	gp.persistence = 0.5f;
	gp.lacunarity = lacunarity;
	gp.base_noise_amp = p_params.base_noise_amp;
	gp.bulk_amp = p_params.bulk_amp;
	gp.center_x = p_params.center.x;
	gp.center_y = p_params.center.y;

	PackedFloat32Array out2;
	return s_gpu.eval_geo(gp, p_gw, p_gh, p_params.dx, p_params.dy, PackedFloat32Array(), r_out, out2);
}

PackedFloat32Array mountain_inselberg_solve_best(int p_gw, int p_gh, const Rect2 &p_rect,
		const MountainInselbergParams &p_params) {
	return dispatch_or_cpu<PackedFloat32Array>(
			p_gw, p_gh,
			[&](PackedFloat32Array &r_out) { return mountain_inselberg_eval_gpu(p_gw, p_gh, p_rect, p_params, r_out); },
			[&]() { return mountain_inselberg_solve(p_gw, p_gh, p_rect, p_params); });
}

bool mountain_range_radial_eval_gpu(int p_gw, int p_gh, const Rect2 &p_rect, const MountainRangeRadialParams &p_params,
		Array &r_out) {
	if (p_gw < 1 || p_gh < 1) return false;
	Pasture3DGraphGPU &s_gpu = graph_gpu();

	const float lacunarity = p_params.lacunarity;
	const int n = p_gw * p_gh;

	GeoGpuParams gp;
	gp.op = 2; // MountainRangeRadial
	gp.octaves = nyquist_octave_cap(p_params.octaves, std::max(p_params.kw_x, p_params.kw_y), lacunarity, std::min(p_gw, p_gh));
	gp.seed_u = wang_hash((uint32_t)p_params.seed);
	gp.flags = (p_params.ctrl_param.size() == n ? 1 : 0) |
			(p_params.dx.size() == n ? 2 : 0) |
			(p_params.dy.size() == n ? 4 : 0);
	gp.elevation = p_params.elevation;
	gp.kw = p_params.kw_x;
	gp.kw2 = p_params.kw_y;
	gp.half_width = p_params.half_width;
	gp.angle_spread_ratio = p_params.angle_spread_ratio;
	gp.core_size_ratio = p_params.core_size_ratio;
	gp.weight = p_params.weight;
	gp.persistence = p_params.persistence;
	gp.lacunarity = lacunarity;
	gp.center_x = p_params.center.x;
	gp.center_y = p_params.center.y;

	PackedFloat32Array h_out, a_out;
	if (s_gpu.eval_geo(gp, p_gw, p_gh, p_params.ctrl_param, p_params.dx, p_params.dy, h_out, a_out)) {
		r_out.clear();
		r_out.append(h_out);
		r_out.append(a_out);
		return true;
	}
	return false;
}

Array mountain_range_radial_solve_best(int p_gw, int p_gh, const Rect2 &p_rect,
		const MountainRangeRadialParams &p_params) {
	return dispatch_or_cpu<Array>(
			p_gw, p_gh,
			[&](Array &r_out) { return mountain_range_radial_eval_gpu(p_gw, p_gh, p_rect, p_params, r_out); },
			[&]() { return mountain_range_radial_solve(p_gw, p_gh, p_rect, p_params); });
}

bool mountain_tibesti_eval_gpu(int p_gw, int p_gh, const Rect2 &p_rect, const MountainTibestiParams &p_params,
		PackedFloat32Array &r_out) {
	if (p_gw < 1 || p_gh < 1) return false;
	Pasture3DGraphGPU &s_gpu = graph_gpu();

	const float scale = p_params.scale;
	const float kw_base = p_params.peak_kw / scale;
	const float kw_noise4 = 4.0f / scale;
	const float kw_noise2 = 2.0f / scale;
	const float lacunarity = 2.0f;
	const float alpha = p_params.angle * 0.0174532925f;
	const int n = p_gw * p_gh;
	const int shape_min = std::min(p_gw, p_gh);

	GeoGpuParams gp;
	gp.op = 3; // MountainTibesti
	gp.octaves = nyquist_octave_cap(p_params.octaves, kw_base, lacunarity, shape_min);
	gp.octaves2 = nyquist_octave_cap(p_params.octaves, kw_noise4, lacunarity, shape_min);
	gp.octaves3 = nyquist_octave_cap(p_params.octaves, kw_noise2, lacunarity, shape_min);
	gp.seed_u = wang_hash((uint32_t)p_params.seed);
	gp.flags = (p_params.dx.size() == n ? 1 : 0) |
			(p_params.dy.size() == n ? 2 : 0);
	gp.elevation = p_params.elevation;
	gp.scale = scale;
	gp.kw = kw_base;
	gp.cos_alpha = std::cos(alpha);
	gp.sin_alpha = std::sin(alpha);
	gp.angle_spread_ratio = p_params.angle_spread_ratio;
	gp.gamma = p_params.gamma;
	gp.persistence = 0.5f;
	gp.lacunarity = lacunarity;
	gp.base_noise_amp = p_params.base_noise_amp;
	gp.bulk_amp = p_params.bulk_amp;
	gp.center_x = p_params.center.x;
	gp.center_y = p_params.center.y;

	PackedFloat32Array out2;
	return s_gpu.eval_geo(gp, p_gw, p_gh, p_params.dx, p_params.dy, PackedFloat32Array(), r_out, out2);
}

PackedFloat32Array mountain_tibesti_solve_best(int p_gw, int p_gh, const Rect2 &p_rect,
		const MountainTibestiParams &p_params) {
	return dispatch_or_cpu<PackedFloat32Array>(
			p_gw, p_gh,
			[&](PackedFloat32Array &r_out) { return mountain_tibesti_eval_gpu(p_gw, p_gh, p_rect, p_params, r_out); },
			[&]() { return mountain_tibesti_solve(p_gw, p_gh, p_rect, p_params); });
}

bool mountain_stump_eval_gpu(int p_gw, int p_gh, const Rect2 &p_rect, const MountainStumpParams &p_params,
		PackedFloat32Array &r_out) {
	if (p_gw < 1 || p_gh < 1) return false;
	Pasture3DGraphGPU &s_gpu = graph_gpu();

	const float scale = p_params.scale;
	const float kw = p_params.peak_kw / scale;
	const float lacunarity = 2.0f;
	const float alpha = p_params.angle * 0.0174532925f;
	const int n = p_gw * p_gh;

	GeoGpuParams gp;
	gp.op = 4; // MountainStump
	gp.octaves = nyquist_octave_cap(p_params.octaves, kw, lacunarity, std::min(p_gw, p_gh));
	gp.seed_u = wang_hash((uint32_t)p_params.seed);
	gp.flags = (p_params.dx.size() == n ? 1 : 0) |
			(p_params.dy.size() == n ? 2 : 0);
	gp.elevation = p_params.elevation;
	gp.scale = scale;
	gp.kw = kw;
	gp.cos_alpha = std::cos(alpha);
	gp.sin_alpha = std::sin(alpha);
	gp.gamma = p_params.gamma;
	gp.persistence = 0.5f;
	gp.lacunarity = lacunarity;
	gp.base_noise_amp = p_params.base_noise_amp;
	gp.ridge_amp = p_params.ridge_amp;
	gp.k_smoothing = p_params.k_smoothing;
	gp.center_x = p_params.center.x;
	gp.center_y = p_params.center.y;

	PackedFloat32Array out2;
	return s_gpu.eval_geo(gp, p_gw, p_gh, p_params.dx, p_params.dy, PackedFloat32Array(), r_out, out2);
}

PackedFloat32Array mountain_stump_solve_best(int p_gw, int p_gh, const Rect2 &p_rect,
		const MountainStumpParams &p_params) {
	return dispatch_or_cpu<PackedFloat32Array>(
			p_gw, p_gh,
			[&](PackedFloat32Array &r_out) { return mountain_stump_eval_gpu(p_gw, p_gh, p_rect, p_params, r_out); },
			[&]() { return mountain_stump_solve(p_gw, p_gh, p_rect, p_params); });
}

bool shattered_peak_eval_gpu(int p_gw, int p_gh, const Rect2 &p_rect, const ShatteredPeakParams &p_params,
		PackedFloat32Array &r_out) {
	if (p_gw < 1 || p_gh < 1) return false;
	Pasture3DGraphGPU &s_gpu = graph_gpu();

	const float scale = p_params.scale;
	const float kw = p_params.peak_kw / scale;
	const float lacunarity = 2.0f;
	const float alpha = p_params.angle * 0.0174532925f;
	const int n = p_gw * p_gh;

	GeoGpuParams gp;
	gp.op = 5; // ShatteredPeak
	gp.octaves = nyquist_octave_cap(p_params.octaves, kw, lacunarity, std::min(p_gw, p_gh));
	gp.seed_u = wang_hash((uint32_t)p_params.seed);
	gp.flags = (p_params.dx.size() == n ? 1 : 0) |
			(p_params.dy.size() == n ? 2 : 0);
	gp.elevation = p_params.elevation;
	gp.scale = scale;
	gp.kw = kw;
	gp.cos_alpha = std::cos(alpha);
	gp.sin_alpha = std::sin(alpha);
	gp.gamma = p_params.gamma;
	gp.persistence = 0.5f;
	gp.lacunarity = lacunarity;
	gp.base_noise_amp = p_params.base_noise_amp;
	gp.bulk_amp = p_params.bulk_amp;
	gp.center_x = p_params.center.x;
	gp.center_y = p_params.center.y;

	PackedFloat32Array out2;
	return s_gpu.eval_geo(gp, p_gw, p_gh, p_params.dx, p_params.dy, PackedFloat32Array(), r_out, out2);
}

PackedFloat32Array shattered_peak_solve_best(int p_gw, int p_gh, const Rect2 &p_rect,
		const ShatteredPeakParams &p_params) {
	return dispatch_or_cpu<PackedFloat32Array>(
			p_gw, p_gh,
			[&](PackedFloat32Array &r_out) { return shattered_peak_eval_gpu(p_gw, p_gh, p_rect, p_params, r_out); },
			[&]() { return shattered_peak_solve(p_gw, p_gh, p_rect, p_params); });
}

bool caldera_eval_gpu(int p_gw, int p_gh, const Rect2 &p_rect, const CalderaParams &p_params,
		PackedFloat32Array &r_out) {
	if (p_gw < 1 || p_gh < 1) return false;
	Pasture3DGraphGPU &s_gpu = graph_gpu();

	const int n = p_gw * p_gh;

	GeoGpuParams gp;
	gp.op = 6; // Caldera
	gp.flags = (p_params.noise.size() == n ? 1 : 0);
	gp.elevation = p_params.elevation;
	gp.radius = p_params.radius;
	gp.sigma_inner = p_params.sigma_inner;
	gp.sigma_outer = p_params.sigma_outer;
	gp.z_bottom = p_params.z_bottom;
	gp.noise_r_amp = p_params.noise_r_amp;
	gp.noise_z_ratio = p_params.noise_z_ratio;
	gp.center_x = p_params.center.x;
	gp.center_y = p_params.center.y;

	PackedFloat32Array out2;
	return s_gpu.eval_geo(gp, p_gw, p_gh, p_params.noise, PackedFloat32Array(), PackedFloat32Array(), r_out, out2);
}

PackedFloat32Array caldera_solve_best(int p_gw, int p_gh, const Rect2 &p_rect,
		const CalderaParams &p_params) {
	return dispatch_or_cpu<PackedFloat32Array>(
			p_gw, p_gh,
			[&](PackedFloat32Array &r_out) { return caldera_eval_gpu(p_gw, p_gh, p_rect, p_params, r_out); },
			[&]() { return caldera_solve(p_gw, p_gh, p_rect, p_params); });
}

} // namespace godot

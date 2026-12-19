// Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.

#ifndef PASTURE3D_UTIL_CLASS_H
#define PASTURE3D_UTIL_CLASS_H

#include <godot_cpp/classes/array_mesh.hpp>
#include <godot_cpp/classes/image.hpp>
#include <godot_cpp/classes/node.hpp>
#include <godot_cpp/classes/resource_loader.hpp>
#include <godot_cpp/variant/utility_functions.hpp>

#include "constants.h"
#include "generated_texture.h"
// Pasture3DPathCarveParams is not named in this header, but path_carve_grid forwards to a kernel
// declared there and the enum values are what its callers pass; including it keeps the two together.
#include "pasture_3d_path_carve.h"

class Pasture3D;

// This file holds stateless utility functions for both C++ and GDScript
// The class exposes static member and inline functions to GDscript
// The inline functions below are not part of the class but are in the namespace, eg bilerp
// However some of these inline functions are also exposed to GDScript

class Pasture3DUtil : public Object {
	GDCLASS(Pasture3DUtil, Object);
	CLASS_NAME_STATIC("Pasture3DUtil");

public:
	// Print info to the console
	static void print_arr(const String &p_name, const Array &p_arr, const int p_level = 2); // Level 2: DEBUG
	static void print_dict(const String &p_name, const Dictionary &p_dict, const int p_level = 2); // Level 2: DEBUG
	static void dump_gentex(const GeneratedTexture &p_gen, const String &p_name = "");
	static void dump_maps(const TypedArray<Image> &p_maps, const String &p_name = "");

	// String functions
	static Vector2i filename_to_location(const String &p_filename);
	static Vector2i string_to_location(const String &p_string);
	static String location_to_filename(const Vector2i &p_region_loc);
	static String location_to_layer_filename(const Vector2i &p_region_loc);
	static String location_to_string(const Vector2i &p_region_loc);
	static PackedStringArray get_files(const String &p_dir, const String &p_glob = "*");

	// Editor-only non-destructive layer files (see PASTURE3D_LAYERS_GUIDE.md §7.1). The manifest holds
	// ordered layer metadata; per-region slices hold each upper layer's sparse pixel tiles.
	static inline const char *LAYER_MANIFEST_FILENAME = "pasture3d_layers.res";
	static inline const char *LAYER_FILE_PREFIX = "pasture3d_layers";
	// Every region on disk, loaded or not (PASTURE3D_REGION_STREAMING_AND_TYPES_SPEC.md §A).
	static inline const char *REGION_INDEX_FILENAME = "pasture3d_region_index.res";

	// Image operations
	static Ref<Image> black_to_alpha(const Ref<Image> &p_image);
	static Vector2 get_min_max(const Ref<Image> &p_image);
	static Ref<Image> get_thumbnail(const Ref<Image> &p_image, const Vector2i &p_size = V2I(256));
	static Ref<Image> get_filled_image(const Vector2i &p_size,
			const Color &p_color = COLOR_BLACK,
			const bool p_create_mipmaps = true,
			const Image::Format p_format = Image::FORMAT_MAX);
	static Ref<Image> load_image(const String &p_file_name, const int p_cache_mode = ResourceLoader::CACHE_MODE_IGNORE,
			const Vector2 &p_r16_height_range = Vector2(0.f, 255.f), const Vector2i &p_r16_size = V2I_ZERO);
	static Ref<Image> pack_image(const Ref<Image> &p_src_rgb,
			const Ref<Image> &p_src_a,
			const Ref<Image> &p_src_ao,
			const bool p_invert_green = false,
			const bool p_invert_alpha = false,
			const bool p_normalize_alpha = false,
			const int p_alpha_channel = 0,
			const int p_ao_channel = 0);
	static Ref<Image> luminance_to_height(const Ref<Image> &p_src_rgb);
	static void benchmark(Pasture3D *p_terrain);

	// Water-body surface meshing (PASTURE3D_WATER_BODIES_SPEC.md §12 q1).
	//
	// The O(area) half of Pasture3DPool.rebuild(): a uniform grid clipped to a closed loop, with
	// interior lattice points shared between the four cells that touch them and boundary cells
	// exactly clipped and triangulated. The GDScript implementation in connectors/pasture3d_pool.gd stays as
	// the A/B oracle -- selected by `force_gdscript_mesh` -- exactly as force_gdscript_raster does
	// for the brushes, so the two can be compared on the same inputs at any time.
	//
	// Deliberately takes the polygon and the grid rather than the node: policy (vertex spacing, the
	// vertex ceiling, which curve, the configuration warnings) stays in the authoring node, and this
	// owns only the loop that costs milliseconds. That split is also what makes the A/B exact --
	// both implementations are handed identical inputs.
	static Ref<ArrayMesh> build_pool_mesh(const PackedVector2Array &p_poly, const Vector2 &p_min,
			const real_t p_spacing, const int p_grid_w, const int p_grid_h);

	// The same mask that mesher walks, for O(1) containment. See the .cpp.
	static PackedByteArray build_inside_mask(const PackedVector2Array &p_poly, const Vector2 &p_min,
			const real_t p_spacing, const int p_grid_w, const int p_grid_h);

	// The shore mask's signed distance field: the alternative to meshing an outline at all.
	// Negative inside. See the .cpp for the banding, the encoding and why both exist.
	//
	// bench/shore_sdf.gd is the GDScript oracle, kept for the same reason pool.gd's mesher is:
	// bench/WaterShoreRebuildProbe.gd renders both and requires the waterline to land in the
	// same place, so a port that silently diverges cannot pass.
	static Ref<Image> build_shore_sdf(const PackedVector2Array &p_poly, const Vector2 &p_min,
			const real_t p_texel, const int p_texels, const real_t p_range,
			const int p_exact_band = 2, const bool p_half_float = true,
			const bool p_sqrt_encoding = false);
	// The tiled shore field (PASTURE3D_REGION_STREAMING_AND_TYPES_SPEC.md §I, large lakes): classifies a grid
	// of p_count square tiles of p_tile metres from p_origin, row-major. 1 = the shore passes within p_margin
	// of the tile (it needs a baked field), -1 = wholly inside the polygon, 0 = wholly outside. So a lake's
	// field costs its shore length, not its area.
	static PackedInt32Array classify_shore_tiles(const PackedVector2Array &p_poly, const Vector2 &p_origin,
			const real_t p_tile, const Vector2i &p_count, const real_t p_margin);

	// Native terrain-graph CELL-RUN evaluator (PASTURE3D_TERRAIN_GRAPH_SPEC.md §6, C++ parity step). Given
	// a program compiled by Pasture3DTerrainGraph.compile_cell_program, evaluate the whole `p_gw x p_gh`
	// field over `p_rect` in C++. The GDScript folded evaluator (Pasture3DTerrainGraph.evaluate) is the A/B
	// oracle — GraphCppParityGate holds the two to 1e-4 m. Returns a flat 0 field for an empty/malformed
	// program, the same defined nothing the oracle returns for a missing output. Bound so a headless gate
	// can compare the paths directly, before the live bake path routes through native (which awaits the
	// grid-node interleave + GPU backend).
	static PackedFloat32Array graph_cell_eval_grid(const Dictionary &p_program, const int p_gw,
			const int p_gh, const Rect2 &p_rect);

	// Native WHOLE-graph evaluator (the grid-pass interleave): materialises every node — Input / Smooth /
	// Output included — so a graph carrying a grid node runs end-to-end in C++. `p_program` comes from
	// Pasture3DTerrainGraph.compile_graph_program; `p_input` feeds Input nodes. The GDScript `_eval_unfolded`
	// is the A/B oracle (GraphNativeGraphGate). Bound for the gate and for the native rasteriser.
	// The op vocabulary: GDScript op tag -> GraphCellOpType id, for EVERY op the native evaluator
	// implements. GDScript used to hand-type these 70 ids in `_lower_node_op` and restate the set again
	// as a `SUPPORTED` allow-list; an id typed wrong lowered the wrong kernel, and an op missing from the
	// allow-list silently dropped the WHOLE graph to the script evaluator. Both are now one C++ list.
	static Dictionary graph_op_ids();

	static PackedFloat32Array graph_eval_grid(const Dictionary &p_program, const int p_gw, const int p_gh,
			const Rect2 &p_rect, const PackedFloat32Array &p_input);

	// graph_eval_grid for a program carrying a freeze table: {"field", "frozen": Array of reports}, one report
	// per FROZEN solver slot ({node_id, key, served, stale[, channels]}). Stateless, so a worker may call it;
	// the host adopts the reports on the main thread (Pasture3DTerrainGraph.adopt_native_freeze).
	static Dictionary graph_eval_grid_frozen(const Dictionary &p_program, const int p_gw, const int p_gh,
			const Rect2 &p_rect, const PackedFloat32Array &p_input);

	// Single-pass multi-tap graph evaluator: evaluate one program ONCE and return several nodes' buffers at
	// once, keyed by SSA slot ({int -> PackedFloat32Array}). Backs the graph editor's inline node previews —
	// N open previews cost one evaluation, not N. Empty Dictionary when the program cannot be built.
	// `tap_channels` names the output CHANNEL of each requested slot (V2, spec §8) — 0 (or absent) is the
	// slot's own output, 1.. are the aux channels a multi-output op publishes (Erosion: 1=flow, 2=ero,
	// 3=dep, 4=wet). A tapped channel is ALLOCATED because it was tapped; without that half the op skips
	// writing it and the tap returns zeros, which for `flow` reads as calm water rather than as no answer.
	static Dictionary graph_eval_grid_taps(const Dictionary &p_program, const int p_gw, const int p_gh,
			const Rect2 &p_rect, const PackedFloat32Array &p_input, const PackedInt32Array &p_tap_slots,
			const PackedInt32Array &p_tap_channels = PackedInt32Array());

	// GPU whole-graph evaluator (RenderingDevice). Same program/inputs as graph_eval_grid, run on a local
	// RD. Returns an EMPTY array when the GPU path is unavailable (headless/no driver) or fails, so a caller
	// falls back to the CPU. Bound for GraphGpuParityGate (run NON-headless). See pasture_3d_graph_gpu.
	static PackedFloat32Array graph_eval_grid_gpu(const Dictionary &p_program, const int p_gw, const int p_gh,
			const Rect2 &p_rect, const PackedFloat32Array &p_input);

	// The shared distance metric and repeat modes (pasture_3d_distance_metric.h), exposed ONLY so
	// GraphDistanceMetricGate can hold the C++ copy against the GDScript oracle. Metrics 4-7 have no kernel
	// caller until the Gradient node exists, so without these they would be untested code. Not used by any
	// node. `p_b` is an end point; the direction is derived here, which is what exercises the +X fallback.
	static PackedFloat32Array graph_distance_metric_grid(const int p_metric, const int p_gw, const int p_gh,
			const Rect2 &p_rect, const Vector2 &p_a, const Vector2 &p_b);
	static PackedFloat32Array graph_repeat_values(const int p_mode, const PackedFloat32Array &p_values);

	// The cell-count crossover at or above which the graph takes the GPU route, AS THE CALLING THREAD
	// SEES IT — 0 off the main thread, because RenderingDevice is main-thread only. Bound so
	// GraphWorkerThreadGate can assert that refusal instead of assuming it, and so an operator can read
	// back the `pasture_3d/performance/graph_gpu_threshold` setting GraphGpuBenchGate tells them to set.
	static int gd_graph_gpu_threshold();
	// Color Ramp's per-cell mapping (gradient spec §7.2): `p_field` through the lowered stop table
	// ([offset, r, g, b, a] x n) with p3d_ramp_sample. A non-finite cell takes the colour at offset 0; no stops
	// gives grey t.
	static PackedColorArray color_ramp_cells(const PackedFloat32Array &p_field, const PackedFloat32Array &p_stops,
			const int p_n, const int p_mode, const int p_space, const double p_in_min, const double p_in_max,
			const int p_repeat);

	// Color Blend's per-cell fold: out = lerp(a, fold(a, b), clamp(mask)*strength), the GDScript
	// ColorBlend._fold arithmetic channel for channel. `p_a` / `p_b` are a Color or a PackedColorArray; a
	// short array reads the fallback past its end. A non-finite mask cell is 0 (the node's unwired answer is A).
	static PackedColorArray color_blend_cells(const Variant &p_a, const Variant &p_b, const PackedFloat32Array &p_mask,
			const int p_n, const int p_mode, const double p_strength, const Color &p_fallback_a,
			const Color &p_fallback_b);

	// The cap every native parallel region honours (0 = every hardware thread), and a count of the regions
	// that actually split. Bound so a gate can run a kernel at 1 thread and at N and prove both halves of a
	// threading claim: the answers match bit for bit, AND the threaded arm really ran threaded.
	static void gd_set_max_threads(const int p_count);
	static int gd_get_max_threads();
	static int64_t gd_parallel_dispatch_count();

	// Stream-power fluvial erosion for the graph-native Erosion SOLVER node. A thin binding over the native
	// erosion_solve (the same solver the brush erosion modifier and Pasture3DSim run — one implementation),
	// so the GDScript Erosion node can solve without reimplementing it. `p_z` is the absolute surface
	// (gw*gh, row-major); a NaN cell is a no-data outlet (water leaves there), and it is restored as NaN in
	// the returned height so the graph's brush-loop boundary survives. `p_params` is read by
	// erosion_params_from_dict (iterations / erosion_rate / area_exponent / diffusion / deposition /
	// erodability_*). Returns { ok:bool, z, flow, ero, dep, wet } — the eroded height plus the four channels
	// in the units the brush publishes (flow m², ero/dep positive metres, wet = lake depth). An empty/failed
	// solve returns { ok:false }.
	static Dictionary erosion_solve_grid(const PackedFloat32Array &p_z, const int p_gw, const int p_gh,
			const double p_cell_size, const Dictionary &p_params, const PackedFloat32Array &p_erodability);

	// Native grid hydraulic erosion solver (MUSGRAVE or PIPE).
	// Returns { ok:bool, height, eroded, deposited, flow } -- all in metres; see ErosionHydraulicResult.
	static Dictionary erosion_hydraulic_solve_grid(const PackedFloat32Array &p_surface, const int p_gw,
			const int p_gh, const Rect2 &p_rect, const Dictionary &p_params);

	// Native Particle Hydraulic Erosion solver (Lagrangian droplet model). Returns { ok:bool, height, sediment, flow, water_depth }.
	static Dictionary hydraulic_particle_solve_grid(const PackedFloat32Array &p_surface, const int p_gw,
			const int p_gh, const Rect2 &p_rect, const Dictionary &p_params);

	// Native Logarithmic Stream Power Erosion solver. Returns { ok:bool, height, channel_mask, flow_accumulation }.
	static Dictionary hydraulic_stream_log_solve_grid(const PackedFloat32Array &p_surface, const int p_gw,
			const int p_gh, const Rect2 &p_rect, const Dictionary &p_params);

	// Native Salève Structural Hydraulic Erosion solver. Returns { ok:bool, height, eroded_rock, sediment }.
	static Dictionary hydraulic_saleve_solve_grid(const PackedFloat32Array &p_surface, const int p_gw,
			const int p_gh, const Rect2 &p_rect, const Dictionary &p_params);
	// Native Salève Hydraulic Erosion (uplift + stream power). Returns { ok, height, eroded_rock, drainage_area,
	// steps, vertex_count } plus the vertex network with params.debug_network.
	static Dictionary saleve_stream_power_solve_grid(const PackedFloat32Array &p_surface, const int p_gw,
			const int p_gh, const Rect2 &p_rect, const Dictionary &p_params);

	// Native Geological Primitives generators.
	static PackedFloat32Array mountain_cone_generate_grid(const int p_gw, const int p_gh, const Rect2 &p_rect, const Dictionary &p_params);
	static PackedFloat32Array mountain_cone_generate_grid_best(const int p_gw, const int p_gh, const Rect2 &p_rect, const Dictionary &p_params);
	static PackedFloat32Array mountain_cone_generate_grid_gpu(const int p_gw, const int p_gh, const Rect2 &p_rect, const Dictionary &p_params);

	static PackedFloat32Array mountain_inselberg_generate_grid(const int p_gw, const int p_gh, const Rect2 &p_rect, const Dictionary &p_params);
	static PackedFloat32Array mountain_inselberg_generate_grid_best(const int p_gw, const int p_gh, const Rect2 &p_rect, const Dictionary &p_params);
	static PackedFloat32Array mountain_inselberg_generate_grid_gpu(const int p_gw, const int p_gh, const Rect2 &p_rect, const Dictionary &p_params);

	static Array mountain_range_radial_generate_grid(const int p_gw, const int p_gh, const Rect2 &p_rect, const Dictionary &p_params);
	static Array mountain_range_radial_generate_grid_best(const int p_gw, const int p_gh, const Rect2 &p_rect, const Dictionary &p_params);
	static Array mountain_range_radial_generate_grid_gpu(const int p_gw, const int p_gh, const Rect2 &p_rect, const Dictionary &p_params);

	static PackedFloat32Array mountain_tibesti_generate_grid(const int p_gw, const int p_gh, const Rect2 &p_rect, const Dictionary &p_params);
	static PackedFloat32Array mountain_tibesti_generate_grid_best(const int p_gw, const int p_gh, const Rect2 &p_rect, const Dictionary &p_params);
	static PackedFloat32Array mountain_tibesti_generate_grid_gpu(const int p_gw, const int p_gh, const Rect2 &p_rect, const Dictionary &p_params);

	static PackedFloat32Array mountain_stump_generate_grid(const int p_gw, const int p_gh, const Rect2 &p_rect, const Dictionary &p_params);
	static PackedFloat32Array mountain_stump_generate_grid_best(const int p_gw, const int p_gh, const Rect2 &p_rect, const Dictionary &p_params);
	static PackedFloat32Array mountain_stump_generate_grid_gpu(const int p_gw, const int p_gh, const Rect2 &p_rect, const Dictionary &p_params);

	static PackedFloat32Array shattered_peak_generate_grid(const int p_gw, const int p_gh, const Rect2 &p_rect, const Dictionary &p_params);
	static PackedFloat32Array shattered_peak_generate_grid_best(const int p_gw, const int p_gh, const Rect2 &p_rect, const Dictionary &p_params);
	static PackedFloat32Array shattered_peak_generate_grid_gpu(const int p_gw, const int p_gh, const Rect2 &p_rect, const Dictionary &p_params);

	static PackedFloat32Array caldera_generate_grid(const int p_gw, const int p_gh, const Rect2 &p_rect, const Dictionary &p_params);
	static PackedFloat32Array caldera_generate_grid_best(const int p_gw, const int p_gh, const Rect2 &p_rect, const Dictionary &p_params);
	static PackedFloat32Array caldera_generate_grid_gpu(const int p_gw, const int p_gh, const Rect2 &p_rect, const Dictionary &p_params);

	// GPU-accelerated Hydraulic Erosion solver (RenderingDevice compute shader). Returns { ok:bool, height, sediment, flow } or { ok:false }.
	static Dictionary erosion_hydraulic_solve_grid_gpu(const PackedFloat32Array &p_surface, const int p_gw,
			const int p_gh, const Rect2 &p_rect, const Dictionary &p_params);

	// Automatic 3-tier best Hydraulic Erosion solver (GPU -> C++ -> GDScript fallback).
	static Dictionary erosion_hydraulic_solve_grid_best(const PackedFloat32Array &p_surface, const int p_gw,
			const int p_gh, const Rect2 &p_rect, const Dictionary &p_params);

	// Native Priority-Flood depression filling filter.
	static PackedFloat32Array depression_filling_grid(const PackedFloat32Array &p_surface, const int p_gw,
			const int p_gh, const Rect2 &p_rect, const double p_epsilon_slope, const double p_fill_depth_limit,
			const double p_amount);

	// Native Lake Flooding & Shoreline extraction solver. Returns { ok:bool, height, water_depth, shoreline, contours }.
	static Dictionary lake_flooding_grid(const PackedFloat32Array &p_surface, const int p_gw, const int p_gh,
			const Rect2 &p_rect, const int p_flood_mode, const double p_water_elevation,
			const double p_flood_percent, const double p_shoreline_width);

	// Native Stream Extraction & Thalweg routing solver. Returns { ok:bool, height, channel_mask, flow_rate, stream_points }.
	static Dictionary stream_extraction_grid(const PackedFloat32Array &p_surface, const int p_gw, const int p_gh,
			const Rect2 &p_rect, const double p_min_catchment_cells, const double p_carve_depth,
			const double p_channel_width, const double p_bank_falloff);

	// DLA massif growth, the C++ port of Pasture3DReliefDLA.grow_into. `params` carries the relief's
	// properties plus host_ex/host_ez and, when seeding, seed_surface/seed_gw/seed_gh/frame.
	// Returns { field, n, dims } exactly as grow_into's state does.
	static Dictionary dla_grow_field(const Dictionary &p_params);
	// For GraphDLANativeParityGate: the port's random stream, `count` rounds of [randi, randf, randfn(0, dev)].
	static PackedFloat64Array dla_rng_probe(int64_t p_seed, int p_count, double p_dev);

	// Native Thermal Erosion solver. Returns { ok:bool, height, talus }.
	static Dictionary erosion_thermal_solve_grid(const PackedFloat32Array &p_surface, const PackedFloat32Array &p_hardness,
			const int p_gw, const int p_gh, const Rect2 &p_rect, const double p_talus_angle_deg,
			const int p_iterations, const double p_settling_rate);

	// Native Angle-of-Repose Talus Projection filter.
	// Transform — affine resample of a height grid (spec §4.1).
	static PackedFloat32Array transform_grid(const PackedFloat32Array &p_surface, int p_gw, int p_gh,
			const Rect2 &p_rect, const Vector2 &p_offset, double p_rotation_deg, double p_scale,
			const Vector2 &p_pivot, int p_edge_mode, double p_amount);

	// DistanceTransform (spec §5.1). Returns a Dictionary { "grid": PackedFloat32Array,
	// "divisor": float } rather than a bare array ON PURPOSE: in NORMALISED mode the field is
	// meaningless without the divisor that produced it, and a divisor that is only printed is not an
	// interface. Making the caller unpack it is what stops it being dropped.
	static Dictionary distance_transform_grid(const PackedFloat32Array &p_mask, int p_gw, int p_gh,
			const Rect2 &p_rect, double p_threshold, int p_direction, int p_metric, int p_units,
			double p_max_distance);

	// ExpandShrink (spec §5.2). Grayscale morphology; p_radius_m is METRES, not cells.
	static PackedFloat32Array ridge_sharpen_grid(const PackedFloat32Array &p_surface,
			const int p_gw, const int p_gh, const Rect2 &p_rect,
			const double p_radius_m, const double p_amount);
	static PackedFloat32Array expand_shrink_grid(const PackedFloat32Array &p_surface,
			const PackedFloat32Array &p_mask, int p_gw, int p_gh, const Rect2 &p_rect, int p_mode,
			double p_radius_m, int p_kernel, int p_iterations, double p_amount);

	// Phase 3 (spec §6). Radii are METRES.
	static PackedFloat32Array box_mean_grid(const PackedFloat32Array &p_surface, int p_gw, int p_gh,
			const Rect2 &p_rect, double p_radius_m);

	static PackedFloat32Array relative_elevation_grid(const PackedFloat32Array &p_surface, int p_gw,
			int p_gh, const Rect2 &p_rect, double p_radius_m, int p_units);

	// Returns { "height": PackedFloat32Array, "deposition": PackedFloat32Array, "divisor": float }.
	// The deposition channel is normalised, so its divisor travels with it — same rule as
	// distance_transform_grid.
	static Dictionary smooth_fill_grid(const PackedFloat32Array &p_surface,
			const PackedFloat32Array &p_mask, int p_gw, int p_gh, const Rect2 &p_rect, int p_mode,
			double p_radius_m, double p_k, double p_amount);

	static PackedFloat32Array recast_cliff_grid(const PackedFloat32Array &p_surface,
			int p_gw, int p_gh, const Rect2 &p_rect,
			double p_talus_angle_deg, double p_radius_m, double p_amplitude, double p_gain,
			double p_direction_deg, double p_direction_spread_deg, double p_amount);

	static PackedFloat32Array warp_downslope_grid(const PackedFloat32Array &p_surface,
			const PackedFloat32Array &p_mask, int p_gw, int p_gh, const Rect2 &p_rect,
			double p_displacement_m, double p_radius_m, bool p_reverse, double p_amount);

	// Resample a surface at the point offset by two metre fields (Hesiod's Warp).
	static PackedFloat32Array displace_grid(const PackedFloat32Array &p_surface, const PackedFloat32Array &p_dx,
			const PackedFloat32Array &p_dy, const PackedFloat32Array &p_mask, int p_gw, int p_gh,
			const Rect2 &p_rect, double p_scale, double p_amount, int p_direction);

	// Power-curve the ground between a floor and a cut height (after Hesiod's Recast Canyon).
	static PackedFloat32Array recast_canyon_grid(const PackedFloat32Array &p_surface,
			const PackedFloat32Array &p_noise, int p_gw, int p_gh,
			double p_cut_height, double p_floor_height, double p_gamma, double p_amount);

	static PackedFloat32Array talus_projection_grid(const PackedFloat32Array &p_surface, const PackedFloat32Array &p_mask,
			const int p_gw, const int p_gh, const Rect2 &p_rect, const double p_talus_angle_deg,
			const int p_iterations, const double p_transfer_rate, const double p_amount);

	// Native 3-Band Spatial Spectral Equalizer filter.
	static PackedFloat32Array spectral_equalizer_grid(const PackedFloat32Array &p_surface, const PackedFloat32Array &p_mask,
			const int p_gw, const int p_gh, const double p_macro_gain, const double p_meso_gain,
			const double p_micro_gain, const int p_macro_passes, const int p_meso_passes, const double p_amount);

	// Analytic nearest-point query against a PATH, rasterised over a grid
	// (PASTURE3D_GRAPH_GEOMETRY_PORTS_SPEC.md §5.2). `p_points` is the world-space XZ centreline and
	// `p_widths` the half-width at each vertex (empty = 1.0 everywhere, which makes `t` signed metres).
	// Returns { ok, distance, s, t }, each a p_gw*p_gh row-major grid sampled at cell CENTRES over p_rect:
	// unsigned metres to the polyline (clamped at the ends), absolute arc length, and the across-position
	// normalised by the local half-width with POSITIVE = the driver's right. An empty path fills `distance`
	// with p_unreachable and s/t with 0 — never 0 distance, which would read as "every cell is on the road".
	// p_max_distance > 0 clamps `distance` only.
	//
	// A fourth channel, `height`, answers the path's own per-vertex elevation at that same `s`, and NaN
	// where the path carries none — including for every cell of an empty path, because an elevation of 0
	// reads as sea level and an elevation of p_unreachable reads as ten kilometres. `p_heights` is APPENDED
	// and defaulted, so every existing seven-argument call keeps its meaning and gets NaN.
	static Dictionary path_query_grid(const PackedVector2Array &p_points, const PackedFloat32Array &p_widths,
			const int p_gw, const int p_gh, const Rect2 &p_rect, const double p_unreachable,
			const double p_max_distance, const PackedFloat32Array &p_heights = PackedFloat32Array(),
			const PackedInt32Array &p_part_starts = PackedInt32Array());

	// Single point spatial lookup on polyline path (P9h). Returns { distance, s, t, segment, side }
	static Dictionary path_geom_locate(const PackedVector2Array &p_points, const Vector2 &p_at,
			const PackedFloat32Array &p_widths = PackedFloat32Array());
	static Dictionary path_geom_locate_brute(const PackedVector2Array &p_points, const Vector2 &p_at,
			const PackedFloat32Array &p_widths = PackedFloat32Array());
	static Array road_plan_nearest(const PackedVector2Array &p_plan, const PackedFloat32Array &p_cum,
			const Vector2 &p_at);

	// Carve one cross-section along a PATH (PASTURE3D_SPLINE_GRAPH_SPEC.md §7.1). Returns { ok, height,
	// bed, flank, cut, fill }: the composited surface plus four coverage masks, which exist so erosion can
	// be wired to weather AROUND a carve rather than through it.
	//
	// The dozen parameters arrive as ONE PackedFloat32Array rather than a dozen arguments, in the order
	// Pasture3DGraphNodePathCarve.native_lower() writes them — the same sixteen-slot layout the lowered
	// program uses. A twelve-argument binding and a sixteen-float program block would be two orderings of
	// one thing, and the failure when they drifted would be a carve that silently read `falloff` as a
	// slope angle.
	//
	// `p_profile` is a 0..1 ramp with index 0 at the FLAT EDGE reading 1 and the last index at the FLANK
	// FOOT reading 0. The caller always bakes a full table — a user Curve or the analytic cosine default.
	static Dictionary path_carve_grid(const PackedVector2Array &p_points,
			const PackedFloat32Array &p_widths, const PackedFloat32Array &p_heights, const bool p_closed,
			const PackedFloat32Array &p_surface, const int p_gw, const int p_gh, const Rect2 &p_rect,
			const PackedFloat32Array &p_profile, const PackedFloat32Array &p_params,
			const PackedInt32Array &p_part_starts = PackedInt32Array());
	static Dictionary leveler_grid(const PackedVector2Array &p_points, const PackedFloat32Array &p_widths,
			const bool p_closed, const PackedFloat32Array &p_height, const PackedFloat32Array &p_mask,
			const int p_gw, const int p_gh, const Rect2 &p_rect, const PackedFloat32Array &p_lut,
			const PackedFloat32Array &p_params, const PackedInt32Array &p_part_starts = PackedInt32Array());

	// Rasterise a PATH as a [0,1] mask (PASTURE3D_GRAPH_GEOMETRY_PORTS_SPEC.md §5.2). TWO RULES chosen by
	// `p_closed`, not one rule with a parameter: an OPEN path masks a corridor — 1 on the carriageway,
	// falling to 0 over `p_feather` metres beyond an edge that tracks the local half-width times
	// `p_width_scale` — while a CLOSED path masks its INTERIOR by an even-odd winding test, feathering only
	// outward, and ignores `p_width_scale` because a width says nothing about an area. An empty path masks
	// NOTHING (0, or 1 with p_invert), so a graph mid-edit does not erase what an inverted mask protects.
	// Coastal Erosion: {height, cut, deposit}. p_exposure may be empty (reads as 1).
	static Dictionary coastal_erosion_grid(const PackedFloat32Array &p_height, const PackedFloat32Array &p_exposure,
			const int p_gw, const int p_gh, const Rect2 &p_rect, const PackedFloat32Array &p_params);

	// Islet Scatter: {height, islets, stacks}. p_exposure may be empty (reads as 1).
	static Dictionary islet_scatter_grid(const PackedFloat32Array &p_height, const PackedFloat32Array &p_exposure,
			const int p_gw, const int p_gh, const Rect2 &p_rect, const PackedFloat32Array &p_params);

	// Shore Character: {cliff, beach, hardness, erosion}. p_exposure may be empty (reads as 1).
	static Dictionary shore_character_grid(const PackedFloat32Array &p_height, const PackedFloat32Array &p_exposure,
			const int p_gw, const int p_gh, const Rect2 &p_rect, const PackedFloat32Array &p_params);

	// Wave Exposure: {exposure, fetch} from a heightfield and the 16-slot param block.
	static Dictionary wave_exposure_grid(const PackedFloat32Array &p_height, const int p_gw, const int p_gh,
			const Rect2 &p_rect, const PackedFloat32Array &p_params);

	// Coast Profile on a closed outline (points are the ring WITHOUT its closing repeat). p_cliff may be empty.
	// Slope: {degrees, mask, aspect}; params min_angle, max_angle, falloff, scale.
	static Dictionary slope_grid(const PackedFloat32Array &p_surface, const int p_gw, const int p_gh,
			const Rect2 &p_rect, const PackedFloat32Array &p_params);
	// Mask Feather: params feather_m, side, falloff, threshold, invert (pasture_3d_mask_feather.h).
	static PackedFloat32Array mask_feather_grid(const PackedFloat32Array &p_mask, const int p_gw, const int p_gh,
			const Rect2 &p_rect, const PackedFloat32Array &p_params);

	static Dictionary path_range_grid(const PackedVector2Array &p_points, const PackedFloat32Array &p_heights,
			bool p_closed, const PackedFloat32Array &p_base, const PackedFloat32Array &p_amount, int p_gw, int p_gh,
			const Rect2 &p_rect, const PackedFloat32Array &p_params, const PackedInt32Array &p_part_starts = PackedInt32Array());
	static Dictionary range_splines_solve(const PackedVector2Array &p_outline, bool p_closed,
			const PackedFloat32Array &p_params);
	static Dictionary coast_profile_grid(const PackedVector2Array &p_points, const PackedFloat32Array &p_cliff,
			const int p_gw, const int p_gh, const Rect2 &p_rect, const PackedFloat32Array &p_params);

	static PackedFloat32Array path_mask_grid(const PackedVector2Array &p_points,
			const PackedFloat32Array &p_widths, const bool p_closed, const int p_gw, const int p_gh,
			const Rect2 &p_rect, const double p_width_scale, const double p_feather, const bool p_invert,
			const PackedInt32Array &p_part_starts = PackedInt32Array());

	// Layer brush stage 1 (PASTURE3D_LAYER_BRUSH_SPEC.md §7.2), native so the base never walks its extent in
	// GDScript. The grid's cell (ix, iz) sits at (p_min_x + ix * p_vs, p_min_z + iz * p_vs).
	//
	// Children Footprints profile: the max over every path of `path_mask_grid` (width scale 1, feather
	// `p_margin`), then smoothstep. A closed ring is 0 beyond its bounds grown by the margin, so each ring is
	// only evaluated inside that box; open paths cover the grid.
	static PackedFloat64Array layer_footprint_profile(const Array &p_points, const Array &p_widths,
			const PackedByteArray &p_closed, const int p_gw, const int p_gh, const double p_min_x,
			const double p_min_z, const double p_vs, const double p_margin);
	// Whole Region profile: 1 inside the union of the region squares at `p_regions` (region coordinates, each
	// `p_region_world` metres, owning vertices [origin, origin + size - vs]), smoothstep to 0 over the margin.
	static PackedFloat64Array layer_region_profile(const PackedVector2Array &p_regions, const double p_region_world,
			const int p_gw, const int p_gh, const double p_min_x, const double p_min_z, const double p_vs,
			const double p_margin);
	// The cells the base holds: `p_result` where it is a number and moved at least `p_eps` off `p_below`
	// (every number when `p_hold_every`), NaN elsewhere. Returns [vals, held_count].
	static Array layer_base_filter(const PackedFloat32Array &p_result, const PackedFloat32Array &p_below,
			const double p_eps, const bool p_hold_every);
	// The cell bounds where two row-major grids of width `p_gw` differ (NaN == NaN), or an empty Rect2i.
	static Rect2i grid_changed_bounds(const PackedFloat32Array &p_a, const PackedFloat32Array &p_b, const int p_gw);
	// The worst |p_zo - served| over the grid, where `served` is `p_cache` rebased onto `p_z` by `p_cache_z`
	// exactly as a stale graph serve does it (no rebase when `p_cache_z` is empty), over the cells where `p_z`
	// is a number (the rest are outside the brush and never painted). NaN == NaN; INF when the sizes disagree
	// or one side alone is NaN. 0 means a solved answer paints what its preview painted.
	static double stale_serve_worst(const PackedFloat32Array &p_zo, const PackedFloat32Array &p_z,
			const PackedFloat32Array &p_cache, const PackedFloat32Array &p_cache_z);

	// PATH Operations: Derive family (GRID -> PATH) and Reshape family (PATH -> PATH)
	static PackedFloat32Array path_drape_solve(const PackedVector2Array &p_points,
			const PackedFloat32Array &p_existing_heights, const bool p_closed,
			const PackedFloat32Array &p_grid, const int p_gw, const int p_gh, const Rect2 &p_rect,
			const double p_offset, const bool p_force_downhill, const double p_min_drop);

	static PackedFloat32Array path_width_field_solve(const PackedVector2Array &p_points,
			const PackedFloat32Array &p_existing_widths,
			const PackedFloat32Array &p_field, const int p_gw, const int p_gh, const Rect2 &p_rect,
			const double p_field_min, const double p_field_max, const double p_half_width_min,
			const double p_half_width_max, const PackedFloat32Array &p_curve_lut,
			const bool p_scale_existing, const double p_min_half_width);

	static Dictionary path_from_flow_solve(const PackedFloat32Array &p_flow,
			const PackedFloat32Array &p_surface, const int p_gw, const int p_gh, const Rect2 &p_rect,
			const int p_seed_mode, const Vector2 &p_seed_point, const double p_seed_radius,
			const double p_min_flow, const int p_step_cells, const int p_max_points,
			const double p_half_width);

	static Dictionary path_resample_solve(const PackedVector2Array &p_points,
			const PackedFloat32Array &p_widths, const PackedFloat32Array &p_heights,
			const bool p_closed, const int p_method, const double p_step, const bool p_close);

	static Dictionary path_smooth_solve(const PackedVector2Array &p_points,
			const PackedFloat32Array &p_widths, const PackedFloat32Array &p_heights,
			const bool p_closed, const int p_window, const double p_intensity,
			const double p_inertia, const bool p_pin_ends);

	static Dictionary path_decimate_solve(const PackedVector2Array &p_points,
			const PackedFloat32Array &p_widths, const PackedFloat32Array &p_heights,
			const bool p_closed, const int p_target_points, const double p_min_area);

	static Dictionary path_fractalize_solve(const PackedVector2Array &p_points,
			const PackedFloat32Array &p_widths, const PackedFloat32Array &p_heights,
			const bool p_closed, const int p_orientation, const double p_wavelength,
			const double p_lacunarity, const int p_iterations, const double p_sigma,
			const double p_persistence, const int p_seed, const bool p_pin_ends);

	static Dictionary path_meanderize_solve(const PackedVector2Array &p_points,
			const PackedFloat32Array &p_widths, const PackedFloat32Array &p_heights,
			const bool p_closed, const double p_wavelength, const double p_amplitude,
			const double p_ratio, const double p_noise_ratio, const int p_seed,
			const int p_iterations, const double p_min_segment_length,
			const int p_edge_divisions, const bool p_remove_loops, const bool p_pin_ends);

	static PackedFloat32Array path_width_solve(const PackedVector2Array &p_points,
			const PackedFloat32Array &p_existing_widths, const bool p_closed,
			const int p_mode, const double p_half_width, const PackedFloat32Array &p_along_lut,
			const double p_min_half_width);

	// The road grader (PASTURE3D_GRAPH_GEOMETRY_PORTS_SPEC.md §5.2). Pasture3DRoadGrader.grade forwards
	// here, so the brush's own step and the graph's Road Grade node are ONE implementation rather than two
	// that agree. The alignment arrives as four numbers — ds, s0, the solved heights and the bank ratios
	// — because a kernel that took a Resource would be a kernel that only ran in the editor.
	// p_opts: crown, cut_batter, fill_batter, surface_fade, skip. Returns
	// { ok, height, roadbed, cut, fill, verge, structure, surface }.
	static Dictionary road_grade_grid(const PackedFloat32Array &p_height, const int p_gw, const int p_gh,
			const double p_min_x, const double p_min_z, const double p_vs,
			const PackedVector2Array &p_plan, const double p_align_ds, const double p_align_s0,
			const PackedFloat32Array &p_align_z, const PackedFloat32Array &p_align_bank,
			const PackedFloat32Array &p_half_width, const PackedFloat32Array &p_shoulder,
			const PackedFloat32Array &p_verge, const PackedByteArray &p_suppress,
			const Dictionary &p_opts);

	static Dictionary road_align_solve(const PackedFloat32Array &p_ground, const double p_ds,
			const double p_max_grade, const Dictionary &p_opts);
	static Dictionary road_align_solve_with_plan(const PackedVector2Array &p_plan,
			const PackedFloat32Array &p_ground, const double p_ds, const double p_max_grade,
			const double p_design_speed, const double p_max_superelevation,
			const Dictionary &p_opts);
	static PackedFloat32Array road_plan_curvature(const PackedVector2Array &p_plan);
	static PackedFloat32Array road_plan_curvature_along(const PackedVector2Array &p_plan,
			const PackedFloat32Array &p_cum, const double p_ds, const int p_n);
	static PackedFloat32Array road_superelevation(const PackedFloat32Array &p_curvature,
			const double p_design_speed, const double p_max_superelevation, const double p_ds,
			const double p_transition_length = 25.0, const double p_mountain_banking_cap = -1.0);

	static Vector2 road_plan_point_at(const PackedVector2Array &p_plan, const PackedFloat32Array &p_cum, const double p_s);
	static Vector2 road_plan_tangent_at(const PackedVector2Array &p_plan, const PackedFloat32Array &p_cum, const double p_s, const double p_h = 0.5);
	static PackedVector2Array resample_plan(const PackedVector2Array &p_plan, const PackedFloat32Array &p_cum, const double p_ds, const int p_n_s);

	static Array road_mesh_build_chunk(const PackedVector2Array &p_plan, const PackedFloat32Array &p_cum,
			const double p_align_ds, const PackedFloat32Array &p_align_z, const PackedFloat32Array &p_align_bank,
			const double p_from, const double p_to, const double p_half, const double p_shoulder,
			const double p_crown, const int p_lod = 0, const double p_lift = 0.02,
			const double p_align_s0 = 0.0, const int p_crown_mode = 0, const double p_max_bank = 0.0,
			const int p_left_kerb = 0, const int p_right_kerb = 0, const double p_kerb_width = 0.8,
			const double p_kerb_height = 0.08, const double p_kerb_rumble_pitch = 0.4,
			const double p_kerb_rumble_depth = 0.02, const Dictionary &p_section = Dictionary());

	static Array road_mesh_build_apron(const Vector2 &p_center, const double p_radius,
			const PackedVector2Array &p_plan, const PackedFloat32Array &p_cum,
			const double p_align_ds, const PackedFloat32Array &p_align_z, const PackedFloat32Array &p_align_bank,
			const double p_crown, const int p_segments = 24, const double p_lift = 0.02,
			const double p_align_s0 = 0.0);

	static Array road_mesh_build_terminus_apron(const PackedVector2Array &p_plan, const PackedFloat32Array &p_cum,
			const double p_align_ds, const PackedFloat32Array &p_align_z, const PackedFloat32Array &p_align_bank,
			const double p_s_end, const double p_half, const double p_shoulder,
			const double p_crown, const bool p_is_start = false, const double p_apron_length = 2.5,
			const double p_apron_drop = 0.08, const int p_rings_count = 4, const double p_lift = 0.0,
			const double p_align_s0 = 0.0, const int p_crown_mode = 0, const double p_max_bank = 0.0,
			const double p_roundness = 0.5);

	// Native Curvature Discrete Laplacian filter.
	// Float to Mask's kernel, bound so the node's GDScript eval and GraphFloatToMaskGate reach the same code
	// the native op runs. `p_params` is the node's native_lower block.
	static PackedFloat32Array float_to_mask_grid(const PackedFloat32Array &p_surface, const int p_gw, const int p_gh,
			const PackedFloat32Array &p_params);
	// Measure's reduction (src/pasture_3d_measure.h), bound for the node's script route and its gate.
	// Returns [a, b, count]. An empty `selection` (or one of the wrong size) means every finite cell.
	static PackedFloat64Array measure_field(const PackedFloat32Array &p_values, const PackedFloat32Array &p_selection,
			const int p_mode, const double p_low_pct, const double p_high_pct);
	static PackedFloat32Array curvature_grid(const PackedFloat32Array &p_surface, const int p_gw, const int p_gh,
			const int p_mode, const int p_radius, const double p_contrast);

	// Native Warp Coordinate Distortion Evaluator.
	static PackedFloat32Array warp_grid(const PackedFloat32Array &p_surface, const int p_gw, const int p_gh,
			const Rect2 &p_rect, const int p_warp_type, const double p_frequency, const double p_strength,
			const int p_octaves, const double p_amplitude, const double p_roughness, const int p_seed);

	// Native Jordan derivative-feedback fBm noise generator.
	static PackedFloat32Array noise_jordan_grid(const int p_gw, const int p_gh, const Rect2 &p_rect,
			const double p_amplitude, const double p_frequency, const int p_octaves,
			const double p_gain, const double p_lacunarity, const double p_warp_strength,
			const double p_damp_strength, const int p_seed);

	// Water nodes (spec §8.1, §8.2). Both return a Dictionary because both have derived channels the
	// caller needs alongside the primary field.
	static Dictionary flooding_uniform_level_grid(const PackedFloat32Array &p_surface, int p_gw, int p_gh,
			double p_level, bool p_clamp_terrain);

	static Dictionary water_mask_grid(const PackedFloat32Array &p_depth, int p_gw, int p_gh,
			const Rect2 &p_rect, double p_depth_threshold, double p_shore_width_m, int p_shore_falloff);

	// Mudslide (spec §8.3).
	static Dictionary mudslide_grid(const PackedFloat32Array &p_surface, const PackedFloat32Array &p_mask,
			int p_gw, int p_gh, const Rect2 &p_rect, double p_talus_angle_deg, double p_depth_m,
			double p_travel_distance_m, double p_depth_exponent, double p_viscosity_power,
			double p_amount);

	// Gavoronoise eroded-terrain noise (spec §7.2). `p_params` keys are GavoronoiseParams' field names;
	// a missing key takes its default.
	static PackedFloat32Array gavoronoise_grid(const int p_gw, const int p_gh, const Rect2 &p_rect,
			const Dictionary &p_params);

	// Gavoronoise eroding an input surface along its own slope (the base-input form).
	static PackedFloat32Array gavoronoise_base_grid(const int p_gw, const int p_gh, const Rect2 &p_rect,
			const Dictionary &p_params, const PackedFloat32Array &p_base, const double p_base_smoothing_m);

	// Native Swiss ridge noise generator.
	static PackedFloat32Array noise_swiss_grid(const int p_gw, const int p_gh, const Rect2 &p_rect,
			const double p_amplitude, const double p_frequency, const int p_octaves,
			const double p_gain, const double p_lacunarity, const double p_ridge_offset,
			const double p_erosion_accent, const int p_seed);

	// Native Geological Primitive generator (inselbergs, calderas, cuestas).
	static PackedFloat32Array geological_primitive_grid(const int p_gw, const int p_gh, const Rect2 &p_rect,
			const int p_primitive_type, const int p_mapping, const double p_height, const double p_radius,
			const double p_eccentricity, const double p_steepness, const double p_azimuth_degrees,
			const Vector2 &p_center_offset);

	// Native Furrows generator (parallel corrugations).
	static PackedFloat32Array furrows_grid(const int p_gw, const int p_gh, const Rect2 &p_rect,
			const double p_amplitude, const double p_spacing, const double p_direction_deg,
			const int p_profile, const double p_wobble_amount, const double p_wobble_size, const int p_seed);

	// Native Dunes generator (asymmetrical dunes).
	static PackedFloat32Array dunes_grid(const int p_gw, const int p_gh, const Rect2 &p_rect,
			const double p_amplitude, const double p_wavelength, const double p_direction_deg,
			const double p_asymmetry, const double p_crest_sharpness, const double p_wander_amount,
			const double p_wander_size, const int p_seed);

	// Native Fractal generator (the relief FRACTAL material: fBm / ridged / billow + domain warp).
	static PackedFloat32Array fractal_grid(const int p_gw, const int p_gh, const Rect2 &p_rect,
			const int p_style, const double p_amplitude, const double p_feature_size, const int p_octaves,
			const double p_lacunarity, const double p_gain, const double p_sharpness, const int p_seed,
			const double p_warp_amount, const double p_warp_size, const int p_warp_octaves);

	// Native Crater generator (impact craters).
	static PackedFloat32Array crater_grid(const int p_gw, const int p_gh, const Rect2 &p_rect,
			const double p_amplitude, const double p_floor_depth, const double p_rim_height,
			const double p_rim_width, const double p_ejecta_falloff, const double p_floor_flatness,
			const int p_terrace_steps);

	// Native Scree solver (talus shedding).
	static Array scree_solve_grid(const PackedFloat32Array &p_surface, const int p_gw, const int p_gh,
			const Rect2 &p_rect, const double p_amplitude, const double p_grain_size,
			const double p_downslope_streak, const double p_toe_deposition, const double p_min_slope_deg,
			const double p_slope_falloff_deg, const int p_seed);

	// Native Strata filter (geological rock layers).
	static PackedFloat32Array strata_grid(const PackedFloat32Array &p_surface, const int p_gw, const int p_gh,
			const Rect2 &p_rect, const double p_band_height, const double p_hardness,
			const double p_amount, const double p_dip, const double p_dip_direction_deg,
			const double p_break_amount, const double p_break_size, const int p_seed,
			const PackedFloat32Array &p_profile_lut, const int p_profile_mode, const double p_hardness_variation,
			const int p_octaves, const double p_lacunarity, const double p_mask_low, const double p_mask_high,
			const double p_outcrop_strength, const double p_outcrop_size);

	// Native Curve transfer filter.
	static PackedFloat32Array curve_grid(const PackedFloat32Array &p_surface, const PackedFloat32Array &p_lut,
			const double p_in_min, const double p_in_max, const double p_out_min, const double p_out_max, const double p_amount);

	// Native Remap filter.
	static PackedFloat32Array remap_grid(const PackedFloat32Array &p_surface,
			const double p_in_min, const double p_in_max, const double p_out_min, const double p_out_max,
			const bool p_clamp_output, const double p_soft_knee, const bool p_invert);

	// Native Mask generator (slope, altitude, curvature).
	static PackedFloat32Array mask_grid(const PackedFloat32Array &p_surface, const int p_gw, const int p_gh,
			const Rect2 &p_rect, const int p_property, const double p_band_min, const double p_band_max,
			const double p_falloff_lo, const double p_falloff_hi, const bool p_invert, const double p_strength);

	// Thumbnail representations (spec §5.3). The enum is the contract between graph_editor.gd's
	// type->representation defaults and the renderer; the editor never passes a raw integer it made up.
	enum PreviewRepr {
		PREVIEW_HILLSHADE = 0,     // relief-lit, for HEIGHT
		PREVIEW_RAMP_SEQ = 1,      // perceptually sequential dark->light, for unsigned FIELD
		PREVIEW_RAMP_DIV = 2,      // two-hued, neutral at 0, for SIGNED
		PREVIEW_MASK_ALPHA = 3,    // tint at alpha=value over a checkerboard, for MASK
		PREVIEW_INDEX_PALETTE = 4, // nearest colour, never interpolated, for INT
		PREVIEW_NO_DATA = 5,       // "asked and not served" - not a choice, a report
		PREVIEW_RAW_GRAY = 6,      // absolute 0..1 grayscale, manual only
		PREVIEW_PATH_GEOM = 7,     // draws the polyline; taps NO grid. See preview_image_path
	};

	// Native 2D preview image generator for graph node thumbnails.
	//
	// The range is passed IN rather than measured here: spec §5.2 rule 1 makes the range a property of the
	// port TYPE (a MASK is absolute 0..1 whatever its data does), and rule 3 makes it lockable. A renderer
	// that measured its own min/max could not honour either, which is the normalisation defect §4.2.
	// Pass p_range_max <= p_range_min to mean "measure this grid" (AUTO).
	// PATH_GEOM. A separate entry point because its input is not a grid and never can be: a PATH node's
	// grid slot is zeros by construction, so rendering it renders nothing, and asking for a tap to get
	// those zeros is work spent to produce a black square. Draws the centreline, the vertices, and the
	// width envelope at +/- half width, fitted to the path's OWN bounds so a short path is legible.
	// `p_half_widths` may be empty (a half width of 1.0 everywhere) or shorter than `p_points`, in which
	// case the last entry extends.
	static PackedByteArray preview_image_path(const PackedVector2Array &p_points,
			const PackedFloat32Array &p_half_widths, const int p_gw, const int p_gh);

	static PackedByteArray preview_image_grid(const PackedFloat32Array &p_surface, const int p_gw,
			const int p_gh, const int p_repr, const double p_range_min, const double p_range_max,
			const bool p_mark_clamped);

	// Back-compat wrapper: HILLSHADE, or MASK_ALPHA when p_is_mask, both on an auto range.
	static PackedByteArray hillshade_image_grid(const PackedFloat32Array &p_surface, const int p_gw,
			const int p_gh, const bool p_is_mask);

	// Native bilinear grid resampling for thumbnail previews.
	static PackedFloat32Array resample_grid(const PackedFloat32Array &p_src, const int p_src_w,
			const int p_src_h, const int p_dst_w, const int p_dst_h);

	// Native sample dome brush generator for thumbnail previews.
	static PackedFloat32Array sample_brush_input(const int p_w, const int p_h, const Rect2 &p_rect);

protected:
	static void _bind_methods();
};

VARIANT_ENUM_CAST(Pasture3DUtil::PreviewRepr);

using Util = Pasture3DUtil;

// Inline Functions

///////////////////////////
// Type Conversion
///////////////////////////

// Convert Vector3 to Vector2i, ignoring Y
inline Vector2i v3v2i(const Vector3 &p_v3) {
	return Vector2i(p_v3.x, p_v3.z);
}

// Convert Vector2i to Vector3, ignoring Y
inline Vector3 v2iv3(const Vector2i &p_v2) {
	return Vector3(p_v2.x, 0., p_v2.y);
}

// Convert Vector3 to Vector2, ignoring Y
inline Vector2 v3v2(const Vector3 &p_v3) {
	return Vector2(p_v3.x, p_v3.z);
}

// Convert Vector2 to Vector3, ignoring Y
inline Vector3 v2v3(const Vector2 &p_v2) {
	return Vector3(p_v2.x, 0., p_v2.y);
}

///////////////////////////
// Math
///////////////////////////

inline bool is_valid_region_size(int value) {
	return value >= 64 && value <= 2048 && Math::is_power_of_2(value);
}

// Integer round to multiples
// https://stackoverflow.com/questions/3407012/rounding-up-to-the-nearest-multiple-of-a-number

// Integer round up to a multiple
template <typename T>
inline T int_ceil_mult(const T numToRound, const T multiple) {
	static_assert(std::numeric_limits<T>::is_integer, "Only integer types are allowed");
	ASSERT(multiple != 0, 0);
	T isPositive = (T)(numToRound >= 0);
	return ((numToRound + isPositive * (multiple - 1)) / multiple) * multiple;
}

// Integer round up to a power of 2 multiple (3.7x faster)
template <typename T>
inline T int_ceil_pow2(T numToRound, T multiple) {
	static_assert(std::numeric_limits<T>::is_integer, "Only integer types are allowed");
	ASSERT(Math::is_power_of_2(multiple), int_ceil_mult(numToRound, multiple));
	return (numToRound + multiple - 1) & -multiple;
}

// Integer round to nearest +/- multiple
// https://stackoverflow.com/questions/29557459/round-to-nearest-multiple-of-a-number
template <typename T>
inline T int_round_mult(const T numToRound, const T multiple) {
	static_assert(std::numeric_limits<T>::is_integer, "Only integer types are allowed");
	ASSERT(multiple != 0, 0);
	T abs_num;
	if constexpr (std::is_signed_v<T>) {
		abs_num = std::abs(numToRound);
	} else {
		abs_num = numToRound;
	}
	T result = abs_num + multiple / 2;
	result -= result % multiple;
	result *= numToRound > 0 ? 1 : -1;
	return result;
}

// Integer division with rounding up, down, nearest
// https : //stackoverflow.com/questions/2422712/rounding-integer-division-instead-of-truncating/58568736#58568736
#define V2I_DIVIDE_CEIL(v, f) Vector2i(int_divide_ceil(v.x, int32_t(f)), int_divide_ceil(v.y, int32_t(f)))
#define V2I_DIVIDE_FLOOR(v, f) Vector2i(int_divide_floor(v.x, int32_t(f)), int_divide_floor(v.y, int32_t(f)))

// Integer division rounding up
template <typename T>
inline T int_divide_ceil(const T numer, const T denom) {
	static_assert(std::numeric_limits<T>::is_integer, "Only integer types are allowed");
	T result = ((numer) < 0) != ((denom) < 0) ? (numer) / (denom) : ((numer) + ((denom) < 0 ? (denom) + 1 : (denom)-1)) / (denom);
	return result;
}

// Integer division rounding down
template <typename T>
inline T int_divide_floor(const T numer, const T denom) {
	static_assert(std::numeric_limits<T>::is_integer, "Only integer types are allowed");
	T result = ((numer) < 0) != ((denom) < 0) ? ((numer) - ((denom) < 0 ? (denom) + 1 : (denom)-1)) / (denom) : (numer) / (denom);
	return result;
}

// Integer division rounding to nearest int
template <typename T>
inline T int_divide_round(const T numer, const T denom) {
	static_assert(std::numeric_limits<T>::is_integer, "Only integer types are allowed");
	T result = ((numer) < 0) != ((denom) < 0) ? ((numer) - ((denom) / 2)) / (denom) : ((numer) + ((denom) / 2)) / (denom);
	return result;
}

// Returns the bilinearly interpolated value derived from parameters:
// * 4 values to be interpolated
// * Positioned at the 4 corners of the p_pos00 - p_pos11 rectangle
// * Interpolated to the position p_pos, which is global, not a 0-1 percentage
inline real_t bilerp(const real_t p_v00, const real_t p_v01, const real_t p_v10, const real_t p_v11,
		const Vector2 &p_pos00, const Vector2 &p_pos11, const Vector2 &p_pos) {
	real_t x2x1 = p_pos11.x - p_pos00.x;
	real_t y2y1 = p_pos11.y - p_pos00.y;
	real_t x2x = p_pos11.x - p_pos.x;
	real_t y2y = p_pos11.y - p_pos.y;
	real_t xx1 = p_pos.x - p_pos00.x;
	real_t yy1 = p_pos.y - p_pos00.y;
	return (p_v00 * x2x * y2y +
				   p_v01 * x2x * yy1 +
				   p_v10 * xx1 * y2y +
				   p_v11 * xx1 * yy1) /
			(x2x1 * y2y1);
}

inline real_t bilerp(const real_t p_v00, const real_t p_v01, const real_t p_v10, const real_t p_v11,
		const Vector3 &p_pos00, const Vector3 &p_pos11, const Vector3 &p_pos) {
	Vector2 pos00 = Vector2(p_pos00.x, p_pos00.z);
	Vector2 pos11 = Vector2(p_pos11.x, p_pos11.z);
	Vector2 pos = Vector2(p_pos.x, p_pos.z);
	return bilerp(p_v00, p_v01, p_v10, p_v11, pos00, pos11, pos);
}

inline Rect2 aabb2rect(const AABB &p_aabb) {
	Rect2 rect;
	rect.position = Vector2(p_aabb.position.x, p_aabb.position.z);
	rect.size = Vector2(p_aabb.size.x, p_aabb.size.z);
	return rect;
}

// Functions to match GLSL when needing to duplicate shader code CPU side.
//
// THE DEGENERATE CASE. `low == high` is a step, so the answer is 0 below the edge and 1 at or above it.
// This guard used to be absent here (a divide by zero, giving inf/NaN out of a function documented to
// return 0..1) while six byte-identical anonymous-namespace copies across the solvers returned `p_from`
// — a threshold in METRES handed back as a 0..1 weight, which is wrong in a different way. Only
// relief_ops.cpp's copy had it right. This is now the single definition; the copies call it.
inline real_t smoothstep(const real_t p_low, const real_t p_high, const real_t p_value) {
	if (Math::is_equal_approx(p_low, p_high)) {
		return p_value < p_low ? 0.f : 1.f;
	}
	real_t t = CLAMP((p_value - p_low) / (p_high - p_low), 0.f, 1.f);
	return t * t * (3.f - 2.f * t);
}

// Double-precision smoothstep, same contract. The solvers work in double all the way through so their
// results can be compared bit-for-bit against the GDScript oracle; taking a real_t detour would put a
// float rounding step in the middle of that.
inline double smoothstep_d(const double p_low, const double p_high, const double p_value) {
	if (Math::is_equal_approx(p_low, p_high)) {
		return p_value < p_low ? 0.0 : 1.0;
	}
	const double t = CLAMP((p_value - p_low) / (p_high - p_low), 0.0, 1.0);
	return t * t * (3.0 - 2.0 * t);
}

inline Vector2 smoothstep(const real_t p_low, const real_t p_high, const Vector2 &p_value) {
	Vector2 t = (p_value - Vector2(p_low, p_low)) / (p_high - p_low);
	t.x = CLAMP(t.x, 0.f, 1.f);
	t.y = CLAMP(t.y, 0.f, 1.f);
	return t * t * (Vector2(3.f, 3.f) - 2.f * t);
}

inline Vector3 smoothstep(const real_t p_low, const real_t p_high, const Vector3 &p_value) {
	Vector3 t = (p_value - Vector3(p_low, p_low, p_low)) / (p_high - p_low);
	t.x = CLAMP(t.x, 0.f, 1.f);
	t.y = CLAMP(t.y, 0.f, 1.f);
	t.z = CLAMP(t.z, 0.f, 1.f);
	return t * t * (Vector3(3.f, 3.f, 3.f) - 2.f * t);
}

///////////////////////////
// Controlmap Handling
///////////////////////////

// Getters read the 32-bit float as a 32-bit uint, then mask bits to retreive value
// Encoders return a full 32-bit uint with bits in the proper place for ORing
// Aliases for GDScript prefixed with gd_ since it can't handle overridden functions
inline float as_float(const uint32_t p_value) { return *(float *)&p_value; }
inline uint32_t as_uint(const float p_value) { return *(uint32_t *)&p_value; }

inline uint8_t get_base(const uint32_t p_pixel) { return p_pixel >> 27 & 0x1F; }
inline uint8_t get_base(const float p_pixel) { return get_base(as_uint(p_pixel)); }
inline uint32_t enc_base(const uint8_t p_base) { return (p_base & 0x1F) << 27; }
inline uint32_t gd_get_base(const uint32_t p_pixel) { return get_base(p_pixel); }
inline uint32_t gd_enc_base(const uint32_t p_base) { return enc_base(p_base); }

inline uint8_t get_overlay(const uint32_t p_pixel) { return p_pixel >> 22 & 0x1F; }
inline uint8_t get_overlay(const float p_pixel) { return get_overlay(as_uint(p_pixel)); }
inline uint32_t enc_overlay(const uint8_t p_over) { return (p_over & 0x1F) << 22; }
inline uint32_t gd_get_overlay(const uint32_t p_pixel) { return get_overlay(p_pixel); }
inline uint32_t gd_enc_overlay(const uint32_t p_over) { return enc_overlay(p_over); }

inline uint8_t get_blend(const uint32_t p_pixel) { return p_pixel >> 14 & 0xFF; }
inline uint8_t get_blend(const float p_pixel) { return get_blend(as_uint(p_pixel)); }
inline uint32_t enc_blend(const uint8_t p_blend) { return (p_blend & 0xFF) << 14; }
inline uint32_t gd_get_blend(const uint32_t p_pixel) { return get_blend(p_pixel); }
inline uint32_t gd_enc_blend(const uint32_t p_blend) { return enc_blend(p_blend); }

inline uint8_t get_uv_rotation(const uint32_t p_pixel) { return p_pixel >> 10 & 0xF; }
inline uint8_t get_uv_rotation(const float p_pixel) { return get_uv_rotation(as_uint(p_pixel)); }
inline uint32_t enc_uv_rotation(const uint8_t p_rotation) { return (p_rotation & 0xF) << 10; }
inline uint32_t gd_get_uv_rotation(const uint32_t p_pixel) { return get_uv_rotation(p_pixel); }
inline uint32_t gd_enc_uv_rotation(const uint32_t p_rotation) { return enc_uv_rotation(p_rotation); }

inline uint8_t get_uv_scale(const uint32_t p_pixel) { return p_pixel >> 7 & 0x7; }
inline uint8_t get_uv_scale(const float p_pixel) { return get_uv_scale(as_uint(p_pixel)); }
inline uint32_t enc_uv_scale(const uint8_t p_scale) { return (p_scale & 0x7) << 7; }
inline uint32_t gd_get_uv_scale(const uint32_t p_pixel) { return get_uv_scale(p_pixel); }
inline uint32_t gd_enc_uv_scale(const uint32_t p_scale) { return enc_uv_scale(p_scale); }

inline bool is_hole(const uint32_t p_pixel) { return (p_pixel >> 2 & 0x1) == 1; }
inline bool is_hole(const float p_pixel) { return is_hole(as_uint(p_pixel)); }
inline uint32_t enc_hole(const bool p_hole) { return (p_hole & 0x1) << 2; }
inline bool gd_is_hole(const uint32_t p_pixel) { return is_hole(p_pixel); }

inline bool is_nav(const uint32_t p_pixel) { return (p_pixel >> 1 & 0x1) == 1; }
inline bool is_nav(const float p_pixel) { return is_nav(as_uint(p_pixel)); }
inline uint32_t enc_nav(const bool p_nav) { return (p_nav & 0x1) << 1; }
inline bool gd_is_nav(const uint32_t p_pixel) { return is_nav(p_pixel); }

inline bool is_auto(const uint32_t p_pixel) { return (p_pixel & 0x1) == 1; }
inline bool is_auto(const float p_pixel) { return is_auto(as_uint(p_pixel)); }
inline uint32_t enc_auto(const bool p_auto) { return p_auto & 0x1; }
inline bool gd_is_auto(const uint32_t p_pixel) { return is_auto(p_pixel); }

///////////////////////////
// Memory
///////////////////////////

template <typename TType>
_FORCE_INLINE_ bool memdelete_safely(TType *&p_ptr) {
	if (p_ptr) {
		memdelete(p_ptr);
		p_ptr = nullptr;
		return true;
	}
	return false;
}

_FORCE_INLINE_ bool remove_from_tree(Node *p_node) {
	// Note: is_in_tree() doesn't work in Godot-cpp 4.1.3
	if (p_node) {
		Node *parent = p_node->get_parent();
		if (parent) {
			parent->remove_child(p_node);
			return true;
		}
	}
	return false;
}

_FORCE_INLINE_ String ptr_to_str(const void *p_ptr) {
	return "0x" + String::num_uint64(uint64_t(p_ptr), 16, true);
}

// Returns if A is shallow different from B
// O(1) size and pointer compare for Array/Dictionary/String/StringName/NodePath
// Operator==() otherwise
// Two arrays/dicts with different pointers could have the same value, this will return true
// Two strings or ints with different pointers but the same value will return false
// Could be extended for PackedArray and other special types
template <typename T>
_FORCE_INLINE_ bool differs(const T &a, const T &b) {
	if constexpr (std::is_base_of_v<String, T>) {
		if (a.length() != b.length()) {
			return true;
		}
		if (a.is_empty()) { // Both empty
			return false;
		}
		// Both non-empty, but same length
		if (a.ptr() == b.ptr()) { // Same COW buffer
			return false;
		}
		return a != b; // Full comparison
	} else if constexpr (std::is_base_of_v<Array, T> || std::is_base_of_v<Dictionary, T>) {
		if (a.size() != b.size()) { // Redundant but common path predictable
			return true;
		}
		// These store a real GDExtensionTypePtr (void**) at offset 0
		return *(const void **)a._native_ptr() != *(const void **)b._native_ptr();
	} else {
		return a != b;
	}
}

// Sets A if different from B, otherwise returns
#define SET_IF_DIFF(a, b) \
	if (differs(a, b)) { \
		a = b; \
	} else { \
		return; \
	}

#endif // PASTURE3D_UTIL_CLASS_H

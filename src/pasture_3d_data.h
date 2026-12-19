// Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.

#ifndef PASTURE3D_DATA_CLASS_H
#define PASTURE3D_DATA_CLASS_H

#include "constants.h"
#include "generated_texture.h"
#include "pasture_3d_layer_stack.h"
#include "pasture_3d_region.h"
#include "pasture_3d_region_index.h"
#include "pasture_3d_region_type.h"

class Pasture3D;

class Pasture3DData : public Object {
	GDCLASS(Pasture3DData, Object);
	CLASS_NAME();
	friend Pasture3D;
	// Phase 5 tool-API test drives the global->region math, which normally needs a Pasture3D node to
	// set _region_size / _vertex_spacing. Friending lets the standalone test configure them directly.
	friend void test_layer_road_connector();
	friend void test_layer_subtiling(); // Phase 6 test; same descale-field access as above.
	friend void test_layer_control_color(); // Phase 7 test; same descale-field access as above.
	friend void test_layer_region_size_change(); // change_region_size x layer-stack migration test.

public: // Constants
	static inline const real_t CURRENT_DATA_VERSION = 0.93f; // Current Data format version
	// The region map's edge in region locations, from the project setting REGION_MAP_SIZE_SETTING (read
	// once per process: the map is sized when the first terrain initialises). Locations run from
	// -size/2 to size/2 - 1 on each axis.
	static inline const int REGION_MAP_SIZE_DEFAULT = 256;
	static inline const char *REGION_MAP_SIZE_SETTING = "pasture_3d/regions/region_map_size";
	// Texture-array slots are allocated in chunks of this many, so a load rarely has to grow (recreate) the
	// arrays. Growing re-uploads every slot; filling a free slot uploads one layer.
	static inline const int SLOT_CHUNK = 16;
	// The GPU crossover defaults, in cells. Public and named so the READER (_gpu_raster_threshold,
	// graph_gpu_threshold) and the Project Settings REGISTRATION cannot disagree — they did, by 16x,
	// for the whole life of the GPU rasteriser, and every stamp between 256^2 and 1024^2 quietly took
	// the CPU path as a result.
	static inline const int GPU_RASTER_THRESHOLD_DEFAULT = 65536;  // 256^2
	static inline const int GRAPH_GPU_THRESHOLD_DEFAULT = 65536;   // 256^2

	enum HeightFilter {
		HEIGHT_FILTER_NEAREST,
		HEIGHT_FILTER_MINIMUM
	};

	// SLICED writes the whole terrain as one image, cut into 16384 px tiles because that is the
	// ceiling most image formats and GPUs accept -- a terrain wider than that used to produce one
	// oversized file. PER_REGION writes one file per region, named by location.
	enum ExportMode {
		EXPORT_SLICED,
		EXPORT_PER_REGION
	};

private:
	Pasture3D *_terrain = nullptr;

	// Data Settings & flags
	int _region_size = 0; // Set by Pasture3D::set_region_size
	Vector2i _region_sizev = V2I(_region_size);
	real_t _vertex_spacing = 1.f; // Set by Pasture3D::set_vertex_spacing
	// The height of unsculpted ground (Pasture3D::base_height). New regions start at it; changing it moves
	// the Base layer of every region by the difference. Each region's index entry records the base its file
	// was written under, so a region unloaded during a change catches up when it loads (_rebase_if_stale).
	real_t _base_height = 0.f;

	AABB _edited_area;
	Vector2 _master_height_range = V2_ZERO;

	/////////
	// Pasture3DRegions house the maps, instances, and other data for each region.
	// Regions are dual indexed:
	// 1) By `region_location:Vector2i` as the primary key. This is the only stable index
	// so should be the main index for users.
	// 2) By `region_id:int`, which is the region's SLOT in the texture arrays. A region keeps its slot
	// for as long as it is loaded; unloading or deleting it frees the slot for the next region to load.
	// Slots are internal: users should index by location.

	// Private functions should be indexed by region_id or region_location
	// Public functions by region_location or global_position

	// `_regions` stores all loaded Pasture3DRegions, indexed by region_location. If marked for
	// deletion they are removed from here upon saving, however they may stay in memory if tracked
	// by the Undo system.
	Dictionary _regions; // Dict[region_location:Vector2i] -> Pasture3DRegion

	// Active regions are the loaded, non-deleted ones. `_region_locations` lists them (in slot order after
	// update_maps); it no longer defines the slot.
	TypedArray<Vector2i> _region_locations;

	// Slot pools (PASTURE3D_REGION_STREAMING_AND_TYPES_SPEC.md §B, §D), one per texture-array set: POOL_FINE
	// holds Standard (texel ratio 1) regions at full size, POOL_COARSE every coarse region at the finest
	// coarse ratio loaded (1 << _coarse_store_shift), so a ratio-4 region costs 1/16 of a Standard one.
	// locations[slot] is the location in that slot, or V2I_MAX when free; region_ids[slot] is the ObjectID of
	// the region uploaded there, so a region object replaced at the same location (undo, reload) is
	// re-uploaded. Its size is the array capacity, a multiple of SLOT_CHUNK. Allocation takes the LOWEST free
	// slot. maps[] are the slot-indexed images backing the arrays; a free slot holds a placeholder. Capacity
	// grows a chunk at a time and shrinks by compaction (PASTURE3D_BAKE_MEMORY_SPEC.md M2), see _sync_slots.
	struct SlotPool {
		TypedArray<Vector2i> locations;
		PackedInt64Array region_ids;
		Dictionary slots; // Dict[region_location:Vector2i] -> slot:int
		TypedArray<Image> maps[TYPE_MAX];
		Ref<Image> placeholders[TYPE_MAX]; // One blank per map type, shaped like the array it pads
		GeneratedTexture gens[TYPE_MAX]; // The TextureArray RIDs from the RenderingServer
	};
	enum PoolId {
		POOL_FINE,
		POOL_COARSE,
		POOL_MAX,
	};
	SlotPool _pools[POOL_MAX];
	int _coarse_store_shift = 0; // log2 of the coarse arrays' texel ratio; 0 while no coarse region is loaded
	int _collapse_ratio_max = 1; // Coarsest texel ratio among loaded regions whose type collapses; 1 with none
	bool _seam_stitch_enabled = true; // Not saved: off only for gates that need the unstitched seam as a control
	// Region types by path. "" and a missing file both resolve to Standard (see load_region_type).
	mutable Dictionary _type_cache;
	mutable Ref<Pasture3DRegionType> _fallback_standard;

	// get_region_map_size()^2 encoded texels (region_map_encode): 0 = no region. The CPU copy for C++
	// readers; _generated_region_map is the same values as an RF texture for the shaders.
	PackedInt32Array _region_map;
	bool _region_map_dirty = true;
	GeneratedTexture _generated_region_map;

	// Upload accounting, so a gate can prove that loading one region uploads one layer per map type.
	int64_t _stat_layer_uploads = 0;
	int64_t _stat_array_creates = 0;
	int64_t _stat_region_map_uploads = 0;
	// Write accounting (PASTURE3D_BAKE_MEMORY_SPEC.md M3): the index and the manifest describe the whole world,
	// so a gate counts how often they are written, and how often a manifest write was found unnecessary.
	int64_t _stat_index_writes = 0;
	int64_t _stat_manifest_writes = 0;
	int64_t _stat_manifest_skips = 0;
	// What _save_layer_manifest last wrote: the content hash, the path, and the file's modified time after the
	// write. A manifest whose content, path and file are all unchanged is not written again.
	int64_t _manifest_hash = 0;
	String _manifest_path;
	uint64_t _manifest_mtime = 0;

	// Optional editor-only non-destructive layer stack. Null on plain terrains; the region images
	// above remain the composited source of truth either way, so the runtime path is unchanged.
	Ref<Pasture3DLayerStack> _layer_stack;

	// Every region on disk, loaded or not (PASTURE3D_REGION_STREAMING_AND_TYPES_SPEC.md §A). _regions holds
	// only what is loaded, so once regions can unload this is the only record that an unloaded one exists.
	Ref<Pasture3DRegionIndex> _region_index;
	// region_location -> number of times it has been loaded or unloaded this session (0 when never). Undo
	// snapshots record it, and an undo whose recorded generation no longer matches skips that region: the
	// region it captured was unloaded, and what is there now (if anything) is a different load of it.
	Dictionary _region_generation;

	// GPU analytic rasteriser (PASTURE3D_BRUSH_GPU_RASTER_SPEC.md). Lazily created on the first large
	// stamp; owns a local RenderingDevice. Null until used; freed in _clear(). Plain pointer (not an
	// Object/Ref) — it is internal infrastructure, not exposed to the engine.
	class Pasture3DGPURaster *_gpu_raster = nullptr;
	// Lazily create + return the GPU rasteriser, or nullptr if GPU rasterisation is disabled
	// (gpu_raster_threshold == 0) or unavailable. Cheap to call repeatedly.
	class Pasture3DGPURaster *_ensure_gpu_raster();
	// Project-setting threshold (cells) at/above which a stamp box uses the GPU path. 0 disables GPU;
	// 1 forces GPU-always (testing). Reads `pasture_3d/performance/gpu_raster_threshold`.
	int _gpu_raster_threshold() const;
	// Register one performance threshold in Project Settings, if it is not registered already.
	static void _register_threshold(class ProjectSettings *p_ps, const String &p_name, const int p_default);

	// Functions
	void _clear();
	// Slot pools. _sync_slots frees slots whose region went away (or moved to the other pool) and gives every
	// active region of the pool without one the lowest free slot; r_fresh gets each slot whose contents must
	// be uploaded. When less than half the capacity is used, by half a chunk or more, it packs the used slots
	// down from 0 and shrinks the capacity to the chunks they need. Returns true if the capacity changed (the
	// arrays must be recreated, and every slot is uploaded by that).
	static PoolId _pool_of(const Pasture3DRegion *p_region) { return p_region->is_coarse() ? POOL_COARSE : POOL_FINE; }
	bool _sync_slots(const PoolId p_pool, PackedInt32Array &r_fresh);
	void _release_slot(const PoolId p_pool, const Vector2i &p_region_loc);
	// The coarse arrays' ratio: the finest coarse ratio among the loaded regions (0 with none).
	int _coarse_shift_needed() const;
	void _rebuild_region_map();
	// A blank shaped like p_like (size, format, mipmaps), cached per pool and map type.
	Ref<Image> _placeholder(const PoolId p_pool, const MapType p_type, const Ref<Image> &p_like);
	void _build_array(const PoolId p_pool, const MapType p_type);
	// The image a region uploads for a map type: its own map, except a coarse region coarser than the coarse
	// arrays' ratio, which uploads a copy upsampled to it (the shader reads only its lattice texels for height).
	Ref<Image> _gpu_map(const Pasture3DRegion *p_region, const MapType p_type) const;
	// A region's map at full size: a coarse one upsampled as the CPU reads it (exports).
	Ref<Image> _full_size_map(const Pasture3DRegion *p_region, const MapType p_type) const;
	// Seam stitch (spec §D). Where the region's -x or -z neighbour is coarser, that neighbour's lattice ends on
	// this region's first column (row), and a collapsed mesh meets it with straight segments between the
	// lattice points. The region's edge texels between them are set to the line, so the mesh, collision and
	// get_height agree. Reads only the neighbour's ratio (the region index's when it is unloaded) and this
	// region's own texels, plus the next region's origin for the last segment, which is left alone while that
	// region is unloaded. Returns true if a texel changed.
	bool _stitch_region(const Vector2i &p_region_loc);
	// Texel ratio of the region at a location, loaded or only indexed; 0 when there is none.
	int _ratio_at(const Vector2i &p_region_loc) const;
	// Region type flags for the region map, from the region's type.
	void _region_flags(const Pasture3DRegion *p_region, bool &r_collapse, bool &r_color_only) const;
	// Height at a fine vertex (region-local) of a coarse region: bilinear on its lattice, whose far corners
	// are the neighbours' vertices.
	real_t _coarse_height(const Pasture3DRegion *p_region, const Vector2i &p_region_loc, const Vector2i &p_fine) const;
	void _resample_region(Pasture3DRegion *p_region, const Vector2i &p_region_loc, const int p_ratio);
	void _synthesize_base_layer();
	// Whether the dense Base layer (index 0) still aliases the region height maps (same Ref<Image>).
	// Aliasing is the zero-copy load state; it is correct for a single flatten but double-applies
	// ADD/MAX/MIN under live re-compositing, so the Base must be un-aliased before per-stroke editing
	// (PASTURE3D_LAYERS_GUIDE.md §5.1). Detected by pointer identity so tests need no extra flag.
	bool _is_base_aliased() const;
	// Give the Base its own source buffer (deep copy of each aliased region tile) so the composite
	// target (region->_height_map) and the Base source become distinct. Idempotent.
	void _unalias_base_layer();
	// Convert a world position to its region location (out param) and region-local vertex pixel,
	// reusing the set_pixel math. Used by the layer-targeted tool-API writes (PASTURE3D_LAYERS_GUIDE.md §8.2).
	Vector2i _global_to_region_pixel(const Vector3 &p_global_position, Vector2i &r_region_loc) const;
	// Region-local vertex rect (clamped to [0, region_size]) covered by a world-space AABB's XZ extent,
	// for one region location. Used to scope a sub-tile clear to the footprint of a tool re-render.
	Rect2i _region_pixel_rect(const AABB &p_area, const Vector2i &p_region_loc) const;
	// _region_pixel_rect in the region's MAP pixels: on a coarse region, the texels whose lattice vertex lies
	// in the fine rect (texel j sits on fine vertex j * texel_ratio).
	Rect2i _region_map_rect(const AABB &p_area, const Pasture3DRegion *p_region) const;
	// A region-local fine vertex to the pixel layers store it at. On a coarse region that is its texel; with
	// p_lattice_only a vertex off the lattice has no texel of its own and returns false, so a writer walking
	// fine vertices writes each texel once.
	bool _layer_pixel(const Pasture3DRegion *p_region, const Vector2i &p_fine, const bool p_lattice_only, Vector2i &r_px) const;
	// Keep the stack's region -> map size table (which every layer shares) in step with the regions.
	void _sync_region_map_size(const Vector2i &p_region_loc);
	void _sync_region_map_sizes();
	// A layer's tiles over one region, taken to a new texel ratio (streaming phase 2b).
	Dictionary _resample_layer_tiles(const Pasture3DLayer *p_layer, const Dictionary &p_tiles, const int p_ts0, const int p_r0, const int p_r1, const int p_ts1) const;
	// get_height_below_point in layer pixels (a coarse region's texels).
	real_t _height_below_px(const int p_below_layer_id, const Vector2i &p_region_loc, const Vector2i &p_px);
	// Per-map-type compositing passes (Phase 7), each writing one region map over the given rect:
	//   height  — REPLACE/ADD/MAX/MIN blend (unchanged; byte-identical to pre-Phase-7).
	//   control — topmost-covered-wins; a covered overlay fully replaces the value below (no float blend).
	//   color   — alpha-over: acc.rgb = lerp(below, overlay.rgb, weight*opacity); roughness (alpha) kept.
	// control/color seed from the dense base of that map type (the hand-authored source, distinct from
	// the region map being written), so a clear + recomposite is idempotent (§5.1).
	// Blend height layers [0, p_layer_end) over p_rect into p_acc (rect_w*rect_h, row-major, indexed by
	// (y-rect.y)*rect_w + (x-rect.x); pre-filled with NaN by the caller). Shared by the full height
	// composite and composite_height_below. p_acc is a raw pointer to avoid <vector> in the header.
	void _accumulate_height(real_t *p_acc, const Vector2i &p_region_loc, const Rect2i &p_rect, const int p_layer_end);
	void _composite_height_region(Pasture3DRegion *p_region, const Vector2i &p_region_loc, const Rect2i &p_rect);
	void _composite_control_region(Pasture3DRegion *p_region, const Vector2i &p_region_loc, const Rect2i &p_rect);
	void _composite_color_region(Pasture3DRegion *p_region, const Vector2i &p_region_loc, const Rect2i &p_rect);
	// Lazily create the dense base layer for a control/color map type, seeded from the current region
	// maps (the hand-authored control/color). Idempotent; returns the base layer index or -1.
	int _ensure_typed_base(const MapType p_map_type);
	// Make every base layer (height/control/color) cover a newly added region by adopting its region map
	// (alias for a single-layer height base, an owned copy otherwise). Skipped during initial load.
	void _adopt_region_into_bases(Pasture3DRegion *p_region);
	// Re-map the layer stack's pixel data onto the new region grid at the end of change_region_size.
	// change_region_size snapshots each layer's tiles/tile size (p_old_tiles / p_old_tile_sizes) and
	// empties the layers up front, so base adoption during the region re-add works against the NEW grid;
	// this pass then restores the old pixels: base tiles are blitted back over the adopted seeds (the
	// hand-authored source must stay distinct from the composite, §5.1) and overlay tiles are re-keyed
	// to their new region/tile coordinates (global pixel positions are preserved).
	void _migrate_layers_region_size(const int p_old_size, const int p_new_size, const TypedArray<Dictionary> &p_old_tiles, const PackedInt32Array &p_old_tile_sizes);
	void _copy_paste_dfr(const Pasture3DRegion *p_src_region, const Rect2i &p_src_rect, const Rect2i &p_dst_rect, const Pasture3DRegion *p_dst_region);
	Error _save_export_image(const Ref<Image> &p_img, const String &p_path, const String &p_ext, const MapType p_map_type) const;
	Rect2i _region_bounds_px() const;

	// Region load/unload (PASTURE3D_REGION_STREAMING_AND_TYPES_SPEC.md phase 0).
	// A hash of what a region's composite depends on besides its own tiles: every layer's uid, order,
	// blend, opacity, visibility and map type. Recorded in the index when a region is written; a region
	// that loads under a different signature was composited against a stack that has since changed.
	int64_t _stack_signature() const;
	String _data_dir() const;
	void _bump_generation(const Vector2i &p_region_loc);
	// Record a loaded region's height range and the current stack signature in the index.
	void _index_region(const Vector2i &p_region_loc);
	void _load_region_index(const String &p_dir);
	void _save_region_index(const String &p_dir);
	// Writes the manifest only when its content differs from the file this data last wrote there, or the file
	// changed or went since. So the manifest on disk always knows every layer uid of every slice written after
	// it, which is what makes deferring it unnecessary, and a stack that did not change costs no write.
	void _save_layer_manifest(const String &p_dir);
	// Write (or remove, when it has no tiles) one region's layer slice. Layers are matched on reload by
	// uid, so each slice layer carries its stack layer's uid.
	void _save_layer_slice(const String &p_dir, const Vector2i &p_region_loc, const bool p_base_aliased);
	// Merge one region's saved slice into the live stack, matching layers by uid (legacy slices, whose
	// layers carry none, fall back to index). A slice layer whose uid is no longer in the stack belonged
	// to a layer removed while the region was unloaded, and is dropped. Returns whether a slice existed.
	bool _merge_layer_slice(const String &p_dir, const Vector2i &p_region_loc);
	bool _merge_layer_slice_from(const Ref<Pasture3DLayerStack> &p_slice, const Vector2i &p_region_loc);
	void _drop_region(const Vector2i &p_region_loc, const bool p_update);
	// Drop every layer's tiles for one region (the region is leaving memory, or is about to be re-read).
	void _evict_region_tiles(const Vector2i &p_region_loc);
	// Recomposite a just-loaded region when the index says it was written under a different stack.
	// Returns whether it recomposited.
	bool _recomposite_if_stale(const Vector2i &p_region_loc);
	// Add p_delta to a loaded region's Base layer and recomposite it. Marks it modified.
	void _shift_region_base(const Vector2i &p_region_loc, const real_t p_delta);
	// Shift a just-loaded region whose file was written under another base height. Returns whether it did.
	bool _rebase_if_stale(const Vector2i &p_region_loc);

public:
	Pasture3DData() { _region_index.instantiate(); }
	void initialize(Pasture3D *p_terrain);
	~Pasture3DData() { _clear(); }

	// Regions

	int get_region_count() const { return _region_locations.size(); }
	void set_region_locations(const TypedArray<Vector2i> &p_locations);
	TypedArray<Vector2i> get_region_locations() const { return _region_locations; }
	TypedArray<Pasture3DRegion> get_regions_active(const bool p_copy = false, const bool p_deep = false) const;
	Dictionary get_regions_all() const { return _regions; }
	PackedInt32Array get_region_map() const { return _region_map; }
	RID get_region_map_rid() const { return _generated_region_map.get_rid(); }
	static int get_region_map_size();
	static inline int s_region_map_size = 0; // Cached project setting; 0 until first read
	static int _read_region_map_size();
	static int get_region_map_index(const Vector2i &p_region_loc);
	// The region map encoding, defined here and in shaders/region_map.glsl ONLY. A Standard region is
	// (slot + 1) | color_only << 20; a coarse one -((slot + 1) | shift << 16 | collapse << 19 | color_only << 20).
	static int region_map_encode(const int p_slot, const int p_shift = 0, const bool p_collapse = false, const bool p_color_only = false) {
		const int flags = (int(p_color_only) << 20) | (p_shift > 0 ? (p_shift << 16) | (int(p_collapse) << 19) : 0);
		return p_shift > 0 ? -((p_slot + 1) | flags) : (p_slot + 1) | flags;
	}
	// A location the region index names but that is not loaded (spec §I): no slot, so every decoder reads it
	// as no region. Only a reader that must tell "unknown" from "nothing here" (the water terrain check) looks
	// for it. Negative, so older readers that treat a negative texel as no region stay correct.
	static inline const int REGION_MAP_UNLOADED = -(1 << 21);
	// The GPU texel for REGION_MAP_UNLOADED. Not an integer, so int(round(v)) reads it as 0 (no region) in
	// region_map_slot with no extra instruction: an explicit `v == -(1 << 21)` test there ran per fragment
	// tap and cost the terrain 4% of its frame. Only the water check reads the raw value.
	static constexpr float REGION_MAP_UNLOADED_TEXEL = 0.25f;
	// A region id: -1 for none (or unloaded), else slot | shift << 16 | collapse << 19 | color_only << 20.
	static int region_map_decode(const int p_value) {
		return p_value == 0 || p_value == REGION_MAP_UNLOADED ? -1 : Math::abs(p_value) - 1;
	}
	static int region_id_slot(const int p_id) { return p_id < 0 ? -1 : (p_id & 0xFFFF); }
	static bool region_id_is_coarse(const int p_id) { return p_id >= 0 && ((p_id >> 16) & 0x7) != 0; }
	TypedArray<Vector2i> get_slot_locations() const;
	int get_slot_capacity() const { return _pools[POOL_FINE].locations.size(); }
	TypedArray<Vector2i> get_coarse_slot_locations() const;
	int get_coarse_slot_capacity() const { return _pools[POOL_COARSE].locations.size(); }
	int get_coarse_store_ratio() const { return _coarse_store_shift > 0 ? 1 << _coarse_store_shift : 0; }
	int get_coarse_store_shift() const { return _coarse_store_shift; }
	// Vertex collapse moves a vertex back (-x, -z) by up to this ratio minus one vertices, which can carry a
	// triangle outside its clipmap mesh's cull AABB; the mesher widens the AABBs by it (Pasture3D).
	int get_collapse_ratio_max() const { return _collapse_ratio_max; }
	// The seam stitch (_stitch_region) is on by default and not saved. Off leaves a Standard region's edge
	// against a coarser neighbour as authored, so the collapsed mesh cracks there: a gate control, not a mode.
	void set_seam_stitch_enabled(const bool p_enabled) { _seam_stitch_enabled = p_enabled; }
	bool is_seam_stitch_enabled() const { return _seam_stitch_enabled; }
	Dictionary get_upload_stats() const;
	void reset_upload_stats();

	void do_for_regions(const Rect2i &p_area, const Callable &p_callback);
	void change_region_size(int region_size);

	Vector2i get_region_location(const Vector3 &p_global_position) const;
	int get_region_id(const Vector2i &p_region_loc) const;
	int get_region_idp(const Vector3 &p_global_position) const;

	bool has_region(const Vector2i &p_region_loc) const { return get_region_id(p_region_loc) != -1; }
	bool has_regionp(const Vector3 &p_global_position) const { return get_region_idp(p_global_position) != -1; }
	Ref<Pasture3DRegion> get_region(const Vector2i &p_region_loc) const;
	Pasture3DRegion *get_region_ptr(const Vector2i &p_region_loc) const;
	template <typename T> // Catch invalid types. See note below in implementation.
	Pasture3DRegion *get_region_ptr(const T &p_region_loc) const = delete;
	Ref<Pasture3DRegion> get_regionp(const Vector3 &p_global_position) const;

	void set_region_modified(const Vector2i &p_region_loc, const bool p_modified = true);
	bool is_region_modified(const Vector2i &p_region_loc) const;
	void set_region_deleted(const Vector2i &p_region_loc, const bool p_deleted = true);
	bool is_region_deleted(const Vector2i &p_region_loc) const;

	Ref<Pasture3DRegion> add_region_blankp(const Vector3 &p_global_position, const bool p_update = true);
	Ref<Pasture3DRegion> add_region_blank(const Vector2i &p_region_loc, const bool p_update = true);
	Error add_region(const Ref<Pasture3DRegion> &p_region, const bool p_update = true);
	void remove_regionp(const Vector3 &p_global_position, const bool p_update = true);
	void remove_regionl(const Vector2i &p_region_loc, const bool p_update = true);
	void remove_region(const Ref<Pasture3DRegion> &p_region, const bool p_update = true);

	// Region load/unload (PASTURE3D_REGION_STREAMING_AND_TYPES_SPEC.md phase 0). remove_region above means
	// DELETE (the file goes on the next save); unload_region takes a region out of memory and keeps it on
	// disk. The region is saved first, together with its layer slice, the layer manifest and the region
	// index, so what comes back on load is exactly what left. Its undo history is dropped: an undo recorded
	// against it is skipped from now on (see _region_generation).
	// p_write_index false updates the index in memory only; a caller unloading many regions (the scoped
	// bake) passes false and calls write_region_index once at the end (PASTURE3D_BAKE_MEMORY_SPEC.md M3).
	// If that write never happens, the file keeps the entries of before: type, ratio and lock are unchanged
	// by an unload, a stale height range is replaced on load, and a stale stack signature costs a
	// recomposite on load from a manifest and slices that are consistent (see _save_layer_manifest).
	Error unload_region(const Vector2i &p_region_loc, const bool p_update = true, const bool p_write_index = true);
	// Write the in-memory region index to the data directory. Returns ERR_UNCONFIGURED with no directory.
	Error write_region_index();
	bool is_region_loaded(const Vector2i &p_region_loc) const;
	// Streaming's unload (spec §H): drops the region WITHOUT saving, and refuses (ERR_BUSY) one whose changes are
	// not on disk. A game never writes its data.
	Error release_region(const Vector2i &p_region_loc, const bool p_update = true);
	// The region file for a location in p_dir, falling back to a legacy terrain3d_ file (r_legacy set); "" if
	// neither exists. What load_region reads, so a streamer can read the same file on a worker thread.
	static String region_file_path(const String &p_dir, const Vector2i &p_region_loc, bool *r_legacy = nullptr);
	static String get_region_file_path(const String &p_dir, const Vector2i &p_region_loc) { return region_file_path(p_dir, p_region_loc); }
	Ref<Pasture3DRegionIndex> get_region_index() const { return _region_index; }
	// The water terrain check (spec §I), mirrored exactly from water_terrain.gdshaderinc so a gate can say what
	// the shader should draw. States: 0 no region (open sea, or beyond the world), 1 indexed but unloaded,
	// 2 land (stored height >= level + margin, holes included), 3 terrain below that (water shown).
	int get_water_terrain_state(const Vector2 &p_xz, const real_t p_level, const real_t p_margin) const;
	// Whether the check removes a water vertex at p_xz: its centre and the four corners at +-p_radius are all
	// unloaded or land. p_radius is the ring's reach (3.5 cells in the shader); 0 tests the centre only.
	bool is_water_hidden(const Vector2 &p_xz, const real_t p_level, const real_t p_margin, const real_t p_radius) const;
	int get_region_generation(const Vector2i &p_region_loc) const { return _region_generation.get(p_region_loc, 0); }
	// The generation of every LOADED region, including those still at 0. An undo snapshot records this;
	// a location missing from it was not loaded when the snapshot was taken.
	Dictionary get_region_generations() const;
	// Generation-aware restore of one layer's tiles from an undo snapshot. Only LOADED regions whose
	// generation still equals the one recorded in p_generations are touched: set to the snapshot's tiles,
	// or erased when the snapshot has none. Anything loaded or unloaded since is left as it is now.
	// Returns the regions it changed, for the caller to recomposite.
	TypedArray<Vector2i> restore_layer_tiles(const int p_layer_id, const Dictionary &p_tiles, const Dictionary &p_generations);

	// Region types and lock (PASTURE3D_REGION_STREAMING_AND_TYPES_SPEC.md §C, phase 2)
	Ref<Pasture3DRegionType> load_region_type(const String &p_path) const;
	Ref<Pasture3DRegionType> get_region_type(const Vector2i &p_region_loc) const;
	Ref<Pasture3DRegionType> get_region_type_of(const Pasture3DRegion *p_region) const;
	// Retypes a region. A different texel_ratio resamples its maps (downsampling DISCARDS detail, and
	// going coarse discards the region's layer tiles: a coarse region has no layers until phase 2b).
	// A DROP type clears its instances. Refused on a locked region. The type must be a saved resource:
	// a region stores it by path.
	Error set_region_type(const Vector2i &p_region_loc, const Ref<Pasture3DRegionType> &p_type, const bool p_update = true);
	// The region's cached texel_ratio differs from its type's: the type changed or went missing. Only
	// set_region_type converts it.
	bool is_region_type_mismatched(const Vector2i &p_region_loc) const;
	Error set_region_locked(const Vector2i &p_region_loc, const bool p_locked);
	bool is_region_locked(const Vector2i &p_region_loc) const;
	bool region_has_collision(const Pasture3DRegion *p_region) const;
	bool region_keeps_instances(const Pasture3DRegion *p_region) const;
	// Height at a fine vertex (global vertex coordinates), whatever the region's resolution. NaN outside
	// every region. The one place a coarse region's lattice is interpolated.
	real_t get_height_at_vertex(const Vector2i &p_vertex) const;

	// Layer stack (editor-only, optional)
	bool has_layer_stack() const { return _layer_stack.is_valid(); }
	Ref<Pasture3DLayerStack> get_layer_stack() const { return _layer_stack; }
	void set_layer_stack(const Ref<Pasture3DLayerStack> &p_stack) {
		_layer_stack = p_stack;
		_sync_region_map_sizes();
	}

	// True when sculpt strokes should route into the active layer instead of writing the region image
	// directly: a real layer exists above the Base (count > 1). A Base-only stack (plain terrain, or a
	// brand-new one) behaves exactly as before until the user adds a layer. By the un-alias invariant
	// count > 1 implies the Base owns its own buffer. See PASTURE3D_LAYERS_GUIDE.md §6.
	bool is_layer_routing() const { return _layer_stack.is_valid() && _layer_stack->get_layer_count() > 1; }
	// Lazily create a single "Base" layer for a terrain that has none yet (e.g. a freshly added node
	// that was never loaded from disk), so the Layers panel can show and grow the stack. Returns
	// whether a stack exists afterward.
	bool ensure_layer_stack();

	// Layer-stack management surfaced for the GDScript Layers panel. These wrap Pasture3DLayerStack
	// and additionally un-alias the Base (when the first non-Base layer appears) and recomposite the
	// affected regions so the viewport stays live (PASTURE3D_LAYERS_GUIDE.md §5.2, §6). They return the
	// new index where relevant, or -1 on failure.
	//
	// All of these — plus create_owned_layer(_typed) when it actually creates — emit `layers_changed`.
	// It exists because the Layers dock had no way to hear about a layer it did not create itself: a
	// tool node calling create_owned_layer (a brush's "Add New Layer", a road connector, the Sim) left
	// the dock showing a stale row list until the user re-selected the terrain. Structural changes only,
	// never per-sample writes, so a bake does not drag the UI along with it.
	int layer_add(const String &p_name, const int p_blend_mode);
	int layer_add_typed(const String &p_name, const int p_blend_mode, const int p_map_type);
	int layer_duplicate(const int p_idx);
	void layer_remove(const int p_idx);
	void layer_move(const int p_from, const int p_to);
	// Recomposite every region the layer covers, then push a single GPU update. Call after changing a
	// layer's visibility, opacity, blend mode, or order.
	void recomposite_layer(const int p_idx);
	// Re-point an aliased (single-layer) Base onto the current region height maps. No-op once the Base
	// is un-aliased (multi-layer). Called after undo/redo swaps region objects so a later layer_add
	// un-aliases from the live region maps rather than a stale, detached image.
	void refresh_base_alias();

	// Compositing (editor-only). Flattens the layer stack down into the region height images that
	// drive the shader/collision and ship in the runtime .res files. A no-op when no stack exists,
	// so a build with no extra layers behaves exactly as before with zero added cost.
	// p_dirty_rect is in region-local vertex coordinates [0, region_size); an empty rect means the
	// whole region. With p_update, edited regions are pushed to the GPU via update_maps(TYPE_HEIGHT).
	void composite_region(const Vector2i &p_region_loc, const Rect2i &p_dirty_rect = Rect2i(), const bool p_update = true);
	void composite_regions(); // Composite every active region fully, then a single GPU update
	// Composite the dirty rect of a world-space AABB across every region it overlaps (no GPU upload unless
	// p_update). Lets a tool composite its whole footprint ONCE after a batch of no-composite layer writes,
	// instead of paying a per-pixel composite on each write — the dirty-rect counterpart of composite_region.
	void composite_area(const AABB &p_area, const bool p_update = false);
	// Below-layer sampling (PASTURE3D_BRUSH_BELOW_LAYER_SPEC.md): a brush's base reference = the composite
	// of the layers BENEATH its own, so features stop climbing each other / their own layer.
	// composite_height_below fills a gw*gh row-major grid (aligned to min_x/min_z, step vs) with the height
	// of layers [0, below_layer_id); NaN where uncovered. get_height_below is the single-point version (snap).
	PackedFloat32Array composite_height_below(const int p_below_layer_id, const double p_min_x, const double p_min_z, const double p_vs, const int p_gw, const int p_gh);
	real_t get_height_below(const int p_below_layer_id, const Vector3 &p_global_position);
	real_t get_height_below_point(const int p_below_layer_id, const Vector2i &p_region_loc, const Vector2i &p_img_pos);

	// Tool API (PASTURE3D_LAYERS_GUIDE.md §8). Lets generator/tool nodes (RoadPastureConnector) draw
	// into a reserved layer of their own instead of writing the Base destructively, so re-running them
	// is idempotent and hand-sculpting underneath survives. The *_on_layer writes convert global_pos to
	// a region_loc + region-local pixel, set the layer sample, and dirty-scope composite that pixel back
	// into the region image (no GPU upload — the tool calls update_maps once at the end). When no stack
	// exists, set_height_on_layer falls back to set_height so plain terrains keep working (§8.3).
	int get_layer_stack_size() const { return _layer_stack.is_valid() ? _layer_stack->get_layer_count() : 0; }
	int find_layer_by_owner(const String &p_owner_id) const;
	// Find an existing reserved layer by owner_id, or create one (named p_name, blend p_blend_mode) and
	// mark it reserved+owned. Un-aliases the Base when the new layer is the first non-Base layer. Returns
	// the layer index, or -1 if a Base could not be anchored. Idempotent by owner_id.
	int create_owned_layer(const String &p_owner_id, const String &p_name, const int p_blend_mode);
	// Like create_owned_layer but for a chosen map type (Phase 7). For TYPE_CONTROL/TYPE_COLOR it first
	// ensures the dense typed base exists (capturing the current hand-authored control/color), then adds
	// the reserved overlay. Holes/texture/color tools own a control/color layer this way (§8.3, §11.4).
	int create_owned_layer_typed(const String &p_owner_id, const String &p_name, const int p_blend_mode, const int p_map_type);
	// p_composite=false writes the layer sample but SKIPS the per-pixel composite, so a tool can batch many
	// writes and composite the whole footprint once via composite_area (much cheaper for large edits).
	void set_height_on_layer(const int p_layer_id, const Vector3 &p_global_position, const real_t p_height, const real_t p_weight = 1.f, const bool p_composite = true);
	// Write a packed control uint32 (or just a hole bit) into a control overlay layer, then dirty-scope
	// composite it back into the region control map. set_hole_on_layer reads the composited control at the
	// position, sets/clears the hole bit (preserving texture/nav/etc), and stores the full value at weight 1.
	// Both fall back to the destructive set_control/set_control_hole path when no stack/invalid layer (§8.3).
	void set_control_on_layer(const int p_layer_id, const Vector3 &p_global_position, const int p_control, const real_t p_weight = 1.f, const bool p_composite = true);
	void set_hole_on_layer(const int p_layer_id, const Vector3 &p_global_position, const bool p_hole);
	// Write an RGBA albedo + coverage weight into a color overlay layer, then dirty-scope composite it
	// (alpha-over). Falls back to set_color when no stack/invalid layer.
	void set_color_on_layer(const int p_layer_id, const Vector3 &p_global_position, const Color &p_color, const real_t p_weight = 1.f, const bool p_composite = true);
	// Graph channel sinks, one grid per call: the GDScript loop these replace made one engine call per cell.
	// Cell centres are rect.position + (i + 0.5) * size / g; a cell is written only where mask > eps.
	// Colours: p_colors[i] where it has that cell, else p_fallback. Returns the cells written.
	int set_colors_on_layer_grid(const int p_layer_id, const Rect2 &p_rect, const int p_gw, const int p_gh,
			const PackedFloat32Array &p_mask, const float p_eps, const PackedColorArray &p_colors, const Color &p_fallback);
	// Control words composed like Pasture3DGraphNodeControlSink.control_word: base (or the base beneath when
	// p_preserve_base) | overlay | blend | every bit below 14 carried from the composited word beneath. A cell
	// whose base or overlay is outside 0..31 is refused, never clamped. p_blend_field[i] overrides p_blend.
	int set_controls_on_layer_grid(const int p_layer_id, const Rect2 &p_rect, const int p_gw, const int p_gh,
			const PackedFloat32Array &p_mask, const float p_eps, const bool p_preserve_base, const int p_base,
			const int p_overlay, const float p_blend, const PackedFloat32Array &p_blend_field);
	void add_height_on_layer(const int p_layer_id, const Vector3 &p_global_position, const real_t p_delta, const real_t p_weight = 1.f, const bool p_composite = true);
	real_t get_layer_height(const int p_layer_id, const Vector3 &p_global_position) const;
	// Clear the layer's tiles in every region the area (world-space AABB, XZ used) overlaps, then
	// recomposite the cleared footprint so it falls back to what is below. Sub-tile precise (phase 6):
	// only the sub-tiles overlapping the AABB are dropped, so a co-located feature in another sub-tile
	// of the same region survives (the Phase 5 partial-refresh fix). Degrades to region-granular when
	// _tile_size == region size.
	// p_composite=false drops the tiles without recompositing (a tool that follows with a batch of writes
	// + one composite_area should pass false to avoid a redundant recomposite of the cleared footprint).
	void clear_layer_in_area(const int p_layer_id, const AABB &p_area, const bool p_composite = true);

	// Native spline-brush rasterisers (Round 2 perf): port of the GDScript Pasture3DTerrainBrush per-cell
	// loops. Each builds the field (closed-loop SDF / open polyline) over the grid in `params` and writes
	// the result into the layer DEFERRED (no per-pixel composite — the tool calls composite_area once).
	// Geometry is world-space + decimated; `clip` is the tile-snapped dirty box (max-edge exclusive);
	// `params` is a Dictionary of grid (min_x/min_z/vs/gw/gh) + shape knobs; `lut` is a 0..1 ramp LUT
	// (empty => analytic default). The GDScript keeps the equivalent loop as a fallback / A/B reference.
	void stamp_mound_loop(const int p_layer_id, const PackedVector2Array &p_poly, const AABB &p_clip, const Dictionary &p_params, const PackedFloat32Array &p_lut);
	// Write a grid into a layer through the batched raw-tile apply (NaN = no write), without compositing.
	// Grid cell (ix, iz) is world (min_x + ix*vs, min_z + iz*vs). The Layer brush's base stage (§6.1).
	void stamp_grid(const int p_layer_id, const PackedFloat32Array &p_vals, const double p_min_x, const double p_min_z,
			const double p_vs, const int p_gw, const int p_gh, const int p_blend);
	// The modifier stack over caller-supplied grids, through stamp_mound_loop's own step loop (Layer brush §7.3).
	PackedFloat32Array brush_run_stack_on_field(const Dictionary &p_params, const PackedFloat32Array &p_basey,
			const PackedFloat64Array &p_amp, const PackedFloat64Array &p_profile);
	void stamp_road_line(const int p_layer_id, const PackedVector2Array &p_plan, const AABB &p_clip, const Dictionary &p_params);
	PackedFloat32Array get_height_below_along_plan(const int p_layer_id, const PackedVector2Array &p_plan, const PackedFloat32Array &p_cum, const double p_ds, const int p_n_s);
	int stamp_road_surface_control(const int p_layer_id, const PackedFloat32Array &p_surface,
			const int p_gw, const int p_gh, const double p_min_x, const double p_min_z, const double p_vs,
			const int p_texture_id, const bool p_preserve_base = true, const double p_min_coverage = 0.004);
	void stamp_plow_loop(const int p_layer_id, const PackedVector2Array &p_poly, const AABB &p_clip, const Dictionary &p_params, const PackedFloat32Array &p_lut, const PackedFloat32Array &p_src_data);
	void stamp_splat_loop(const int p_layer_id, const PackedVector2Array &p_poly, const AABB &p_clip, const Dictionary &p_params, const PackedFloat32Array &p_lut);
	// Capability query (spec §5.3): true if a local RenderingDevice + the analytic compute pipeline could
	// be created. For tooling/tests/diagnostics; read-only, no behaviour change. Bound to GDScript.
	bool gpu_raster_available();
	// Whether the GPU closed-loop field can take a gw x gh grid (the device's 2D texture limit). False with no GPU.
	bool gpu_raster_fits(int p_gw, int p_gh);

	// ---- Pasture3DSim (PASTURE3D_SIM_NODE_SPEC.md) ----
	// The stream-power solver, exposed as a PURE function of a heightfield: no terrain is read or written,
	// so the phase-1 gates can drive it on synthetic fields. `z` is gw*gh row-major with NaN for no-data;
	// `params` carries the ErosionParams keys (see pasture_3d_erosion.h). Returns a Dictionary with "z"
	// (and, when params.want_diagnostics, "flow" / "lake_depth" / "receiver" / "stack" / "boundary").
	Dictionary erode_heightfield(const PackedFloat32Array &p_z, const Dictionary &p_params, const PackedFloat32Array &p_erodability);
	Vector2i erosion_progress() const;
	// NaN-aware corner-aligned grid resample: box-averages when shrinking a dimension, bilinear when
	// growing. Both grids span the same world rect, so sample (0,0) and (w-1,h-1) coincide. This is the
	// §6 preview/build bridge — heights DOWN onto the sim grid, deltas back UP onto the terrain grid.
	PackedFloat32Array resample_grid(const PackedFloat32Array &p_src, const int p_sw, const int p_sh, const int p_dw, const int p_dh);
	// Take a sim-resolution delta field to a terrain-resolution write grid through the loop's falloff
	// mask (§5 "simulate wide, write narrow"). Cells outside the mask come back NaN so apply_sim_block
	// never touches them — the catchment margin is computed over but never written. Pass the pre-solve
	// surface as params["baseline"] to hand `deltas` the POST-solve surface and difference it here.
	// §17: the per-cell erosion/write mask over a sim grid, from a stack of relief selectors (and,
	// optionally, the erodability texture composed in). Empty when there is nothing to mask with.
	PackedFloat32Array selector_mask_field(const PackedFloat32Array &p_z, const Dictionary &p_params, const PackedFloat32Array &p_selectors, const Dictionary &p_sim_result);
	PackedFloat32Array sim_mask_deltas(const PackedFloat32Array &p_deltas, const PackedVector2Array &p_poly, const Dictionary &p_params, const PackedFloat32Array &p_lut);
	// §19.2 — the two halves of Pasture3DSimManager's pass chain, both over one cluster's sim grid.
	// `sim_chain_blend` folds one pass's solved surface in through that pass's own loop gate (a NaN gate is
	// 0, so the surface passes through untouched and the next pass still sees continuous ground).
	// `sim_chain_write` takes the finished chain's total delta z_N - z0 up to the terrain write grid, with
	// no polygon and no falloff — every pass already gated its own contribution. Params for the latter:
	// {sw, sh, gw, gh, sim_min_x, sim_min_z, sim_cell, min_x, min_z, vs}.
	PackedFloat32Array sim_chain_blend(const PackedFloat32Array &p_before, const PackedFloat32Array &p_after, const PackedFloat32Array &p_gate);
	PackedFloat32Array sim_chain_write(const PackedFloat32Array &p_z0, const PackedFloat32Array &p_zn, const Dictionary &p_params);
	// §21.2 — the same fold, split in two, for a Pasture3DSimPass whose MEMBERS all read one input surface.
	// `sim_pass_accumulate` adds one member's gated delta gate*(after - before) into a double accumulator
	// without touching `before`; `sim_pass_commit` turns the accumulator back into a surface once every
	// member has run. One member through the pair is bitwise `sim_chain_blend`, which is what keeps a
	// container of one — and a bare Sim that is a pass — identical to phase 6.
	PackedFloat64Array sim_pass_accumulate(const PackedFloat64Array &p_acc, const PackedFloat32Array &p_before, const PackedFloat32Array &p_after, const PackedFloat32Array &p_gate);
	PackedFloat32Array sim_pass_commit(const PackedFloat32Array &p_before, const PackedFloat64Array &p_acc);
	// §8.1 — batched delta write, the same raw-tile path the stamp_* rasterisers use. Deltas are gw*gh
	// row-major with NaN = skip, anchored at vertex round(min_x/vs), round(min_z/vs). Deferred: the
	// caller composites the box and pushes to the GPU once.
	void apply_sim_block(const int p_layer_id, const double p_min_x, const double p_min_z, const double p_vs,
			const int p_gw, const int p_gh, const PackedFloat32Array &p_deltas, const int p_blend);
	// `_blend_replace_over_row` for the GDScript route, which holds its grid in script. Cells outside a non-empty
	// `clip` come back NaN, because the row out there was not cleared for this bake and still holds this brush.
	PackedFloat32Array blend_replace_over_layer(const int p_layer_id, const double p_min_x, const double p_min_z, const double p_vs,
			const int p_gw, const int p_gh, const PackedFloat32Array &p_vals, const PackedFloat32Array &p_weights,
			const PackedFloat32Array &p_below, const AABB &p_clip) const;
	// §8.2 — the four Pasture3DSimResult channels. Each entry of `parts` is one solved loop
	// {sw, sh, min_x, min_z, cell, z0, z1, flow, lake, write_min_x/z, write_max_x/z}; `target` is the
	// grid they are merged onto {min_x, min_z, cell_size, width, height}. Returns
	// {ok, flow, erosion, deposition, wetness, parts}. `flow` is log-scaled (exp() it to get m²), and
	// erosion/deposition are the negative and positive halves of one net delta field, never both.
	Dictionary sim_result_build(const Array &p_parts, const Dictionary &p_target);
	// §10 — rivers and lakes off ONE routing pass over an already-eroded surface. `params` carries the
	// grid ({gw, gh, cell_size, min_x, min_z}) and the thresholds ({river_area_threshold,
	// min_river_length, curve_tolerance, lake_depth_threshold, min_lake_area, lake_depth_percentile}).
	// Returns {ok, rivers, lakes, channel_cells, lake_cells}, where each river is
	// {points, areas, length, cells} — one polyline per link between confluences, already
	// Douglas-Peucker simplified — and each lake is {contour, level, depth, area, cells}.
	Dictionary sim_extract_water(const PackedFloat32Array &p_z, const Dictionary &p_params);
	// Per-cell write used by the native rasterisers. When p_composite, defers to the per-pixel composite
	// API (full-refresh path). Otherwise writes the sample directly into p_layer, caching the resolved
	// region in r_loc/r_region so a run of cells in the same region skips the per-cell layer+region
	// lookups (the bottleneck for write-heavy brushes like Trough). r_value is the target (set) or the
	// delta (add). Not bound — internal helper for stamp_*.
	void _stamp_write(class Pasture3DLayer *p_layer, const int p_layer_id, const bool p_composite,
			Vector2i &r_loc, Pasture3DRegion *&r_region, const Vector3 &p_pos, const real_t p_value, const int p_blend);
	// Batched raw-tile apply for the native rasterisers (PASTURE3D_BRUSH_GPU_RASTER_SPEC.md Phase 1b). Writes
	// a box-grid of values (gw*gh, row-major, NaN = skip) into a non-base RGF overlay layer, resolving each
	// tile ONCE (get_data/set_data) and applying the same-layer blend per cell — replacing the per-cell
	// _stamp_write (tile dict-lookup + set_pixelv) that dominated terrain-scale bakes. The box grid is
	// anchored at vertex (p_min_px, p_min_pz) = round(min_x/vs), round(min_z/vs). Caller-provided values
	// already include base height + noise. Deferred-composite path only (orchestration composites the box).
	void _apply_stamp_block(class Pasture3DLayer *p_layer, const int p_min_px, const int p_min_pz,
			const int p_gw, const int p_gh, const float *p_vals, const int p_blend);
	// A REPLACE member fading in over what earlier members of its row wrote this bake:
	//     own + (1 - weight) * (row - below)
	// which is the row at this brush's edge and this brush at the row's own edge, so neither ends on a cliff.
	// Only cells the row already holds move, and a full-weight cell stays an exact replace. Every caller's row
	// must have been cleared for this bake inside the grid, or the brush fades in over its own last result.
	void _blend_replace_over_row(const class Pasture3DLayer *p_layer, const int p_min_px, const int p_min_pz,
			const int p_gw, const int p_gh, float *r_vals, const float *p_weights, const float *p_below) const;
	// Splat's Phase 1d analogue: batched control apply. Writes packed uint32 control words (where
	// p_mask != 0) into the TYPE_CONTROL overlay's RGF tiles (R = control bits as float, G = weight 1),
	// resolving each tile once. Control is REPLACE (no numeric blend); the skip mask is separate from the
	// data because any uint32 bit pattern is a valid R value (so NaN can't double as a sentinel).
	void _apply_control_block(class Pasture3DLayer *p_layer, const int p_min_px, const int p_min_pz,
			const int p_gw, const int p_gh, const uint32_t *p_ctrl, const uint8_t *p_mask);
	// Garbage-collect a layer's fully-uncovered tiles (frees memory after erasing/moving a feature).
	void gc_layer(const int p_layer_id);
	void set_active_layer(const int p_layer_id);
	int get_active_layer() const { return _layer_stack.is_valid() ? _layer_stack->get_active_layer() : -1; }

	// File I/O
	void save_directory(const String &p_dir);
	void save_region(const Vector2i &p_region_loc, const String &p_dir, const bool p_16_bit = false);
	void load_directory(const String &p_dir);
	Error load_region(const Vector2i &p_region_loc, const String &p_dir, const bool p_update = true);
	// The main-thread half of load_region, from a region (and optional layer slice) already read from p_path.
	Error adopt_region(const Vector2i &p_region_loc, const Ref<Pasture3DRegion> &p_region, const String &p_path,
			const bool p_legacy, const Ref<Pasture3DLayerStack> &p_slice, const bool p_update = true);

	// Editor-only layer persistence (PASTURE3D_LAYERS_GUIDE.md §7). Save/load the layer stack as
	// pasture3d_layers*.res alongside the runtime region files, which are never touched. Called by
	// save_directory/load_directory; exposed so tools and tests can drive them directly.
	void save_layers(const String &p_dir);
	bool load_layers(const String &p_dir); // Returns true if a manifest was found and loaded.

	// Maps
	TypedArray<Image> get_height_maps() const { return _pools[POOL_FINE].maps[TYPE_HEIGHT]; }
	TypedArray<Image> get_control_maps() const { return _pools[POOL_FINE].maps[TYPE_CONTROL]; }
	TypedArray<Image> get_color_maps() const { return _pools[POOL_FINE].maps[TYPE_COLOR]; }
	TypedArray<Image> get_maps(const MapType p_map_type) const;
	void update_maps(const MapType p_map_type = TYPE_MAX, const bool p_all_regions = true, const bool p_generate_mipmaps = false);
	RID get_height_maps_rid() const { return _pools[POOL_FINE].gens[TYPE_HEIGHT].get_rid(); }
	RID get_control_maps_rid() const { return _pools[POOL_FINE].gens[TYPE_CONTROL].get_rid(); }
	RID get_color_maps_rid() const { return _pools[POOL_FINE].gens[TYPE_COLOR].get_rid(); }
	// The coarse arrays (spec §D) and their slot-indexed images; invalid and empty while no coarse region is loaded.
	TypedArray<Image> get_coarse_maps(const MapType p_map_type) const {
		return p_map_type >= 0 && p_map_type < TYPE_MAX ? _pools[POOL_COARSE].maps[p_map_type] : TypedArray<Image>();
	}
	RID get_coarse_maps_rid(const MapType p_map_type) const {
		return p_map_type >= 0 && p_map_type < TYPE_MAX ? _pools[POOL_COARSE].gens[p_map_type].get_rid() : RID();
	}

	void set_pixel(const MapType p_map_type, const Vector3 &p_global_position, const Color &p_pixel);
	Color get_pixel(const MapType p_map_type, const Vector3 &p_global_position) const;
	void set_height(const Vector3 &p_global_position, const real_t p_height);
	real_t get_height(const Vector3 &p_global_position) const;
	void set_color(const Vector3 &p_global_position, const Color &p_color);
	Color get_color(const Vector3 &p_global_position) const;
	void set_control(const Vector3 &p_global_position, const uint32_t p_control);
	uint32_t get_control(const Vector3 &p_global_position) const;
	// get_control answers UINT32_MAX for "no region, deleted region, or no control map yet", which is a
	// SENTINEL and not a control word. Decoded it is base id 31 with the hole and navigation bits set, so
	// a writer that ORs bits into it paints the last texture slot, punches a hole (get_height then returns
	// NAN, and the cell reads as no-data) and turns navigation on. Every reader that intends to MODIFY a
	// control word wants this instead; only a reader asking "is there data here" wants the raw sentinel.
	// The splat rasteriser missed the check that its road sibling ten lines away already had.
	uint32_t control_or_default(const Vector3 &p_global_position) const;
	void set_roughness(const Vector3 &p_global_position, const real_t p_roughness);
	real_t get_roughness(const Vector3 &p_global_position) const;

	// Control Map
	void set_control_base_id(const Vector3 &p_global_position, const uint8_t p_base);
	uint32_t get_control_base_id(const Vector3 &p_global_position) const;
	void set_control_overlay_id(const Vector3 &p_global_position, const uint8_t p_overlay);
	uint32_t get_control_overlay_id(const Vector3 &p_global_position) const;
	void set_control_blend(const Vector3 &p_global_position, const real_t p_blend);
	real_t get_control_blend(const Vector3 &p_global_position) const;
	void set_control_angle(const Vector3 &p_global_position, const real_t p_angle);
	real_t get_control_angle(const Vector3 &p_global_position) const;
	void set_control_scale(const Vector3 &p_global_position, const real_t p_scale);
	real_t get_control_scale(const Vector3 &p_global_position) const;
	void set_control_hole(const Vector3 &p_global_position, const bool p_hole);
	bool get_control_hole(const Vector3 &p_global_position) const;
	void set_control_navigation(const Vector3 &p_global_position, const bool p_navigation);
	bool get_control_navigation(const Vector3 &p_global_position) const;
	void set_control_auto(const Vector3 &p_global_position, const bool p_auto);
	bool get_control_auto(const Vector3 &p_global_position) const;

	Vector3 get_normal(const Vector3 &p_global_position) const;
	bool is_in_slope(const Vector3 &p_global_position, const Vector2 &p_slope_range, const Vector3 &p_normal = V3_ZERO) const;
	Vector3 get_texture_id(const Vector3 &p_global_position) const;
	Vector3 get_mesh_vertex(const int32_t p_lod, const HeightFilter p_filter, const Vector3 &p_global_position) const;

	void add_edited_area(const AABB &p_area);
	void clear_edited_area() { _edited_area = AABB(); }
	AABB get_edited_area() const { return _edited_area; }

	Vector2 get_height_range() const { return _master_height_range; }
	void update_master_height(const real_t p_height);
	void update_master_heights(const Vector2 &p_low_high);
	void calc_height_range(const bool p_recursive = false);
	// Called by Pasture3D::set_base_height. Before load, only records it; after, moves the loaded regions
	// and returns the area they cover (empty when none moved).
	AABB set_base_height(const real_t p_height);
	real_t get_base_height() const { return _base_height; }

	void import_images(const TypedArray<Image> &p_images, const Vector3 &p_global_position = V3_ZERO,
			const real_t p_offset = 0.f, const real_t p_scale = 1.f);
	Error export_image(const String &p_file_name, const MapType p_map_type = TYPE_HEIGHT, const ExportMode p_mode = EXPORT_SLICED) const;
	Ref<Image> layered_to_image(const MapType p_map_type, const Rect2i &p_bounds = Rect2i()) const;

	// Utility
	void dump(const bool verbose = false) const;

protected:
	static void _bind_methods();
};

VARIANT_ENUM_CAST(Pasture3DData::HeightFilter);
VARIANT_ENUM_CAST(Pasture3DData::ExportMode);

// Inline Region Functions

// Verifies the location is within the bounds of the _region_map array and
// the world, returning the _region_map index, which contains the region_id.
// Valid region locations are -16, -16 to 15, 15, or when offset: 0, 0 to 31, 31
// If any bits other than 0x1F are set, it's out of bounds and returns -1
inline int Pasture3DData::get_region_map_size() {
	if (s_region_map_size == 0) {
		s_region_map_size = _read_region_map_size();
	}
	return s_region_map_size;
}

inline int Pasture3DData::get_region_map_index(const Vector2i &p_region_loc) {
	const int size = get_region_map_size();
	// Offset world to positive values only; the size is a power of two.
	Vector2i loc = p_region_loc + V2I(size / 2);
	if ((uint32_t(loc.x | loc.y) & uint32_t(~(size - 1))) > 0) {
		return -1;
	}
	return loc.y * size + loc.x;
}

// Returns a region location given a global position. No bounds checking nor data access.
inline Vector2i Pasture3DData::get_region_location(const Vector3 &p_global_position) const {
	Vector2 descaled_position = v3v2(p_global_position) / _vertex_spacing;
	return Vector2i((descaled_position / real_t(_region_size)).floor());
}

// Returns id of any active region. -1 if out of bounds or no region, or region id
inline int Pasture3DData::get_region_id(const Vector2i &p_region_loc) const {
	int map_index = get_region_map_index(p_region_loc);
	if (map_index >= 0) {
		int region_id = region_map_decode(_region_map[map_index]);
		const int slot = region_id_slot(region_id);
		if (slot >= 0 && slot < _pools[region_id_is_coarse(region_id) ? POOL_COARSE : POOL_FINE].locations.size()) {
			return region_id;
		}
	}
	return -1;
}

inline int Pasture3DData::get_region_idp(const Vector3 &p_global_position) const {
	return get_region_id(get_region_location(p_global_position));
}

// This function is slower than the version below, but safer when interacting with Godot, which requires
// References. This includes backing up regions in the UndoRedoManager.
// Ref<> has a pointer constructor, so a reference can be created with Ref<>(ptr). Godot detects the
// pointer is already tracked and increments the reference counter.
// Passing the pointer to a function with a Ref<> parameter works, and there's an implicit conversion to Ref.
// However, let's require explicit conversions for clarity, so wrap a Ref around it:
// eg. backup_region(Ref<Pasture3D>(raw_ptr));
// Should be used for most functions in Editor and Instancer.
inline Ref<Pasture3DRegion> Pasture3DData::get_region(const Vector2i &p_region_loc) const {
	return _regions.get(p_region_loc, Ref<Pasture3DRegion>());
}

// Using the raw pointer is faster than creating a Ref<>. It can also safely be converted to a Ref as needed
// with Ref<>(ptr). Use this function when retreiving regions frequently, eg looping over get_pixel().
// Should be used for most data processing in Data, but not region handling.
// Re overloaded template
// get_region_ptr(region_locs[i]) worked with an implicit conversion of Variant::Vector2i to Vector2i.
// However it also worked for Variant::Object, which silently sent invalid data.
// The overloaded template was added to catch this. Pulling out of a dictionary/array gives a Variant,
// so now explicit conversion is required, eg. get_region_ptr(Vector2i(locs[i])).
inline Pasture3DRegion *Pasture3DData::get_region_ptr(const Vector2i &p_region_loc) const {
	if (_regions.has(p_region_loc)) {
		return cast_to<Pasture3DRegion>(_regions[p_region_loc]);
	}
	return nullptr;
}

inline Ref<Pasture3DRegion> Pasture3DData::get_regionp(const Vector3 &p_global_position) const {
	return _regions.get(get_region_location(p_global_position), Ref<Pasture3DRegion>());
}

// Inline Map Functions

inline void Pasture3DData::set_height(const Vector3 &p_global_position, const real_t p_height) {
	set_pixel(TYPE_HEIGHT, p_global_position, Color(p_height, 0.f, 0.f, 1.f));
}

inline void Pasture3DData::set_color(const Vector3 &p_global_position, const Color &p_color) {
	Color clr = p_color;
	clr.a = get_roughness(p_global_position);
	set_pixel(TYPE_COLOR, p_global_position, clr);
}

inline Color Pasture3DData::get_color(const Vector3 &p_global_position) const {
	Color clr = get_pixel(TYPE_COLOR, p_global_position);
	clr.a = 1.0f;
	return clr;
}

inline void Pasture3DData::set_control(const Vector3 &p_global_position, const uint32_t p_control) {
	set_pixel(TYPE_CONTROL, p_global_position, Color(as_float(p_control), 0.f, 0.f, 1.f));
}

inline uint32_t Pasture3DData::get_control(const Vector3 &p_global_position) const {
	real_t val = get_pixel(TYPE_CONTROL, p_global_position).r;
	return (std::isnan(val)) ? UINT32_MAX : as_uint(val);
}

// Every read-modify-write setter below goes through this: they OR their field into the word they read
// back, so on a region with no control map yet the sentinel would set every OTHER field at once -- base
// id 31, hole, navigation -- as a side effect of setting one. The getters have always guarded it; the
// setters had not.
inline uint32_t Pasture3DData::control_or_default(const Vector3 &p_global_position) const {
	const uint32_t c = get_control(p_global_position);
	return (c == UINT32_MAX) ? 0u : c;
}

inline void Pasture3DData::set_control_base_id(const Vector3 &p_global_position, const uint8_t p_base) {
	uint32_t control = control_or_default(p_global_position);
	uint8_t base = CLAMP(p_base, uint8_t(0), uint8_t(31));
	set_control(p_global_position, (control & ~(0x1F << 27)) | enc_base(base));
}

inline uint32_t Pasture3DData::get_control_base_id(const Vector3 &p_global_position) const {
	uint32_t control = get_control(p_global_position);
	return control == UINT32_MAX ? UINT32_MAX : get_base(control);
}

inline void Pasture3DData::set_control_overlay_id(const Vector3 &p_global_position, const uint8_t p_overlay) {
	uint32_t control = control_or_default(p_global_position);
	uint8_t overlay = CLAMP(p_overlay, uint8_t(0), uint8_t(31));
	set_control(p_global_position, (control & ~(0x1F << 22)) | enc_overlay(overlay));
}

inline uint32_t Pasture3DData::get_control_overlay_id(const Vector3 &p_global_position) const {
	uint32_t control = get_control(p_global_position);
	return control == UINT32_MAX ? UINT32_MAX : get_overlay(control);
}

// Expects 0.0 to 1.0 range
inline void Pasture3DData::set_control_blend(const Vector3 &p_global_position, const real_t p_blend) {
	uint32_t control = control_or_default(p_global_position);
	uint8_t blend = uint8_t(CLAMP(Math::round(p_blend * 255.f), 0.f, 255.f));
	set_control(p_global_position, (control & ~(0xFF << 14)) | enc_blend(blend));
}

inline real_t Pasture3DData::get_control_blend(const Vector3 &p_global_position) const {
	uint32_t control = get_control(p_global_position);
	return control == UINT32_MAX ? NAN : real_t(get_blend(control)) / 255.f;
}

// Expects angle in degrees
inline void Pasture3DData::set_control_angle(const Vector3 &p_global_position, const real_t p_angle) {
	uint32_t control = control_or_default(p_global_position);
	uint8_t uvrotation = uint8_t(CLAMP(Math::round(p_angle / 22.5f), 0.f, 15.f));
	set_control(p_global_position, (control & ~(0xF << 10)) | enc_uv_rotation(uvrotation));
}

// returns angle in degrees
inline real_t Pasture3DData::get_control_angle(const Vector3 &p_global_position) const {
	uint32_t control = get_control(p_global_position);
	real_t angle = real_t(get_uv_rotation(control)) * 22.5f;
	return control == UINT32_MAX ? NAN : angle;
}

// Expects scale as a percentage modifier
inline void Pasture3DData::set_control_scale(const Vector3 &p_global_position, const real_t p_scale) {
	uint32_t control = control_or_default(p_global_position);
	std::array<uint32_t, 8> scale_align = { 5, 6, 7, 0, 1, 2, 3, 4 };
	uint8_t uvscale = scale_align[uint8_t(CLAMP(Math::round((p_scale + 60.f) / 20.f), 0.f, 7.f))];
	set_control(p_global_position, (control & ~(0x7 << 7)) | enc_uv_scale(uvscale));
}

inline real_t Pasture3DData::get_control_scale(const Vector3 &p_global_position) const {
	uint32_t control = get_control(p_global_position);
	std::array<real_t, 8> scale_values = { 0.0f, 20.0f, 40.0f, 60.0f, 80.0f, -60.0f, -40.0f, -20.0f };
	real_t scale = scale_values[get_uv_scale(control)]; //select from array UI return values
	return control == UINT32_MAX ? NAN : scale;
}

inline void Pasture3DData::set_control_hole(const Vector3 &p_global_position, const bool p_hole) {
	uint32_t control = control_or_default(p_global_position);
	set_control(p_global_position, (control & ~(0x1 << 2)) | enc_hole(p_hole));
}

inline bool Pasture3DData::get_control_hole(const Vector3 &p_global_position) const {
	uint32_t control = get_control(p_global_position);
	return control == UINT32_MAX ? false : is_hole(control);
}

inline void Pasture3DData::set_control_navigation(const Vector3 &p_global_position, const bool p_navigation) {
	uint32_t control = control_or_default(p_global_position);
	set_control(p_global_position, (control & ~(0x1 << 1)) | enc_nav(p_navigation));
}

inline bool Pasture3DData::get_control_navigation(const Vector3 &p_global_position) const {
	uint32_t control = get_control(p_global_position);
	return control == UINT32_MAX ? false : is_nav(control);
}

inline void Pasture3DData::set_control_auto(const Vector3 &p_global_position, const bool p_auto) {
	uint32_t control = control_or_default(p_global_position);
	set_control(p_global_position, (control & ~(0x1)) | enc_auto(p_auto));
}

inline bool Pasture3DData::get_control_auto(const Vector3 &p_global_position) const {
	uint32_t control = get_control(p_global_position);
	return control == UINT32_MAX ? false : is_auto(control);
}

inline void Pasture3DData::set_roughness(const Vector3 &p_global_position, const real_t p_roughness) {
	Color clr = get_pixel(TYPE_COLOR, p_global_position);
	clr.a = p_roughness;
	set_pixel(TYPE_COLOR, p_global_position, clr);
}

inline real_t Pasture3DData::get_roughness(const Vector3 &p_global_position) const {
	return get_pixel(TYPE_COLOR, p_global_position).a;
}

inline void Pasture3DData::update_master_height(const real_t p_height) {
	if (p_height < _master_height_range.x) {
		_master_height_range.x = p_height;
	} else if (p_height > _master_height_range.y) {
		_master_height_range.y = p_height;
	}
}

inline void Pasture3DData::update_master_heights(const Vector2 &p_low_high) {
	if (p_low_high.x < _master_height_range.x) {
		_master_height_range.x = p_low_high.x;
	}
	if (p_low_high.y > _master_height_range.y) {
		_master_height_range.y = p_low_high.y;
	}
}

#endif // PASTURE3D_DATA_CLASS_H

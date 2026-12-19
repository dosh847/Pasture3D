// Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.

#include <godot_cpp/classes/dir_access.hpp>
#include <godot_cpp/classes/editor_file_system.hpp>
#include <godot_cpp/classes/editor_interface.hpp>
#include <godot_cpp/classes/engine.hpp>
#include <godot_cpp/classes/file_access.hpp>
#include <godot_cpp/classes/resource_saver.hpp>

#include <vector>

#include <godot_cpp/classes/project_settings.hpp>
#include <godot_cpp/classes/resource_loader.hpp>

#include "logger.h"
#include "pasture_3d_data.h"
#include "pasture_3d_gpu_raster.h"

///////////////////////////
// Private Functions
///////////////////////////

void Pasture3DData::_clear() {
	LOG(INFO, "Clearing data");
	_region_map_dirty = true;
	_region_map.clear();
	_region_map.resize(get_region_map_size() * get_region_map_size());
	_regions.clear();
	for (int p = 0; p < POOL_MAX; p++) {
		SlotPool &pool = _pools[p];
		pool.locations.clear();
		pool.region_ids.clear();
		pool.slots.clear();
		for (int t = 0; t < TYPE_MAX; t++) {
			pool.maps[t].clear();
			pool.placeholders[t].unref();
			pool.gens[t].clear();
		}
	}
	_coarse_store_shift = 0;
	_generated_region_map.clear();
	_region_locations.clear();
	_region_index.instantiate();
	_region_generation.clear();
	_type_cache.clear();
	_fallback_standard.unref();
	_master_height_range = V2_ZERO;
	_layer_stack.unref();
	if (_gpu_raster) {
		memdelete(_gpu_raster);
		_gpu_raster = nullptr;
	}
}

// --- GPU rasteriser plumbing (PASTURE3D_BRUSH_GPU_RASTER_SPEC.md) ---

int Pasture3DData::_gpu_raster_threshold() const {
	// Below it the C++ path wins (no readback latency). 0 disables GPU, 1 forces GPU-always (A/B).
	ProjectSettings *ps = ProjectSettings::get_singleton();
	if (!ps) {
		return GPU_RASTER_THRESHOLD_DEFAULT;
	}
	return (int)ps->get_setting("pasture_3d/performance/gpu_raster_threshold", GPU_RASTER_THRESHOLD_DEFAULT);
}

Pasture3DGPURaster *Pasture3DData::_ensure_gpu_raster() {
	if (_gpu_raster_threshold() == 0) {
		return nullptr; // GPU globally disabled.
	}
	if (!_gpu_raster) {
		_gpu_raster = memnew(Pasture3DGPURaster);
	}
	return _gpu_raster;
}

bool Pasture3DData::gpu_raster_available() {
	Pasture3DGPURaster *gpu = _ensure_gpu_raster();
	return gpu && gpu->available();
}

bool Pasture3DData::gpu_raster_fits(int p_gw, int p_gh) {
	Pasture3DGPURaster *gpu = _ensure_gpu_raster();
	return gpu && gpu->fits_texture(p_gw, p_gh);
}

// Lerp that holds p_a at t == 0, so a NaN neighbour the weight never reaches cannot poison the result.
static inline real_t _lerp_hold(const real_t p_a, const real_t p_b, const real_t p_t) {
	return p_t == 0.f ? p_a : p_a + (p_b - p_a) * p_t;
}

// Builds a one-layer stack whose dense "Base" layer aliases the loaded region height maps, so an
// existing terrain opens as a single-layer stack with no pixel copy. Called when no layer files are
// present (phase 1 has no layer persistence yet, so this always runs after load). The stack is not
// yet read by the runtime/compositor, so this introduces no behaviour change.
void Pasture3DData::_synthesize_base_layer() {
	if (_region_size <= 0) {
		LOG(DEBUG, "No region size yet; skipping base layer synthesis");
		return;
	}
	_layer_stack.instantiate();
	_sync_region_map_sizes();
	Ref<Pasture3DLayer> base;
	base.instantiate();
	base->set_layer_name("Base");
	base->set_map_type(TYPE_HEIGHT);
	base->set_tile_size(_region_size); // Phase 1: one tile per region == the region image
	base->set_blend_mode(Pasture3DLayer::REPLACE);
	base->set_base(true);
	// Into the stack before its tiles: that is where it learns a coarse region's tile edge.
	_layer_stack->add_layer_ref(base);
	Array locations = _regions.keys();
	for (const Vector2i &region_loc : locations) {
		Pasture3DRegion *region = get_region_ptr(region_loc);
		if (region && region->get_height_map().is_valid()) {
			base->set_region_image(region_loc, region->get_height_map());
		}
	}
	base->set_modified(false);
	LOG(INFO, "Synthesized Base layer over ", locations.size(), " region(s)");
}

// The Base aliases the region maps when at least one of its tiles is the very same Ref<Image> as the
// region's height map. After un-aliasing none are, so this returns false and routing/live compositing
// is safe (PASTURE3D_LAYERS_GUIDE.md §5.1).
bool Pasture3DData::_is_base_aliased() const {
	if (_layer_stack.is_null()) {
		return false;
	}
	Pasture3DLayer *base = _layer_stack->get_layer_ptr(0);
	if (!base) {
		return false;
	}
	TypedArray<Vector2i> locations = base->get_region_locations();
	for (const Vector2i &loc : locations) {
		Pasture3DRegion *region = get_region_ptr(loc);
		Ref<Image> tile = base->get_tile(loc, V2I_ZERO);
		if (region && tile.is_valid() && tile == region->get_height_map()) {
			return true;
		}
	}
	return false;
}

void Pasture3DData::_unalias_base_layer() {
	if (_layer_stack.is_null()) {
		return;
	}
	Pasture3DLayer *base = _layer_stack->get_layer_ptr(0);
	if (!base) {
		return;
	}
	bool changed = false;
	TypedArray<Vector2i> locations = base->get_region_locations();
	for (const Vector2i &loc : locations) {
		Pasture3DRegion *region = get_region_ptr(loc);
		Ref<Image> tile = base->get_tile(loc, V2I_ZERO);
		if (region && tile.is_valid() && tile == region->get_height_map()) {
			// Deep copy so the Base source and the composite target are distinct buffers.
			Ref<Image> owned = Image::create_from_data(tile->get_width(), tile->get_height(), tile->has_mipmaps(), tile->get_format(), tile->get_data());
			base->set_region_image(loc, owned);
			changed = true;
		}
	}
	if (changed) {
		LOG(INFO, "Un-aliased Base layer; it now owns its source buffer");
	}
}

bool Pasture3DData::ensure_layer_stack() {
	if (_layer_stack.is_null()) {
		_synthesize_base_layer(); // Builds an empty Base when no regions exist yet; that's fine.
	}
	return _layer_stack.is_valid();
}

int Pasture3DData::layer_add(const String &p_name, const int p_blend_mode) {
	if (_layer_stack.is_null()) {
		_synthesize_base_layer(); // No stack yet (e.g. plain terrain not yet opened through a stack).
		if (_layer_stack.is_null()) {
			LOG(ERROR, "Cannot add a layer: no region data to anchor a Base layer");
			return -1;
		}
	}
	int idx = _layer_stack->add_layer(p_name, Pasture3DLayer::BlendMode(p_blend_mode));
	if (idx > 0) {
		// First non-Base layer: the Base must own its buffer so live re-compositing is correct.
		_unalias_base_layer();
	}
	if (idx >= 0) {
		emit_signal("layers_changed");
	}
	return idx;
}

// A HAND-AUTHORED layer of any map type. The typed twin of layer_add, and deliberately NOT
// create_owned_layer_typed: that one reserves the layer to a tool, which blocks sculpt strokes (§6) and
// hands the layer's contents to whatever bakes into it. This one leaves owner_id empty and reserved
// false, so the layer is the user's to paint. The two differ in exactly that, which is why they are two
// functions rather than one with a flag — a wrong flag here is a control layer the user can paint that a
// brush then clears on the next bake.
int Pasture3DData::layer_add_typed(const String &p_name, const int p_blend_mode, const int p_map_type) {
	if (p_map_type < 0 || p_map_type >= TYPE_MAX) {
		LOG(ERROR, "Invalid map type ", p_map_type, " for layer '", p_name, "'");
		return -1;
	}
	if (!ensure_layer_stack()) {
		LOG(ERROR, "Cannot add a layer: no region data to anchor a Base layer");
		return -1;
	}
	// Control/color overlays need a dense base of their type beneath them, or the composite has no
	// hand-authored source distinct from the region map it writes into. Same requirement, same call, as
	// create_owned_layer_typed — see §5.1.
	if (p_map_type == TYPE_CONTROL || p_map_type == TYPE_COLOR) {
		_ensure_typed_base((MapType)p_map_type);
	}
	int idx = _layer_stack->add_layer(p_name, Pasture3DLayer::BlendMode(p_blend_mode));
	if (idx < 0) {
		return -1;
	}
	if (Pasture3DLayer *layer = _layer_stack->get_layer_ptr(idx)) {
		layer->set_map_type((MapType)p_map_type); // Before any tiles: picks the tile format (RGF / RGBA8).
	}
	if (idx > 0) {
		_unalias_base_layer();
	}
	emit_signal("layers_changed");
	return idx;
}

int Pasture3DData::layer_duplicate(const int p_idx) {
	if (_layer_stack.is_null()) {
		return -1;
	}
	Pasture3DLayer *src = _layer_stack->get_layer_ptr(p_idx);
	if (!src) {
		LOG(ERROR, "Cannot duplicate layer ", p_idx, ": out of range");
		return -1;
	}
	Ref<Pasture3DLayer> copy = src->clone();
	copy->set_layer_name(src->get_layer_name() + " copy");
	copy->set_owner_id(String()); // A duplicate is hand-editable, never a tool-reserved layer.
	copy->set_reserved(false);
	int idx = _layer_stack->add_layer_ref(copy);
	_unalias_base_layer();
	recomposite_layer(idx);
	if (idx >= 0) {
		emit_signal("layers_changed");
	}
	return idx;
}

void Pasture3DData::layer_remove(const int p_idx) {
	if (_layer_stack.is_null() || p_idx == 0) {
		return; // The Base layer is protected.
	}
	Pasture3DLayer *layer = _layer_stack->get_layer_ptr(p_idx);
	TypedArray<Vector2i> locs = layer ? layer->get_region_locations() : TypedArray<Vector2i>();
	_layer_stack->remove_layer(p_idx);
	// Recomposite the regions the removed layer used to cover so they fall back to what is below.
	for (const Vector2i &loc : locs) {
		composite_region(loc, Rect2i(), false);
	}
	update_maps(TYPE_MAX, false, false); // The removed layer may be control/color, not just height.
	emit_signal("layers_changed");
}

void Pasture3DData::layer_move(const int p_from, const int p_to) {
	if (_layer_stack.is_null()) {
		return;
	}
	Pasture3DLayer *layer = _layer_stack->get_layer_ptr(p_from);
	TypedArray<Vector2i> locs = layer ? layer->get_region_locations() : TypedArray<Vector2i>();
	_layer_stack->move_layer(p_from, p_to);
	for (const Vector2i &loc : locs) {
		composite_region(loc, Rect2i(), false);
	}
	update_maps(TYPE_MAX, false, false);
	emit_signal("layers_changed");
}

void Pasture3DData::recomposite_layer(const int p_idx) {
	if (_layer_stack.is_null()) {
		return;
	}
	Pasture3DLayer *layer = _layer_stack->get_layer_ptr(p_idx);
	if (!layer) {
		return;
	}
	TypedArray<Vector2i> locations = layer->get_region_locations();
	for (const Vector2i &loc : locations) {
		composite_region(loc, Rect2i(), false);
	}
	update_maps(TYPE_MAX, false, false);
}

void Pasture3DData::refresh_base_alias() {
	// Only a single-layer (plain-terrain) Base is meant to alias the region maps; a multi-layer Base
	// owns its buffer and must not be disturbed by region swaps.
	if (_layer_stack.is_null() || _layer_stack->get_layer_count() != 1) {
		return;
	}
	Pasture3DLayer *base = _layer_stack->get_layer_ptr(0);
	if (!base) {
		return;
	}
	for (const Vector2i &loc : _regions.keys()) {
		Pasture3DRegion *region = get_region_ptr(loc);
		if (region && region->get_height_map().is_valid()) {
			base->set_region_image(loc, region->get_height_map());
		}
	}
	base->set_modified(false);
}

// Structured to work with do_for_regions. Should be renamed when copy_paste is expanded
void Pasture3DData::_copy_paste_dfr(const Pasture3DRegion *p_src_region, const Rect2i &p_src_rect, const Rect2i &p_dst_rect, const Pasture3DRegion *p_dst_region) {
	if (!p_src_region || !p_dst_region) {
		return;
	}
	TypedArray<Image> src_maps = p_src_region->get_maps();
	TypedArray<Image> dst_maps = p_dst_region->get_maps();
	for (int i = 0; i < dst_maps.size(); i++) {
		Image *img = cast_to<Image>(dst_maps[i]);
		if (img) {
			img->blit_rect(src_maps[i], p_src_rect, p_dst_rect.position);
		}
	}
	if (_terrain) { // Null on standalone data (unit tests).
		_terrain->get_instancer()->copy_paste_dfr(p_src_region, p_src_rect, p_dst_region);
	}
}

///////////////////////////
// Public Functions
///////////////////////////

void Pasture3DData::initialize(Pasture3D *p_terrain) {
	if (!p_terrain) {
		LOG(ERROR, "Initialization failed, p_terrain is null");
		return;
	}
	LOG(INFO, "Initializing data");
	bool prev_initialized = _terrain != nullptr;
	_terrain = p_terrain;
	_region_map.resize(get_region_map_size() * get_region_map_size());
	_vertex_spacing = _terrain->get_vertex_spacing();
	_base_height = _terrain->get_base_height(); // Before loading: regions written under another are moved to it
	if (!prev_initialized && !_terrain->get_data_directory().is_empty()) {
		load_directory(_terrain->get_data_directory());
	}
	_region_size = _terrain->get_region_size();
	_region_sizev = V2I(_region_size);

	// Register the two performance thresholds once so they are discoverable/tunable in Project Settings
	// (spec §5.1). Idempotent.
	//
	// The registered VALUE is the same constant the reader defaults to. It used to be 1048576 (1024^2)
	// while `_gpu_raster_threshold()` and both comments said ~256x256 — a 16x disagreement, so every
	// stamp between 256^2 and 1024^2 silently took the CPU path and the perf spec's crossover claim was
	// not what shipped. A registered default that differs from the code's own is a lie the UI tells.
	//
	// graph_gpu_threshold was read by pasture_3d_graph_gpu.cpp and registered NOWHERE, so it never
	// appeared in the Project Settings UI at all — and GraphGpuBenchGate tells the operator to set it
	// there. A setting the code reads must be a setting the user can see.
	ProjectSettings *ps = ProjectSettings::get_singleton();
	_register_threshold(ps, "pasture_3d/performance/gpu_raster_threshold", GPU_RASTER_THRESHOLD_DEFAULT);
	_register_threshold(ps, "pasture_3d/performance/graph_gpu_threshold", GRAPH_GPU_THRESHOLD_DEFAULT);
}

// One threshold setting: value, initial value and range hint, only if it is not already there.
void Pasture3DData::_register_threshold(ProjectSettings *p_ps, const String &p_name, const int p_default) {
	if (!p_ps || p_ps->has_setting(p_name)) {
		return;
	}
	p_ps->set_setting(p_name, p_default);
	p_ps->set_initial_value(p_name, p_default);
	Dictionary info;
	info["name"] = p_name;
	info["type"] = Variant::INT;
	info["hint"] = PROPERTY_HINT_RANGE;
	info["hint_string"] = "0,16777216,1";
	p_ps->add_property_info(info);
}

void Pasture3DData::set_region_locations(const TypedArray<Vector2i> &p_locations) {
	SET_IF_DIFF(_region_locations, p_locations);
	LOG(INFO, "Setting _region_locations with array sized: ", p_locations.size());
	_region_map_dirty = true;
	update_maps(TYPE_MAX, false, false); // only rebuild region map
}

// Returns an array of active regions, optionally a shallow or deep copy
TypedArray<Pasture3DRegion> Pasture3DData::get_regions_active(const bool p_copy, const bool p_deep) const {
	TypedArray<Pasture3DRegion> region_arr;
	for (const Vector2i &region_loc : _region_locations) {
		Ref<Pasture3DRegion> region = get_region(region_loc);
		if (region.is_valid()) {
			region_arr.push_back(p_copy ? region->duplicate_region(p_deep) : region);
		}
	}
	return region_arr;
}

// Calls the callback function for every region within the given (descaled) area
// The callable receives: source Pasture3DRegion, source Rect2i, dest Rect2i, (bindings)
// Used with change_region_size, dest Pasture3DRegion is bound as the 4th parameter
void Pasture3DData::do_for_regions(const Rect2i &p_area, const Callable &p_callback) {
	Rect2i location_bounds(V2I_DIVIDE_FLOOR(p_area.position, _region_size), V2I_DIVIDE_CEIL(p_area.size, _region_size));
	LOG(DEBUG, "Processing global area: ", p_area, " -> ", location_bounds);
	Point2i current_region_loc;
	for (int y = location_bounds.position.y; y < location_bounds.get_end().y; y++) {
		current_region_loc.y = y;
		for (int x = location_bounds.position.x; x < location_bounds.get_end().x; x++) {
			current_region_loc.x = x;
			const Pasture3DRegion *region = get_region_ptr(current_region_loc);
			if (region && !region->is_deleted()) {
				LOG(DEBUG, "Current region: ", current_region_loc);
				Rect2i region_area = p_area.intersection(Rect2i(current_region_loc * _region_size, _region_sizev));
				LOG(DEBUG, "Region bounds: ", Rect2i(current_region_loc * _region_size, _region_sizev));
				LOG(DEBUG, "Region area: ", region_area);
				Rect2i dst_coords(region_area.position - p_area.position, region_area.size);
				Rect2i src_coords(region_area.position - (region->get_location() * _region_sizev), dst_coords.size);
				LOG(DEBUG, "src map coords: ", src_coords);
				LOG(DEBUG, "dst map coords: ", dst_coords);
				p_callback.call(region, src_coords, dst_coords);
			}
		}
	}
}

void Pasture3DData::change_region_size(int p_new_size) {
	LOG(INFO, "Changing region size from: ", _region_size, " to ", p_new_size);
	if (!is_valid_region_size(p_new_size)) {
		LOG(ERROR, "Invalid region size: ", p_new_size, ". Must be power of 2, 64-2048");
		return;
	}
	for (const Vector2i &loc : _regions.keys()) {
		const Pasture3DRegion *region = get_region_ptr(loc);
		if (region && !region->is_deleted() && region->is_coarse()) {
			LOG(ERROR, "Region ", loc, " is coarse; set every region Standard before changing region size");
			return;
		}
	}
	if (p_new_size == _region_size) {
		return;
	}
	const int old_size = _region_size;

	// Snapshot each layer's tiles, then empty the layers and pre-size their tile grids for the new
	// region size. Base layers must match the new size exactly, or _adopt_region_into_bases silently
	// skips every re-added region and the stack never covers the terrain again (the "layer system
	// breaks after changing region size" bug). The snapshot (outer + inner dictionaries duplicated,
	// images shared) is re-mapped onto the new grid by _migrate_layers_region_size below.
	TypedArray<Dictionary> old_layer_tiles;
	PackedInt32Array old_layer_tile_sizes;
	if (_layer_stack.is_valid()) {
		for (int i = 0; i < _layer_stack->get_layer_count(); i++) {
			Pasture3DLayer *layer = _layer_stack->get_layer_ptr(i);
			old_layer_tiles.push_back(layer ? layer->get_tiles().duplicate(true) : Dictionary());
			old_layer_tile_sizes.push_back(layer ? layer->get_tile_size() : 0);
			if (layer) {
				layer->set_tiles(Dictionary());
				// Overlays keep their sub-tiling but can never exceed the region size.
				layer->set_tile_size(layer->is_base() ? p_new_size : MIN(layer->get_tile_size(), p_new_size));
			}
		}
	}

	// Get current region corners expressed in new region_size coordinates
	Dictionary new_region_locations;
	Array region_locations = _regions.keys();
	for (const Vector2i &region_loc : region_locations) {
		const Pasture3DRegion *region = get_region_ptr(region_loc);
		if (region && !region->is_deleted()) {
			Vector2i region_position = region->get_location() * _region_size;
			Rect2i location_bounds(V2I_DIVIDE_FLOOR(region_position, p_new_size), V2I_DIVIDE_CEIL(_region_sizev, p_new_size));
			for (int y = location_bounds.position.y; y < location_bounds.get_end().y; y++) {
				for (int x = location_bounds.position.x; x < location_bounds.get_end().x; x++) {
					new_region_locations[Vector2i(x, y)] = 1;
				}
			}
		}
	}

	// Make new regions to receive copied data
	TypedArray<Pasture3DRegion> new_regions;
	Array new_locations = new_region_locations.keys();
	for (const Vector2i &region_loc : new_locations) {
		Ref<Pasture3DRegion> new_region;
		new_region.instantiate();
		new_region->set_location(region_loc);
		new_region->set_region_size(p_new_size);
		new_region->set_vertex_spacing(_vertex_spacing);
		new_region->set_modified(true);
		new_region->sanitize_maps();

		// Copy current data from current into new region, up to new region size
		Rect2i area;
		area.position = region_loc * p_new_size;
		area.size = V2I(p_new_size);
		do_for_regions(area, callable_mp(this, &Pasture3DData::_copy_paste_dfr).bind(new_region.ptr()));
		new_regions.push_back(new_region);
	}

	// Remove old data
	if (_terrain) {
		_terrain->get_instancer()->destroy();
	}
	TypedArray<Pasture3DRegion> old_regions = get_regions_active();
	for (const Ref<Pasture3DRegion> &region : old_regions) {
		remove_region(region, false);
	}

	// Change region size
	if (_terrain) {
		_terrain->set_region_size((Pasture3D::RegionSize)p_new_size); // Also writes our _region_size.
	} else {
		_region_size = p_new_size; // Standalone data (unit tests): no node to route through.
		_region_sizev = V2I(p_new_size);
	}

	// Add new regions and rebuild. Base adoption inside add_region re-seeds every base layer from the
	// new region maps (alias for a single-layer height Base, owned copies otherwise).
	for (const Ref<Pasture3DRegion> &region : new_regions) {
		add_region(region, false);
	}

	// Restore the layer stack's pixel data onto the new grid (see _migrate_layers_region_size).
	_migrate_layers_region_size(old_size, p_new_size, old_layer_tiles, old_layer_tile_sizes);

	calc_height_range(true);
	if (_terrain) {
		update_maps(TYPE_MAX, true, true);
		_terrain->get_instancer()->update_mmis(-1, V2I_MAX, true);
	}
}

void Pasture3DData::set_region_modified(const Vector2i &p_region_loc, const bool p_modified) {
	Pasture3DRegion *region = get_region_ptr(p_region_loc);
	if (!region) {
		LOG(ERROR, "Region not found at: ", p_region_loc);
		return;
	}
	return region->set_modified(p_modified);
}

bool Pasture3DData::is_region_modified(const Vector2i &p_region_loc) const {
	Pasture3DRegion *region = get_region_ptr(p_region_loc);
	if (!region) {
		LOG(ERROR, "Region not found at: ", p_region_loc);
		return false;
	}
	return region->is_modified();
}

void Pasture3DData::set_region_deleted(const Vector2i &p_region_loc, const bool p_deleted) {
	Pasture3DRegion *region = get_region_ptr(p_region_loc);
	if (!region) {
		LOG(ERROR, "Region not found at: ", p_region_loc);
		return;
	}
	return region->set_deleted(p_deleted);
}

bool Pasture3DData::is_region_deleted(const Vector2i &p_region_loc) const {
	const Pasture3DRegion *region = get_region_ptr(p_region_loc);
	if (!region) {
		LOG(ERROR, "Region not found at: ", p_region_loc);
		return true;
	}
	return region->is_deleted();
}

Ref<Pasture3DRegion> Pasture3DData::add_region_blankp(const Vector3 &p_global_position, const bool p_update) {
	return add_region_blank(get_region_location(p_global_position));
}

Ref<Pasture3DRegion> Pasture3DData::add_region_blank(const Vector2i &p_region_loc, const bool p_update) {
	Ref<Pasture3DRegion> region;
	region.instantiate();
	region->set_location(p_region_loc);
	region->set_region_size(_region_size);
	region->set_vertex_spacing(_vertex_spacing);
	if (_base_height != 0.f) {
		region->sanitize_maps();
		region->get_height_map()->fill(Color(_base_height, 0.f, 0.f, 1.f));
	}
	if (add_region(region, p_update) == OK) {
		region->set_modified(true);
		return region;
	}
	return Ref<Pasture3DRegion>();
}

/** Adds a Pasture3DRegion to the terrain
 * Marks region as modified
 *	p_update - rebuild the maps if true. Set to false if bulk adding many regions.
 */
Error Pasture3DData::add_region(const Ref<Pasture3DRegion> &p_region, const bool p_update) {
	if (p_region.is_null()) {
		LOG(ERROR, "Provided region is null. Returning");
		return FAILED;
	}
	Vector2i region_loc = p_region->get_location();
	LOG(INFO, "Adding region at location ", region_loc, ", update maps: ", p_update ? "yes" : "no");

	// Check bounds and slow report errors
	if (get_region_map_index(region_loc) < 0) {
		LOG(ERROR, "Location ", region_loc, " out of bounds. Max: ",
				-get_region_map_size() / 2, " to ", get_region_map_size() / 2 - 1);
		return FAILED;
	}
	p_region->sanitize_maps();
	p_region->set_deleted(false);
	if (!_region_locations.has(region_loc)) {
		_region_locations.push_back(region_loc);
	} else {
		LOG(INFO, "Overwriting ", (_regions.has(region_loc)) ? "deleted" : "existing", " region at ", region_loc);
	}
	_regions[region_loc] = p_region;
	// If a layer stack already exists (editing, not the initial load — the stack is built after the load
	// loop), make every base layer (height + any control/color base) cover this newly added region so
	// compositing/routing include it. A single-layer height Base aliases the region map; others own a copy.
	if (_layer_stack.is_valid()) {
		_adopt_region_into_bases(p_region.ptr());
	}
	_region_map_dirty = true;
	LOG(DEBUG, "Storing region ", region_loc, " version ", vformat("%.3f", p_region->get_version()), " id: ", _region_locations.size());
	if (p_update) {
		update_maps(TYPE_MAX, false, false); // The new region takes one slot; nothing else re-uploads
		_terrain->get_instancer()->update_mmis(-1, V2I_MAX, true);
	}
	return OK;
}

void Pasture3DData::remove_regionp(const Vector3 &p_global_position, const bool p_update) {
	Ref<Pasture3DRegion> region = get_region(get_region_location(p_global_position));
	remove_region(region, p_update);
}

void Pasture3DData::remove_regionl(const Vector2i &p_region_loc, const bool p_update) {
	Ref<Pasture3DRegion> region = get_region(p_region_loc);
	remove_region(region, p_update);
}

// Remove region marks the region for deletion, and removes it from the active arrays indexed by ID
// It remains stored in _regions and the file remains on disk until saved, when both are removed
void Pasture3DData::remove_region(const Ref<Pasture3DRegion> &p_region, const bool p_update) {
	if (p_region.is_null()) {
		LOG(ERROR, "Region not found or is null. Returning");
		return;
	}

	Vector2i region_loc = p_region->get_location();
	int region_id = _region_locations.find(region_loc);
	LOG(INFO, "Marking region ", region_loc, " for deletion. update_maps: ", p_update ? "yes" : "no");
	if (region_id < 0) {
		LOG(ERROR, "Region ", region_loc, " not found in region_locations. Returning");
		return;
	}
	p_region->set_deleted(true);
	_region_locations.remove_at(region_id);
	_region_map_dirty = true;
	LOG(DEBUG, "Removing from region_locations, new size: ", _region_locations.size());
	if (p_update) {
		LOG(DEBUG, "Updating generated maps");
		update_maps(TYPE_MAX, false, false); // Frees the slot
		_terrain->get_instancer()->update_mmis(-1, V2I_MAX, true);
	}
}

void Pasture3DData::save_directory(const String &p_dir) {
	LOG(INFO, "Saving data files to ", p_dir);
	Array locations = _regions.keys();
	for (const Vector2i &region_loc : locations) {
		save_region(region_loc, p_dir, _terrain->get_save_16_bit());
	}
	// Persist the editor-side layer stack as pasture3d_layers*.res. The runtime region files written
	// above are the authoritative composited data and are not touched by this (see §7.2).
	save_layers(p_dir);
	// After save_layers: a region's index entry records the stack signature it was written under.
	for (const Vector2i &region_loc : _regions.keys()) {
		_index_region(region_loc);
	}
	_save_region_index(p_dir);
	if (IS_EDITOR && !EditorInterface::get_singleton()->get_resource_filesystem()->is_scanning()) {
		EditorInterface::get_singleton()->get_resource_filesystem()->scan();
	}
}

// You may need to do a file system scan to update FileSystem panel
void Pasture3DData::save_region(const Vector2i &p_region_loc, const String &p_dir, const bool p_16_bit) {
	Ref<Pasture3DRegion> region = get_region(p_region_loc);
	if (region.is_null()) {
		LOG(ERROR, "No region found at: ", p_region_loc);
		return;
	}
	String fname = Util::location_to_filename(p_region_loc);
	String path = p_dir + String("/") + fname;
	// If region marked for deletion, remove from disk and from _regions, but don't free in case stored in undo
	if (region->is_deleted()) {
		LOG(DEBUG, "Removing ", p_region_loc, " from _regions");
		_regions.erase(p_region_loc);
		_region_index->erase_entry(p_region_loc);
		LOG(DEBUG, "File to be deleted: ", path);
		if (!FileAccess::file_exists(path)) {
			LOG(INFO, "File to delete ", path, " doesn't exist. (Maybe from add, undo, save)");
			return;
		}
		Ref<DirAccess> da = DirAccess::open(p_dir);
		if (da.is_null()) {
			LOG(ERROR, "Cannot open directory for writing: ", p_dir, " error: ", DirAccess::get_open_error());
			return;
		}
		Error err = da->remove(fname);
		if (err != OK) {
			LOG(ERROR, "Could not remove file: ", fname, ", error code: ", err);
		}
		LOG(INFO, "File ", path, " deleted");
		// Its layer slice goes too. save_layers only visits regions still in _regions, so the slice used
		// to outlive the region, and a region later created at the same location loaded the dead one's
		// layer pixels.
		const String slice_fname = Util::location_to_layer_filename(p_region_loc);
		if (da->file_exists(slice_fname)) {
			da->remove(slice_fname);
		}
		return;
	}
	Error err = region->save(path, p_16_bit);
	if (!(err == OK || err == ERR_SKIP)) {
		LOG(ERROR, "Could not save file: ", path, ", error: ", UtilityFunctions::error_string(err), " (", err, ")");
	}
	// After a successful save under the new name, remove any legacy terrain3d_<loc>.res for this
	// location so a migrated region isn't loaded twice on the next open.
	if (err == OK) {
		String legacy_fname = fname.replace("pasture3d", "terrain3d");
		if (legacy_fname != fname) {
			Ref<DirAccess> da = DirAccess::open(p_dir);
			if (da.is_valid() && da->file_exists(legacy_fname)) {
				da->remove(legacy_fname);
				LOG(INFO, "Removed legacy region file ", legacy_fname);
			}
		}
	}
}

// Persists the editor-side layer stack alongside the runtime region files WITHOUT touching the
// pasture3d_<loc>.res data (PASTURE3D_LAYERS_GUIDE.md §7). Writes a metadata-only manifest
// (pasture3d_layers.res) plus one per-region pixel slice (pasture3d_layers_<loc>.res) holding the
// sparse tiles of the non-Base layers that fall in each region. The Base layer's pixels ARE the
// region height maps, so they are never serialized here — only re-aliased on load (see §5.1's
// aliasing caveat). A stack with just the Base layer (a plain terrain) writes nothing and removes
// any stale layer files so the feature adds zero footprint when unused.
void Pasture3DData::save_layers(const String &p_dir) {
	Ref<DirAccess> da = DirAccess::open(p_dir);
	if (da.is_null()) {
		LOG(ERROR, "Cannot open directory for writing layers: ", p_dir, " error: ", DirAccess::get_open_error());
		return;
	}

	// No stack, or only the Base layer => nothing worth persisting. Remove any stale files so a
	// terrain that lost its extra layers doesn't reload them on the next open.
	if (_layer_stack.is_null() || _layer_stack->get_layer_count() <= 1) {
		if (da->file_exists(Util::LAYER_MANIFEST_FILENAME)) {
			da->remove(Util::LAYER_MANIFEST_FILENAME);
		}
		for (const Vector2i &region_loc : _regions.keys()) {
			String slice_fname = Util::location_to_layer_filename(region_loc);
			if (da->file_exists(slice_fname)) {
				da->remove(slice_fname);
			}
		}
		return;
	}

	const int layer_count = _layer_stack->get_layer_count();
	_save_layer_manifest(p_dir);

	// While the Base still aliases the region maps its pixels ARE the runtime data, so they are never
	// serialized (re-aliased on load). Once un-aliased (the moment a real layer exists) the Base owns
	// true base heights that the flattened region map no longer holds, so those must be persisted too
	// — otherwise live re-compositing after load would read the flattened map as the base (§5.1).
	const bool base_aliased = _is_base_aliased();
	for (const Vector2i &region_loc : _regions.keys()) {
		_save_layer_slice(p_dir, region_loc, base_aliased);
	}
	LOG(INFO, "Saved layer stack (", layer_count, " layers) to ", p_dir);
}

// Manifest: a metadata-only copy of the stack. Each layer is cloned with its tiles dropped so the file
// stays small and never carries the aliased Base pixels. The clone keeps the layer's uid, which is what
// a slice written now, or written by an unload an hour ago, matches its layers against.
void Pasture3DData::_save_layer_manifest(const String &p_dir) {
	if (_layer_stack.is_null()) {
		return;
	}
	const int layer_count = _layer_stack->get_layer_count();
	// The content first: the manifest is every layer's metadata and the stack version, all plain values, so
	// their hash says whether the file this data wrote last is still what it would write now.
	Array content;
	content.push_back(_layer_stack->get_version());
	for (int i = 0; i < layer_count; i++) {
		Pasture3DLayer *layer = _layer_stack->get_layer_ptr(i);
		Dictionary d;
		if (layer) {
			layer->ensure_layer_uid();
			d = layer->get_data();
			d.erase("tiles"); // Metadata only.
		}
		content.push_back(d);
	}
	const int64_t hash = int64_t(Variant(content).hash());
	const String manifest_path = p_dir + String("/") + Util::LAYER_MANIFEST_FILENAME;
	if (hash == _manifest_hash && manifest_path == _manifest_path && FileAccess::file_exists(manifest_path) &&
			FileAccess::get_modified_time(manifest_path) == _manifest_mtime) {
		_stat_manifest_skips++;
		return;
	}
	Ref<Pasture3DLayerStack> manifest;
	manifest.instantiate();
	manifest->set_scene_unique_id("stack"); // deterministic bytes, as in _save_layer_slice
	manifest->set_version(_layer_stack->get_version());
	TypedArray<Pasture3DLayer> meta_layers;
	for (int i = 0; i < layer_count; i++) {
		Ref<Pasture3DLayer> meta;
		meta.instantiate();
		meta->set_scene_unique_id("layer_" + itos(i)); // deterministic bytes, as in _save_layer_slice
		if (_layer_stack->get_layer_ptr(i)) {
			meta->set_data(content[i + 1]);
		}
		meta_layers.push_back(meta);
	}
	manifest->set_layers(meta_layers);
	_manifest_hash = 0; // A failed write leaves nothing trusted
	Error err = ResourceSaver::get_singleton()->save(manifest, manifest_path, ResourceSaver::FLAG_COMPRESS);
	_stat_manifest_writes++;
	if (err != OK) {
		LOG(ERROR, "Could not save layer manifest: ", manifest_path, ", error: ", err);
		return;
	}
	manifest->take_over_path(manifest_path);
	_manifest_hash = hash;
	_manifest_path = manifest_path;
	_manifest_mtime = FileAccess::get_modified_time(manifest_path);
}

// Per-region slice: an index-aligned stack whose layer i carries only this region's tiles for stack layer
// i, stamped with that layer's uid. Index-aligned so a build that predates uids still reads it; the uid is
// what a reload trusts, because the stack may have been reordered or lost layers while this region was
// unloaded. A region with no tiles to save gets no slice, and a stale one is removed.
void Pasture3DData::_save_layer_slice(const String &p_dir, const Vector2i &p_region_loc, const bool p_base_aliased) {
	Ref<DirAccess> da = DirAccess::open(p_dir);
	if (da.is_null() || _layer_stack.is_null()) {
		return;
	}
	const int layer_count = _layer_stack->get_layer_count();
	const String slice_fname = Util::location_to_layer_filename(p_region_loc);
	const String slice_path = p_dir + String("/") + slice_fname;
	bool has_pixels = false;
	Ref<Pasture3DLayerStack> slice;
	slice.instantiate();
	slice->set_scene_unique_id("stack"); // see the layer ids below
	slice->set_version(_layer_stack->get_version());
	TypedArray<Pasture3DLayer> slice_layers;
	for (int i = 0; i < layer_count; i++) {
		Ref<Pasture3DLayer> slice_layer;
		slice_layer.instantiate();
		Pasture3DLayer *layer = _layer_stack->get_layer_ptr(i);
		// A deterministic sub-resource id. Left empty, the binary saver draws a random one for every save,
		// so re-saving an unchanged slice (every unload does) rewrites the file with different bytes, and
		// a region nothing touched stops being byte-identical on disk (streaming spec §F).
		slice_layer->set_scene_unique_id("layer_" + itos(i));
		if (layer) {
			slice_layer->set_layer_uid(layer->ensure_layer_uid());
		}
		if (i > 0 || !p_base_aliased) { // Serialize upper layers always; Base only once un-aliased.
			if (layer && layer->has_region(p_region_loc)) {
				Dictionary tiles;
				tiles[p_region_loc] = layer->get_tiles()[p_region_loc];
				slice_layer->set_tiles(tiles);
				has_pixels = true;
			}
		}
		slice_layers.push_back(slice_layer);
	}
	if (!has_pixels) {
		if (da->file_exists(slice_fname)) {
			da->remove(slice_fname);
		}
		return;
	}
	slice->set_layers(slice_layers);
	Error serr = ResourceSaver::get_singleton()->save(slice, slice_path, ResourceSaver::FLAG_COMPRESS);
	if (serr != OK) {
		LOG(ERROR, "Could not save layer slice: ", slice_path, ", error: ", serr);
	} else {
		slice->take_over_path(slice_path);
	}
}

// Loads a previously saved layer stack (manifest + per-region slices) into _layer_stack and re-aliases
// the Base layer onto the freshly loaded region height maps (PASTURE3D_LAYERS_GUIDE.md §7.3). The
// region images are already the composited runtime data, so this does NOT re-composite: under the
// current Base-aliasing scheme a second pass would double-apply ADD/MAX/MIN deltas (see §5.1).
// Returns true if a manifest was found and loaded; false (no-op) otherwise so the caller can fall
// back to _synthesize_base_layer for plain terrains.
bool Pasture3DData::load_layers(const String &p_dir) {
	const String manifest_path = p_dir + String("/") + Util::LAYER_MANIFEST_FILENAME;
	if (!FileAccess::file_exists(manifest_path)) {
		return false;
	}
	Ref<Pasture3DLayerStack> manifest = ResourceLoader::get_singleton()->load(manifest_path, "Pasture3DLayerStack", ResourceLoader::CACHE_MODE_IGNORE);
	if (manifest.is_null()) {
		LOG(ERROR, "Cannot load layer manifest at ", manifest_path);
		return false;
	}
	const int layer_count = manifest->get_layer_count();
	if (layer_count <= 0) {
		LOG(ERROR, "Layer manifest ", manifest_path, " has no layers; falling back to Base synthesis");
		return false;
	}

	// Layers from a manifest written before uids existed get one now; their slices carry none and are
	// matched by index, which is still right because nothing could reorder a stack behind a slice then.
	for (int i = 0; i < layer_count; i++) {
		Pasture3DLayer *layer = manifest->get_layer_ptr(i);
		if (layer) {
			layer->ensure_layer_uid();
		}
	}
	_layer_stack = manifest;
	_sync_region_map_sizes();

	// Merge each region's saved pixel slice back into the matching layers.
	for (const Vector2i &region_loc : _regions.keys()) {
		_merge_layer_slice(p_dir, region_loc);
	}

	// Re-alias the Base layer (index 0) onto the loaded region maps ONLY for regions whose own base
	// pixels were not persisted (plain/legacy terrains). Regions that loaded their own un-aliased base
	// heights keep them — the flattened region map is the runtime data, the base buffer is the source.
	Pasture3DLayer *base = manifest->get_layer_ptr(0);
	if (base) {
		base->set_base(true); // Normalize pre-Phase-7 manifests whose Base predates the is_base flag.
		for (const Vector2i &region_loc : _regions.keys()) {
			if (base->has_region(region_loc)) {
				continue; // Loaded its own (un-aliased) base heights.
			}
			Pasture3DRegion *region = get_region_ptr(region_loc);
			if (region && region->get_height_map().is_valid()) {
				base->set_region_image(region_loc, region->get_height_map());
			}
		}
		base->set_modified(false);
	}
	for (const Vector2i &region_loc : _regions.keys()) {

		Pasture3DRegion *region = get_region_ptr(region_loc);
		if (region && !region->is_deleted()) {
			_adopt_region_into_bases(region);
		}
	}
	LOG(INFO, "Loaded layer stack (", layer_count, " layers) from ", p_dir);
	return true;

}

void Pasture3DData::load_directory(const String &p_dir) {
	if (p_dir.is_empty()) {
		LOG(ERROR, "Specified directory name is blank");
		return;
	}

	LOG(INFO, "Loading region files from ", p_dir);
	PackedStringArray files = Util::get_files(p_dir, "pasture3d*.res");
	// Also load legacy Terrain3D region files so pre-rebrand maps still open. They are migrated to
	// Pasture3DRegion in memory and rewritten as pasture3d_*.res on the next save (old file removed).
	files.append_array(Util::get_files(p_dir, "terrain3d*.res"));
	if (files.size() == 0) {
		LOG(INFO, "No Pasture3D region files found in: ", p_dir);
		return;
	}

	_clear();
	// A game with a Pasture3DStreamer starts with no region in memory: the index says what exists, and the
	// streamer loads what its sources are near (Pasture3D::starts_index_only).
	const bool index_only = _terrain && _terrain->starts_index_only();
	// The editor reopens with the regions that were loaded when the index was last written: an entry
	// recorded unloaded stays on disk. The index is read BEFORE the files for that, and an entry without the
	// flag (an index from an older build) reads as loaded, which is what every region used to be.
	_load_region_index(p_dir);
	const bool restore_unloaded = !index_only && _terrain && _terrain->restores_region_state();
	TypedArray<Vector2i> on_disk;
	for (const String &fname : files) {
		// Skip layer manifest/slice files (pasture3d_layers*.res); they are handled by load_layers,
		// not parsed as regions. The "pasture3d*.res" glob above otherwise sweeps them up.
		if (fname.begins_with(Util::LAYER_FILE_PREFIX) || fname == Util::REGION_INDEX_FILENAME) {
			continue;
		}
		String path = p_dir + String("/") + fname;
		LOG(DEBUG, "Loading region from ", path);
		Vector2i loc = Util::filename_to_location(fname);
		if (loc.x == INT32_MAX) {
			LOG(ERROR, "Cannot get region location from file name: ", fname);
			continue;
		}
		// pasture3d files are scanned first; skip a legacy file for an already-loaded location.
		if (_regions.has(loc)) {
			LOG(DEBUG, "Region ", loc, " already loaded; skipping legacy file ", fname);
			continue;
		}
		const bool legacy = fname.begins_with("terrain3d");
		on_disk.push_back(loc);
		if (index_only) {
			continue;
		}
		if (restore_unloaded && !bool(_region_index->get_entry(loc).get("loaded", true))) {
			LOG(INFO, "Region ", loc, " was unloaded when the index was written; leaving it on disk");
			continue;
		}
		Ref<Pasture3DRegion> region = ResourceLoader::get_singleton()->load(path, "Pasture3DRegion", ResourceLoader::CACHE_MODE_IGNORE);
		if (region.is_null()) {
			LOG(ERROR, "Cannot load region at ", path);
			continue;
		}
		if (legacy) {
			// Re-class the legacy Terrain3DRegion as a real Pasture3DRegion and mark it modified so
			// the next save writes pasture3d_<loc>.res and removes the old terrain3d_<loc>.res.
			Ref<Pasture3DRegion> migrated;
			migrated.instantiate();
			migrated->set_data(region->get_data());
			region = migrated;
			region->set_modified(true);
		}
		LOG(INFO, "Loaded region: ", loc, " size: ", region->get_region_size());
		if (_regions.is_empty()) {
			_terrain->set_region_size((Pasture3D::RegionSize)region->get_region_size());
		} else {
			if (_terrain->get_region_size() != (Pasture3D::RegionSize)region->get_region_size()) {
				LOG(ERROR, "Region size mismatch. First loaded: ", _terrain->get_region_size(), " next: ",
						region->get_region_size(), " in file: ", path);
				return;
			}
		}
		if (!legacy) {
			region->take_over_path(path);
		}
		region->set_location(loc);
		region->set_version(CURRENT_DATA_VERSION); // Sends upgrade warning if old version
		add_region(region, false);
	}
	update_maps(TYPE_MAX, true, false);
	// If a saved layer stack exists, load it and re-alias the Base onto the loaded region maps.
	// Otherwise every terrain opens as a single-layer stack whose Base aliases those region maps.
	if (!load_layers(p_dir)) {
		_synthesize_base_layer();
	}
	// The index (read above) says, per region, which stack its file was composited under. A region unloaded
	// while the stack changed (a layer removed, reordered, re-weighted) was saved before the change and the
	// manifest after it, so its file is stale against the stack that just loaded. Rebuild those composites now.
	// A file the index does not name (no index file yet, or written by an older build) is still a region. With
	// everything loaded _index_region below fills it in; index-only, it gets a bare entry, which reads as a
	// Standard region of unknown height.
	for (const Vector2i &loc : on_disk) {
		if (!_region_index->has_entry(loc)) {
			_region_index->set_entry(loc, Dictionary());
		}
	}
	if (_regions.is_empty() && !on_disk.is_empty()) {
		// No region is loaded to say how big regions are (index only, or an editor that left every one unloaded). The index says; an older index does not, and then
		// one region file is read for it and let go.
		int size = _region_index->get_region_size();
		if (size <= 0) {
			bool legacy = false;
			const String path = region_file_path(p_dir, on_disk[0], &legacy);
			Ref<Pasture3DRegion> first = path.is_empty() ? Ref<Pasture3DRegion>() :
					Ref<Pasture3DRegion>(ResourceLoader::get_singleton()->load(path, "", ResourceLoader::CACHE_MODE_IGNORE));
			size = first.is_valid() ? first->get_region_size() : 0;
		}
		if (size > 0) {
			_terrain->set_region_size((Pasture3D::RegionSize)size);
		}
	}
	bool recomposited = false;
	for (const Vector2i &region_loc : _regions.keys()) {
		recomposited = _rebase_if_stale(region_loc) || recomposited;
		recomposited = _recomposite_if_stale(region_loc) || recomposited;
		_index_region(region_loc);
	}
	if (recomposited) {
		update_maps(TYPE_MAX, false, false);
	}
}

String Pasture3DData::region_file_path(const String &p_dir, const Vector2i &p_region_loc, bool *r_legacy) {
	const String fname = Util::location_to_filename(p_region_loc);
	String path = p_dir + String("/") + fname;
	bool legacy = false;
	if (!FileAccess::file_exists(path)) {
		// Fall back to a legacy Terrain3D region file for this location.
		path = p_dir + String("/") + fname.replace("pasture3d", "terrain3d");
		legacy = true;
		if (!FileAccess::file_exists(path)) {
			path = String();
			legacy = false;
		}
	}
	if (r_legacy) {
		*r_legacy = legacy;
	}
	return path;
}

//TODO have load_directory call load_region, or make a load_file that loads a specific path
// Loads one region from disk into memory (PASTURE3D_REGION_STREAMING_AND_TYPES_SPEC.md phase 0). Its layer
// slice is merged BEFORE add_region so a base that persisted its own pixels wins over base adoption, which
// only fills a base that has nothing for this location.
Error Pasture3DData::load_region(const Vector2i &p_region_loc, const String &p_dir, const bool p_update) {
	LOG(INFO, "Loading region from location ", p_region_loc);
	if (_regions.has(p_region_loc)) {
		Pasture3DRegion *existing = get_region_ptr(p_region_loc);
		if (existing && existing->is_deleted()) {
			// Deleted but not yet saved: reading the file back would silently undo the delete.
			LOG(ERROR, "Region ", p_region_loc, " is marked for deletion; save or undo before loading it");
			return ERR_BUSY;
		}
		LOG(DEBUG, "Region ", p_region_loc, " is already loaded");
		return OK;
	}
	bool legacy = false;
	const String path = region_file_path(p_dir, p_region_loc, &legacy);
	if (path.is_empty()) {
		LOG(ERROR, "No region file for ", p_region_loc, " in ", p_dir);
		return ERR_FILE_NOT_FOUND;
	}
	Ref<Pasture3DRegion> region = ResourceLoader::get_singleton()->load(path, "Pasture3DRegion", ResourceLoader::CACHE_MODE_IGNORE);
	Ref<Pasture3DLayerStack> slice;
	const String slice_path = p_dir + String("/") + Util::location_to_layer_filename(p_region_loc);
	if (_layer_stack.is_valid() && FileAccess::file_exists(slice_path)) {
		slice = ResourceLoader::get_singleton()->load(slice_path, "Pasture3DLayerStack", ResourceLoader::CACHE_MODE_IGNORE);
		if (slice.is_null()) {
			LOG(ERROR, "Cannot load layer slice at ", slice_path);
		}
	}
	return adopt_region(p_region_loc, region, path, legacy, slice, p_update);
}

// The main-thread half of a load: everything after the file reads. load_region calls it with what it just
// read; Pasture3DStreamer calls it with what a worker thread read (ResourceLoader::load_threaded_request).
// p_path is the file the region came from, p_slice its layer slice or null.
Error Pasture3DData::adopt_region(const Vector2i &p_region_loc, const Ref<Pasture3DRegion> &p_region, const String &p_path,
		const bool p_legacy, const Ref<Pasture3DLayerStack> &p_slice, const bool p_update) {
	if (_regions.has(p_region_loc)) {
		Pasture3DRegion *existing = get_region_ptr(p_region_loc);
		if (existing && existing->is_deleted()) {
			LOG(ERROR, "Region ", p_region_loc, " is marked for deletion; save or undo before loading it");
			return ERR_BUSY;
		}
		return OK;
	}
	Ref<Pasture3DRegion> region = p_region;
	const bool legacy = p_legacy;
	const String &path = p_path;
	if (region.is_null()) {
		LOG(ERROR, "Cannot load region at ", path);
		return ERR_FILE_CORRUPT;
	}
	if (legacy) {
		// Re-class to Pasture3DRegion and mark modified so the next save migrates the file name.
		Ref<Pasture3DRegion> migrated;
		migrated.instantiate();
		migrated->set_data(region->get_data());
		region = migrated;
		region->set_modified(true);
	}
	if (_regions.is_empty() && _terrain) {
		_terrain->set_region_size((Pasture3D::RegionSize)region->get_region_size());
	} else if (_region_size > 0 && _region_size != region->get_region_size()) {
		LOG(ERROR, "Region size mismatch. Terrain: ", _region_size, " region: ",
				region->get_region_size(), " in file: ", path);
		return ERR_INVALID_DATA;
	}
	if (!legacy) {
		region->take_over_path(path);
		// Deserialisation runs the map and range setters, which flag the region modified. It is exactly its
		// file right now, and the index and unload both read modified as "memory is ahead of the file".
		region->set_modified(false);
	}
	region->set_location(p_region_loc);
	region->set_version(CURRENT_DATA_VERSION); // Sends upgrade warning if old version

	// Anything a layer still holds for this location is a leftover (an undo restored tiles for a region that
	// was unloaded at the time); the slice on disk is what the region left with.
	_evict_region_tiles(p_region_loc);
	_merge_layer_slice_from(p_slice, p_region_loc);
	Error err = add_region(region, false);
	if (err != OK) {
		_evict_region_tiles(p_region_loc);
		return err;
	}
	_rebase_if_stale(p_region_loc);
	_recomposite_if_stale(p_region_loc);
	_index_region(p_region_loc);
	_bump_generation(p_region_loc);
	if (p_update) {
		update_maps(TYPE_MAX, false, false); // One slot, one layer per map type
		if (_terrain) {
			_terrain->get_instancer()->update_mmis(-1, p_region_loc);
		}
	}
	if (_terrain) {
		_terrain->get_collision()->region_changed(p_region_loc);
	}
	emit_signal("region_loaded", p_region_loc);
	return OK;
}

// Takes a region out of memory and keeps it on disk (PASTURE3D_REGION_STREAMING_AND_TYPES_SPEC.md phase 0).
// Auto-saves first: the region file, its layer slice, the layer manifest (the slice's uids must resolve
// against a manifest that knows them) and the region index. Refuses rather than lose data when it cannot
// save, and refuses a region marked for deletion (that is remove_region's job, finished by the next save).
Error Pasture3DData::unload_region(const Vector2i &p_region_loc, const bool p_update, const bool p_write_index) {
	Ref<Pasture3DRegion> region = get_region(p_region_loc);
	if (region.is_null()) {
		LOG(ERROR, "No loaded region at ", p_region_loc);
		return ERR_DOES_NOT_EXIST;
	}
	if (region->is_deleted()) {
		LOG(ERROR, "Region ", p_region_loc, " is marked for deletion; save or undo before unloading it");
		return ERR_BUSY;
	}
	const String dir = _data_dir();
	if (dir.is_empty()) {
		// Nowhere to write it, so unloading would destroy it.
		LOG(ERROR, "Cannot unload region ", p_region_loc, ": the terrain has no data directory to save it to");
		return ERR_UNCONFIGURED;
	}
	const String path = dir + String("/") + Util::location_to_filename(p_region_loc);
	if (!region->is_modified() && !FileAccess::file_exists(path)) {
		// Never saved and unmodified (e.g. a blank region added and left alone): it still has to be written,
		// or it would stop existing.
		region->set_modified(true);
	}
	save_region(p_region_loc, dir, _terrain ? _terrain->get_save_16_bit() : false);
	if (region->is_modified() || !FileAccess::file_exists(path)) {
		LOG(ERROR, "Region ", p_region_loc, " could not be saved; not unloading it");
		return ERR_FILE_CANT_WRITE;
	}
	if (_layer_stack.is_valid() && _layer_stack->get_layer_count() > 1) {
		_save_layer_manifest(dir);
		_save_layer_slice(dir, p_region_loc, _is_base_aliased());
	}
	_index_region(p_region_loc);
	_drop_region(p_region_loc, p_update);
	// After the drop, which records the entry unloaded: that is the state the editor reopens with.
	if (p_write_index) {
		_save_region_index(dir);
	}
	return OK;
}

Error Pasture3DData::write_region_index() {
	const String dir = _data_dir();
	if (dir.is_empty()) {
		return ERR_UNCONFIGURED;
	}
	_save_region_index(dir);
	return OK;
}

// Streaming's unload (spec §H): a game must never write its data, so nothing is saved. A region with changes
// not on disk (runtime deformation, or an editor edit) is refused rather than lost; the caller keeps it.
Error Pasture3DData::release_region(const Vector2i &p_region_loc, const bool p_update) {
	const Pasture3DRegion *region = get_region_ptr(p_region_loc);
	if (!region) {
		return ERR_DOES_NOT_EXIST;
	}
	if (region->is_deleted() || region->is_modified()) {
		LOG(DEBUG, "Region ", p_region_loc, " has changes that are not on disk; not releasing it");
		return ERR_BUSY;
	}
	_drop_region(p_region_loc, p_update);
	return OK;
}

// What unload_region and release_region share once the region's data is safe (or needs no saving).
void Pasture3DData::_drop_region(const Vector2i &p_region_loc, const bool p_update) {
	_evict_region_tiles(p_region_loc);
	if (_terrain) {
		_terrain->get_instancer()->destroy_by_location(p_region_loc);
	}
	_regions.erase(p_region_loc);
	int region_id = _region_locations.find(p_region_loc);
	if (region_id >= 0) {
		_region_locations.remove_at(region_id);
	}
	// What the editor reopens with (load_directory). A game's release changes it too, but a game never writes
	// the index.
	if (_region_index->has_entry(p_region_loc)) {
		Dictionary entry = _region_index->get_entry(p_region_loc).duplicate();
		entry["loaded"] = false;
		_region_index->set_entry(p_region_loc, entry);
	}
	_region_map_dirty = true;
	_bump_generation(p_region_loc);
	LOG(INFO, "Unloaded region ", p_region_loc);
	if (p_update) {
		update_maps(TYPE_MAX, false, false); // Frees the slot; nothing re-uploads
	}
	if (_terrain) {
		_terrain->get_collision()->region_changed(p_region_loc);
	}
	emit_signal("region_unloaded", p_region_loc);
}

bool Pasture3DData::is_region_loaded(const Vector2i &p_region_loc) const {
	const Pasture3DRegion *region = get_region_ptr(p_region_loc);
	return region && !region->is_deleted();
}

TypedArray<Vector2i> Pasture3DData::restore_layer_tiles(const int p_layer_id, const Dictionary &p_tiles, const Dictionary &p_generations) {
	TypedArray<Vector2i> changed;
	if (_layer_stack.is_null()) {
		return changed;
	}
	Pasture3DLayer *layer = _layer_stack->get_layer_ptr(p_layer_id);
	if (!layer) {
		return changed;
	}
	// Every location either side might name: what the layer holds now and what the snapshot holds.
	Dictionary locations;
	for (const Vector2i &loc : layer->get_region_locations()) {
		locations[loc] = true;
	}
	for (const Vector2i &loc : p_tiles.keys()) {
		locations[loc] = true;
	}
	for (const Vector2i &loc : locations.keys()) {
		if (!is_region_loaded(loc)) {
			continue; // Nothing operates on an unloaded region; its tiles are on disk.
		}
		if (!p_generations.has(loc) || int(p_generations[loc]) != get_region_generation(loc)) {
			LOG(WARN, "Undo skipped region ", loc, " on layer ", p_layer_id, ": it was unloaded or loaded since this edit");
			continue;
		}
		layer->restore_region_tiles(loc, p_tiles.get(loc, Dictionary()));
		changed.push_back(loc);
	}
	return changed;
}

Dictionary Pasture3DData::get_region_generations() const {
	Dictionary gens;
	for (const Vector2i &loc : _regions.keys()) {
		if (is_region_loaded(loc)) {
			gens[loc] = get_region_generation(loc);
		}
	}
	return gens;
}

void Pasture3DData::_bump_generation(const Vector2i &p_region_loc) {
	_region_generation[p_region_loc] = get_region_generation(p_region_loc) + 1;
}

String Pasture3DData::_data_dir() const {
	return _terrain ? _terrain->get_data_directory() : String();
}

int64_t Pasture3DData::_stack_signature() const {
	if (_layer_stack.is_null()) {
		return 0;
	}
	String sig;
	const int count = _layer_stack->get_layer_count();
	for (int i = 0; i < count; i++) {
		const Pasture3DLayer *layer = _layer_stack->get_layer_ptr(i);
		if (!layer) {
			continue;
		}
		sig += layer->get_layer_uid() + ":" + itos(layer->get_blend_mode()) + ":" + String::num(layer->get_opacity(), 6) +
				":" + (layer->is_visible() ? "1" : "0") + ":" + itos(layer->get_map_type()) + ":" +
				(layer->is_base() ? "1" : "0") + ";";
	}
	return int64_t(sig.hash());
}

// The entry describes the FILE, so a region whose memory is ahead of its file (modified, or never saved)
// is left as it was: recording the current signature for it would tell the next load that a stale file is
// current. Called after every write, where modified has just been cleared.
void Pasture3DData::_index_region(const Vector2i &p_region_loc) {
	const Pasture3DRegion *region = get_region_ptr(p_region_loc);
	if (!region || region->is_deleted() || region->is_modified()) {
		return;
	}
	Dictionary entry = _region_index->get_entry(p_region_loc).duplicate();
	entry["height_range"] = region->get_height_range();
	entry["stack_signature"] = _stack_signature();
	entry["base_height"] = _base_height; // Unmodified: the file holds this base (see _rebase_if_stale)
	entry["type_path"] = region->get_type_path();
	entry["texel_ratio"] = region->get_texel_ratio();
	entry["locked"] = region->is_locked();
	entry["loaded"] = true;
	_region_index->set_entry(p_region_loc, entry);
}

void Pasture3DData::_load_region_index(const String &p_dir) {
	const String path = p_dir + String("/") + Util::REGION_INDEX_FILENAME;
	Ref<Pasture3DRegionIndex> index;
	if (FileAccess::file_exists(path)) {
		index = ResourceLoader::get_singleton()->load(path, "Pasture3DRegionIndex", ResourceLoader::CACHE_MODE_IGNORE);
		if (index.is_null()) {
			LOG(ERROR, "Cannot load region index at ", path, "; rebuilding it from the region files");
		}
	}
	if (index.is_null()) {
		index.instantiate();
	}
	// Entries whose file is gone (deleted outside the editor) describe nothing.
	for (const Vector2i &loc : index->get_locations()) {
		const String fname = Util::location_to_filename(loc);
		if (!FileAccess::file_exists(p_dir + String("/") + fname) &&
				!FileAccess::file_exists(p_dir + String("/") + fname.replace("pasture3d", "terrain3d"))) {
			index->erase_entry(loc);
		}
	}
	_region_index = index;
	_region_map_dirty = true; // The map encodes which indexed regions are not loaded
}

void Pasture3DData::_save_region_index(const String &p_dir) {
	const String path = p_dir + String("/") + Util::REGION_INDEX_FILENAME;
	_region_index->set_region_size(_region_size);
	Error err = ResourceSaver::get_singleton()->save(_region_index, path, ResourceSaver::FLAG_COMPRESS);
	_stat_index_writes++;
	if (err != OK) {
		LOG(ERROR, "Could not save region index: ", path, ", error: ", err);
	}
}

bool Pasture3DData::_merge_layer_slice(const String &p_dir, const Vector2i &p_region_loc) {
	if (_layer_stack.is_null()) {
		return false;
	}
	const String slice_path = p_dir + String("/") + Util::location_to_layer_filename(p_region_loc);
	if (!FileAccess::file_exists(slice_path)) {
		return false;
	}
	Ref<Pasture3DLayerStack> slice = ResourceLoader::get_singleton()->load(slice_path, "Pasture3DLayerStack", ResourceLoader::CACHE_MODE_IGNORE);
	if (slice.is_null()) {
		LOG(ERROR, "Cannot load layer slice at ", slice_path);
		return false;
	}
	return _merge_layer_slice_from(slice, p_region_loc);
}

// The merge itself, from a slice already read (by the line above, or by a streamer's worker thread).
bool Pasture3DData::_merge_layer_slice_from(const Ref<Pasture3DLayerStack> &p_slice, const Vector2i &p_region_loc) {
	if (_layer_stack.is_null() || p_slice.is_null()) {
		return false;
	}
	const Ref<Pasture3DLayerStack> &slice = p_slice;
	const int layer_count = _layer_stack->get_layer_count();
	Dictionary index_by_uid;
	for (int i = 0; i < layer_count; i++) {
		const Pasture3DLayer *layer = _layer_stack->get_layer_ptr(i);
		if (layer && !layer->get_layer_uid().is_empty()) {
			index_by_uid[layer->get_layer_uid()] = i;
		}
	}
	const int slice_count = slice->get_layer_count();
	for (int i = 0; i < slice_count; i++) {
		Pasture3DLayer *slice_layer = slice->get_layer_ptr(i);
		if (!slice_layer) {
			continue;
		}
		Dictionary slice_tiles = slice_layer->get_tiles();
		if (!slice_tiles.has(p_region_loc)) {
			continue;
		}
		const String uid = slice_layer->get_layer_uid();
		int target = -1;
		if (uid.is_empty()) {
			target = i < layer_count ? i : -1; // Legacy slice: index-aligned by construction.
		} else if (index_by_uid.has(uid)) {
			target = index_by_uid[uid];
		}
		if (target < 0) {
			LOG(INFO, "Region ", p_region_loc, ": dropping tiles of a layer removed while it was unloaded");
			continue;
		}
		Pasture3DLayer *layer = _layer_stack->get_layer_ptr(target);
		Dictionary tiles = layer->get_tiles();
		tiles[p_region_loc] = slice_tiles[p_region_loc];
		layer->set_tiles(tiles);
	}
	return true;
}

void Pasture3DData::_evict_region_tiles(const Vector2i &p_region_loc) {
	if (_layer_stack.is_null()) {
		return;
	}
	const int layer_count = _layer_stack->get_layer_count();
	for (int i = 0; i < layer_count; i++) {
		Pasture3DLayer *layer = _layer_stack->get_layer_ptr(i);
		if (layer && layer->has_region(p_region_loc)) {
			layer->restore_region_tiles(p_region_loc, Dictionary()); // Empty = erase.
		}
	}
}

// Adds p_delta to every height in an RF (or RGF: value, weight) image. NaN is "no value" and stays NaN.
static void add_to_height_image(const Ref<Image> &p_image, const real_t p_delta) {
	if (p_image.is_null()) {
		return;
	}
	const Image::Format format = p_image->get_format();
	ERR_FAIL_COND_MSG(format != Image::FORMAT_RF && format != Image::FORMAT_RGF,
			"Cannot shift a height image of format " + itos(format));
	const int stride = format == Image::FORMAT_RF ? 1 : 2;
	const int64_t n = (int64_t)p_image->get_width() * p_image->get_height();
	float *f = reinterpret_cast<float *>(p_image->ptrw());
	for (int64_t i = 0; i < n; i++) {
		float &v = f[i * stride];
		if (!std::isnan(v)) {
			v += (float)p_delta;
		}
	}
}

void Pasture3DData::_shift_region_base(const Vector2i &p_region_loc, const real_t p_delta) {
	Pasture3DRegion *region = get_region_ptr(p_region_loc);
	if (!region || region->is_deleted() || p_delta == 0.f) {
		return;
	}
	Ref<Image> height_map = region->get_height_map();
	const int base_idx = _layer_stack.is_valid() ? _layer_stack->find_base_layer(TYPE_HEIGHT) : -1;
	Pasture3DLayer *base = base_idx >= 0 ? _layer_stack->get_layer_ptr(base_idx) : nullptr;
	if (!base || !base->has_region(p_region_loc) || base->get_tile(p_region_loc, V2I_ZERO) == height_map) {
		// No layers, or the Base aliases the region map: the map IS the Base.
		add_to_height_image(height_map, p_delta);
	} else {
		// The Base is its own source: move it, and the layers above re-blend over it.
		Dictionary tiles = base->get_tiles()[p_region_loc];
		Array images = tiles.values();
		for (int i = 0; i < images.size(); i++) {
			add_to_height_image(images[i], p_delta);
		}
		base->set_modified(true);
		composite_region(p_region_loc, Rect2i(), false);
	}
	region->calc_height_range();
	region->set_modified(true);
	region->set_edited(true);
}

bool Pasture3DData::_rebase_if_stale(const Vector2i &p_region_loc) {
	const Dictionary entry = _region_index->get_entry(p_region_loc);
	// No entry: nothing says what this file was written under. An entry from before base heights: 0.
	if (entry.is_empty()) {
		return false;
	}
	const real_t written = entry.get("base_height", 0.0);
	if (written == _base_height || !get_region_ptr(p_region_loc)) {
		return false;
	}
	LOG(INFO, "Region ", p_region_loc, " was written at base height ", written, "; moving it to ", _base_height);
	_shift_region_base(p_region_loc, _base_height - written);
	return true;
}

AABB Pasture3DData::set_base_height(const real_t p_height) {
	if (p_height == _base_height) {
		return AABB();
	}
	const real_t delta = p_height - _base_height;
	_base_height = p_height;
	if (!_terrain) {
		return AABB(); // Not loaded yet: regions are moved to it as they load.
	}
	AABB area;
	bool any = false;
	const real_t extent = (real_t)_region_size * _vertex_spacing;
	for (const Vector2i &region_loc : _region_locations) {
		const Pasture3DRegion *region = get_region_ptr(region_loc);
		if (!region || region->is_deleted()) {
			continue;
		}
		_shift_region_base(region_loc, delta);
		const AABB box(Vector3(region_loc.x * extent, region->get_height_range().x, region_loc.y * extent),
				Vector3(extent, MAX(region->get_height_range().y - region->get_height_range().x, (real_t)1.f), extent));
		area = any ? area.merge(box) : box;
		any = true;
	}
	if (!any) {
		return AABB();
	}
	calc_height_range();
	update_maps(TYPE_HEIGHT, true, false);
	area = area.grow(MAX(Math::abs(delta), (real_t)1.f));
	add_edited_area(area);
	return area;
}

bool Pasture3DData::_recomposite_if_stale(const Vector2i &p_region_loc) {
	if (_layer_stack.is_null()) {
		return false;
	}
	Pasture3DRegion *region = get_region_ptr(p_region_loc);
	const Dictionary entry = _region_index->get_entry(p_region_loc);
	if (!region || !entry.has("stack_signature") || int64_t(entry["stack_signature"]) == _stack_signature()) {
		return false;
	}
	// A Base aliasing the region map IS the composite; there is no separate source to rebuild it from.
	const Pasture3DLayer *base = _layer_stack->get_layer_ptr(0);
	if (base) {
		Ref<Image> tile = base->get_tile(p_region_loc, V2I_ZERO);
		if (tile.is_valid() && tile == region->get_height_map()) {
			return false;
		}
	}
	LOG(INFO, "Region ", p_region_loc, " was written under a different layer stack; recompositing");
	composite_region(p_region_loc, Rect2i(), false);
	return true;
}

TypedArray<Image> Pasture3DData::get_maps(const MapType p_map_type) const {
	if (p_map_type < 0 || p_map_type >= TYPE_MAX) {
		LOG(ERROR, "Specified map type out of range");
		return TypedArray<Image>();
	}
	switch (p_map_type) {
		case TYPE_HEIGHT:
			return get_height_maps();
			break;
		case TYPE_CONTROL:
			return get_control_maps();
			break;
		case TYPE_COLOR:
			return get_color_maps();
			break;
		default:
			break;
	}
	return TypedArray<Image>();
}

int Pasture3DData::_read_region_map_size() {
	ProjectSettings *ps = ProjectSettings::get_singleton();
	int size = REGION_MAP_SIZE_DEFAULT;
	if (ps) {
		if (!ps->has_setting(REGION_MAP_SIZE_SETTING)) {
			ps->set_setting(REGION_MAP_SIZE_SETTING, REGION_MAP_SIZE_DEFAULT);
			ps->set_initial_value(REGION_MAP_SIZE_SETTING, REGION_MAP_SIZE_DEFAULT);
			ps->set_restart_if_changed(REGION_MAP_SIZE_SETTING, true);
			Dictionary info;
			info["name"] = REGION_MAP_SIZE_SETTING;
			info["type"] = Variant::INT;
			info["hint"] = PROPERTY_HINT_ENUM;
			info["hint_string"] = "32,64,128,256,512,1024";
			ps->add_property_info(info);
		}
		size = int(ps->get_setting_with_override(REGION_MAP_SIZE_SETTING));
	}
	// A power of two: get_region_map_index bounds-checks with a mask.
	const int clamped = CLAMP(int(Math::closest_power_of_2(uint32_t(MAX(size, 1)))), 32, 1024);
	if (clamped != size) {
		UtilityFunctions::push_warning(vformat("Pasture3D: %s = %d is not a power of two in [32, 1024]; using %d",
				REGION_MAP_SIZE_SETTING, size, clamped));
	}
	return clamped;
}

static TypedArray<Vector2i> _pool_slot_table(const TypedArray<Vector2i> &p_locations) {
	// Free slots read as V2I_ZERO: the shader only indexes slots the region map points at.
	TypedArray<Vector2i> out;
	out.resize(p_locations.size());
	for (int i = 0; i < p_locations.size(); i++) {
		const Vector2i loc = p_locations[i];
		out[i] = loc == V2I_MAX ? V2I_ZERO : loc;
	}
	return out;
}

TypedArray<Vector2i> Pasture3DData::get_slot_locations() const {
	return _pool_slot_table(_pools[POOL_FINE].locations);
}

TypedArray<Vector2i> Pasture3DData::get_coarse_slot_locations() const {
	return _pool_slot_table(_pools[POOL_COARSE].locations);
}

Dictionary Pasture3DData::get_upload_stats() const {
	Dictionary stats;
	stats["layer_uploads"] = _stat_layer_uploads;
	stats["array_creates"] = _stat_array_creates;
	stats["region_map_uploads"] = _stat_region_map_uploads;
	stats["index_writes"] = _stat_index_writes;
	stats["manifest_writes"] = _stat_manifest_writes;
	stats["manifest_skips"] = _stat_manifest_skips;
	stats["slot_capacity"] = _pools[POOL_FINE].locations.size();
	stats["coarse_slot_capacity"] = _pools[POOL_COARSE].locations.size();
	stats["coarse_store_ratio"] = get_coarse_store_ratio();
	// Bytes of one array layer per pool, summed over the three map types (mipmaps included): what a slot
	// costs in VRAM. 0 for a pool with no arrays.
	for (int p = 0; p < POOL_MAX; p++) {
		int64_t bytes = 0;
		for (int t = 0; t < TYPE_MAX; t++) {
			const Ref<Image> &ph = _pools[p].placeholders[t];
			if (ph.is_valid() && _pools[p].gens[t].get_rid().is_valid()) {
				bytes += ph->get_data_size();
			}
		}
		stats[p == POOL_FINE ? "fine_layer_bytes" : "coarse_layer_bytes"] = bytes;
	}
	return stats;
}

void Pasture3DData::reset_upload_stats() {
	_stat_layer_uploads = 0;
	_stat_array_creates = 0;
	_stat_region_map_uploads = 0;
	_stat_index_writes = 0;
	_stat_manifest_writes = 0;
	_stat_manifest_skips = 0;
}

void Pasture3DData::_release_slot(const PoolId p_pool, const Vector2i &p_region_loc) {
	SlotPool &pool = _pools[p_pool];
	if (!pool.slots.has(p_region_loc)) {
		return;
	}
	const int slot = pool.slots[p_region_loc];
	pool.slots.erase(p_region_loc);
	pool.locations[slot] = V2I_MAX;
	pool.region_ids[slot] = 0;
	// Drop the slot's references so an unloaded region's images can be freed. The GPU layer keeps stale
	// texels, which nothing reads because the region map no longer points at the slot.
	for (int t = 0; t < TYPE_MAX; t++) {
		if (slot < pool.maps[t].size()) {
			pool.maps[t][slot] = pool.placeholders[t];
		}
	}
}

bool Pasture3DData::_sync_slots(const PoolId p_pool, PackedInt32Array &r_fresh) {
	SlotPool &pool = _pools[p_pool];
	const int old_capacity = pool.locations.size();
	// Free the slot of every location that is no longer active, or whose region now belongs to the other pool.
	for (int slot = 0; slot < pool.locations.size(); slot++) {
		const Vector2i loc = pool.locations[slot];
		if (loc == V2I_MAX) {
			continue;
		}
		const Pasture3DRegion *region = get_region_ptr(loc);
		if (!region || region->is_deleted() || _pool_of(region) != p_pool) {
			_release_slot(p_pool, loc);
		}
	}
	// Give every active region of the pool without a slot the lowest free one, and re-upload a slot whose
	// region object was replaced at the same location (undo, or an unload and load inside one batch).
	for (const Vector2i &loc : _regions.keys()) {
		const Pasture3DRegion *region = get_region_ptr(loc);
		if (!region || region->is_deleted() || _pool_of(region) != p_pool || get_region_map_index(loc) < 0) {
			continue;
		}
		const int64_t id = int64_t(region->get_instance_id());
		if (pool.slots.has(loc)) {
			const int slot = pool.slots[loc];
			if (pool.region_ids[slot] != id) {
				pool.region_ids[slot] = id;
				r_fresh.push_back(slot);
			}
			continue;
		}
		int slot = -1;
		for (int i = 0; i < pool.locations.size(); i++) {
			if (Vector2i(pool.locations[i]) == V2I_MAX) {
				slot = i;
				break;
			}
		}
		if (slot < 0) {
			slot = pool.locations.size();
			const int capacity = ((slot / SLOT_CHUNK) + 1) * SLOT_CHUNK;
			pool.locations.resize(capacity);
			pool.region_ids.resize(capacity);
			for (int i = slot; i < capacity; i++) {
				pool.locations[i] = V2I_MAX;
				pool.region_ids[i] = 0;
			}
		}
		pool.locations[slot] = loc;
		pool.region_ids[slot] = id;
		pool.slots[loc] = slot;
		r_fresh.push_back(slot);
	}
	// Compaction (PASTURE3D_BAKE_MEMORY_SPEC.md M2). Without it the arrays keep their peak capacity, every
	// free slot a full-size placeholder, for the rest of the session: an All-regions bake left 3 GB of arrays
	// with nothing loaded, and a streamer keeps the capacity of the densest place it has been. It fires when
	// less than half the capacity is used by half a chunk or more: under half, so a bake releasing n regions
	// recreates the arrays about log2(n) times rather than once per chunk; the half-chunk margin, so one
	// region coming and going near a boundary never recreates anything (16 of 32 used stays at 32). A move
	// changes a region's slot, and the region map is rebuilt from the slots right after this in update_maps,
	// so it follows.
	const int capacity = pool.locations.size();
	const int used = pool.slots.size();
	const int target = ((used + SLOT_CHUNK - 1) / SLOT_CHUNK) * SLOT_CHUNK;
	if (used * 2 + SLOT_CHUNK <= capacity) {
		LOG(DEBUG, "Pool ", p_pool, " compacts from ", capacity, " slots to ", target, " (", used, " used)");
		TypedArray<Vector2i> locations;
		PackedInt64Array region_ids;
		locations.resize(target);
		region_ids.resize(target);
		for (int i = 0; i < target; i++) {
			locations[i] = V2I_MAX;
			region_ids[i] = 0;
		}
		PackedInt32Array moved_to;
		moved_to.resize(capacity);
		int next = 0;
		for (int slot = 0; slot < capacity; slot++) {
			moved_to[slot] = -1;
			const Vector2i loc = pool.locations[slot];
			if (loc == V2I_MAX) {
				continue;
			}
			locations[next] = loc;
			region_ids[next] = pool.region_ids[slot];
			pool.slots[loc] = next;
			moved_to[slot] = next;
			next++;
		}
		pool.locations = locations;
		pool.region_ids = region_ids;
		for (int t = 0; t < TYPE_MAX; t++) {
			pool.maps[t].clear(); // _build_array refills them at the new capacity
		}
		// Slots handed out above were numbered before the move.
		for (int i = 0; i < r_fresh.size(); i++) {
			r_fresh[i] = moved_to[r_fresh[i]];
		}
	}
	return pool.locations.size() != old_capacity;
}

// log2 of a texel ratio, which is a power of two.
static int _ratio_shift(const int p_ratio) {
	int shift = 0;
	while ((1 << shift) < p_ratio) {
		shift++;
	}
	return shift;
}

int Pasture3DData::_coarse_shift_needed() const {
	int shift = 0;
	const SlotPool &pool = _pools[POOL_COARSE];
	for (int slot = 0; slot < pool.locations.size(); slot++) {
		const Vector2i loc = pool.locations[slot];
		const Pasture3DRegion *region = loc == V2I_MAX ? nullptr : get_region_ptr(loc);
		if (region) {
			const int s = _ratio_shift(region->get_texel_ratio());
			shift = shift == 0 ? s : MIN(shift, s);
		}
	}
	return shift;
}

void Pasture3DData::_region_flags(const Pasture3DRegion *p_region, bool &r_collapse, bool &r_color_only) const {
	const Ref<Pasture3DRegionType> type = load_region_type(p_region->get_type_path());
	r_collapse = type.is_valid() && type->get_vertex_collapse();
	r_color_only = type.is_valid() && type->get_material_mode() == Pasture3DRegionType::MATERIAL_COLOR_ONLY;
}

int Pasture3DData::get_water_terrain_state(const Vector2 &p_xz, const real_t p_level, const real_t p_margin) const {
	// Every step as water_terrain.gdshaderinc does it, in the same order and with the same roundings.
	const Vector2i v = Vector2i((p_xz / _vertex_spacing + Vector2(0.5f, 0.5f)).floor());
	const Vector2i loc = Vector2i(Math::floor(real_t(v.x) / real_t(_region_size)), Math::floor(real_t(v.y) / real_t(_region_size)));
	const int map_index = get_region_map_index(loc);
	if (map_index < 0 || map_index >= _region_map.size()) {
		return 0;
	}
	const int e = _region_map[map_index];
	if (e == 0) {
		return 0;
	}
	if (e == REGION_MAP_UNLOADED) {
		return 1;
	}
	const Pasture3DRegion *region = get_region_ptr(loc);
	const Ref<Image> height = region ? region->get_height_map() : Ref<Image>();
	if (height.is_null()) {
		return 0;
	}
	const Vector2i local = v - loc * _region_size;
	// A coarse region's lattice texel: its own map at local >> shift (the GPU reads the same texel upsampled).
	const int shift = e < 0 ? ((Math::abs(e) - 1) >> 16) & 0x7 : 0;
	const real_t h = height->get_pixel(local.x >> shift, local.y >> shift).r;
	return h >= p_level + p_margin ? 2 : 3;
}

bool Pasture3DData::is_water_hidden(const Vector2 &p_xz, const real_t p_level, const real_t p_margin, const real_t p_radius) const {
	static const Vector2 TAPS[5] = { Vector2(0, 0), Vector2(-1, -1), Vector2(1, -1), Vector2(-1, 1), Vector2(1, 1) };
	for (const Vector2 &t : TAPS) {
		const int state = get_water_terrain_state(p_xz + t * p_radius, p_level, p_margin);
		if (state != 1 && state != 2) {
			return false;
		}
	}
	return true;
}

void Pasture3DData::_rebuild_region_map() {
	const int size = get_region_map_size();
	_region_map.resize(size * size);
	_region_map.fill(0);
	_region_locations = TypedArray<Vector2i>(); // enforce new pointer
	PackedFloat32Array texels;
	texels.resize(size * size);
	texels.fill(0.f);
	_collapse_ratio_max = 1;
	for (int p = 0; p < POOL_MAX; p++) {
		const SlotPool &pool = _pools[p];
		for (int slot = 0; slot < pool.locations.size(); slot++) {
			const Vector2i loc = pool.locations[slot];
			if (loc == V2I_MAX) {
				continue;
			}
			const int map_index = get_region_map_index(loc);
			const Pasture3DRegion *region = get_region_ptr(loc);
			if (map_index < 0 || !region) {
				continue;
			}
			bool collapse = false;
			bool color_only = false;
			_region_flags(region, collapse, color_only);
			const int shift = p == POOL_COARSE ? _ratio_shift(region->get_texel_ratio()) : 0;
			_region_map[map_index] = region_map_encode(slot, shift, collapse, color_only);
			if (collapse && shift > 0) {
				_collapse_ratio_max = MAX(_collapse_ratio_max, 1 << shift);
			}
			// Exact: the encoded values are under 2^21, far below float32's 2^24.
			texels[map_index] = float(_region_map[map_index]);
			_region_locations.push_back(loc);
		}
	}
	// Indexed but not loaded (spec §I). A region still in _regions is loaded, or deleted and not yet saved,
	// which is no region; either way it is not unknown.
	if (_region_index.is_valid()) {
		for (const Vector2i &loc : _region_index->get_locations()) {
			const int map_index = get_region_map_index(loc);
			if (map_index >= 0 && _region_map[map_index] == 0 && !_regions.has(loc)) {
				_region_map[map_index] = REGION_MAP_UNLOADED;
				texels[map_index] = REGION_MAP_UNLOADED_TEXEL;
			}
		}
	}
	Ref<Image> img = Image::create_from_data(size, size, false, Image::FORMAT_RF, texels.to_byte_array());
	const Ref<Image> old = _generated_region_map.get_image();
	if (_generated_region_map.get_rid().is_valid() && old.is_valid() && old->get_size() == img->get_size()) {
		_generated_region_map.update_2d(img);
	} else {
		_generated_region_map.clear();
		_generated_region_map.create(img);
	}
	_stat_region_map_uploads++;
}

Ref<Image> Pasture3DData::_placeholder(const PoolId p_pool, const MapType p_type, const Ref<Image> &p_like) {
	Ref<Image> &ph = _pools[p_pool].placeholders[p_type];
	if (ph.is_null() || ph->get_size() != p_like->get_size() || ph->get_format() != p_like->get_format() ||
			ph->has_mipmaps() != p_like->has_mipmaps()) {
		ph = Image::create_empty(p_like->get_width(), p_like->get_height(), p_like->has_mipmaps(), p_like->get_format());
	}
	return ph;
}

void Pasture3DData::_build_array(const PoolId p_pool, const MapType p_type) {
	SlotPool &pool = _pools[p_pool];
	TypedArray<Image> &arr = pool.maps[p_type];
	GeneratedTexture &gen = pool.gens[p_type];
	const int capacity = pool.locations.size();
	auto slot_region = [&](const int p_slot) -> const Pasture3DRegion * {
		const Vector2i loc = pool.locations[p_slot];
		return loc == V2I_MAX ? nullptr : get_region_ptr(loc);
	};
	Ref<Image> like;
	for (int slot = 0; slot < capacity && like.is_null(); slot++) {
		const Pasture3DRegion *region = slot_region(slot);
		if (region) {
			like = _gpu_map(region, p_type);
		}
	}
	arr.clear();
	gen.clear();
	if (like.is_null()) {
		return; // No regions: cleared, as an empty create always did.
	}
	const Ref<Image> ph = _placeholder(p_pool, p_type, like);
	arr.resize(capacity);
	for (int slot = 0; slot < capacity; slot++) {
		const Pasture3DRegion *region = slot_region(slot);
		arr[slot] = region ? _gpu_map(region, p_type) : ph;
	}
	gen.create(arr);
	_stat_array_creates++;
}

int Pasture3DData::_ratio_at(const Vector2i &p_region_loc) const {
	const Pasture3DRegion *region = get_region_ptr(p_region_loc);
	if (region && !region->is_deleted()) {
		return region->get_texel_ratio();
	}
	if (_region_index.is_valid() && _region_index->has_entry(p_region_loc)) {
		return int(_region_index->get_entry(p_region_loc).get("texel_ratio", 1));
	}
	return 0;
}

bool Pasture3DData::_stitch_region(const Vector2i &p_region_loc) {
	Pasture3DRegion *region = get_region_ptr(p_region_loc);
	Image *map = region && !region->is_deleted() ? region->get_map_ptr(TYPE_HEIGHT) : nullptr;
	if (!map || !_seam_stitch_enabled) {
		return false;
	}
	const int r = region->get_texel_ratio();
	const int m = region->get_map_size();
	bool changed = false;
	// axis 0: the -x neighbour meets column 0, which runs along +z; axis 1: the -z neighbour meets row 0.
	for (int axis = 0; axis < 2; axis++) {
		const Vector2i across = axis == 0 ? Vector2i(1, 0) : Vector2i(0, 1);
		const Vector2i along = axis == 0 ? Vector2i(0, 1) : Vector2i(1, 0);
		const int nr = _ratio_at(p_region_loc - across);
		if (nr <= r) {
			continue;
		}
		const int q = nr / r; // This region's texels per neighbour lattice step
		for (int k0 = 0; k0 < m; k0 += q) {
			const real_t a = map->get_pixelv(along * k0).r;
			const int k1 = k0 + q;
			real_t b;
			if (k1 < m) {
				b = map->get_pixelv(along * k1).r;
			} else {
				// The last lattice point is the next region's origin.
				const Vector2i next = p_region_loc + along;
				b = get_height_at_vertex(next * _region_size);
				if (std::isnan(b)) {
					if (_ratio_at(next) > 0) {
						continue; // Unloaded: the segment keeps what it was stitched to
					}
					b = a; // The world's edge: hold
				}
			}
			for (int j = 1; j < q && k0 + j < m; j++) {
				const Vector2i px = along * (k0 + j);
				const real_t v = Math::lerp(a, b, real_t(j) / real_t(q));
				if (map->get_pixelv(px).r != v) {
					map->set_pixelv(px, Color(v, 0.f, 0.f, 1.f));
					changed = true;
				}
			}
		}
	}
	if (changed) {
		region->set_modified(true);
	}
	return changed;
}

void Pasture3DData::update_maps(const MapType p_map_type, const bool p_all_regions, const bool p_generate_mipmaps) {
	// Generate region color mipmaps
	if (p_generate_mipmaps && (p_map_type == TYPE_COLOR || p_map_type == TYPE_MAX)) {
		LOG(EXTREME, "Regenerating color mipmaps");
		for (const Vector2i &region_loc : _regions.keys()) {
			Pasture3DRegion *region = get_region_ptr(region_loc);
			// Generate all or only those marked edited
			if (region && !region->is_deleted() && (p_all_regions || region->is_edited())) {
				region->get_color_map()->generate_mipmaps();
			}
		}
	}

	static const char *SIGNALS[TYPE_MAX] = { "height_maps_changed", "control_maps_changed", "color_maps_changed" };

	// Mark texture arrays dirty for rebuilding
	if (p_all_regions) {
		LOG(EXTREME, "Marking dirty maps of type: ", p_map_type);
		for (int p = 0; p < POOL_MAX; p++) {
			for (int t = 0; t < TYPE_MAX; t++) {
				if (p_map_type == TYPE_MAX || p_map_type == t) {
					_pools[p].gens[t].clear();
				}
			}
		}
		if (p_map_type == TYPE_MAX) {
			_region_map_dirty = true;
		}
	}

	bool any_changed = false;

	// Slots and the region map. A region that gained a slot needs one layer per map type uploaded; only a
	// capacity change recreates a pool's arrays.
	PackedInt32Array fresh[POOL_MAX];
	if (_region_map_dirty) {
		_region_map_dirty = false;
		for (int p = 0; p < POOL_MAX; p++) {
			if (_sync_slots(PoolId(p), fresh[p])) {
				LOG(DEBUG, "Pool ", p, " slot capacity changed to ", _pools[p].locations.size(), "; recreating its texture arrays");
				for (int t = 0; t < TYPE_MAX; t++) {
					_pools[p].gens[t].clear();
				}
			}
		}
		// The coarse arrays hold the finest coarse ratio loaded; when that moves, every coarse layer changes size.
		const int shift = _coarse_shift_needed();
		if (shift != _coarse_store_shift) {
			LOG(DEBUG, "Coarse arrays move from ratio ", get_coarse_store_ratio(), " to ", shift > 0 ? 1 << shift : 0);
			_coarse_store_shift = shift;
			for (int t = 0; t < TYPE_MAX; t++) {
				_pools[POOL_COARSE].gens[t].clear();
			}
		}
		_rebuild_region_map();
		any_changed = true;
		LOG(DEBUG, "Emitting region_map_changed");
		emit_signal("region_map_changed");
	}

	// Seam stitch. A region's stitch reads its -x and -z neighbours' ratios and its +x and +z neighbours'
	// origins, so a region that changed or arrived re-stitches itself and those four.
	Dictionary restitched; // Dict[region_location] -> true: stitched height, uploaded below like an edit
	if (p_map_type == TYPE_MAX || p_map_type == TYPE_HEIGHT) {
		Dictionary todo;
		for (const Vector2i &loc : _region_locations) {
			const Pasture3DRegion *region = get_region_ptr(loc);
			const PoolId p = region ? _pool_of(region) : POOL_FINE;
			const bool is_fresh = region && fresh[p].has(int(_pools[p].slots.get(loc, -1)));
			if (region && (p_all_regions || region->is_edited() || is_fresh)) {
				todo[loc] = true;
				todo[loc + Vector2i(1, 0)] = true;
				todo[loc + Vector2i(0, 1)] = true;
				todo[loc - Vector2i(1, 0)] = true;
				todo[loc - Vector2i(0, 1)] = true;
			}
		}
		for (const Vector2i &loc : todo.keys()) {
			if (_stitch_region(loc)) {
				restitched[loc] = true;
			}
		}
		if (!restitched.is_empty()) {
			calc_height_range();
		}
	}

	// An image that no longer matches its array's shape (region size, format, mipmaps) cannot go up as a
	// single layer, so that array is recreated instead.
	auto shape_ok = [&](const int p, const int t, const Pasture3DRegion *p_region) -> bool {
		const Ref<Image> &ph = _pools[p].placeholders[t];
		if (ph.is_null()) {
			return false;
		}
		if (p_region->is_coarse() && p_region->get_texel_ratio() != get_coarse_store_ratio()) {
			// Its upload is a copy built to the coarse arrays' size (_gpu_map).
			return ph->get_size() == V2I(_region_size >> _coarse_store_shift);
		}
		const Ref<Image> p_img = p_region->get_map(MapType(t));
		return p_img.is_valid() && p_img->get_size() == ph->get_size() &&
				p_img->get_format() == ph->get_format() && p_img->has_mipmaps() == ph->has_mipmaps();
	};
	for (int p = 0; p < POOL_MAX; p++) {
		for (int t = 0; t < TYPE_MAX; t++) {
			if (_pools[p].gens[t].is_dirty()) {
				continue;
			}
			for (const Vector2i &loc : _pools[p].slots.keys()) {
				const Pasture3DRegion *region = get_region_ptr(loc);
				const int slot = _pools[p].slots[loc];
				if (region && (region->is_edited() || fresh[p].has(slot)) && !shape_ok(p, t, region)) {
					LOG(DEBUG, "Region ", loc, " map ", t, " changed shape; recreating its texture array");
					_pools[p].gens[t].clear();
					break;
				}
			}
		}
	}

	// Recreate dirty arrays in full. A pool with no regions and no arrays stays empty and silent.
	bool rebuilt[POOL_MAX][TYPE_MAX] = {};
	bool signal[TYPE_MAX] = { false, false, false };
	for (int p = 0; p < POOL_MAX; p++) {
		for (int t = 0; t < TYPE_MAX; t++) {
			GeneratedTexture &gen = _pools[p].gens[t];
			if (!gen.is_dirty()) {
				continue;
			}
			const bool had_rid = gen.get_rid().is_valid() || _pools[p].maps[t].size() > 0;
			if (_pools[p].slots.is_empty() && !had_rid) {
				continue;
			}
			LOG(EXTREME, "Regenerating pool ", p, " texture array ", t, " from regions");
			_build_array(PoolId(p), MapType(t));
			rebuilt[p][t] = true;
			signal[t] = true;
			any_changed = true;
		}
	}
	if (rebuilt[POOL_FINE][TYPE_HEIGHT] || rebuilt[POOL_COARSE][TYPE_HEIGHT]) {
		calc_height_range();
	}

	// Fresh slots: exactly one layer per map type
	bool any_fresh = false;
	for (int p = 0; p < POOL_MAX; p++) {
		SlotPool &pool = _pools[p];
		for (const int slot : fresh[p]) {
			const Pasture3DRegion *region = get_region_ptr(Vector2i(pool.locations[slot]));
			if (!region) {
				continue;
			}
			any_fresh = true;
			for (int t = 0; t < TYPE_MAX; t++) {
				if (rebuilt[p][t] || !pool.gens[t].get_rid().is_valid()) {
					continue;
				}
				const Ref<Image> img = _gpu_map(region, MapType(t));
				pool.maps[t][slot] = img;
				pool.gens[t].update(img, slot);
				_stat_layer_uploads++;
				signal[t] = true;
			}
		}
	}
	if (any_fresh) {
		calc_height_range();
	}

	// Regions marked Edited have been changed by Pasture3DEditor::_operate_map or undo / redo processing, and
	// restitched ones by the stitch above (height only): re-upload their layer of each requested map type
	// that was not recreated above.
	for (const Vector2i &region_loc : _region_locations) {
		const Pasture3DRegion *region = get_region_ptr(region_loc);
		const bool stitched = restitched.has(region_loc);
		if (!region || !(region->is_edited() || stitched)) {
			continue;
		}
		const PoolId p = _pool_of(region);
		SlotPool &pool = _pools[p];
		const int slot = pool.slots.get(region_loc, -1);
		if (slot < 0 || fresh[p].has(slot)) {
			continue;
		}
		for (int t = 0; t < TYPE_MAX; t++) {
			if (rebuilt[p][t] || !pool.gens[t].get_rid().is_valid() || (p_map_type != TYPE_MAX && p_map_type != t) ||
					(!region->is_edited() && t != TYPE_HEIGHT)) {
				continue;
			}
			const Ref<Image> img = _gpu_map(region, MapType(t));
			pool.maps[t][slot] = img;
			pool.gens[t].update(img, slot);
			_stat_layer_uploads++;
			signal[t] = true;
		}
	}

	for (int t = 0; t < TYPE_MAX; t++) {
		if (signal[t]) {
			any_changed = true;
			LOG(DEBUG, "Emitting ", SIGNALS[t]);
			emit_signal(SIGNALS[t]);
		}
	}

	if (any_changed) {
		LOG(DEBUG, "Emitting maps_changed");
		emit_signal("maps_changed");
		if (_terrain) { // Null on standalone data (unit tests).
			_terrain->snap();
		}
	}
}

// Flattens the layer stack down into one region's height image, dirty-scoped to p_dirty_rect.
// For each pixel it walks the layers bottom->top, skipping hidden layers and uncovered (weight 0)
// samples, applying the layer's blend with a = weight * opacity (see PASTURE3D_LAYERS_GUIDE.md §5.1).
// All-uncovered pixels are left untouched: the Base layer is always covered wherever terrain exists,
// so the accumulator is defined everywhere a height exists. Holes/control stay on the composited
// control map for v1 (height-only). No stack => no-op, leaving the runtime path unchanged.
void Pasture3DData::composite_region(const Vector2i &p_region_loc, const Rect2i &p_dirty_rect, const bool p_update) {
	if (_layer_stack.is_null()) {
		return; // Plain terrain: the region images already are the source of truth.
	}
	Pasture3DRegion *region = get_region_ptr(p_region_loc);
	if (!region || region->is_deleted()) {
		return;
	}
	Ref<Image> height_map = region->get_height_map();
	if (height_map.is_null()) {
		LOG(ERROR, "Region ", p_region_loc, " has no height map to composite into");
		return;
	}
	// An empty dirty rect means "the whole region". Clamp to the region image bounds either way.
	Rect2i region_rect(V2I_ZERO, height_map->get_size());
	Rect2i rect = p_dirty_rect.has_area() ? p_dirty_rect.intersection(region_rect) : region_rect;
	if (!rect.has_area()) {
		return;
	}

	// Height always composites (the stack carries the dense height Base). Control/color only run when an
	// overlay of that type exists, so height-only terrains stay byte-identical and pay zero extra cost.
	const bool do_control = _layer_stack->has_overlay_of_type(TYPE_CONTROL);
	const bool do_color = _layer_stack->has_overlay_of_type(TYPE_COLOR);
	_composite_height_region(region, p_region_loc, rect);
	if (do_control) {
		_composite_control_region(region, p_region_loc, rect);
	}
	if (do_color) {
		_composite_color_region(region, p_region_loc, rect);
	}
	region->set_edited(true);
	// The composited runtime image changed, so it has to reach disk. Per-sample layer writes already mark
	// their region, but a whole-layer recomposite (layer remove/move/opacity, an undo restore) came only
	// through here and did not: the next save skipped the region and its file kept the old composite. A
	// reload then compares index signatures and trusts the file, so the file must be what was composited.
	region->set_modified(true);
	if (p_update) {
		// Reuse the is_edited() fast path: only edited regions are pushed to the GPU.
		update_maps(TYPE_HEIGHT, false, false);
		if (do_control) {
			update_maps(TYPE_CONTROL, false, false);
		}
		if (do_color) {
			update_maps(TYPE_COLOR, false, false);
		}
	}
}

// Blend height layers [0, p_layer_end) over p_rect into p_acc (rect-relative, NaN-prefilled). Shared by
// the full height composite and composite_height_below: resolve each tile once and read only its
// box-overlap raw (see _composite_height_region for the rationale).
void Pasture3DData::_accumulate_height(real_t *p_acc, const Vector2i &p_region_loc, const Rect2i &p_rect, const int p_layer_end) {
	const int rect_x = p_rect.position.x;
	const int rect_y = p_rect.position.y;
	const int rect_w = p_rect.size.x;
	const int rect_h = p_rect.size.y;
	for (int i = 0; i < p_layer_end; i++) {
		const Pasture3DLayer *layer = _layer_stack->get_layer_ptr(i);
		if (!layer || !layer->is_visible() || layer->get_map_type() != TYPE_HEIGHT) {
			continue;
		}
		if (!layer->has_region(p_region_loc)) {
			continue; // (C) per-region cull.
		}
		const int ts = layer->get_region_tile_size(p_region_loc);
		const real_t op = layer->get_opacity();
		const int bm = (int)layer->get_blend_mode();
		const int tx0 = rect_x / ts;
		const int tx1 = (rect_x + rect_w - 1) / ts;
		const int ty0 = rect_y / ts;
		const int ty1 = (rect_y + rect_h - 1) / ts;
		for (int ty = ty0; ty <= ty1; ty++) {
			for (int tx = tx0; tx <= tx1; tx++) {
				Ref<Image> tile = layer->get_tile(p_region_loc, Vector2i(tx, ty));
				if (tile.is_null()) {
					continue;
				}
				const bool rf = tile->get_format() == Image::FORMAT_RF;
				const int stride = rf ? 1 : 2;
				const bool always_covered = layer->is_base() || rf;
				const int bx = tx * ts;
				const int by = ty * ts;
				const int x0 = MAX(rect_x, bx);
				const int x1 = MIN(rect_x + rect_w, bx + ts);
				const int y0 = MAX(rect_y, by);
				const int y1 = MIN(rect_y + rect_h, by + ts);
				if (x0 >= x1 || y0 >= y1) {
					continue;
				}
				const float *fdata = reinterpret_cast<const float *>(tile->ptr());
				if (!fdata) {
					continue;
				}
				for (int y = y0; y < y1; y++) {
					real_t *acc_row = &p_acc[(y - rect_y) * rect_w];
					const float *trow = fdata + (size_t)(y - by) * ts * stride;
					for (int x = x0; x < x1; x++) {
						const int fi = (x - bx) * stride;
						const real_t w = always_covered ? 1.f : trow[fi + 1];
						if (w == 0.f) {
							continue;
						}
						const real_t v = trow[fi];
						if (std::isnan(v)) {
							continue;
						}
						const real_t a = w * op;
						real_t &dst = acc_row[x - rect_x];
						switch (bm) {
							case Pasture3DLayer::REPLACE:
								dst = std::isnan(dst) ? v : dst + (v - dst) * a;
								break;
							case Pasture3DLayer::ADD:
								dst = (std::isnan(dst) ? 0.f : dst) + v * a;
								break;
							case Pasture3DLayer::MAX: {
								const real_t blended = std::isnan(dst) ? v : dst + (v - dst) * a;
								dst = std::isnan(dst) ? blended : MAX(dst, blended);
								break;
							}
							case Pasture3DLayer::MIN: {
								const real_t blended = std::isnan(dst) ? v : dst + (v - dst) * a;
								dst = std::isnan(dst) ? blended : MIN(dst, blended);
								break;
							}
							default:
								break;
						}
					}
				}
			}
		}
	}
}

// Composite the height of layers [0, p_below_layer_id) over a brush grid (origin min_x/min_z, step vs,
// gw*gh). Returns row-major heights, NaN where no lower layer covers, so a brush samples the ground
// beneath its own layer instead of the full terrain (features stop climbing each other).
PackedFloat32Array Pasture3DData::composite_height_below(const int p_below_layer_id, const double p_min_x, const double p_min_z, const double p_vs, const int p_gw, const int p_gh) {
	PackedFloat32Array out;
	if (p_gw < 1 || p_gh < 1) {
		return out;
	}
	out.resize(p_gw * p_gh);
	real_t *optr = out.ptrw();
	for (int i = 0; i < p_gw * p_gh; i++) {
		optr[i] = NAN;
	}
	if (_layer_stack.is_null() || p_below_layer_id <= 0) {
		return out; // Nothing below -> all NaN (caller falls back to plane / live height).
	}
	const int ox = (int)Math::round(p_min_x / p_vs); // grid origin in global vertex units
	const int oz = (int)Math::round(p_min_z / p_vs);
	const int rsz = _region_size;
	const Vector2i loc_min = get_region_location(Vector3(p_min_x, 0.0, p_min_z));
	const Vector2i loc_max = get_region_location(Vector3(p_min_x + (p_gw - 1) * p_vs, 0.0, p_min_z + (p_gh - 1) * p_vs));
	std::vector<real_t> acc;
	for (int ry = loc_min.y; ry <= loc_max.y; ry++) {
		for (int rx = loc_min.x; rx <= loc_max.x; rx++) {
			const Vector2i loc(rx, ry);
			Pasture3DRegion *region = get_region_ptr(loc);
			if (!region || region->is_deleted()) {
				continue;
			}
			// Grid columns/rows that fall in this region: global vertex (ox+ix) in [rx*rsz, (rx+1)*rsz).
			const int ix0 = MAX(0, rx * rsz - ox);
			const int ix1 = MIN(p_gw, (rx + 1) * rsz - ox);
			const int iz0 = MAX(0, ry * rsz - oz);
			const int iz1 = MIN(p_gh, (ry + 1) * rsz - oz);
			if (ix0 >= ix1 || iz0 >= iz1) {
				continue;
			}
			const int r = region->get_texel_ratio();
			if (r > 1) {
				// Coarse: composite the texels under these vertices, then read each vertex bilinearly on the
				// lattice, the far edge held (as get_height_below_point does).
				const int m = region->get_map_size();
				const int fx0 = ox + ix0 - rx * rsz;
				const int fz0 = oz + iz0 - ry * rsz;
				const int fx1 = ox + ix1 - rx * rsz;
				const int fz1 = oz + iz1 - ry * rsz;
				const int cx0 = fx0 / r;
				const int cz0 = fz0 / r;
				const int cx1 = MIN(m, (fx1 - 1) / r + 2);
				const int cz1 = MIN(m, (fz1 - 1) / r + 2);
				const int cw = cx1 - cx0;
				acc.assign((size_t)cw * (cz1 - cz0), NAN);
				_accumulate_height(acc.data(), loc, Rect2i(cx0, cz0, cw, cz1 - cz0), p_below_layer_id);
				auto at = [&](const int p_cx, const int p_cz) -> real_t {
					return acc[(size_t)(MIN(p_cz, m - 1) - cz0) * cw + (MIN(p_cx, m - 1) - cx0)];
				};
				for (int iz = iz0; iz < iz1; iz++) {
					const int fz = oz + iz - ry * rsz;
					const int jz = fz / r;
					const real_t tz = real_t(fz - jz * r) / real_t(r);
					for (int ix = ix0; ix < ix1; ix++) {
						const int fx = ox + ix - rx * rsz;
						const int jx = fx / r;
						const real_t tx = real_t(fx - jx * r) / real_t(r);
						const real_t top = _lerp_hold(at(jx, jz), at(jx + 1, jz), tx);
						const real_t bot = _lerp_hold(at(jx, jz + 1), at(jx + 1, jz + 1), tx);
						optr[iz * p_gw + ix] = _lerp_hold(top, bot, tz);
					}
				}
				continue;
			}
			const int rw = ix1 - ix0;
			const int rh = iz1 - iz0;
			const Rect2i rect(ox + ix0 - rx * rsz, oz + iz0 - ry * rsz, rw, rh);
			acc.assign((size_t)rw * rh, NAN);
			_accumulate_height(acc.data(), loc, rect, p_below_layer_id);
			for (int j = 0; j < rh; j++) {
				const int iz = iz0 + j;
				for (int k = 0; k < rw; k++) {
					optr[iz * p_gw + (ix0 + k)] = acc[(size_t)j * rw + k];
				}
			}
		}
	}
	return out;
}

// Single-point version of composite_height_below (moved-point surface snap). NaN if no lower layer covers.
real_t Pasture3DData::get_height_below(const int p_below_layer_id, const Vector3 &p_global_position) {
	if (_layer_stack.is_null() || p_below_layer_id <= 0) {
		return NAN;
	}
	Vector2i region_loc;
	const Vector2i img_pos = _global_to_region_pixel(p_global_position, region_loc);
	return get_height_below_point(p_below_layer_id, region_loc, img_pos);
}

real_t Pasture3DData::get_height_below_point(const int p_below_layer_id, const Vector2i &p_region_loc, const Vector2i &p_img_pos) {
	if (_layer_stack.is_null() || p_below_layer_id <= 0) {
		return NAN;
	}
	Pasture3DRegion *region = get_region_ptr(p_region_loc);
	if (!region || region->is_deleted()) {
		return NAN;
	}
	if (p_img_pos.x < 0 || p_img_pos.x >= _region_size || p_img_pos.y < 0 || p_img_pos.y >= _region_size) {
		return NAN;
	}
	const int r = region->get_texel_ratio();
	if (r == 1) {
		return _height_below_px(p_below_layer_id, p_region_loc, p_img_pos);
	}
	// Coarse: bilinear on the lattice, the far edge held (a neighbour's layers are not read here).
	const int m = region->get_map_size();
	const Vector2i i0(p_img_pos.x / r, p_img_pos.y / r);
	const real_t tx = real_t(p_img_pos.x - i0.x * r) / real_t(r);
	const real_t ty = real_t(p_img_pos.y - i0.y * r) / real_t(r);
	const Vector2i i1(MIN(i0.x + 1, m - 1), MIN(i0.y + 1, m - 1));
	const real_t h00 = _height_below_px(p_below_layer_id, p_region_loc, i0);
	const real_t h10 = tx > 0.f ? _height_below_px(p_below_layer_id, p_region_loc, Vector2i(i1.x, i0.y)) : h00;
	const real_t h01 = ty > 0.f ? _height_below_px(p_below_layer_id, p_region_loc, Vector2i(i0.x, i1.y)) : h00;
	const real_t h11 = (tx > 0.f && ty > 0.f) ? _height_below_px(p_below_layer_id, p_region_loc, i1) : (tx > 0.f ? h10 : h01);
	return _lerp_hold(_lerp_hold(h00, h10, tx), _lerp_hold(h01, h11, tx), ty);
}

real_t Pasture3DData::_height_below_px(const int p_below_layer_id, const Vector2i &p_region_loc, const Vector2i &p_img_pos) {
	const Pasture3DRegion *region = get_region_ptr(p_region_loc);
	const int map_size = region ? region->get_map_size() : 0;
	if (p_img_pos.x < 0 || p_img_pos.x >= map_size || p_img_pos.y < 0 || p_img_pos.y >= map_size) {
		return NAN;
	}
	real_t dst = NAN;
	const int end = MIN(p_below_layer_id, _layer_stack->get_layer_count());
	for (int i = 0; i < end; i++) {
		const Pasture3DLayer *layer = _layer_stack->get_layer_ptr(i);
		if (!layer || !layer->is_visible() || layer->get_map_type() != TYPE_HEIGHT || !layer->has_region(p_region_loc)) {
			continue;
		}
		const int ts = layer->get_region_tile_size(p_region_loc);
		const Vector2i tile_coord(p_img_pos.x / ts, p_img_pos.y / ts);
		Ref<Image> tile = layer->get_tile(p_region_loc, tile_coord);
		if (tile.is_null()) {
			continue;
		}
		const bool rf = tile->get_format() == Image::FORMAT_RF;
		const int stride = rf ? 1 : 2;
		const bool always_covered = layer->is_base() || rf;
		const int lx = p_img_pos.x - tile_coord.x * ts;
		const int ly = p_img_pos.y - tile_coord.y * ts;
		const float *fdata = reinterpret_cast<const float *>(tile->ptr());
		if (!fdata) {
			continue;
		}
		const int fi = (ly * ts + lx) * stride;
		const real_t w = always_covered ? 1.f : fdata[fi + 1];
		if (w == 0.f) {
			continue;
		}
		const real_t v = fdata[fi];
		if (std::isnan(v)) {
			continue;
		}
		const real_t a = w * layer->get_opacity();
		const int bm = (int)layer->get_blend_mode();
		switch (bm) {
			case Pasture3DLayer::REPLACE:
				dst = std::isnan(dst) ? v : dst + (v - dst) * a;
				break;
			case Pasture3DLayer::ADD:
				dst = (std::isnan(dst) ? 0.f : dst) + v * a;
				break;
			case Pasture3DLayer::MAX: {
				const real_t blended = std::isnan(dst) ? v : dst + (v - dst) * a;
				dst = std::isnan(dst) ? blended : MAX(dst, blended);
				break;
			}
			case Pasture3DLayer::MIN: {
				const real_t blended = std::isnan(dst) ? v : dst + (v - dst) * a;
				dst = std::isnan(dst) ? blended : MIN(dst, blended);
				break;
			}
			default:
				break;
		}
	}
	return dst;
}

// Height pass — walks only the height layers (the dense Base + height overlays) bottom->top and blends
// REPLACE/ADD/MAX/MIN exactly as before. Filtering by map type is a no-op for pre-Phase-7 stacks (all
// layers were height), so the output stays byte-identical.
void Pasture3DData::_composite_height_region(Pasture3DRegion *p_region, const Vector2i &p_region_loc, const Rect2i &p_rect) {
	Ref<Image> height_map = p_region->get_height_map();
	if (height_map.is_null()) {
		return;
	}
	// Round 3 compositing: accumulate per-layer into a rect-sized buffer, resolving each layer's tile ONCE
	// per tile-block instead of a Dictionary lookup + image decode PER PIXEL PER LAYER (the old hot path).
	const int rect_x = p_rect.position.x;
	const int rect_y = p_rect.position.y;
	const int rect_w = p_rect.size.x;
	const int rect_h = p_rect.size.y;
	if (rect_w <= 0 || rect_h <= 0) {
		return;
	}
	std::vector<real_t> acc(rect_w * rect_h, NAN); // Undefined until the first covered layer (Base) writes.
	_accumulate_height(acc.data(), p_region_loc, p_rect, _layer_stack->get_layer_count());
	// Write back via an ISOLATED box image + blit_rect, not set_pixelv per pixel (each a GDExtension
	// boundary call — the real cost) and NOT set_data on the shared region image (that hung the editor).
	// Seed the box from the existing region pixels so all-uncovered (NaN) cells pass through unchanged,
	// overlay the composited values, then blit the box back in one in-place copy.
	const Rect2i box_rect(rect_x, rect_y, rect_w, rect_h);
	Ref<Image> box_img = height_map->get_region(box_rect);
	if (box_img.is_valid()) {
		PackedByteArray bdata = box_img->get_data();
		float *bptr = reinterpret_cast<float *>(bdata.ptrw());
		for (int y = 0; y < rect_h; y++) {
			const real_t *acc_row = &acc[y * rect_w];
			float *brow = bptr + (size_t)y * rect_w;
			for (int x = 0; x < rect_w; x++) {
				const real_t v = acc_row[x];
				if (!std::isnan(v)) {
					brow[x] = (float)v;
				}
			}
		}
		box_img->set_data(rect_w, rect_h, false, Image::FORMAT_RF, bdata);
		height_map->blit_rect(box_img, Rect2i(0, 0, rect_w, rect_h), Vector2i(rect_x, rect_y));
	}
}

// Control pass — topmost-covered-wins (PASTURE3D_LAYERS_GUIDE.md §5.1). Control is a packed uint32 (a
// float bit pattern in the R channel), NOT float-blendable, so there is no arithmetic mix: the seed is
// the dense control base (the hand-authored control map captured into its own buffer), and each covered
// control overlay, walked bottom->top, fully replaces the accumulated value. The last (topmost) covered
// overlay wins. Uncovered pixels keep the hand-authored base, so clearing a control layer restores it.
void Pasture3DData::_composite_control_region(Pasture3DRegion *p_region, const Vector2i &p_region_loc, const Rect2i &p_rect) {
	Ref<Image> control_map = p_region->get_control_map();
	if (control_map.is_null()) {
		return;
	}
	const int rect_x = p_rect.position.x;
	const int rect_y = p_rect.position.y;
	const int rect_w = p_rect.size.x;
	const int rect_h = p_rect.size.y;
	if (rect_w <= 0 || rect_h <= 0) {
		return;
	}
	const int base_idx = _layer_stack->find_base_layer(TYPE_CONTROL);
	const Pasture3DLayer *base = base_idx >= 0 ? _layer_stack->get_layer_ptr(base_idx) : nullptr;
	std::vector<float> acc(rect_w * rect_h, NAN);

	// Seed accumulator from base layer (if present and has region) or fallback to current control_map
	const float *ctrl_ptr = reinterpret_cast<const float *>(control_map->ptr());
	const int rsz = control_map->get_width(); // The region's map size, smaller on a coarse region

	if (base && base->has_region(p_region_loc)) {
		const int ts = base->get_region_tile_size(p_region_loc);
		const int tx0 = rect_x / ts;
		const int tx1 = (rect_x + rect_w - 1) / ts;
		const int ty0 = rect_y / ts;
		const int ty1 = (rect_y + rect_h - 1) / ts;
		for (int ty = ty0; ty <= ty1; ty++) {
			for (int tx = tx0; tx <= tx1; tx++) {
				Ref<Image> tile = base->get_tile(p_region_loc, Vector2i(tx, ty));
				if (tile.is_null()) {
					continue;
				}
				const bool rf = tile->get_format() == Image::FORMAT_RF;
				const int stride = rf ? 1 : 2;
				const int bx = tx * ts;
				const int by = ty * ts;
				const int x0 = MAX(rect_x, bx);
				const int x1 = MIN(rect_x + rect_w, bx + ts);
				const int y0 = MAX(rect_y, by);
				const int y1 = MIN(rect_y + rect_h, by + ts);
				if (x0 >= x1 || y0 >= y1) {
					continue;
				}
				const float *fdata = reinterpret_cast<const float *>(tile->ptr());
				if (!fdata) {
					continue;
				}
				for (int y = y0; y < y1; y++) {
					float *acc_row = &acc[(y - rect_y) * rect_w];
					const float *trow = fdata + (size_t)(y - by) * ts * stride;
					for (int x = x0; x < x1; x++) {
						acc_row[x - rect_x] = trow[(x - bx) * stride];
					}
				}
			}
		}
	} else if (ctrl_ptr) {
		for (int y = 0; y < rect_h; y++) {
			float *acc_row = &acc[y * rect_w];
			const float *crow = ctrl_ptr + (size_t)(rect_y + y) * rsz;
			for (int x = 0; x < rect_w; x++) {
				acc_row[x] = crow[rect_x + x];
			}
		}
	}

	// Walk overlays bottom->top (topmost wins)
	const int layer_count = _layer_stack->get_layer_count();
	for (int i = 0; i < layer_count; i++) {
		const Pasture3DLayer *layer = _layer_stack->get_layer_ptr(i);
		if (!layer || layer->is_base() || !layer->is_visible() || layer->get_map_type() != TYPE_CONTROL || !layer->has_region(p_region_loc)) {
			continue;
		}
		const int ts = layer->get_region_tile_size(p_region_loc);
		const int tx0 = rect_x / ts;
		const int tx1 = (rect_x + rect_w - 1) / ts;
		const int ty0 = rect_y / ts;
		const int ty1 = (rect_y + rect_h - 1) / ts;
		for (int ty = ty0; ty <= ty1; ty++) {
			for (int tx = tx0; tx <= tx1; tx++) {
				Ref<Image> tile = layer->get_tile(p_region_loc, Vector2i(tx, ty));
				if (tile.is_null()) {
					continue;
				}
				const int bx = tx * ts;
				const int by = ty * ts;
				const int x0 = MAX(rect_x, bx);
				const int x1 = MIN(rect_x + rect_w, bx + ts);
				const int y0 = MAX(rect_y, by);
				const int y1 = MIN(rect_y + rect_h, by + ts);
				if (x0 >= x1 || y0 >= y1) {
					continue;
				}
				const float *fdata = reinterpret_cast<const float *>(tile->ptr());
				if (!fdata) {
					continue;
				}
				const bool rf = tile->get_format() == Image::FORMAT_RF;
				const int stride = rf ? 1 : 2;
				for (int y = y0; y < y1; y++) {
					float *acc_row = &acc[(y - rect_y) * rect_w];
					const float *trow = fdata + (size_t)(y - by) * ts * stride;
					for (int x = x0; x < x1; x++) {
						const int fi = (x - bx) * stride;
						const float w = rf ? 1.f : trow[fi + 1];
						if (w > 0.f) {
							acc_row[x - rect_x] = trow[fi];
						}
					}
				}
			}
		}
	}

	// Write back to control_map
	float *dst_ptr = reinterpret_cast<float *>(control_map->ptrw());
	if (dst_ptr) {
		for (int y = 0; y < rect_h; y++) {
			const float *acc_row = &acc[y * rect_w];
			float *dst_row = dst_ptr + (size_t)(rect_y + y) * rsz;
			for (int x = 0; x < rect_w; x++) {
				const float v = acc_row[x];
				if (!std::isnan(v)) {
					dst_row[rect_x + x] = v;
				}
			}
		}
	}
}

// Color pass — alpha-over by weight. The seed is the dense color base (the hand-authored color map,
// RGBA8, carrying albedo in RGB and roughness in A). Each covered color overlay (walked bottom->top)
// blends its albedo over the accumulator by weight*opacity; the roughness (alpha) channel is preserved
// from the base, since color overlays author albedo + coverage, not roughness.
void Pasture3DData::_composite_color_region(Pasture3DRegion *p_region, const Vector2i &p_region_loc, const Rect2i &p_rect) {
	Ref<Image> color_map = p_region->get_color_map();
	if (color_map.is_null()) {
		return;
	}
	const int rect_x = p_rect.position.x;
	const int rect_y = p_rect.position.y;
	const int rect_w = p_rect.size.x;
	const int rect_h = p_rect.size.y;
	if (rect_w <= 0 || rect_h <= 0) {
		return;
	}
	const int base_idx = _layer_stack->find_base_layer(TYPE_COLOR);
	const Pasture3DLayer *base = base_idx >= 0 ? _layer_stack->get_layer_ptr(base_idx) : nullptr;
	const int rsz = color_map->get_width(); // The region's map size, smaller on a coarse region

	struct AccumColor {
		float r = 0.f;
		float g = 0.f;
		float b = 0.f;
		float a = 1.f; // roughness preserved from base
	};
	std::vector<AccumColor> acc(rect_w * rect_h);

	const uint8_t *col_ptr = color_map->ptr();

	// Seed accumulator from base layer (if present and has region) or fallback to current color_map
	if (base && base->has_region(p_region_loc)) {
		const int ts = base->get_region_tile_size(p_region_loc);
		const int tx0 = rect_x / ts;
		const int tx1 = (rect_x + rect_w - 1) / ts;
		const int ty0 = rect_y / ts;
		const int ty1 = (rect_y + rect_h - 1) / ts;
		for (int ty = ty0; ty <= ty1; ty++) {
			for (int tx = tx0; tx <= tx1; tx++) {
				Ref<Image> tile = base->get_tile(p_region_loc, Vector2i(tx, ty));
				if (tile.is_null()) {
					continue;
				}
				const int bx = tx * ts;
				const int by = ty * ts;
				const int x0 = MAX(rect_x, bx);
				const int x1 = MIN(rect_x + rect_w, bx + ts);
				const int y0 = MAX(rect_y, by);
				const int y1 = MIN(rect_y + rect_h, by + ts);
				if (x0 >= x1 || y0 >= y1) {
					continue;
				}
				const uint8_t *tptr = tile->ptr();
				if (!tptr) {
					continue;
				}
				for (int y = y0; y < y1; y++) {
					AccumColor *acc_row = &acc[(y - rect_y) * rect_w];
					const uint8_t *trow = tptr + (size_t)(y - by) * ts * 4;
					for (int x = x0; x < x1; x++) {
						const int fi = (x - bx) * 4;
						AccumColor &dst = acc_row[x - rect_x];
						dst.r = trow[fi] / 255.f;
						dst.g = trow[fi + 1] / 255.f;
						dst.b = trow[fi + 2] / 255.f;
						dst.a = trow[fi + 3] / 255.f;
					}
				}
			}
		}
	} else if (col_ptr) {
		for (int y = 0; y < rect_h; y++) {
			AccumColor *acc_row = &acc[y * rect_w];
			const uint8_t *crow = col_ptr + (size_t)(rect_y + y) * rsz * 4;
			for (int x = 0; x < rect_w; x++) {
				const int fi = (rect_x + x) * 4;
				AccumColor &dst = acc_row[x];
				dst.r = crow[fi] / 255.f;
				dst.g = crow[fi + 1] / 255.f;
				dst.b = crow[fi + 2] / 255.f;
				dst.a = crow[fi + 3] / 255.f;
			}
		}
	}

	// Walk overlays bottom->top (blend RGB by weight * opacity; roughness in A remains untouched)
	const int layer_count = _layer_stack->get_layer_count();
	for (int i = 0; i < layer_count; i++) {
		const Pasture3DLayer *layer = _layer_stack->get_layer_ptr(i);
		if (!layer || layer->is_base() || !layer->is_visible() || layer->get_map_type() != TYPE_COLOR || !layer->has_region(p_region_loc)) {
			continue;
		}
		const real_t op = layer->get_opacity();
		const int ts = layer->get_region_tile_size(p_region_loc);
		const int tx0 = rect_x / ts;
		const int tx1 = (rect_x + rect_w - 1) / ts;
		const int ty0 = rect_y / ts;
		const int ty1 = (rect_y + rect_h - 1) / ts;
		for (int ty = ty0; ty <= ty1; ty++) {
			for (int tx = tx0; tx <= tx1; tx++) {
				Ref<Image> tile = layer->get_tile(p_region_loc, Vector2i(tx, ty));
				if (tile.is_null()) {
					continue;
				}
				const int bx = tx * ts;
				const int by = ty * ts;
				const int x0 = MAX(rect_x, bx);
				const int x1 = MIN(rect_x + rect_w, bx + ts);
				const int y0 = MAX(rect_y, by);
				const int y1 = MIN(rect_y + rect_h, by + ts);
				if (x0 >= x1 || y0 >= y1) {
					continue;
				}
				const uint8_t *tptr = tile->ptr();
				if (!tptr) {
					continue;
				}
				for (int y = y0; y < y1; y++) {
					AccumColor *acc_row = &acc[(y - rect_y) * rect_w];
					const uint8_t *trow = tptr + (size_t)(y - by) * ts * 4;
					for (int x = x0; x < x1; x++) {
						const int fi = (x - bx) * 4;
						const float w = (trow[fi + 3] / 255.f) * (float)op;
						if (w <= 0.f) {
							continue;
						}
						AccumColor &dst = acc_row[x - rect_x];
						const float cr = trow[fi] / 255.f;
						const float cg = trow[fi + 1] / 255.f;
						const float cb = trow[fi + 2] / 255.f;
						dst.r = dst.r + (cr - dst.r) * w;
						dst.g = dst.g + (cg - dst.g) * w;
						dst.b = dst.b + (cb - dst.b) * w;
					}
				}
			}
		}
	}

	// Write back to color_map
	uint8_t *dst_ptr = color_map->ptrw();
	if (dst_ptr) {
		for (int y = 0; y < rect_h; y++) {
			const AccumColor *acc_row = &acc[y * rect_w];
			uint8_t *dst_row = dst_ptr + (size_t)(rect_y + y) * rsz * 4;
			for (int x = 0; x < rect_w; x++) {
				const int fi = (rect_x + x) * 4;
				const AccumColor &src = acc_row[x];
				dst_row[fi] = (uint8_t)CLAMP(Math::round(src.r * 255.f), 0, 255);
				dst_row[fi + 1] = (uint8_t)CLAMP(Math::round(src.g * 255.f), 0, 255);
				dst_row[fi + 2] = (uint8_t)CLAMP(Math::round(src.b * 255.f), 0, 255);
				dst_row[fi + 3] = (uint8_t)CLAMP(Math::round(src.a * 255.f), 0, 255);
			}
		}
	}
}

// Convenience: composite every active region in full, then a single GPU update for all edits.
void Pasture3DData::composite_regions() {
	if (_layer_stack.is_null()) {
		return;
	}
	Array locations = _regions.keys();
	for (const Vector2i &region_loc : locations) {
		composite_region(region_loc, Rect2i(), false);
	}
	update_maps(TYPE_MAX, false, false);
}

void Pasture3DData::composite_area(const AABB &p_area, const bool p_update) {
	if (_layer_stack.is_null()) {
		return; // Plain terrain: region images already are the source of truth.
	}
	const Vector2i loc_min = get_region_location(p_area.position);
	const Vector2i loc_max = get_region_location(p_area.position + p_area.size);
	for (int y = loc_min.y; y <= loc_max.y; y++) {
		for (int x = loc_min.x; x <= loc_max.x; x++) {
			const Vector2i loc(x, y);
			Pasture3DRegion *region = get_region_ptr(loc);
			if (!region || region->is_deleted()) {
				continue;
			}
			// composite_region clamps the rect to the region; an empty rect would mean the whole region, so
			// skip a region the area only grazes to a zero-width pixel rect (nothing to composite there).
			const Rect2i px_rect = _region_map_rect(p_area, region);
			if (px_rect.has_area()) {
				composite_region(loc, px_rect, p_update);
			}
		}
	}
}

int Pasture3DData::_ensure_typed_base(const MapType p_map_type) {
	if (_layer_stack.is_null() || (p_map_type != TYPE_CONTROL && p_map_type != TYPE_COLOR)) {
		return -1;
	}
	int idx = _layer_stack->find_base_layer(p_map_type);
	if (idx >= 0) {
		return idx;
	}
	// Create the dense base seeded from each region's current (hand-authored) control/color map. The base
	// owns its own buffer so the composite target (the region map) and the seed are distinct (§5.1).
	Ref<Pasture3DLayer> base;
	base.instantiate();
	base->set_layer_name(p_map_type == TYPE_CONTROL ? "Control Base" : "Color Base");
	base->set_map_type(p_map_type);
	base->set_tile_size(_region_size);
	base->set_blend_mode(Pasture3DLayer::REPLACE);
	base->set_base(true);
	base->set_reserved(true); // Internal; not a user-editable layer.
	// Into the stack before its tiles: that is where it learns a coarse region's tile edge.
	idx = _layer_stack->add_layer_ref(base);
	for (const Vector2i &region_loc : _regions.keys()) {
		Pasture3DRegion *region = get_region_ptr(region_loc);
		if (!region || region->is_deleted()) {
			continue;
		}
		Ref<Image> src = region->get_map_ptr(p_map_type);
		const int m = region->get_map_size();
		if (src.is_valid() && src->get_width() == m && src->get_height() == m) {
			base->set_region_image(region_loc, Image::create_from_data(src->get_width(), src->get_height(), src->has_mipmaps(), src->get_format(), src->get_data()));
		}
	}
	base->set_modified(true);
	// A non-Base layer now exists, so the height Base must own its buffer too (live-recomposite safety).
	_unalias_base_layer();
	return idx;
}

void Pasture3DData::_adopt_region_into_bases(Pasture3DRegion *p_region) {
	if (_layer_stack.is_null() || !p_region) {
		return;
	}
	const Vector2i loc = p_region->get_location();
	_sync_region_map_size(loc); // Every region joining the stack passes through here
	const int layer_count = _layer_stack->get_layer_count();
	for (int i = 0; i < layer_count; i++) {
		Pasture3DLayer *base = _layer_stack->get_layer_ptr(i);
		if (!base || !base->is_base() || base->has_region(loc)) {
			continue;
		}
		Ref<Image> src = p_region->get_map_ptr(base->get_map_type());
		if (src.is_null()) {
			continue;
		}
		const int base_ts = base->get_region_tile_size(loc);
		if (src->get_width() != base_ts || src->get_height() != base_ts) {
			// A base synthesized before a region-size change carries a stale tile size (e.g. a stack
			// saved by an older build). An empty base can simply be re-sized to match; one with pixel
			// data can't be fixed here, and silently skipping would leave the region uncovered forever —
			// warn so the mismatch is visible.
			if (base->get_region_locations().is_empty() && !p_region->is_coarse()) {
				base->set_tile_size(src->get_width());
			} else {
				LOG(WARN, "Base layer '", base->get_layer_name(), "' tile size ", base->get_tile_size(),
						" != region size ", src->get_width(), "; region ", loc, " not adopted into the stack");
				continue;
			}
		}
		// A single-layer height Base aliases the region map (zero copy); any other base owns a copy so the
		// composite target and the base source stay distinct (the un-alias invariant, §5.1 / §10.4).
		if (base->get_map_type() == TYPE_HEIGHT && layer_count <= 1) {
			base->set_region_image(loc, src);
		} else {
			base->set_region_image(loc, Image::create_from_data(src->get_width(), src->get_height(), src->has_mipmaps(), src->get_format(), src->get_data()));
		}
	}
}

// Re-map the layer stack's pixel data onto the new region grid (called by change_region_size; see the
// header comment). At this point every layer was emptied and re-sized up front, and base adoption
// during the region re-add seeded each base with a copy of the new region maps — i.e. the flattened
// composite. Two passes over the old snapshot restore the true sources:
//   Bases: blit the old hand-authored base pixels back over the adopted seeds, so the base stays
//     distinct from the composite where overlays cover (the idempotency requirement, §5.1). Areas the
//     old grid never covered keep the seed (sanitized defaults there — correct). A single-layer stack
//     is exempt: its Base aliases the region maps and IS the composite by definition.
//   Overlays: tiles re-key exactly. Every size in play is a power of two, so an old tile lands
//     tile-aligned in the new grid — either 1:1 (tile size unchanged) or split into aligned sub-tiles
//     (the tile size was capped to the new region size).
void Pasture3DData::_migrate_layers_region_size(const int p_old_size, const int p_new_size, const TypedArray<Dictionary> &p_old_tiles, const PackedInt32Array &p_old_tile_sizes) {
	if (_layer_stack.is_null() || p_old_size <= 0) {
		return;
	}
	const int layer_count = _layer_stack->get_layer_count();
	for (int i = 0; i < layer_count && i < p_old_tiles.size(); i++) {
		Pasture3DLayer *layer = _layer_stack->get_layer_ptr(i);
		const Dictionary old_tiles = p_old_tiles[i];
		if (!layer || old_tiles.is_empty()) {
			continue; // Nothing to migrate; an empty base was already covered by adoption.
		}
		const bool is_base = layer->is_base();
		if (is_base && layer_count == 1) {
			// Aliased single-layer Base: adoption re-aliased it onto the new maps, which carry the old
			// (composited == base) heights verbatim. Nothing to restore.
			layer->set_modified(false);
			continue;
		}
		const int ts_old = (int)p_old_tile_sizes[i];
		const int ts_new = layer->get_tile_size();
		if (ts_old <= 0) {
			continue;
		}
		const int chunk = MIN(ts_old, ts_new);
		Dictionary new_tiles = layer->get_tiles(); // Shared ref: base blits land in the layer directly.
		for (const Vector2i &old_loc : old_tiles.keys()) {
			const Dictionary tmap = old_tiles[old_loc];
			for (const Vector2i &tc : tmap.keys()) {
				const Ref<Image> img = tmap[tc];
				if (img.is_null() || img->get_width() != ts_old || img->get_height() != ts_old) {
					continue;
				}
				for (int cy = 0; cy < ts_old; cy += chunk) {
					for (int cx = 0; cx < ts_old; cx += chunk) {
						const Vector2i g = old_loc * p_old_size + tc * ts_old + Vector2i(cx, cy);
						const Vector2i new_loc = V2I_DIVIDE_FLOOR(g, p_new_size);
						const Vector2i local = g - new_loc * p_new_size;
						Dictionary ntmap = new_tiles.get(new_loc, Dictionary());
						if (is_base) {
							// Overwrite the composite-derived seed with the old hand-authored base pixels. No
							// seed here means no active region at this location (e.g. an old deleted region).
							Ref<Image> dst = ntmap.get(V2I_ZERO, Ref<Image>());
							if (dst.is_valid() && dst->get_format() == img->get_format()) {
								dst->blit_rect(img, Rect2i(cx, cy, chunk, chunk), local);
							}
						} else {
							// chunk == ts_new for overlays and both grids align, so a chunk IS one new tile.
							ntmap[local / ts_new] = (chunk == ts_old) ? img : img->get_region(Rect2i(cx, cy, chunk, chunk));
							new_tiles[new_loc] = ntmap;
						}
					}
				}
			}
		}
		if (!is_base) {
			layer->set_tiles(new_tiles);
			layer->gc(); // Split tiles may be fully uncovered; reclaim them.
		}
		layer->set_modified(true);
	}
	LOG(INFO, "Migrated layer stack pixel data from region size ", p_old_size, " to ", p_new_size);
}

///////////////////////////
// Tool API (PASTURE3D_LAYERS_GUIDE.md §8)
///////////////////////////

Vector2i Pasture3DData::_global_to_region_pixel(const Vector3 &p_global_position, Vector2i &r_region_loc) const {
	r_region_loc = get_region_location(p_global_position);
	Vector2i global_offset = r_region_loc * _region_size;
	Vector3 descaled_pos = p_global_position / _vertex_spacing;
	Vector2i img_pos = Vector2i(descaled_pos.x - global_offset.x, descaled_pos.z - global_offset.y);
	return img_pos.clamp(V2I_ZERO, V2I(_region_size - 1));
}

bool Pasture3DData::_layer_pixel(const Pasture3DRegion *p_region, const Vector2i &p_fine, const bool p_lattice_only, Vector2i &r_px) const {
	const int r = p_region->get_texel_ratio();
	if (r == 1) {
		r_px = p_fine;
		return true;
	}
	if (p_lattice_only && (p_fine.x % r != 0 || p_fine.y % r != 0)) {
		return false;
	}
	r_px = Vector2i(p_fine.x / r, p_fine.y / r); // p_fine is region-local, so non-negative
	return true;
}

Rect2i Pasture3DData::_region_map_rect(const AABB &p_area, const Pasture3DRegion *p_region) const {
	const Rect2i fine = _region_pixel_rect(p_area, p_region->get_location());
	const int r = p_region->get_texel_ratio();
	if (r == 1 || !fine.has_area()) {
		return fine;
	}
	const Vector2i lo((fine.position.x + r - 1) / r, (fine.position.y + r - 1) / r);
	const Vector2i hi((fine.get_end().x + r - 1) / r, (fine.get_end().y + r - 1) / r);
	return Rect2i(lo, hi - lo);
}

void Pasture3DData::_sync_region_map_size(const Vector2i &p_region_loc) {
	if (_layer_stack.is_null()) {
		return;
	}
	const Pasture3DRegion *region = get_region_ptr(p_region_loc);
	_layer_stack->set_region_map_size(p_region_loc, region && region->is_coarse() ? region->get_map_size() : 0);
}

void Pasture3DData::_sync_region_map_sizes() {
	if (_layer_stack.is_null()) {
		return;
	}
	for (const Vector2i &loc : _regions.keys()) {
		_sync_region_map_size(loc);
	}
}

int Pasture3DData::find_layer_by_owner(const String &p_owner_id) const {
	return _layer_stack.is_valid() ? _layer_stack->find_layer_by_owner(p_owner_id) : -1;
}

int Pasture3DData::create_owned_layer(const String &p_owner_id, const String &p_name, const int p_blend_mode) {
	return create_owned_layer_typed(p_owner_id, p_name, p_blend_mode, TYPE_HEIGHT);
}

int Pasture3DData::create_owned_layer_typed(const String &p_owner_id, const String &p_name, const int p_blend_mode, const int p_map_type) {
	if (!ensure_layer_stack()) {
		LOG(ERROR, "Cannot create owned layer '", p_name, "': no region data to anchor a Base layer");
		return -1;
	}
	if (p_map_type < 0 || p_map_type >= TYPE_MAX) {
		LOG(ERROR, "Invalid map type ", p_map_type, " for owned layer '", p_name, "'");
		return -1;
	}
	// Idempotent: re-use the existing reserved layer for this owner if it is already present.
	int existing = _layer_stack->find_layer_by_owner(p_owner_id);
	if (existing >= 0) {
		return existing;
	}
	// Control/color overlays need a dense base of their type so compositing has a hand-authored source
	// distinct from the region map it writes (the idempotency requirement, §5.1).
	if (p_map_type == TYPE_CONTROL || p_map_type == TYPE_COLOR) {
		_ensure_typed_base((MapType)p_map_type);
	}
	int idx = _layer_stack->add_layer(p_name, Pasture3DLayer::BlendMode(p_blend_mode));
	if (idx < 0) {
		return -1;
	}
	Pasture3DLayer *layer = _layer_stack->get_layer_ptr(idx);
	if (layer) {
		layer->set_map_type((MapType)p_map_type); // Before any tiles: picks the tile format (RGF / RGBA8).
		layer->set_owner_id(p_owner_id);
		layer->set_reserved(true); // Tool-owned: user sculpt strokes are blocked (§6).
	}
	if (idx > 0) {
		// First non-Base layer: the Base must own its buffer so live re-compositing stays idempotent.
		_unalias_base_layer();
	}
	// Only reached when a layer was genuinely created — the idempotent "owner already has one" path
	// returned above. A tool bakes constantly, so firing this on every _ensure_layer_for would rebuild
	// the Layers dock's rows continuously (and eat a rename in progress).
	emit_signal("layers_changed");
	return idx;
}

void Pasture3DData::set_height_on_layer(const int p_layer_id, const Vector3 &p_global_position, const real_t p_height, const real_t p_weight, const bool p_composite) {
	Pasture3DLayer *layer = _layer_stack.is_valid() ? _layer_stack->get_layer_ptr(p_layer_id) : nullptr;
	if (!layer) {
		// Backward-compat: no stack / invalid layer => write the region image directly (§8.3).
		set_height(p_global_position, p_height);
		return;
	}
	Vector2i region_loc;
	Vector2i img_pos = _global_to_region_pixel(p_global_position, region_loc);
	Pasture3DRegion *region = get_region_ptr(region_loc);
	if (!region || region->is_deleted()) {
		return; // No region here; skip silently (the tool may sweep beyond the terrain bounds).
	}
	if (!_layer_pixel(region, img_pos, true, img_pos)) {
		return; // Off a coarse region's lattice: its texel is written at its own vertex
	}
	layer->set_sample(region_loc, img_pos, p_height, p_weight);
	if (p_composite) {
		composite_region(region_loc, Rect2i(img_pos, V2I(1)), false);
	}
	region->set_modified(true); // The composited runtime image changed; persist it on save.
}

void Pasture3DData::add_height_on_layer(const int p_layer_id, const Vector3 &p_global_position, const real_t p_delta, const real_t p_weight, const bool p_composite) {
	Pasture3DLayer *layer = _layer_stack.is_valid() ? _layer_stack->get_layer_ptr(p_layer_id) : nullptr;
	if (!layer) {
		set_height(p_global_position, get_height(p_global_position) + p_delta);
		return;
	}
	Vector2i region_loc;
	Vector2i img_pos = _global_to_region_pixel(p_global_position, region_loc);
	Pasture3DRegion *region = get_region_ptr(region_loc);
	if (!region || region->is_deleted()) {
		return;
	}
	if (!_layer_pixel(region, img_pos, true, img_pos)) {
		return; // A delta applied at every fine vertex would reach a coarse texel r^2 times
	}
	// Accumulate within this layer (uncovered reads as 0); the blend mode decides how it stacks below.
	real_t current = layer->get_weight(region_loc, img_pos) > 0.f ? layer->get_value(region_loc, img_pos) : 0.f;
	layer->set_sample(region_loc, img_pos, current + p_delta, p_weight);
	if (p_composite) {
		composite_region(region_loc, Rect2i(img_pos, V2I(1)), false);
	}
	region->set_modified(true);
}

real_t Pasture3DData::get_layer_height(const int p_layer_id, const Vector3 &p_global_position) const {
	Pasture3DLayer *layer = _layer_stack.is_valid() ? _layer_stack->get_layer_ptr(p_layer_id) : nullptr;
	if (!layer) {
		return NAN;
	}
	Vector2i region_loc;
	Vector2i img_pos = _global_to_region_pixel(p_global_position, region_loc);
	const Pasture3DRegion *region = get_region_ptr(region_loc);
	if (region) {
		_layer_pixel(region, img_pos, false, img_pos);
	}
	return layer->get_value(region_loc, img_pos);
}

void Pasture3DData::set_control_on_layer(const int p_layer_id, const Vector3 &p_global_position, const int p_control, const real_t p_weight, const bool p_composite) {
	Pasture3DLayer *layer = _layer_stack.is_valid() ? _layer_stack->get_layer_ptr(p_layer_id) : nullptr;
	if (!layer || layer->get_map_type() != TYPE_CONTROL) {
		// Backward-compat: no stack / wrong layer => write the region control map directly (§8.3).
		set_control(p_global_position, uint32_t(p_control));
		return;
	}
	Vector2i region_loc;
	Vector2i img_pos = _global_to_region_pixel(p_global_position, region_loc);
	Pasture3DRegion *region = get_region_ptr(region_loc);
	if (!region || region->is_deleted()) {
		return;
	}
	_layer_pixel(region, img_pos, false, img_pos); // Control and colour take the texel under the point
	// Control is a packed uint32 stored as float bits in the R channel (same encoding as the region map).
	layer->set_sample(region_loc, img_pos, as_float(uint32_t(p_control)), p_weight);
	if (p_composite) {
		composite_region(region_loc, Rect2i(img_pos, V2I(1)), false);
	}
	region->set_modified(true);
}

void Pasture3DData::set_hole_on_layer(const int p_layer_id, const Vector3 &p_global_position, const bool p_hole) {
	Pasture3DLayer *layer = _layer_stack.is_valid() ? _layer_stack->get_layer_ptr(p_layer_id) : nullptr;
	if (!layer || layer->get_map_type() != TYPE_CONTROL) {
		set_control_hole(p_global_position, p_hole); // Fallback: destructive carve into the region map.
		return;
	}
	// Author the FULL control value (the composited control here, with the hole bit set) so the
	// topmost-covered-wins composite preserves texture/nav/etc and only flips the hole bit. Reading the
	// live composite picks up the hand-authored base (no hole), so a clear + repaint is idempotent.
	uint32_t control = get_control(p_global_position);
	if (control == UINT32_MAX) {
		control = 0; // No data here yet; start from an empty control word.
	}
	control = (control & ~(0x1 << 2)) | enc_hole(p_hole);
	set_control_on_layer(p_layer_id, p_global_position, int(control), 1.f);
}

void Pasture3DData::set_color_on_layer(const int p_layer_id, const Vector3 &p_global_position, const Color &p_color, const real_t p_weight, const bool p_composite) {
	Pasture3DLayer *layer = _layer_stack.is_valid() ? _layer_stack->get_layer_ptr(p_layer_id) : nullptr;
	if (!layer || layer->get_map_type() != TYPE_COLOR) {
		set_color(p_global_position, p_color); // Backward-compat: write the region color map directly.
		return;
	}
	Vector2i region_loc;
	Vector2i img_pos = _global_to_region_pixel(p_global_position, region_loc);
	Pasture3DRegion *region = get_region_ptr(region_loc);
	if (!region || region->is_deleted()) {
		return;
	}
	_layer_pixel(region, img_pos, false, img_pos);
	layer->set_sample_color(region_loc, img_pos, p_color, p_weight);
	if (p_composite) {
		composite_region(region_loc, Rect2i(img_pos, V2I(1)), false);
	}
	region->set_modified(true);
}

// The texels a sink grid cell covers along one axis: every texel whose vertex `px * vs` lies in the cell's
// half-open box [p_lo, p_hi). Returns false when the cell holds none (a cell finer than a texel).
//
// ---- WHY A CELL WRITES A RANGE AND NOT ONE TEXEL ----
//
// It wrote one: the texel under its centre. That is right only while a cell is one texel wide. A brush
// baking at `bake_scale` 2 hands the sinks a grid twice as coarse as the terrain, so every other texel
// on each axis was never written -- three in four uncovered -- and the layer showed as a field of dots
// over whatever the base held (demo island, 2026-11-12). At 1:1 the range is exactly the old texel,
// whichever way the grid is aligned: a brush's cell is centred on its vertex, a gate's starts at it, and
// both boxes hold that vertex and no other.
//
// The write goes through `(px + 0.5) * vs`, the middle of the texel's world span, so the truncation in
// `_global_to_region_pixel` cannot land one texel short on a vertex spacing that is not exact in floats.
static inline bool sink_cell_texels(const double p_lo, const double p_hi, const double p_vs, int64_t &r_a, int64_t &r_b) {
	r_a = (int64_t)Math::ceil(p_lo / p_vs);
	r_b = (int64_t)Math::ceil(p_hi / p_vs) - 1;
	return r_b >= r_a;
}

int Pasture3DData::set_colors_on_layer_grid(const int p_layer_id, const Rect2 &p_rect, const int p_gw, const int p_gh,
		const PackedFloat32Array &p_mask, const float p_eps, const PackedColorArray &p_colors, const Color &p_fallback) {
	const int n = (p_gw > 0 ? p_gw : 0) * (p_gh > 0 ? p_gh : 0);
	if (n == 0 || p_mask.size() != n) {
		return 0;
	}
	const float *mask = p_mask.ptr();
	const int nc = (int)p_colors.size();
	const double vs = (double)_vertex_spacing;
	const double sx = (double)p_rect.size.x / (double)p_gw;
	const double sz = (double)p_rect.size.y / (double)p_gh;
	int written = 0;
	for (int iz = 0; iz < p_gh; iz++) {
		const double z0 = (double)p_rect.position.y + (double)iz * sz;
		int64_t pz0, pz1;
		if (!sink_cell_texels(z0, z0 + sz, vs, pz0, pz1)) {
			continue;
		}
		for (int ix = 0; ix < p_gw; ix++) {
			const int i = iz * p_gw + ix;
			if (!(mask[i] > p_eps)) {
				continue;
			}
			const double x0 = (double)p_rect.position.x + (double)ix * sx;
			int64_t px0, px1;
			if (!sink_cell_texels(x0, x0 + sx, vs, px0, px1)) {
				continue;
			}
			// The cell's COVERAGE is mask x the colour's alpha: the compositor lerps a colour layer by its weight,
			// so a feathered mask feathers the colour into what lies beneath. Graph colours are premultiplied (a
			// Blend lerps RGBA together), so RGB is divided back out; a transparent colour -- Color Input --
			// covers nothing and leaves what lies beneath. Mirrors Pasture3DGraphChannelSinks.coverage_color.
			// At or under eps the cell stays uncovered.
			const Color src = i < nc ? p_colors[i] : p_fallback;
			const float ca = CLAMP(src.a, 0.f, 1.f);
			const real_t w = MIN(mask[i], 1.f) * ca;
			if (!(w > p_eps)) {
				continue;
			}
			const Color c(CLAMP(src.r / ca, 0.f, 1.f), CLAMP(src.g / ca, 0.f, 1.f), CLAMP(src.b / ca, 0.f, 1.f), 1.f);
			for (int64_t pz = pz0; pz <= pz1; pz++) {
				for (int64_t px = px0; px <= px1; px++) {
					set_color_on_layer(p_layer_id, Vector3((px + 0.5) * vs, 0.0, (pz + 0.5) * vs), c, w, false);
				}
			}
			written++;
		}
	}
	return written;
}

int Pasture3DData::set_controls_on_layer_grid(const int p_layer_id, const Rect2 &p_rect, const int p_gw, const int p_gh,
		const PackedFloat32Array &p_mask, const float p_eps, const bool p_preserve_base, const int p_base,
		const int p_overlay, const float p_blend, const PackedFloat32Array &p_blend_field) {
	const int n = (p_gw > 0 ? p_gw : 0) * (p_gh > 0 ? p_gh : 0);
	if (n == 0 || p_mask.size() != n || p_overlay < 0 || p_overlay > 31) {
		return 0;
	}
	const float *mask = p_mask.ptr();
	const int nb = (int)p_blend_field.size();
	const double vs = (double)_vertex_spacing;
	const double sx = (double)p_rect.size.x / (double)p_gw;
	const double sz = (double)p_rect.size.y / (double)p_gh;
	int written = 0;
	for (int iz = 0; iz < p_gh; iz++) {
		const double z0 = (double)p_rect.position.y + (double)iz * sz;
		int64_t pz0, pz1;
		if (!sink_cell_texels(z0, z0 + sz, vs, pz0, pz1)) {
			continue;
		}
		for (int ix = 0; ix < p_gw; ix++) {
			const int i = iz * p_gw + ix;
			if (!(mask[i] > p_eps)) {
				continue;
			}
			const double x0 = (double)p_rect.position.x + (double)ix * sx;
			int64_t px0, px1;
			if (!sink_cell_texels(x0, x0 + sx, vs, px0, px1)) {
				continue;
			}
			const double blend = CLAMP((double)(i < nb ? p_blend_field[i] : p_blend), 0.0, 1.0);
			const int blend_int = CLAMP((int)Math::round(blend * 255.0), 0, 255);
			bool any = false;
			// Per TEXEL, not per cell: the carried bits and a preserved base are read from the word beneath
			// each texel, which differs across a coarse cell.
			for (int64_t pz = pz0; pz <= pz1; pz++) {
				for (int64_t px = px0; px <= px1; px++) {
					const Vector3 pos((px + 0.5) * vs, 0.0, (pz + 0.5) * vs);
					uint32_t below = get_control(pos);
					if (below == UINT32_MAX) {
						below = 0;
					}
					const int base_id = p_preserve_base ? (int)get_base(below) : p_base;
					if (base_id < 0 || base_id > 31) {
						continue;
					}
					const uint32_t word = enc_base((uint8_t)base_id) | enc_overlay((uint8_t)p_overlay) |
							enc_blend((uint8_t)blend_int) | (below & 0x3FFF);
					set_control_on_layer(p_layer_id, pos, (int)word, 1.f, false);
					any = true;
				}
			}
			if (any) {
				written++;
			}
		}
	}
	return written;
}

Rect2i Pasture3DData::_region_pixel_rect(const AABB &p_area, const Vector2i &p_region_loc) const {
	Vector3 mn = p_area.position / _vertex_spacing;
	Vector3 mx = (p_area.position + p_area.size) / _vertex_spacing;
	Vector2i region_offset = p_region_loc * _region_size;
	// Floor the min and ceil the max so a tile is dropped even on partial coverage.
	Vector2i local_min(Math::floor(mn.x) - region_offset.x, Math::floor(mn.z) - region_offset.y);
	Vector2i local_max(Math::ceil(mx.x) - region_offset.x, Math::ceil(mx.z) - region_offset.y);
	local_min = local_min.clamp(V2I_ZERO, V2I(_region_size));
	local_max = local_max.clamp(V2I_ZERO, V2I(_region_size));
	return Rect2i(local_min, local_max - local_min);
}

void Pasture3DData::clear_layer_in_area(const int p_layer_id, const AABB &p_area, const bool p_composite) {
	Pasture3DLayer *layer = _layer_stack.is_valid() ? _layer_stack->get_layer_ptr(p_layer_id) : nullptr;
	if (!layer) {
		return; // No stack / invalid layer: nothing to clear (plain-terrain writes go to the Base image).
	}
	// A layer tiled at region granularity has one tile per region; sub-tile clearing then degrades to
	// clearing that whole tile. Sub-tiled layers (the default) drop only the tiles the AABB overlaps. A coarse
	// region's tile covers more ground than the caller's tile-aligned box, so there only the texels in the
	// box lose their coverage.
	Vector3 mn = p_area.position;
	Vector3 mx = p_area.position + p_area.size;
	Vector2i loc_min = get_region_location(mn);
	Vector2i loc_max = get_region_location(mx);
	bool any = false;
	for (int y = loc_min.y; y <= loc_max.y; y++) {
		for (int x = loc_min.x; x <= loc_max.x; x++) {
			const Vector2i loc(x, y);
			if (!layer->has_region(loc)) {
				continue;
			}
			Pasture3DRegion *region = get_region_ptr(loc);
			if (!region || region->is_deleted()) {
				continue;
			}
			bool cleared = false;
			const bool coarse = region->is_coarse();
			const int ts = layer->get_region_tile_size(loc);
			const bool region_granular = !coarse && ts >= _region_size;
			const Rect2i px_rect = region_granular ? Rect2i() : _region_map_rect(p_area, region);
			if (region_granular) {
				layer->clear_region(loc);
				cleared = true;
			} else if (coarse) {
				cleared = layer->clear_samples_in_rect(loc, px_rect);
			} else {
				cleared = layer->clear_tiles_in_rect(loc, px_rect);
			}
			if (cleared) {
				if (p_composite) {
					// Recomposite ONLY the dropped tiles' span (the pixel rect grown to tile boundaries),
					// not the whole region — the whole-region recomposite was the dirty-rect bottleneck.
					// Tiles NOT overlapping the AABB (e.g. a co-located feature in another sub-tile) keep
					// their existing composite. An empty rect (region-granular) means the whole region.
					Rect2i comp_rect; // empty => whole region
					if (coarse) {
						comp_rect = px_rect;
					} else if (!region_granular && px_rect.has_area()) {
						const int x0 = (px_rect.position.x / ts) * ts;
						const int y0 = (px_rect.position.y / ts) * ts;
						const int x1 = ((px_rect.position.x + px_rect.size.x + ts - 1) / ts) * ts;
						const int y1 = ((px_rect.position.y + px_rect.size.y + ts - 1) / ts) * ts;
						comp_rect = Rect2i(x0, y0, x1 - x0, y1 - y0);
					}
					composite_region(loc, comp_rect, false);
				}
				region->set_modified(true);
				any = true;
			}
		}
	}
	if (any) {
		LOG(DEBUG, "Cleared layer ", p_layer_id, " in regions overlapping ", p_area);
	}
}

void Pasture3DData::gc_layer(const int p_layer_id) {
	Pasture3DLayer *layer = _layer_stack.is_valid() ? _layer_stack->get_layer_ptr(p_layer_id) : nullptr;
	if (layer) {
		layer->gc();
	}
}

void Pasture3DData::set_active_layer(const int p_layer_id) {
	if (_layer_stack.is_valid()) {
		_layer_stack->set_active_layer(p_layer_id);
	}
}

void Pasture3DData::set_pixel(const MapType p_map_type, const Vector3 &p_global_position, const Color &p_pixel) {
	if (p_map_type < 0 || p_map_type >= TYPE_MAX) {
		LOG(ERROR, "Specified map type out of range");
		return;
	}
	Vector2i region_loc = get_region_location(p_global_position);
	Pasture3DRegion *region = get_region_ptr(region_loc);
	if (!region) {
		LOG(ERROR, "No active region found at: ", p_global_position);
		return;
	}
	if (region->is_deleted()) {
		LOG(ERROR, "No active region found at: ", p_global_position);
		return;
	}
	// On a coarse region this writes the lattice texel at or before the position.
	const Vector2i img_pos = region->world_to_pixel(p_global_position, _vertex_spacing);
	Image *map = region->get_map_ptr(p_map_type);
	if (map) {
		map->set_pixelv(img_pos, p_pixel);
		region->set_modified(true);
	}
}

Color Pasture3DData::get_pixel(const MapType p_map_type, const Vector3 &p_global_position) const {
	if (p_map_type < 0 || p_map_type >= TYPE_MAX) {
		LOG(ERROR, "Specified map type out of range");
		return COLOR_NAN;
	}
	Vector2i region_loc = get_region_location(p_global_position);
	const Pasture3DRegion *region = get_region_ptr(region_loc);
	if (!region) {
		return COLOR_NAN;
	}
	if (region->is_deleted()) {
		return COLOR_NAN;
	}
	// Nearest-below lattice texel. Heights on a coarse region are interpolated by get_height instead.
	const Vector2i img_pos = region->world_to_pixel(p_global_position, _vertex_spacing);
	Image *map = region->get_map_ptr(p_map_type);
	if (map) {
		return map->get_pixelv(img_pos);
	} else {
		return COLOR_NAN;
	}
}

real_t Pasture3DData::get_height(const Vector3 &p_global_position) const {
	if (is_hole(get_control(p_global_position))) {
		return NAN;
	}
	Vector3 pos = p_global_position;
	const real_t &step = _vertex_spacing;
	pos.y = 0.f;
	// The vertex at or before the position, as get_pixel always chose it.
	const Vector2i v00(int(Math::floor(pos.x / step)), int(Math::floor(pos.z / step)));
	// Round to nearest vertex
	Vector3 pos_round = pos.snapped(Vector3(step, 0.f, step));
	// If requested position is close to a vertex, return its height
	if ((pos - pos_round).length_squared() < 0.0001f) {
		return get_height_at_vertex(Vector2i(int(Math::round(pos.x / step)), int(Math::round(pos.z / step))));
	} else {
		// Otherwise, bilinearly interpolate 4 surrounding vertices. On a coarse region each vertex is itself
		// bilinear on the coarse lattice, and a fine cell lies inside one coarse cell, so this is exactly the
		// coarse bilinear surface.
		Vector3 pos00 = Vector3(v00.x * step, 0.f, v00.y * step);
		real_t ht00 = get_height_at_vertex(v00);
		real_t ht01 = get_height_at_vertex(v00 + Vector2i(0, 1));
		real_t ht10 = get_height_at_vertex(v00 + Vector2i(1, 0));
		real_t ht11 = get_height_at_vertex(v00 + Vector2i(1, 1));
		Vector3 pos11 = pos00 + Vector3(step, 0.f, step);
		return bilerp(ht00, ht01, ht10, ht11, pos00, pos11, pos);
	}
}

real_t Pasture3DData::get_height_at_vertex(const Vector2i &p_vertex) const {
	const Vector2i loc = V2I_DIVIDE_FLOOR(p_vertex, _region_size);
	const Pasture3DRegion *region = get_region_ptr(loc);
	if (!region || region->is_deleted()) {
		return NAN;
	}
	const Vector2i fine = p_vertex - loc * _region_size;
	if (region->is_coarse()) {
		return _coarse_height(region, loc, fine);
	}
	const Image *map = region->get_map_ptr(TYPE_HEIGHT);
	return map ? map->get_pixelv(fine).r : NAN;
}

real_t Pasture3DData::_coarse_height(const Pasture3DRegion *p_region, const Vector2i &p_region_loc, const Vector2i &p_fine) const {
	const Image *map = p_region->get_map_ptr(TYPE_HEIGHT);
	if (!map) {
		return NAN;
	}
	const int r = p_region->get_texel_ratio();
	const int m = p_region->get_map_size();
	const Vector2i i0(p_fine.x / r, p_fine.y / r);
	const Vector2i rem = p_fine - i0 * r;
	// A lattice corner past the far edge is the neighbour's vertex. With no neighbour there, hold the edge.
	auto corner = [&](const int ix, const int iy) -> real_t {
		if (ix < m && iy < m) {
			return map->get_pixel(ix, iy).r;
		}
		const real_t h = get_height_at_vertex(p_region_loc * _region_size + Vector2i(ix * r, iy * r));
		return std::isnan(h) ? map->get_pixel(MIN(ix, m - 1), MIN(iy, m - 1)).r : h;
	};
	if (rem == V2I_ZERO) {
		return corner(i0.x, i0.y);
	}
	const real_t tx = real_t(rem.x) / real_t(r);
	const real_t ty = real_t(rem.y) / real_t(r);
	const real_t h00 = corner(i0.x, i0.y);
	const real_t h10 = rem.x ? corner(i0.x + 1, i0.y) : h00;
	const real_t h01 = rem.y ? corner(i0.x, i0.y + 1) : h00;
	const real_t h11 = (rem.x && rem.y) ? corner(i0.x + 1, i0.y + 1) : (rem.x ? h10 : h01);
	return Math::lerp(Math::lerp(h00, h10, tx), Math::lerp(h01, h11, tx), ty);
}

Ref<Image> Pasture3DData::_gpu_map(const Pasture3DRegion *p_region, const MapType p_type) const {
	const Ref<Image> map = p_region->get_map(p_type);
	const int store = get_coarse_store_ratio();
	const int r = p_region->get_texel_ratio();
	if (!p_region->is_coarse() || map.is_null() || store == 0 || r == store) {
		return map;
	}
	// Coarser than the coarse arrays: a copy at their ratio. The shader reads height only at this region's
	// lattice texels, which are exact; between them the copy is the CPU's bilinear surface. Control and
	// colour repeat the cell at or before, as the CPU reads them.
	const int n = _region_size / store;
	const int q = r / store;
	const Vector2i loc = p_region->get_location();
	Ref<Image> up = Image::create_empty(n, n, false, map->get_format());
	for (int y = 0; y < n; y++) {
		for (int x = 0; x < n; x++) {
			if (p_type == TYPE_HEIGHT) {
				up->set_pixel(x, y, Color(_coarse_height(p_region, loc, Vector2i(x * store, y * store)), 0.f, 0.f, 1.f));
			} else {
				up->set_pixel(x, y, map->get_pixel(x / q, y / q));
			}
		}
	}
	if (p_type == TYPE_COLOR && map->has_mipmaps()) {
		up->generate_mipmaps();
	}
	return up;
}

Ref<Image> Pasture3DData::_full_size_map(const Pasture3DRegion *p_region, const MapType p_type) const {
	const Ref<Image> map = p_region->get_map(p_type);
	if (!p_region->is_coarse() || map.is_null()) {
		return map;
	}
	// Sampled as the CPU samples, so an export is what get_height and get_pixel answer.
	const int rs = _region_size;
	const int r = p_region->get_texel_ratio();
	const Vector2i loc = p_region->get_location();
	Ref<Image> up = Image::create_empty(rs, rs, false, map->get_format());
	for (int y = 0; y < rs; y++) {
		for (int x = 0; x < rs; x++) {
			if (p_type == TYPE_HEIGHT) {
				up->set_pixel(x, y, Color(_coarse_height(p_region, loc, Vector2i(x, y)), 0.f, 0.f, 1.f));
			} else {
				up->set_pixel(x, y, map->get_pixel(x / r, y / r));
			}
		}
	}
	return up;
}

void Pasture3DData::_resample_region(Pasture3DRegion *p_region, const Vector2i &p_region_loc, const int p_ratio) {
	const int rs = _region_size;
	const int r0 = p_region->get_texel_ratio();
	const int r1 = p_ratio;
	const int m1 = rs / r1;
	const Image *old_h = p_region->get_map_ptr(TYPE_HEIGHT);
	const Image *old_c = p_region->get_map_ptr(TYPE_CONTROL);
	const Image *old_col = p_region->get_map_ptr(TYPE_COLOR);
	if (!old_h || !old_c || !old_col) {
		LOG(ERROR, "Region ", p_region_loc, " is missing a map; cannot resample");
		return;
	}
	// Height: the surface the CPU answers today at each fine vertex (neighbours included on a coarse
	// region), clamped to the region.
	auto H = [&](int fx, int fy) -> real_t {
		fx = CLAMP(fx, 0, rs - 1);
		fy = CLAMP(fy, 0, rs - 1);
		return r0 > 1 ? _coarse_height(p_region, p_region_loc, Vector2i(fx, fy)) : old_h->get_pixel(fx, fy).r;
	};
	Ref<Image> h = Image::create_empty(m1, m1, false, FORMAT[TYPE_HEIGHT]);
	Ref<Image> c = Image::create_empty(m1, m1, false, FORMAT[TYPE_CONTROL]);
	Ref<Image> col = Image::create_empty(m1, m1, false, FORMAT[TYPE_COLOR]);
	const int half = r1 / 2;
	for (int jy = 0; jy < m1; jy++) {
		for (int jx = 0; jx < m1; jx++) {
			const int fx = jx * r1;
			const int fy = jy * r1;
			// Height. Coarsening: a box of width r1 centred on the lattice vertex, half weight on its two end
			// vertices so the weights sum to r1 per axis. Refining: the surface at the vertex.
			real_t hv;
			if (r1 > r0) {
				double sum = 0.0;
				for (int dy = -half; dy <= half; dy++) {
					const double wy = (dy == -half || dy == half) ? 0.5 : 1.0;
					for (int dx = -half; dx <= half; dx++) {
						const double wx = (dx == -half || dx == half) ? 0.5 : 1.0;
						sum += wx * wy * double(H(fx + dx, fy + dy));
					}
				}
				hv = real_t(sum / double(r1 * r1));
			} else {
				hv = H(fx, fy);
			}
			h->set_pixel(jx, jy, Color(hv, 0.f, 0.f, 1.f));
			// Control is bit-packed and cannot be averaged: the texel at the lattice vertex.
			c->set_pixel(jx, jy, old_c->get_pixel(fx / r0, fy / r0));
			// Colour covers a cell, [j * r1, (j + 1) * r1): the mean of the old texels in it when coarsening.
			if (r1 > r0) {
				const int a = fx / r0;
				const int b = (fx + r1 - 1) / r0;
				const int ay = fy / r0;
				const int by = (fy + r1 - 1) / r0;
				Color acc(0.f, 0.f, 0.f, 0.f);
				for (int y = ay; y <= by; y++) {
					for (int x = a; x <= b; x++) {
						acc += old_col->get_pixel(x, y);
					}
				}
				col->set_pixel(jx, jy, acc / real_t((b - a + 1) * (by - ay + 1)));
			} else {
				col->set_pixel(jx, jy, old_col->get_pixel(fx / r0, fy / r0));
			}
		}
	}
	col->generate_mipmaps();
	p_region->set_texel_ratio(r1);
	p_region->set_height_map(h);
	p_region->set_control_map(c);
	p_region->set_color_map(col);
}

Ref<Pasture3DRegionType> Pasture3DData::load_region_type(const String &p_path) const {
	const String path = p_path.is_empty() ? String(Pasture3DRegionType::STANDARD_PATH) : p_path;
	if (_type_cache.has(path)) {
		return _type_cache[path];
	}
	Ref<Pasture3DRegionType> type;
	if (ResourceLoader::get_singleton()->exists(path)) {
		type = ResourceLoader::get_singleton()->load(path);
	}
	if (type.is_null()) {
		// A missing type is Standard. A coarse region of it then reads as mismatched, not converted.
		if (path != String(Pasture3DRegionType::STANDARD_PATH)) {
			LOG(WARN, "Region type ", path, " not found; its regions are treated as Standard");
		}
		if (_fallback_standard.is_null()) {
			_fallback_standard.instantiate();
		}
		type = _fallback_standard;
	}
	_type_cache[path] = type;
	return type;
}

Ref<Pasture3DRegionType> Pasture3DData::get_region_type_of(const Pasture3DRegion *p_region) const {
	return p_region ? load_region_type(p_region->get_type_path()) : Ref<Pasture3DRegionType>();
}

Ref<Pasture3DRegionType> Pasture3DData::get_region_type(const Vector2i &p_region_loc) const {
	return get_region_type_of(get_region_ptr(p_region_loc));
}

bool Pasture3DData::is_region_type_mismatched(const Vector2i &p_region_loc) const {
	const Pasture3DRegion *region = get_region_ptr(p_region_loc);
	return region && region->get_texel_ratio() != get_region_type_of(region)->get_texel_ratio();
}

bool Pasture3DData::region_has_collision(const Pasture3DRegion *p_region) const {
	return p_region && get_region_type_of(p_region)->get_collision();
}

bool Pasture3DData::region_keeps_instances(const Pasture3DRegion *p_region) const {
	return p_region && get_region_type_of(p_region)->get_instancer_mode() == Pasture3DRegionType::INSTANCER_KEEP;
}

Error Pasture3DData::set_region_locked(const Vector2i &p_region_loc, const bool p_locked) {
	Pasture3DRegion *region = get_region_ptr(p_region_loc);
	if (!region || region->is_deleted()) {
		LOG(ERROR, "No region at ", p_region_loc);
		return ERR_DOES_NOT_EXIST;
	}
	region->set_locked(p_locked);
	return OK;
}

bool Pasture3DData::is_region_locked(const Vector2i &p_region_loc) const {
	const Pasture3DRegion *region = get_region_ptr(p_region_loc);
	return region && region->is_locked();
}

Dictionary Pasture3DData::_resample_layer_tiles(const Pasture3DLayer *p_layer, const Dictionary &p_tiles, const int p_ts0,
		const int p_r0, const int p_r1, const int p_ts1) const {
	Dictionary out;
	if (p_tiles.is_empty()) {
		return out;
	}
	const int rs = _region_size;
	const int m0 = rs / p_r0;
	const int m1 = rs / p_r1;
	const MapType type = p_layer->get_map_type();
	Image::Format fmt = Image::FORMAT_MAX;
	for (const Vector2i &coord : Array(p_tiles.keys())) {
		const Ref<Image> t = p_tiles[coord];
		if (t.is_valid()) {
			fmt = t->get_format();
			break;
		}
	}
	if (fmt == Image::FORMAT_MAX) {
		return out;
	}
	const bool rgba = fmt == Image::FORMAT_RGBA8;
	const bool rf = fmt == Image::FORMAT_RF;
	// The overlay's coverage, or none: a Base (and any RF tile) is always covered, and a colour Base's alpha
	// is roughness, not coverage.
	const bool has_cov = !p_layer->is_base() && !rf;
	// An old texel; an absent tile reads uncovered.
	auto old_px = [&](int x, int y) -> Color {
		x = CLAMP(x, 0, m0 - 1);
		y = CLAMP(y, 0, m0 - 1);
		const Vector2i coord(x / p_ts0, y / p_ts0);
		const Ref<Image> t = p_tiles.get(coord, Ref<Image>());
		return t.is_valid() ? t->get_pixel(x - coord.x * p_ts0, y - coord.y * p_ts0) : Color(0.f, 0.f, 0.f, 0.f);
	};
	// Height, continuous: at a fine vertex, bilinear on the old lattice (held at the far edge), coverage-
	// premultiplied so an uncovered texel's value never bleeds in. Returns (value * w, w).
	auto fine = [&](const int fx, const int fy) -> Vector2 {
		const int ix = fx / p_r0;
		const int iy = fy / p_r0;
		const real_t tx = real_t(fx - ix * p_r0) / real_t(p_r0);
		const real_t ty = real_t(fy - iy * p_r0) / real_t(p_r0);
		Vector2 acc;
		for (int k = 0; k < 4; k++) {
			const real_t w = (k & 1 ? tx : 1.f - tx) * (k & 2 ? ty : 1.f - ty);
			if (w == 0.f) {
				continue;
			}
			const Color c = old_px(ix + (k & 1), iy + (k >> 1));
			const real_t cov = has_cov ? c.g : 1.f;
			acc += Vector2(c.r * cov, cov) * w;
		}
		return acc;
	};
	Ref<Image> img = Image::create_empty(m1, m1, false, fmt);
	const int half = p_r1 / 2;
	for (int jy = 0; jy < m1; jy++) {
		for (int jx = 0; jx < m1; jx++) {
			const int fx = jx * p_r1;
			const int fy = jy * p_r1;
			Color c;
			if (type == TYPE_CONTROL) {
				// Bit-packed: the old texel at the lattice vertex, coverage and all.
				c = old_px(fx / p_r0, fy / p_r0);
			} else if (rgba) {
				// Colour covers a cell, [j * r1, (j + 1) * r1): coarsening takes the mean of the old texels in it,
				// alpha-weighted on an overlay; refining takes the texel under the cell.
				if (p_r1 > p_r0) {
					const int a = fx / p_r0;
					const int b = (fx + p_r1 - 1) / p_r0;
					const int ay = fy / p_r0;
					const int by = (fy + p_r1 - 1) / p_r0;
					Color sum(0.f, 0.f, 0.f, 0.f);
					real_t wsum = 0.f;
					for (int y = ay; y <= by; y++) {
						for (int x = a; x <= b; x++) {
							const Color o = old_px(x, y);
							const real_t w = has_cov ? o.a : 1.f;
							sum += Color(o.r * w, o.g * w, o.b * w, o.a);
							wsum += w;
						}
					}
					const real_t n = real_t((b - a + 1) * (by - ay + 1));
					c = wsum > 0.f ? Color(sum.r / wsum, sum.g / wsum, sum.b / wsum, sum.a / n) : Color(0.f, 0.f, 0.f, 0.f);
				} else {
					c = old_px(fx / p_r0, fy / p_r0);
				}
			} else {
				// Height: coarsening is the box a region coarsens with (width r1 centred on the lattice vertex,
				// half weight on the ends, clamped to the region); refining is the surface at the vertex.
				Vector2 acc;
				if (p_r1 > p_r0) {
					for (int dy = -half; dy <= half; dy++) {
						const real_t wy = (dy == -half || dy == half) ? 0.5f : 1.f;
						for (int dx = -half; dx <= half; dx++) {
							const real_t wx = (dx == -half || dx == half) ? 0.5f : 1.f;
							acc += fine(CLAMP(fx + dx, 0, rs - 1), CLAMP(fy + dy, 0, rs - 1)) * (wx * wy);
						}
					}
					acc /= real_t(p_r1 * p_r1);
				} else {
					acc = fine(fx, fy);
				}
				const real_t v = acc.y > 0.f ? acc.x / acc.y : 0.f;
				c = Color(v, has_cov ? acc.y : 0.f, 0.f, 1.f);
			}
			img->set_pixel(jx, jy, c);
		}
	}
	// Split into the new tile edge; an overlay tile left with no coverage is not kept.
	for (int ty = 0; ty * p_ts1 < m1; ty++) {
		for (int tx = 0; tx * p_ts1 < m1; tx++) {
			const Ref<Image> t = img->get_region(Rect2i(tx * p_ts1, ty * p_ts1, p_ts1, p_ts1));
			bool covered = !has_cov;
			for (int y = 0; y < p_ts1 && !covered; y++) {
				for (int x = 0; x < p_ts1 && !covered; x++) {
					const Color o = t->get_pixel(x, y);
					covered = (rgba ? o.a : o.g) > 0.f;
				}
			}
			if (covered) {
				out[Vector2i(tx, ty)] = t;
			}
		}
	}
	return out;
}

Error Pasture3DData::set_region_type(const Vector2i &p_region_loc, const Ref<Pasture3DRegionType> &p_type, const bool p_update) {
	Pasture3DRegion *region = get_region_ptr(p_region_loc);
	if (!region || region->is_deleted()) {
		LOG(ERROR, "No region at ", p_region_loc);
		return ERR_DOES_NOT_EXIST;
	}
	if (p_type.is_null()) {
		LOG(ERROR, "No region type given");
		return ERR_INVALID_PARAMETER;
	}
	if (region->is_locked()) {
		LOG(WARN, "Region ", p_region_loc, " is locked; its type was not changed");
		return ERR_LOCKED;
	}
	const String path = p_type->get_path();
	if (path.is_empty() || !path.begins_with("res://") && !path.begins_with("user://")) {
		LOG(ERROR, "Region type '", p_type->get_type_name(), "' is not a saved resource. A region stores its type by path: save it first");
		return ERR_FILE_BAD_PATH;
	}
	const int ratio = p_type->get_texel_ratio();
	if (_region_size / ratio < Pasture3DRegionType::MIN_MAP_SIZE) {
		LOG(ERROR, "Texel ratio ", ratio, " leaves region size ", _region_size, " under ", Pasture3DRegionType::MIN_MAP_SIZE, " texels");
		return ERR_INVALID_PARAMETER;
	}
	const int old_ratio = region->get_texel_ratio();
	if (ratio != old_ratio) {
		// Every layer's tiles over the region follow it to the new resolution, and the stack then recomposites
		// the region from them. The region maps are resampled too, for the maps no layer of that type covers.
		// A Base aliasing the region height map is dropped instead and re-aliased to the resampled map.
		std::vector<Pasture3DLayer *> layers;
		std::vector<Dictionary> old_tiles;
		std::vector<int> old_ts;
		const int layer_count = _layer_stack.is_valid() ? _layer_stack->get_layer_count() : 0;
		for (int i = 0; i < layer_count; i++) {
			Pasture3DLayer *layer = _layer_stack->get_layer_ptr(i);
			if (!layer || !layer->has_region(p_region_loc)) {
				continue;
			}
			const Ref<Image> tile0 = layer->get_tile(p_region_loc, V2I_ZERO);
			if (!(layer->is_base() && tile0.is_valid() && tile0 == region->get_height_map())) {
				layers.push_back(layer);
				old_tiles.push_back(Dictionary(layer->get_tiles()[p_region_loc]));
				old_ts.push_back(layer->get_region_tile_size(p_region_loc));
			}
			layer->clear_region(p_region_loc);
			layer->set_modified(true);
		}
		_resample_region(region, p_region_loc, ratio);
		_sync_region_map_size(p_region_loc);
		for (size_t i = 0; i < layers.size(); i++) {
			const Dictionary tiles = _resample_layer_tiles(layers[i], old_tiles[i], old_ts[i], old_ratio, ratio,
					layers[i]->get_region_tile_size(p_region_loc));
			if (!tiles.is_empty()) {
				layers[i]->restore_region_tiles(p_region_loc, tiles);
			}
		}
		_adopt_region_into_bases(region); // Re-aliases a single-layer Base; a no-op for the others
		_bump_generation(p_region_loc); // Undo recorded against the old resolution no longer applies
		if (layer_count > 1) {
			composite_region(p_region_loc, Rect2i(), false);
		}
	}
	region->set_type_path(path);
	if (!region_keeps_instances(region) && !region->get_instances().is_empty()) {
		region->set_instances(Dictionary());
		if (_terrain) {
			_terrain->get_instancer()->destroy_by_location(p_region_loc);
		}
	}
	region->set_modified(true);
	region->set_edited(true);
	_region_map_dirty = true; // The region map carries the pool, ratio and the type's render flags
	calc_height_range();
	if (p_update) {
		update_maps(TYPE_MAX, false, false);
		region->set_edited(false);
		if (_terrain) {
			_terrain->get_collision()->update(V2I_MAX, true);
		}
	}
	return OK;
}

Vector3 Pasture3DData::get_normal(const Vector3 &p_global_position) const {
	if (get_region_idp(p_global_position) < 0 || is_hole(get_control(p_global_position))) {
		return V3_NAN;
	}
	real_t height = get_height(p_global_position);
	real_t u = height - get_height(p_global_position + Vector3(_vertex_spacing, 0.0f, 0.0f));
	real_t v = height - get_height(p_global_position + Vector3(0.f, 0.f, _vertex_spacing));
	Vector3 normal = Vector3(u, _vertex_spacing, v);
	normal.normalize();
	return normal;
}

bool Pasture3DData::is_in_slope(const Vector3 &p_global_position, const Vector2 &p_slope_range, const Vector3 &p_normal) const {
	// If slope is full range, nothing to do here
	const Vector2 slope_range = CLAMP(p_slope_range, V2_ZERO, V2(90.f));
	if (slope_range.y - slope_range.x > 89.99f) {
		return true;
	}

	// Use custom normal if provided
	Vector3 slope_normal = p_normal;
	if (!slope_normal.is_zero_approx()) {
		slope_normal.normalize();
	} else {
		// Else, compute terrain normal
		if (get_region_idp(p_global_position) < 0) {
			return false;
		}
		// Adapted from get_height() to work with holes
		auto get_height = [&](Vector3 pos) -> real_t {
			real_t step = _terrain->get_vertex_spacing();
			// Round to nearest vertex
			Vector3 pos_round = pos.snapped(Vector3(step, 0.f, step));
			real_t height = get_pixel(TYPE_HEIGHT, pos_round).r;
			return std::isnan(height) ? 0.f : height;
		};

		const real_t vertex_spacing = _terrain->get_vertex_spacing();
		const real_t height = get_height(p_global_position);
		const real_t u = height - get_height(p_global_position + Vector3(vertex_spacing, 0.0f, 0.0f));
		const real_t v = height - get_height(p_global_position + Vector3(0.f, 0.f, vertex_spacing));
		slope_normal = Vector3(u, vertex_spacing, v);
		slope_normal.normalize();
	}

	// angle_to() rather than acos(dot()): the dot of two normalized vectors can land a hair
	// above 1.0 through float error on a flat cell, and acos() of that is NaN, which makes
	// every comparison below false -- a perfectly flat point silently failing a 0-degree
	// slope test. angle_to() is atan2(cross.length(), dot), which has no such domain edge.
	const real_t slope_angle = slope_normal.angle_to(V3_UP);
	const real_t slope_angle_degrees = Math::rad_to_deg(slope_angle);
	return (slope_range.x <= slope_angle_degrees) && (slope_angle_degrees <= slope_range.y);
}

/**
 * Returns:
 * X = base index
 * Y = overlay index
 * Z = percentage blend between X and Y. Limited to the fixed values in RANGE.
 * Interpretation of this data is up to the gamedev. Unfortunately due to blending, this isn't
 * pixel perfect. I would have your player print this location as you walk around to see how the
 * blending values look, then consider that the overlay texture is visible starting at a blend
 * value of .3-.5, otherwise it's the base texture.
 **/
Vector3 Pasture3DData::get_texture_id(const Vector3 &p_global_position) const {
	// Verify in a region
	int region_id = get_region_idp(p_global_position);
	if (region_id < 0) {
		return V3_NAN;
	}

	// Verify not in a hole
	float src = get_pixel(TYPE_CONTROL, p_global_position).r; // 32-bit float, not double/real
	if (is_hole(src)) {
		return V3_NAN;
	}

	// If material available, autoshader enabled, and pixel set to auto
	if (_terrain) {
		Ref<Pasture3DMaterial> t_material = _terrain->get_material();
		bool auto_enabled = t_material->get_auto_shader_enabled();
		bool control_auto = is_auto(src);
		if (auto_enabled && control_auto) {
			real_t auto_slope = real_t(t_material->get_shader_param("auto_slope"));
			real_t auto_height_reduction = real_t(t_material->get_shader_param("auto_height_reduction"));
			real_t height = get_height(p_global_position);
			Vector3 normal = get_normal(p_global_position);
			uint32_t base_id = t_material->get_shader_param("auto_base_texture");
			uint32_t overlay_id = t_material->get_shader_param("auto_overlay_texture");
			real_t blend = CLAMP((auto_slope * 2.f * (normal.y - 1.f) + 1.f) - auto_height_reduction * .01f * height, 0.f, 1.f);
			return Vector3(real_t(base_id), real_t(overlay_id), blend);
		}
	}

	// Else, just get textures from control map
	uint32_t base_id = get_base(src);
	uint32_t overlay_id = get_overlay(src);
	real_t blend = real_t(get_blend(src)) / 255.0f;
	return Vector3(real_t(base_id), real_t(overlay_id), blend);
}

/**
 * Returns the location of a terrain vertex at a certain LOD. If there is a hole at the position, it returns
 * NAN in the vector's Y coordinate.
 * p_lod (0-8): Determines how many heights around the given global position will be sampled.
 * p_filter:
 *  HEIGHT_FILTER_NEAREST: Samples the height map at the exact coordinates given.
 *  HEIGHT_FILTER_MINIMUM: Samples (1 << p_lod) ** 2 heights around the given coordinates and returns the lowest.
 * p_global_position: X and Z coordinates of the vertex. Heights will be sampled around these coordinates.
 */
Vector3 Pasture3DData::get_mesh_vertex(const int32_t p_lod, const HeightFilter p_filter, const Vector3 &p_global_position) const {
	LOG(INFO, "Calculating vertex location");
	int32_t step = 1 << CLAMP(p_lod, 0, 8);
	real_t height = 0.0f;

	switch (p_filter) {
		case HEIGHT_FILTER_NEAREST: {
			if (is_hole(get_control(p_global_position))) {
				height = NAN;
			} else {
				height = get_height(p_global_position);
			}
		} break;
		case HEIGHT_FILTER_MINIMUM: {
			height = get_height(p_global_position);
			for (int32_t dx = -step / 2; dx < step / 2; dx += 1) {
				for (int32_t dz = -step / 2; dz < step / 2; dz += 1) {
					Vector3 position = p_global_position + Vector3(dx, 0.f, dz) * _vertex_spacing;
					if (is_hole(get_control(position))) {
						height = NAN;
						break;
					}
					real_t h = get_height(position);
					if (h < height) {
						height = h;
					}
				}
			}
		} break;
	}
	return Vector3(p_global_position.x, height, p_global_position.z);
}

void Pasture3DData::add_edited_area(const AABB &p_area) {
	if (_edited_area.has_surface()) {
		_edited_area = _edited_area.merge(p_area);
	} else {
		_edited_area = p_area;
	}
	LOG(DEBUG, "Emitting maps_edited");
	emit_signal("maps_edited", p_area);
}

// Recalculates master height range from all active regions current height ranges
// Recursive mode has all regions to recalculate from each heightmap pixel
void Pasture3DData::calc_height_range(const bool p_recursive) {
	_master_height_range = V2_ZERO;
	for (const Vector2i &region_loc : _region_locations) {
		Pasture3DRegion *region = get_region_ptr(region_loc);
		if (!region) {
			continue;
		}
		if (p_recursive) {
			region->calc_height_range();
		}
		update_master_heights(region->get_height_range());
	}
	LOG(EXTREME, "Accumulated height range for all regions: ", _master_height_range);
}

/**
 * Imports an Image set (Height, Control, Color) into Pasture3DData
 * It does NOT normalize values to 0-1. You must do that using get_min_max() and adjusting scale and offset.
 * Parameters:
 *	p_images - MapType.TYPE_MAX sized array of Images for Height, Control, Color. Images can be blank or null
 *	p_global_position - X,0,Z location on the region map. Valid range is ~ (+/-8192, +/-8192)
 *	p_offset - Add this factor to all height values, can be negative
 *	p_scale - Scale all height values by this factor (applied after offset)
 */
void Pasture3DData::import_images(const TypedArray<Image> &p_images, const Vector3 &p_global_position, const real_t p_offset, const real_t p_scale) {
	IS_INIT_MESG("Data not initialized", VOID);
	if (p_images.size() != TYPE_MAX) {
		LOG(ERROR, "p_images.size() is ", p_images.size(), ". It should be ", TYPE_MAX, " even if some Images are blank or null");
		return;
	}

	Vector2i img_size = V2I_ZERO;
	for (int i = 0; i < TYPE_MAX; i++) {
		Ref<Image> img = p_images[i];
		if (img.is_valid() && !img->is_empty()) {
			LOG(INFO, "Importing image type ", TYPESTR[i], ", size: ", img->get_size(), ", format: ", img->get_format());
			if (i == TYPE_HEIGHT) {
				LOG(INFO, "Applying offset: ", p_offset, ", scale: ", p_scale);
			}
			if (img_size == V2I_ZERO) {
				img_size = img->get_size();
			} else if (img_size != img->get_size()) {
				LOG(ERROR, "Included Images in p_images have different dimensions. Aborting import");
				return;
			}
		}
	}
	if (img_size == V2I_ZERO) {
		LOG(ERROR, "All images are empty. Nothing to import");
		return;
	}

	Vector3 descaled_position = p_global_position / _vertex_spacing;
	int max_dimension = _region_size * get_region_map_size() / 2;
	if ((std::abs(descaled_position.x) > max_dimension) || (std::abs(descaled_position.z) > max_dimension)) {
		LOG(ERROR, "Specify a position within +/-", Vector3(max_dimension, 0.f, max_dimension) * _vertex_spacing);
		return;
	}
	if ((descaled_position.x + img_size.x > max_dimension) ||
			(descaled_position.z + img_size.y > max_dimension)) {
		LOG(ERROR, img_size, " image will not fit at ", p_global_position,
				". Try ", -(img_size * _vertex_spacing) / 2.f, " to center, or increase region_size");
		return;
	}

	TypedArray<Image> src_images;
	src_images.resize(TYPE_MAX);

	for (int i = 0; i < TYPE_MAX; i++) {
		Ref<Image> img = p_images[i];
		src_images[i] = img;
		if (img.is_null()) {
			continue;
		}

		// Apply scale and offsets to the heightmap and filter out invalid data
		if (i == TYPE_HEIGHT) {
			LOG(DEBUG, "Creating new temp image to adjust scale: ", p_scale, " offset: ", p_offset);
			Ref<Image> newimg = Image::create_empty(img->get_size().x, img->get_size().y, false, FORMAT[TYPE_HEIGHT]);
			for (int y = 0; y < img->get_height(); y++) {
				for (int x = 0; x < img->get_width(); x++) {
					Color clr = img->get_pixel(x, y);
					if (std::isnormal(clr.r)) {
						clr.r = (clr.r * p_scale) + p_offset;
					} else {
						clr.r = p_offset;
					}
					newimg->set_pixel(x, y, clr);
				}
			}
			src_images[i] = newimg;
		}
	}

	// Calculate regions this image will span
	int img_start_x = (int)Math::floor(descaled_position.x);
	int img_start_z = (int)Math::floor(descaled_position.z);
	int img_end_x = img_start_x + img_size.x - 1;
	int img_end_z = img_start_z + img_size.y - 1;

	int start_region_x = (int)Math::floor(real_t(img_start_x) / real_t(_region_size));
	int start_region_z = (int)Math::floor(real_t(img_start_z) / real_t(_region_size));
	int end_region_x = (int)Math::floor(real_t(img_end_x) / real_t(_region_size));
	int end_region_z = (int)Math::floor(real_t(img_end_z) / real_t(_region_size));

	// Clamp region indices to valid range
	int half_region_map = get_region_map_size() / 2;
	start_region_x = CLAMP(start_region_x, -half_region_map, half_region_map - 1);
	start_region_z = CLAMP(start_region_z, -half_region_map, half_region_map - 1);
	end_region_x = CLAMP(end_region_x, -half_region_map, half_region_map - 1);
	end_region_z = CLAMP(end_region_z, -half_region_map, half_region_map - 1);

	LOG(DEBUG, "Image spans regions (", start_region_x, ",", start_region_z, ") to (", end_region_x, ",", end_region_z, ")");

	bool generate_mipmaps = false;
	for (int rz = start_region_z; rz <= end_region_z; rz++) {
		for (int rx = start_region_x; rx <= end_region_x; rx++) {
			Vector2i region_loc = Vector2i(rx, rz);

			int region_start_x = rx * _region_size;
			int region_start_z = rz * _region_size;
			int region_end_x = region_start_x + _region_size - 1;
			int region_end_z = region_start_z + _region_size - 1;

			int overlap_start_x = MAX(region_start_x, img_start_x);
			int overlap_start_z = MAX(region_start_z, img_start_z);
			int overlap_end_x = MIN(region_end_x, img_end_x);
			int overlap_end_z = MIN(region_end_z, img_end_z);

			// Skip if no overlap
			if (overlap_end_x < overlap_start_x || overlap_end_z < overlap_start_z) {
				continue;
			}

			int copy_width = overlap_end_x - overlap_start_x + 1;
			int copy_height = overlap_end_z - overlap_start_z + 1;

			int src_x = overlap_start_x - img_start_x;
			int src_z = overlap_start_z - img_start_z;
			int dst_x = overlap_start_x - region_start_x;
			int dst_z = overlap_start_z - region_start_z;

			LOG(DEBUG, "Region ", region_loc, ": copying ", Vector2i(copy_width, copy_height),
					" from img(", src_x, ",", src_z, ") to region(", dst_x, ",", dst_z, ")");

			Ref<Pasture3DRegion> region = get_region(region_loc);
			if (region.is_valid() && !region->is_deleted() && region->is_coarse()) {
				LOG(ERROR, "Region ", region_loc, " is coarse (texel ratio ", region->get_texel_ratio(),
						"); import into it is refused. Set it Standard first");
				continue;
			}
			if (region.is_null()) {
				region.instantiate();
				region->set_location(region_loc);
				region->set_region_size(_region_size);
				region->set_vertex_spacing(_vertex_spacing);
				add_region(region, false);
			} else if (region->is_deleted()) {
				region->clear();
				region->set_location(region_loc);
				region->set_region_size(_region_size);
				region->set_vertex_spacing(_vertex_spacing);
			}
			for (int i = 0; i < TYPE_MAX; i++) {
				Ref<Image> img = src_images[i];
				if (img.is_valid() && !img->is_empty()) {
					Ref<Image> region_map;

					Ref<Image> existing_map = region->get_map(static_cast<MapType>(i));
					if (existing_map.is_valid() && !existing_map->is_empty()) {
						region_map.instantiate();
						region_map->copy_from(existing_map);
						if (region_map->get_format() != img->get_format()) {
							region_map->convert(img->get_format());
						}
					} else {
						region_map = Util::get_filled_image(_region_sizev, COLOR[i], false, img->get_format());
					}
					region_map->blit_rect(img, Rect2i(src_x, src_z, copy_width, copy_height), Vector2i(dst_x, dst_z));
					region->set_map(static_cast<MapType>(i), region_map);
					if (i == TYPE_COLOR) {
						generate_mipmaps = true;
					}
				}
			}
			region->set_modified(true);
			region->sanitize_maps();
		}
	}
	update_maps(TYPE_MAX, true, generate_mipmaps);
}

/** Exports a specified map as one of r16/raw, exr, jpg, png, webp, res, tres
 * r16 or exr are recommended for roundtrip external editing
 * r16 can be edited by Krita, however you must know the dimensions and min/max before reimporting
 * res/tres stores in Godot's native format.
 */
Error Pasture3DData::export_image(const String &p_file_name, const MapType p_map_type, const ExportMode p_mode) const {
	if (p_map_type < 0 || p_map_type >= TYPE_MAX) {
		LOG(ERROR, "Invalid map type specified: ", p_map_type, " max: ", TYPE_MAX - 1);
		return FAILED;
	}
	if (p_file_name.is_empty()) {
		LOG(ERROR, "No file specified. Nothing to export");
		return FAILED;
	}
	if (get_region_count() == 0) {
		LOG(ERROR, "No valid regions. Nothing to export");
		return FAILED;
	}

	// Simple file name validation
	static const String bad_chars = "?*|%<>\"";
	for (int i = 0; i < bad_chars.length(); ++i) {
		for (int j = 0; j < p_file_name.length(); ++j) {
			if (bad_chars[i] == p_file_name[j]) {
				LOG(ERROR, "Invalid file path '" + p_file_name + "'");
				return FAILED;
			}
		}
	}

	// Update path delimiter
	String file_name = p_file_name.replace("\\", "/");

	// Check if p_file_name has a path and prepend "res://" if not
	bool is_simple_filename = true;
	for (int i = 0; i < file_name.length(); ++i) {
		char32_t c = file_name[i];
		if (c == '/' || c == ':') {
			is_simple_filename = false;
			break;
		}
	}
	if (is_simple_filename) {
		file_name = "res://" + file_name;
	}

	String base_path = file_name.get_basename();
	String ext = file_name.get_extension().to_lower();

	// Validate extension BEFORE touching the disk. Upstream probes for writability first, which
	// creates the file, so a rejected extension left an empty one behind.
	if (ext != "r16" && ext != "raw" && ext != "exr" && ext != "png" &&
			ext != "jpg" && ext != "webp" && ext != "res" && ext != "tres") {
		LOG(ERROR, "No recognized file type. See docs for valid extensions");
		return FAILED;
	}

	// Check the destination is writable before generating any images, which is the expensive part.
	// The probe creates the file, and neither mode below necessarily writes to that exact name --
	// per-region and multi-chunk output are both suffixed -- so remove it rather than leave a
	// zero-byte file next to the real output.
	{
		Ref<FileAccess> file_ref = FileAccess::open(file_name, FileAccess::ModeFlags::WRITE);
		if (file_ref.is_null()) {
			LOG(ERROR, "Cannot open file '" + file_name + "' for writing");
			return FAILED;
		}
		file_ref->close();
		DirAccess::remove_absolute(file_name);
	}

	const Rect2i terrain_rect = _region_bounds_px();
	if (!terrain_rect.has_area()) {
		LOG(ERROR, "No active regions. Nothing to export");
		return FAILED;
	}
	const Vector2i terrain_origin = terrain_rect.position;
	const Vector2i terrain_size = terrain_rect.size;

	LOG(MESG, "=== Pasture3D Export ===");
	LOG(MESG, "Map type: ", TYPESTR[p_map_type]);
	LOG(MESG, "Total size: ", terrain_size, " px");
	LOG(MESG, "Origin: ", terrain_origin, " px, ", Vector2(terrain_origin) * _vertex_spacing, " world");

	int files_exported = 0;
	Error last_error = OK;

	if (p_mode == EXPORT_PER_REGION) {
		LOG(MESG, "Mode: Per-Region (", _region_locations.size(), " regions)");
		LOG(MESG, "");

		for (const Vector2i &region_loc : _region_locations) {
			const Pasture3DRegion *region = get_region_ptr(region_loc);
			if (!region || region->is_deleted()) {
				continue;
			}

			String path = base_path + Util::location_to_string(region_loc) + "." + ext;
			Ref<Image> img = region->get_map(p_map_type);
			if (img.is_null() || img->is_empty()) {
				continue;
			}

			Vector2i pos_px = region_loc * _region_size;
			LOG(MESG, "Exporting: ", path);
			LOG(MESG, "  Size: ", img->get_size(), " px");
			LOG(MESG, "  Position: ", pos_px, " px, ", Vector2(pos_px) * _vertex_spacing, " world");

			Error err = _save_export_image(img, path, ext, p_map_type);
			if (err != OK) {
				last_error = err;
			} else {
				files_exported++;
			}
		}
	} else { // EXPORT_SLICED
		const int MAX_SIZE = 16384;
		int chunks_x = (terrain_size.x + MAX_SIZE - 1) / MAX_SIZE;
		int chunks_y = (terrain_size.y + MAX_SIZE - 1) / MAX_SIZE;

		LOG(MESG, "Mode: Sliced (", chunks_x, " x ", chunks_y, " chunks, max ", MAX_SIZE, " px)");
		LOG(MESG, "");

		for (int cy = 0; cy < chunks_y; cy++) {
			for (int cx = 0; cx < chunks_x; cx++) {
				Vector2i chunk_origin = terrain_origin + Vector2i(cx * MAX_SIZE, cy * MAX_SIZE);
				Vector2i chunk_size;
				chunk_size.x = MIN(MAX_SIZE, terrain_origin.x + terrain_size.x - chunk_origin.x);
				chunk_size.y = MIN(MAX_SIZE, terrain_origin.y + terrain_size.y - chunk_origin.y);

				Ref<Image> img = layered_to_image(p_map_type, Rect2i(chunk_origin, chunk_size));
				if (img.is_null() || img->is_empty()) {
					continue;
				}

				String suffix = (chunks_x == 1 && chunks_y == 1) ? "" : vformat("_%02d_%02d", cx, cy);
				String path = base_path + suffix + "." + ext;

				LOG(MESG, "Exporting: ", path);
				LOG(MESG, "  Size: ", img->get_size(), " px");
				LOG(MESG, "  Position: ", chunk_origin, " px, ", Vector2(chunk_origin) * _vertex_spacing, " world");

				Error err = _save_export_image(img, path, ext, p_map_type);
				if (err != OK) {
					last_error = err;
				} else {
					files_exported++;
				}
			}
		}
	}

	LOG(MESG, "");
	LOG(MESG, "=== Export complete: ", files_exported, " file(s) ===");
	return last_error;
}

Error Pasture3DData::_save_export_image(const Ref<Image> &p_img, const String &p_path,
		const String &p_ext, const MapType p_map_type) const {
	if (p_ext == "r16" || p_ext == "raw") {
		Ref<FileAccess> file = FileAccess::open(p_path, FileAccess::WRITE);
		if (file.is_null()) {
			return ERR_CANT_OPEN;
		}
		Vector2 minmax = Util::get_min_max(p_img);
		real_t height_min = minmax.x;
		real_t height_max = minmax.y;
		real_t hscale = 65535.0 / (height_max - height_min);
		for (int y = 0; y < p_img->get_height(); y++) {
			for (int x = 0; x < p_img->get_width(); x++) {
				int h = int((p_img->get_pixel(x, y).r - height_min) * hscale);
				h = CLAMP(h, 0, 65535);
				file->store_16(h);
			}
		}
		LOG(MESG, "  Height range: ", height_min, " to ", height_max);
		return file->get_error();
	} else if (p_ext == "exr") {
		return p_img->save_exr(p_path, (p_map_type == TYPE_HEIGHT));
	} else if (p_ext == "png") {
		return p_img->save_png(p_path);
	} else if (p_ext == "jpg") {
		return p_img->save_jpg(p_path);
	} else if (p_ext == "webp") {
		return p_img->save_webp(p_path);
	} else if (p_ext == "res" || p_ext == "tres") {
		return ResourceSaver::get_singleton()->save(p_img, p_path, ResourceSaver::FLAG_COMPRESS);
	}
	return ERR_FILE_UNRECOGNIZED;
}

// Exact pixel rect covering every active region. Empty when there are none.
//
// This used to be written inline, twice, and both copies were wrong the same two ways: the corners
// were seeded at (0,0) rather than at a region, and the min/max tests were chained with `else if`
// so a single region could only move one corner. Together those pinned the box to always contain
// the world origin. It never cropped -- the result always enclosed the true extent -- so the only
// symptom was inflation, and on the demo terrain (regions at (0,0), (0,-1), (0,-2), which really do
// straddle the origin) the wrong answer and the right one are identical. That is why it survived.
//
// The inflation was not free. Slicing is measured from this origin, so a terrain sitting far from
// (0,0) got split into several suffixed files where one unsuffixed file was correct; and the r16
// writer derives its 16-bit scale from the min/max of each tile, so the background fill padding the
// extra area dragged the height range down and cost real precision in the exported file.
//
// Deleted regions are excluded. _region_locations is normally kept clear of them -- remove_region()
// drops the entry as it sets the flag -- but set_region_deleted() is bound to GDScript and sets the
// flag alone, without touching the array or dirtying the region map. So a deleted region can sit in
// _region_locations indefinitely, and the callers of this already skip those.
Rect2i Pasture3DData::_region_bounds_px() const {
	bool found = false;
	Vector2i top_left;
	Vector2i bottom_right;
	for (const Vector2i &region_loc : _region_locations) {
		const Pasture3DRegion *region = get_region_ptr(region_loc);
		if (!region || region->is_deleted()) {
			continue;
		}
		if (!found) {
			top_left = region_loc;
			bottom_right = region_loc;
			found = true;
			continue;
		}
		top_left.x = MIN(top_left.x, region_loc.x);
		top_left.y = MIN(top_left.y, region_loc.y);
		bottom_right.x = MAX(bottom_right.x, region_loc.x);
		bottom_right.y = MAX(bottom_right.y, region_loc.y);
	}
	if (!found) {
		return Rect2i();
	}
	return Rect2i(top_left * _region_size,
			(bottom_right - top_left + Vector2i(1, 1)) * _region_size);
}

Ref<Image> Pasture3DData::layered_to_image(const MapType p_map_type, const Rect2i &p_bounds) const {
	LOG(INFO, "Generating a full sized image for all regions including empty regions");
	MapType map_type = p_map_type;
	if (map_type >= TYPE_MAX) {
		map_type = TYPE_HEIGHT;
	}
	const Rect2i terrain_rect = _region_bounds_px();
	if (!terrain_rect.has_area()) {
		LOG(ERROR, "No active regions to build an image from");
		return Ref<Image>();
	}
	LOG(DEBUG, "Full range to cover all regions: ", terrain_rect);

	Rect2i export_rect = p_bounds.has_area() ? p_bounds.intersection(terrain_rect) : terrain_rect;
	if (!export_rect.has_area()) {
		LOG(ERROR, "Export bounds don't intersect terrain");
		return Ref<Image>();
	}

	LOG(DEBUG, "Export rect: ", export_rect);
	Ref<Image> img = Util::get_filled_image(export_rect.size, COLOR[map_type], false, FORMAT[map_type]);

	for (const Vector2i &region_loc : _region_locations) {
		const Pasture3DRegion *region = get_region_ptr(region_loc);
		// Deleted regions are outside the bounds this image was sized to, so blitting one would
		// draw a region the export deliberately excluded.
		if (!region || region->is_deleted()) {
			continue;
		}
		Rect2i region_rect(region_loc * _region_size, _region_sizev);
		Rect2i overlap = region_rect.intersection(export_rect);
		if (!overlap.has_area()) {
			continue;
		}
		Rect2i src_rect(overlap.position - region_rect.position, overlap.size);
		Vector2i dst_pos = overlap.position - export_rect.position;
		LOG(DEBUG, "Region ", region_loc, ": src=", src_rect, " dst=", dst_pos);
		img->blit_rect(_full_size_map(region, map_type), src_rect, dst_pos); // Full size on a coarse region too
	}
	return img;
}

void Pasture3DData::dump(const bool verbose) const {
	LOG(MESG, "_region_locations (", _region_locations.size(), "): ", _region_locations);
	Array keys = _regions.keys();
	LOG(MESG, "_regions (", keys.size(), "):");
	for (const Vector2i &region_loc : keys) {
		const Pasture3DRegion *region = get_region_ptr(region_loc);
		if (!region) {
			LOG(WARN, "No region found at: ", region_loc);
			continue;
		}
		region->dump(verbose);
	}
	if (verbose) {
		for (int i = 0; i < _region_map.size(); i++) {
			if (_region_map[i]) {
				LOG(MESG, "Region map array index: ", i, " / ", _region_map.size() - 1, ", Slot: ", region_map_decode(_region_map[i]));
			}
		}
		Util::dump_maps(_pools[POOL_FINE].maps[TYPE_HEIGHT], "Height maps");
		Util::dump_gentex(_pools[POOL_FINE].gens[TYPE_HEIGHT], "height");
		Util::dump_maps(_pools[POOL_FINE].maps[TYPE_CONTROL], "Control maps");
		Util::dump_gentex(_pools[POOL_FINE].gens[TYPE_CONTROL], "control");
		Util::dump_maps(_pools[POOL_FINE].maps[TYPE_COLOR], "Color maps");
		Util::dump_gentex(_pools[POOL_FINE].gens[TYPE_COLOR], "color");
	}
}

///////////////////////////
// Protected Functions
///////////////////////////

void Pasture3DData::_bind_methods() {
	BIND_ENUM_CONSTANT(HEIGHT_FILTER_NEAREST);
	BIND_ENUM_CONSTANT(HEIGHT_FILTER_MINIMUM);

	BIND_ENUM_CONSTANT(EXPORT_SLICED);
	BIND_ENUM_CONSTANT(EXPORT_PER_REGION);


	ClassDB::bind_method(D_METHOD("get_region_count"), &Pasture3DData::get_region_count);
	ClassDB::bind_method(D_METHOD("set_region_locations", "region_locations"), &Pasture3DData::set_region_locations);
	ClassDB::bind_method(D_METHOD("get_region_locations"), &Pasture3DData::get_region_locations);
	ClassDB::bind_method(D_METHOD("get_regions_active", "copy", "deep"), &Pasture3DData::get_regions_active, DEFVAL(false), DEFVAL(false));
	ClassDB::bind_method(D_METHOD("get_regions_all"), &Pasture3DData::get_regions_all);
	ClassDB::bind_method(D_METHOD("get_region_map"), &Pasture3DData::get_region_map);
	ClassDB::bind_method(D_METHOD("get_region_map_rid"), &Pasture3DData::get_region_map_rid);
	ClassDB::bind_static_method("Pasture3DData", D_METHOD("get_region_map_size"), &Pasture3DData::get_region_map_size);
	ClassDB::bind_static_method("Pasture3DData", D_METHOD("region_map_encode", "slot", "shift", "collapse", "color_only"), &Pasture3DData::region_map_encode, DEFVAL(0), DEFVAL(false), DEFVAL(false));
	ClassDB::bind_static_method("Pasture3DData", D_METHOD("region_map_decode", "value"), &Pasture3DData::region_map_decode);
	ClassDB::bind_method(D_METHOD("get_slot_locations"), &Pasture3DData::get_slot_locations);
	ClassDB::bind_method(D_METHOD("get_coarse_slot_locations"), &Pasture3DData::get_coarse_slot_locations);
	ClassDB::bind_method(D_METHOD("get_coarse_slot_capacity"), &Pasture3DData::get_coarse_slot_capacity);
	ClassDB::bind_method(D_METHOD("get_coarse_store_ratio"), &Pasture3DData::get_coarse_store_ratio);
	ClassDB::bind_method(D_METHOD("get_collapse_ratio_max"), &Pasture3DData::get_collapse_ratio_max);
	ClassDB::bind_method(D_METHOD("set_seam_stitch_enabled", "enabled"), &Pasture3DData::set_seam_stitch_enabled);
	ClassDB::bind_method(D_METHOD("is_seam_stitch_enabled"), &Pasture3DData::is_seam_stitch_enabled);
	ClassDB::bind_method(D_METHOD("get_coarse_maps_rid", "map_type"), &Pasture3DData::get_coarse_maps_rid);
	ClassDB::bind_method(D_METHOD("get_coarse_maps", "map_type"), &Pasture3DData::get_coarse_maps);
	ClassDB::bind_static_method("Pasture3DData", D_METHOD("region_id_slot", "id"), &Pasture3DData::region_id_slot);
	ClassDB::bind_static_method("Pasture3DData", D_METHOD("region_id_is_coarse", "id"), &Pasture3DData::region_id_is_coarse);
	ClassDB::bind_method(D_METHOD("get_slot_capacity"), &Pasture3DData::get_slot_capacity);
	ClassDB::bind_method(D_METHOD("get_upload_stats"), &Pasture3DData::get_upload_stats);
	ClassDB::bind_method(D_METHOD("reset_upload_stats"), &Pasture3DData::reset_upload_stats);
	ClassDB::bind_static_method("Pasture3DData", D_METHOD("get_region_map_index", "region_location"), &Pasture3DData::get_region_map_index);

	ClassDB::bind_method(D_METHOD("do_for_regions", "area", "callback"), &Pasture3DData::do_for_regions);
	ClassDB::bind_method(D_METHOD("change_region_size", "region_size"), &Pasture3DData::change_region_size);

	ClassDB::bind_method(D_METHOD("get_region_location", "global_position"), &Pasture3DData::get_region_location);
	ClassDB::bind_method(D_METHOD("get_region_id", "region_location"), &Pasture3DData::get_region_id);
	ClassDB::bind_method(D_METHOD("get_region_idp", "global_position"), &Pasture3DData::get_region_idp);

	ClassDB::bind_method(D_METHOD("has_region", "region_location"), &Pasture3DData::has_region);
	ClassDB::bind_method(D_METHOD("has_regionp", "global_position"), &Pasture3DData::has_regionp);
	ClassDB::bind_method(D_METHOD("get_region", "region_location"), &Pasture3DData::get_region);
	ClassDB::bind_method(D_METHOD("load_region_type", "path"), &Pasture3DData::load_region_type);
	ClassDB::bind_method(D_METHOD("get_region_type", "region_location"), &Pasture3DData::get_region_type);
	ClassDB::bind_method(D_METHOD("set_region_type", "region_location", "type", "update"), &Pasture3DData::set_region_type, DEFVAL(true));
	ClassDB::bind_method(D_METHOD("is_region_type_mismatched", "region_location"), &Pasture3DData::is_region_type_mismatched);
	ClassDB::bind_method(D_METHOD("set_region_locked", "region_location", "locked"), &Pasture3DData::set_region_locked);
	ClassDB::bind_method(D_METHOD("is_region_locked", "region_location"), &Pasture3DData::is_region_locked);
	ClassDB::bind_method(D_METHOD("get_height_at_vertex", "vertex"), &Pasture3DData::get_height_at_vertex);
	ClassDB::bind_method(D_METHOD("get_regionp", "global_position"), &Pasture3DData::get_regionp);

	ClassDB::bind_method(D_METHOD("set_region_modified", "region_location", "modified"), &Pasture3DData::set_region_modified);
	ClassDB::bind_method(D_METHOD("is_region_modified", "region_location"), &Pasture3DData::is_region_modified);
	ClassDB::bind_method(D_METHOD("set_region_deleted", "region_location", "deleted"), &Pasture3DData::set_region_deleted);
	ClassDB::bind_method(D_METHOD("is_region_deleted", "region_location"), &Pasture3DData::is_region_deleted);

	ClassDB::bind_method(D_METHOD("add_region_blankp", "global_position", "update"), &Pasture3DData::add_region_blankp, DEFVAL(true));
	ClassDB::bind_method(D_METHOD("add_region_blank", "region_location", "update"), &Pasture3DData::add_region_blank, DEFVAL(true));
	ClassDB::bind_method(D_METHOD("add_region", "region", "update"), &Pasture3DData::add_region, DEFVAL(true));
	ClassDB::bind_method(D_METHOD("remove_regionp", "global_position", "update"), &Pasture3DData::remove_regionp, DEFVAL(true));
	ClassDB::bind_method(D_METHOD("remove_regionl", "region_location", "update"), &Pasture3DData::remove_regionl, DEFVAL(true));
	ClassDB::bind_method(D_METHOD("remove_region", "region", "update"), &Pasture3DData::remove_region, DEFVAL(true));

	ClassDB::bind_method(D_METHOD("has_layer_stack"), &Pasture3DData::has_layer_stack);
	ClassDB::bind_method(D_METHOD("get_layer_stack"), &Pasture3DData::get_layer_stack);
	ClassDB::bind_method(D_METHOD("set_layer_stack", "layer_stack"), &Pasture3DData::set_layer_stack);
	ClassDB::bind_method(D_METHOD("composite_region", "region_location", "dirty_rect", "update"), &Pasture3DData::composite_region, DEFVAL(Rect2i()), DEFVAL(true));
	ClassDB::bind_method(D_METHOD("composite_regions"), &Pasture3DData::composite_regions);
	ClassDB::bind_method(D_METHOD("composite_area", "area", "update"), &Pasture3DData::composite_area, DEFVAL(false));
	ClassDB::bind_method(D_METHOD("composite_height_below", "below_layer_id", "min_x", "min_z", "vs", "gw", "gh"), &Pasture3DData::composite_height_below);
	ClassDB::bind_method(D_METHOD("get_height_below", "below_layer_id", "global_position"), &Pasture3DData::get_height_below);
	ClassDB::bind_method(D_METHOD("get_height_below_point", "below_layer_id", "region_location", "image_position"), &Pasture3DData::get_height_below_point);

	ClassDB::bind_method(D_METHOD("is_layer_routing"), &Pasture3DData::is_layer_routing);
	ClassDB::bind_method(D_METHOD("ensure_layer_stack"), &Pasture3DData::ensure_layer_stack);
	ClassDB::bind_method(D_METHOD("layer_add", "name", "blend_mode"), &Pasture3DData::layer_add);
	ClassDB::bind_method(D_METHOD("layer_add_typed", "name", "blend_mode", "map_type"), &Pasture3DData::layer_add_typed);
	ClassDB::bind_method(D_METHOD("layer_duplicate", "index"), &Pasture3DData::layer_duplicate);
	ClassDB::bind_method(D_METHOD("layer_remove", "index"), &Pasture3DData::layer_remove);
	ClassDB::bind_method(D_METHOD("layer_move", "from", "to"), &Pasture3DData::layer_move);
	ClassDB::bind_method(D_METHOD("recomposite_layer", "index"), &Pasture3DData::recomposite_layer);

	// Tool API (PASTURE3D_LAYERS_GUIDE.md §8) — for generator nodes like RoadPastureConnector.
	ClassDB::bind_method(D_METHOD("get_layer_stack_size"), &Pasture3DData::get_layer_stack_size);
	ClassDB::bind_method(D_METHOD("find_layer_by_owner", "owner_id"), &Pasture3DData::find_layer_by_owner);
	ClassDB::bind_method(D_METHOD("create_owned_layer", "owner_id", "name", "blend_mode"), &Pasture3DData::create_owned_layer);
	ClassDB::bind_method(D_METHOD("create_owned_layer_typed", "owner_id", "name", "blend_mode", "map_type"), &Pasture3DData::create_owned_layer_typed);
	ClassDB::bind_method(D_METHOD("set_height_on_layer", "layer_id", "global_position", "height", "weight", "composite"), &Pasture3DData::set_height_on_layer, DEFVAL(1.f), DEFVAL(true));
	ClassDB::bind_method(D_METHOD("set_control_on_layer", "layer_id", "global_position", "control", "weight", "composite"), &Pasture3DData::set_control_on_layer, DEFVAL(1.f), DEFVAL(true));
	ClassDB::bind_method(D_METHOD("set_hole_on_layer", "layer_id", "global_position", "hole"), &Pasture3DData::set_hole_on_layer);
	ClassDB::bind_method(D_METHOD("set_color_on_layer", "layer_id", "global_position", "color", "weight", "composite"), &Pasture3DData::set_color_on_layer, DEFVAL(1.f), DEFVAL(true));
	ClassDB::bind_method(D_METHOD("set_colors_on_layer_grid", "layer_id", "rect", "gw", "gh", "mask", "eps", "colors", "fallback"), &Pasture3DData::set_colors_on_layer_grid);
	ClassDB::bind_method(D_METHOD("set_controls_on_layer_grid", "layer_id", "rect", "gw", "gh", "mask", "eps", "preserve_base", "base", "overlay", "blend", "blend_field"), &Pasture3DData::set_controls_on_layer_grid);
	ClassDB::bind_method(D_METHOD("add_height_on_layer", "layer_id", "global_position", "delta", "weight", "composite"), &Pasture3DData::add_height_on_layer, DEFVAL(1.f), DEFVAL(true));
	ClassDB::bind_method(D_METHOD("get_layer_height", "layer_id", "global_position"), &Pasture3DData::get_layer_height);
	ClassDB::bind_method(D_METHOD("clear_layer_in_area", "layer_id", "area", "composite"), &Pasture3DData::clear_layer_in_area, DEFVAL(true));
	ClassDB::bind_method(D_METHOD("stamp_mound_loop", "layer_id", "poly", "clip", "params", "lut"), &Pasture3DData::stamp_mound_loop);
	ClassDB::bind_method(D_METHOD("brush_run_stack_on_field", "params", "basey", "amp", "profile"), &Pasture3DData::brush_run_stack_on_field);
	ClassDB::bind_method(D_METHOD("stamp_grid", "layer_id", "vals", "min_x", "min_z", "vs", "gw", "gh", "blend"), &Pasture3DData::stamp_grid);
	ClassDB::bind_method(D_METHOD("stamp_road_line", "layer_id", "plan", "clip", "params"), &Pasture3DData::stamp_road_line);
	ClassDB::bind_method(D_METHOD("get_height_below_along_plan", "layer_id", "plan", "cum", "ds", "n_s"), &Pasture3DData::get_height_below_along_plan);
	ClassDB::bind_method(D_METHOD("stamp_road_surface_control", "layer_id", "surface", "gw", "gh", "min_x", "min_z", "vs", "texture_id", "preserve_base", "min_coverage"), &Pasture3DData::stamp_road_surface_control, DEFVAL(true), DEFVAL(0.004));
	ClassDB::bind_method(D_METHOD("stamp_plow_loop", "layer_id", "poly", "clip", "params", "lut", "src_data"), &Pasture3DData::stamp_plow_loop);
	ClassDB::bind_method(D_METHOD("stamp_splat_loop", "layer_id", "poly", "clip", "params", "lut"), &Pasture3DData::stamp_splat_loop);
	ClassDB::bind_method(D_METHOD("gpu_raster_available"), &Pasture3DData::gpu_raster_available);
	ClassDB::bind_method(D_METHOD("gpu_raster_fits", "gw", "gh"), &Pasture3DData::gpu_raster_fits);
	// Pasture3DSim (PASTURE3D_SIM_NODE_SPEC.md §4, §6, §8.1).
	ClassDB::bind_method(D_METHOD("erode_heightfield", "z", "params", "erodability"), &Pasture3DData::erode_heightfield, DEFVAL(PackedFloat32Array()));
	ClassDB::bind_method(D_METHOD("erosion_progress"), &Pasture3DData::erosion_progress);
	ClassDB::bind_method(D_METHOD("resample_grid", "src", "sw", "sh", "dw", "dh"), &Pasture3DData::resample_grid);
	ClassDB::bind_method(D_METHOD("selector_mask_field", "z", "params", "selectors", "sim_result"), &Pasture3DData::selector_mask_field, DEFVAL(Dictionary()));
	ClassDB::bind_method(D_METHOD("sim_mask_deltas", "deltas", "poly", "params", "lut"), &Pasture3DData::sim_mask_deltas);
	ClassDB::bind_method(D_METHOD("sim_chain_blend", "before", "after", "gate"), &Pasture3DData::sim_chain_blend);
	ClassDB::bind_method(D_METHOD("sim_chain_write", "z0", "zn", "params"), &Pasture3DData::sim_chain_write);
	ClassDB::bind_method(D_METHOD("sim_pass_accumulate", "acc", "before", "after", "gate"), &Pasture3DData::sim_pass_accumulate);
	ClassDB::bind_method(D_METHOD("sim_pass_commit", "before", "acc"), &Pasture3DData::sim_pass_commit);
	ClassDB::bind_method(D_METHOD("apply_sim_block", "layer_id", "min_x", "min_z", "vs", "gw", "gh", "deltas", "blend"), &Pasture3DData::apply_sim_block);
	ClassDB::bind_method(D_METHOD("blend_replace_over_layer", "layer_id", "min_x", "min_z", "vs", "gw", "gh", "vals", "weights", "below", "clip"), &Pasture3DData::blend_replace_over_layer);
	ClassDB::bind_method(D_METHOD("sim_result_build", "parts", "target"), &Pasture3DData::sim_result_build);
	ClassDB::bind_method(D_METHOD("sim_extract_water", "z", "params"), &Pasture3DData::sim_extract_water);
	ClassDB::bind_method(D_METHOD("gc_layer", "layer_id"), &Pasture3DData::gc_layer);
	ClassDB::bind_method(D_METHOD("set_active_layer", "layer_id"), &Pasture3DData::set_active_layer);
	ClassDB::bind_method(D_METHOD("get_active_layer"), &Pasture3DData::get_active_layer);

	ClassDB::bind_method(D_METHOD("save_directory", "directory"), &Pasture3DData::save_directory);
	ClassDB::bind_method(D_METHOD("save_region", "region_location", "directory", "save_16_bit"), &Pasture3DData::save_region, DEFVAL(false));
	ClassDB::bind_method(D_METHOD("load_directory", "directory"), &Pasture3DData::load_directory);
	ClassDB::bind_method(D_METHOD("release_region", "region_location", "update"), &Pasture3DData::release_region, DEFVAL(true));
	ClassDB::bind_static_method("Pasture3DData", D_METHOD("get_region_file_path", "directory", "region_location"), &Pasture3DData::get_region_file_path);
	ClassDB::bind_method(D_METHOD("load_region", "region_location", "directory", "update"), &Pasture3DData::load_region, DEFVAL(true));
	ClassDB::bind_method(D_METHOD("unload_region", "region_location", "update", "write_index"), &Pasture3DData::unload_region, DEFVAL(true), DEFVAL(true));
	ClassDB::bind_method(D_METHOD("write_region_index"), &Pasture3DData::write_region_index);
	ClassDB::bind_method(D_METHOD("is_region_loaded", "region_location"), &Pasture3DData::is_region_loaded);
	ClassDB::bind_method(D_METHOD("get_region_index"), &Pasture3DData::get_region_index);
	ClassDB::bind_method(D_METHOD("get_water_terrain_state", "xz", "level", "margin"), &Pasture3DData::get_water_terrain_state);
	ClassDB::bind_method(D_METHOD("is_water_hidden", "xz", "level", "margin", "radius"), &Pasture3DData::is_water_hidden);
	ClassDB::bind_method(D_METHOD("get_region_generation", "region_location"), &Pasture3DData::get_region_generation);
	ClassDB::bind_method(D_METHOD("get_region_generations"), &Pasture3DData::get_region_generations);
	ClassDB::bind_method(D_METHOD("restore_layer_tiles", "layer_id", "tiles", "generations"), &Pasture3DData::restore_layer_tiles);
	ClassDB::bind_method(D_METHOD("save_layers", "directory"), &Pasture3DData::save_layers);
	ClassDB::bind_method(D_METHOD("load_layers", "directory"), &Pasture3DData::load_layers);

	ClassDB::bind_method(D_METHOD("get_height_maps"), &Pasture3DData::get_height_maps);
	ClassDB::bind_method(D_METHOD("get_control_maps"), &Pasture3DData::get_control_maps);
	ClassDB::bind_method(D_METHOD("get_color_maps"), &Pasture3DData::get_color_maps);
	ClassDB::bind_method(D_METHOD("get_maps", "map_type"), &Pasture3DData::get_maps);
	ClassDB::bind_method(D_METHOD("update_maps", "map_type", "all_regions", "generate_mipmaps"), &Pasture3DData::update_maps, DEFVAL(TYPE_MAX), DEFVAL(true), DEFVAL(false));
	ClassDB::bind_method(D_METHOD("get_height_maps_rid"), &Pasture3DData::get_height_maps_rid);
	ClassDB::bind_method(D_METHOD("get_control_maps_rid"), &Pasture3DData::get_control_maps_rid);
	ClassDB::bind_method(D_METHOD("get_color_maps_rid"), &Pasture3DData::get_color_maps_rid);

	ClassDB::bind_method(D_METHOD("set_pixel", "map_type", "global_position", "pixel"), &Pasture3DData::set_pixel);
	ClassDB::bind_method(D_METHOD("get_pixel", "map_type", "global_position"), &Pasture3DData::get_pixel);
	ClassDB::bind_method(D_METHOD("set_height", "global_position", "height"), &Pasture3DData::set_height);
	ClassDB::bind_method(D_METHOD("get_height", "global_position"), &Pasture3DData::get_height);
	ClassDB::bind_method(D_METHOD("set_color", "global_position", "color"), &Pasture3DData::set_color);
	ClassDB::bind_method(D_METHOD("get_color", "global_position"), &Pasture3DData::get_color);
	ClassDB::bind_method(D_METHOD("set_control", "global_position", "control"), &Pasture3DData::set_control);
	ClassDB::bind_method(D_METHOD("get_control", "global_position"), &Pasture3DData::get_control);
	ClassDB::bind_method(D_METHOD("set_roughness", "global_position", "roughness"), &Pasture3DData::set_roughness);
	ClassDB::bind_method(D_METHOD("get_roughness", "global_position"), &Pasture3DData::get_roughness);

	ClassDB::bind_method(D_METHOD("set_control_base_id", "global_position", "texture_id"), &Pasture3DData::set_control_base_id);
	ClassDB::bind_method(D_METHOD("get_control_base_id", "global_position"), &Pasture3DData::get_control_base_id);
	ClassDB::bind_method(D_METHOD("set_control_overlay_id", "global_position", "texture_id"), &Pasture3DData::set_control_overlay_id);
	ClassDB::bind_method(D_METHOD("get_control_overlay_id", "global_position"), &Pasture3DData::get_control_overlay_id);
	ClassDB::bind_method(D_METHOD("set_control_blend", "global_position", "blend_value"), &Pasture3DData::set_control_blend);
	ClassDB::bind_method(D_METHOD("get_control_blend", "global_position"), &Pasture3DData::get_control_blend);
	ClassDB::bind_method(D_METHOD("set_control_angle", "global_position", "degrees"), &Pasture3DData::set_control_angle);
	ClassDB::bind_method(D_METHOD("get_control_angle", "global_position"), &Pasture3DData::get_control_angle);
	ClassDB::bind_method(D_METHOD("set_control_scale", "global_position", "percentage_modifier"), &Pasture3DData::set_control_scale);
	ClassDB::bind_method(D_METHOD("get_control_scale", "global_position"), &Pasture3DData::get_control_scale);
	ClassDB::bind_method(D_METHOD("set_control_hole", "global_position", "enable"), &Pasture3DData::set_control_hole);
	ClassDB::bind_method(D_METHOD("get_control_hole", "global_position"), &Pasture3DData::get_control_hole);
	ClassDB::bind_method(D_METHOD("set_control_navigation", "global_position", "enable"), &Pasture3DData::set_control_navigation);
	ClassDB::bind_method(D_METHOD("get_control_navigation", "global_position"), &Pasture3DData::get_control_navigation);
	ClassDB::bind_method(D_METHOD("set_control_auto", "global_position", "enable"), &Pasture3DData::set_control_auto);
	ClassDB::bind_method(D_METHOD("get_control_auto", "global_position"), &Pasture3DData::get_control_auto);

	ClassDB::bind_method(D_METHOD("get_normal", "global_position"), &Pasture3DData::get_normal);
	ClassDB::bind_method(D_METHOD("is_in_slope", "global_position", "slope_range", "normal"), &Pasture3DData::is_in_slope, DEFVAL(V3_ZERO));
	ClassDB::bind_method(D_METHOD("get_texture_id", "global_position"), &Pasture3DData::get_texture_id);
	ClassDB::bind_method(D_METHOD("get_mesh_vertex", "lod", "filter", "global_position"), &Pasture3DData::get_mesh_vertex);

	ClassDB::bind_method(D_METHOD("get_height_range"), &Pasture3DData::get_height_range);
	ClassDB::bind_method(D_METHOD("calc_height_range", "recursive"), &Pasture3DData::calc_height_range, DEFVAL(false));

	ClassDB::bind_method(D_METHOD("import_images", "images", "global_position", "offset", "scale"), &Pasture3DData::import_images, DEFVAL(V3_ZERO), DEFVAL(0.f), DEFVAL(1.f));
	ClassDB::bind_method(D_METHOD("export_image", "file_name", "map_type", "mode"), &Pasture3DData::export_image, DEFVAL(TYPE_HEIGHT), DEFVAL(EXPORT_SLICED));
	ClassDB::bind_method(D_METHOD("layered_to_image", "map_type", "bounds"), &Pasture3DData::layered_to_image, DEFVAL(Rect2i()));
	ClassDB::bind_method(D_METHOD("dump", "verbose"), &Pasture3DData::dump, DEFVAL(false));

	int ro_flags = PROPERTY_USAGE_EDITOR | PROPERTY_USAGE_READ_ONLY;
	ADD_PROPERTY(PropertyInfo(Variant::ARRAY, "region_locations", PROPERTY_HINT_ARRAY_TYPE, "Vector2i", ro_flags), "set_region_locations", "get_region_locations");
	ADD_PROPERTY(PropertyInfo(Variant::ARRAY, "height_maps", PROPERTY_HINT_ARRAY_TYPE, "Image", ro_flags), "", "get_height_maps");
	ADD_PROPERTY(PropertyInfo(Variant::ARRAY, "control_maps", PROPERTY_HINT_ARRAY_TYPE, "Image", ro_flags), "", "get_control_maps");
	ADD_PROPERTY(PropertyInfo(Variant::ARRAY, "color_maps", PROPERTY_HINT_ARRAY_TYPE, "Image", ro_flags), "", "get_color_maps");

	ADD_SIGNAL(MethodInfo("maps_changed"));
	ADD_SIGNAL(MethodInfo("region_map_changed"));
	ADD_SIGNAL(MethodInfo("height_maps_changed"));
	ADD_SIGNAL(MethodInfo("control_maps_changed"));
	ADD_SIGNAL(MethodInfo("color_maps_changed"));
	ADD_SIGNAL(MethodInfo("maps_edited", PropertyInfo(Variant::AABB, "edited_area")));
	ADD_SIGNAL(MethodInfo("layers_changed"));
	ADD_SIGNAL(MethodInfo("region_loaded", PropertyInfo(Variant::VECTOR2I, "region_location")));
	ADD_SIGNAL(MethodInfo("region_unloaded", PropertyInfo(Variant::VECTOR2I, "region_location")));
}

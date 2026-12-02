# Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.
#
# Pasture3DLayerBrush — a container node that owns one layer and gives it to every height brush beneath it,
# the way a Pasture3DRoadNetwork groups roads. See PASTURE3D_LAYER_BRUSH_SPEC.md.
#
# ---- STAGE 1: THE BASE (phase 3) ----
#
# The Layer's own stack runs over the ground below its base row and writes only the cells it moved into that
# row (`bake_base`), keyed so an unchanged input skips it. Members then bake over it. See "Stage 1" below.
#
# ---- IDENTITY AND MEMBERSHIP ----
#
# Members bake exactly as brushes sharing a free layer always have — the
# sibling repaint in `_refresh_owner` already makes a layer's bake layer-granular. What this node adds is
# WHICH layer that is, and the refusal (in `Pasture3DTerrainBrush._layer_owner_allowed`) to let a member be
# anywhere else.
#
# ---- TWO ROWS, SHOWN AS ONE ----
#
# The node owns a BASE row (`<uid>#base`, REPLACE) directly beneath its MAIN row (`<uid>`). Members paint the
# main row. The base row is where phase 3's stack result will live: members read "the ground below their
# layer", so a result in the row beneath reaches every snap and every below-reading modifier through the read
# they already make. Phase 1 creates, names, pairs and removes both rows; the base stays empty.
#
# The Layers dock lists the pair as ONE row and applies every action to both (§8.4). The unit and
# shown-row logic lives here as static functions, so the dock and the gate run the same code.
#
# ---- IDENTITY ----
#
# The owner id is a uid, not the name: renaming the node renames the rows and never rebinds a member. A
# duplicated node carries the uid it was copied from, so `_claim_unique_uid` gives the copy a fresh one.
@tool
@icon("res://addons/pasture_3d/icons/brush_terrain.svg")
class_name Pasture3DLayerBrush
extends Pasture3DTerrainBrush

const LAYER_BASE_SUFFIX: String = "#base"
## Every Layer brush, so a duplicate can find the node whose uid it copied.
const LAYER_GROUP: StringName = &"pasture3d_layer_brush"
## Refusals kept for the configuration warnings. A record of attempts, not of a broken state: a refused
## assignment leaves the scene unchanged, so there is nothing to fix and no reason to keep every one.
const MAX_VIOLATIONS: int = 5

## The stable half of the owner id. Generated once and never derived from the name (§3.1).
@export_storage var _layer_uid: String = ""

## Refused assignments naming this Layer brush: {node, owner, message, time}. Not persisted.
var _violations: Array = []
var _rename_queued: bool = false
## The rows a delete took off the stack, as [[layer, index], ...] ascending, so undoing the delete puts the
## SAME layer objects back where they were. Exact rather than rebuilt: the tiles come back with them.
var _removed_rows: Array = []
## Delete detection is editor-only: at runtime a Layer brush leaving the tree is a scene being unloaded, and
## taking its rows with it would alter the terrain a game is still showing. Gates turn this on.
var detect_delete_headless: bool = false


func _init() -> void:
	super()
	if _layer_uid == "":
		_layer_uid = _new_uid()


func _ready() -> void:
	_claim_unique_uid()
	add_to_group(LAYER_GROUP)
	super()
	if not renamed.is_connected(_queue_rename_sync):
		renamed.connect(_queue_rename_sync)
	adopt_members()
	_sync_row_names()
	_ready_flip_check()
	_connect_region_signal()


func _notification(what: int) -> void:
	# The base class's _notification runs too (GDScript calls every level); this only adds the delete check.
	if what == NOTIFICATION_EXIT_TREE:
		if _ready_done and (Engine.is_editor_hint() or detect_delete_headless):
			_check_deleted.call_deferred()
	elif what == NOTIFICATION_ENTER_TREE:
		if not _removed_rows.is_empty():
			_restore_rows()


static func _new_uid() -> String:
	return "%x" % absi(ResourceUID.create_id())


## The owner id of the MAIN row, which every member stores in `_layer_owner`.
func layer_owner_id() -> String:
	return LAYER_BRUSH_OWNER_PREFIX + _layer_uid


## The owner id of the BASE row, directly beneath the main row.
func base_owner_id() -> String:
	return layer_owner_id() + LAYER_BASE_SUFFIX


## ---- Brush hooks ----------------------------------------------------------------------------------------

## The Layer brush draws nothing of its own. Answering false keeps it out of every sibling set, hides the
## brush-only Layer dropdown, and stops `_ensure_layer_for` making a row under the base class's naming.
func _paints() -> bool:
	return false


func _wants_own_splines() -> bool:
	return false


func _default_layer_name() -> String:
	return "Layer"


func _layer_brush_refusal_reason() -> String:
	return "A Layer brush is not a member of another; a nested Layer brush owns its own layer."


func _supports_modifiers() -> bool:
	return true


## Only a Height Layer runs its own stack (stage 1), so only it has deferrable work of its own.
func _stack_defers() -> bool:
	return layer_type == LayerType.HEIGHT and super()


## Bake Scale reaches 8x and 16x here. A Layer's stack spans the landscape, and its large-feature noise still
## gets enough samples per period at those spacings; the PERIOD_SAMPLES_MIN cap still steps a finer one down.
func _max_bake_scale_index() -> int:
	return 4


## ---- Bake All Brushes (§9) ------------------------------------------------------------------------------

## Re-solve this Layer and every brush under it, from scratch, as one undo action.
##
## The difference from Refresh is the CACHE DROP. Refresh re-runs the bake, but a frozen erosion solve and a
## grown relief field are both served from cache, so on exactly the brushes this button exists for Refresh
## does visibly nothing. This drops those caches first, which is the same reason the SimManager's Bake All
## Brushes does (see `_bake_all_step` there); that one works per layer owner, and a Layer brush IS one owner,
## so this is that button scoped to this Layer.
@export_tool_button("Bake All Brushes") var _bake_all_btn = bake_all_brushes

## Empty this Layer's rows and drop its members' caches without re-baking: the way to get rid of height a
## removed or moved brush left behind. Bake All Brushes paints the members back from scratch.
@export_tool_button("Clear Layer Data") var _clear_layer_btn = _clear_layer_button


func _clear_layer_button() -> void:
	var dock = Engine.get_meta("pasture3d_layers_dock") if Engine.has_meta("pasture3d_layers_dock") else null
	if dock != null and is_instance_valid(dock) and dock.has_method("clear_layer_brush"):
		dock.clear_layer_brush(self)
	else:
		clear_layer_data()

## The last Bake All Brushes run's report. Not stored in the scene: it describes a run, not a setting. Set by
## both entry points, so the editor button and a script see the same thing.
var last_bake_report: Dictionary = {}

## ---- Layer Type -------------------------------------------------------------------------------------------

## Append only: the int is stored, and matches Pasture3DData.MapType (HEIGHT 0, CONTROL 1, COLOR 2).
enum LayerType { HEIGHT, CONTROL, COLOR }

## What this Layer's rows hold, and so which brushes beneath it are members. Height: height brushes (Mound,
## Plow, ...) and the Layer's own modifier stack. Control: Splat brushes, painting texture. Color: Color
## brushes, whose graph Color Sinks paint the Layer's row. A brush of another type under this node keeps its
## own layer and shows a warning. Only a Height Layer runs its own stack; the others hide it.
##
## Changing it empties both rows (a tile format cannot be converted), retypes them, rebinds the brushes
## beneath and re-bakes. Undo sets it back and re-bakes the same way.
@export var layer_type: LayerType = LayerType.HEIGHT:
	set(v):
		if layer_type == v:
			return
		layer_type = v
		notify_property_list_changed()
		update_configuration_warnings()
		if _ready_done:
			_apply_layer_type()


## The Pasture3DData map type of this Layer's rows. Members must paint the same one
## (`Pasture3DTerrainBrush._layer_type_mismatch`).
func layer_map_type() -> int:
	return int(layer_type)


## Bring the rows and the membership in line with `layer_type`, then re-bake.
func _apply_layer_type() -> void:
	if not is_configured():
		return
	ensure_rows()
	_base_key = ""
	_base_box = AABB()
	_base_change = AABB()
	# Every painting brush whose nearest Layer is this one: the members that no longer match leave for a free
	# layer of their own type, and the ones that now match join.
	if is_inside_tree():
		for n in get_tree().get_nodes_in_group(BRUSH_GROUP):
			if n != self and is_instance_valid(n) and is_ancestor_of(n) and n._paints() and n._layer_brush_host() == self:
				n._sync_layer_host()
				n.update_configuration_warnings()
	if Engine.is_editor_hint():
		_schedule_refresh()
	else:
		bake_layer(false)


## Gate control (LayerBrushTypeGate): rows keep the type they were made with.
var no_retype: bool = false


## Rows created under another type are REPLACED, in place, by fresh rows of `layer_type`: same index, name,
## visibility, lock, opacity and blend, no tiles. Replaced rather than retyped with `set_map_type`, because
## creating a Control or Color row through `create_owned_layer_typed` is what makes the terrain's dense base
## of that type, without which the row has nothing to composite over.
func _retype_rows() -> void:
	var stack := _stack()
	if stack == null:
		return
	var want := layer_map_type()
	if no_retype:
		return
	var stale: Array = [] # [old layer, index, owner], base first
	for owner in [base_owner_id(), layer_owner_id()]:
		var idx: int = stack.find_layer_by_owner(owner)
		if idx >= 0 and stack.get_layer(idx).get_map_type() != want:
			stale.append([stack.get_layer(idx), idx, owner])
	if stale.is_empty():
		return
	var regions := {}
	var old_types := {}
	for e in stale:
		var old: Pasture3DLayer = e[0]
		old_types[old.get_map_type()] = true
		for loc in old.get_region_locations():
			regions[loc] = true
		old.set_owner_id(String(e[2]) + "#retyping") # frees the owner id for the fresh row
	var before: Array = stack.get_layers().duplicate()
	var fresh := {}
	for e in stale:
		var old: Pasture3DLayer = e[0]
		var ni: int = terrain.data.create_owned_layer_typed(e[2], old.get_layer_name(), old.get_blend_mode(), want)
		if ni < 0:
			old.set_owner_id(e[2])
			continue
		var nl: Pasture3DLayer = stack.get_layer(ni)
		nl.set_visible(old.is_visible())
		nl.set_locked(old.is_locked())
		nl.set_opacity(old.get_opacity())
		fresh[old] = nl
	if fresh.is_empty():
		return
	# The fresh rows were appended (and possibly a new dense base with them). Put each fresh row where its
	# old one was, drop the old ones, and keep anything else that appeared.
	var placed := {}
	var layers: Array = []
	for l in before:
		if fresh.has(l):
			layers.append(fresh[l])
			placed[fresh[l]] = true
		else:
			layers.append(l)
	for l in stack.get_layers():
		if not before.has(l) and not placed.has(l):
			layers.append(l)
	_swap_layers(stack, layers, regions)
	for t in old_types:
		terrain.data.update_maps(int(t), false, false)


## ---- Stage 1: the base (§6.1, phase 3) ------------------------------------------------------------------

## Append only: the int is stored.
enum ExtentMode { WHOLE_TERRAIN, CHILDREN_FOOTPRINTS, WHOLE_REGION }

## Where the Layer's stack runs. Whole Terrain: every region. Children Footprints: the members' outlines,
## feathered over Modifier Margin. In Whole Terrain mode no member edit ever re-solves the base.
@export var extent_mode: ExtentMode = ExtentMode.WHOLE_TERRAIN:
	set(v):
		if extent_mode == v:
			return
		extent_mode = v
		notify_property_list_changed()
		_schedule_refresh()

## Append only: the int is stored, and matches Pasture3DLayer.BlendMode.
enum BlendMode { REPLACE, ADD, MAX, MIN }

## How the Layer's main row (the one its children paint) composites onto the rows below. The base row stays
## Replace. Proxies the row, so the Layers dock and the Inspector show and set the same value; the stored copy
## is only used when the rows are first created.
@export var blend_mode: BlendMode = BlendMode.REPLACE:
	get:
		var row := _row_for(layer_owner_id()) if _layer_uid != "" else null
		return (row.get_blend_mode() as BlendMode) if row != null else _blend_mode
	set(v):
		_blend_mode = v
		var row := _row_for(layer_owner_id()) if _layer_uid != "" else null
		if row == null or row.get_blend_mode() == int(v):
			return
		row.set_blend_mode(int(v))
		terrain.data.recomposite_layer(_stack().find_layer_by_owner(layer_owner_id()))
var _blend_mode: BlendMode = BlendMode.REPLACE

## The key the base row was last solved under (§6.2). Stored, so a reload skips stage 1 until something changes.
@export_storage var _base_key: String = ""
## The extent the base row was last written over, so the next solve clears it even when the extent shrinks.
@export_storage var _base_box: AABB = AABB()

## Stage 1 solves since this node was created. Gates count re-solves with it; not persisted.
var base_solve_count: int = 0
## "solve", "skip" or "clear" for the last `bake_base`.
var last_base_decision: String = ""
## Cells the last solve held in the base row (moved by at least MODIFIER_MARGIN_EPS).
var base_cell_count: int = 0
## Test hook for LB-A's control: hold every cell the stack produced, not only the moved ones.
var hold_every_cell: bool = false
## Test hook for LB-K's control: key without the below digest.
var key_without_below: bool = false
## Test hook for LB-G's control: run the first-member flip on load as well.
var flip_on_load: bool = false
## Test hook for LB-H's control: build the Footprints profile from member AABBs, not outlines.
var profile_from_aabbs: bool = false
## Test hook for LB-E's control: clear and recomposite an empty base row as if it held something.
var no_empty_shortcut: bool = false
## Test hooks for LB-R/LB-V/LB-F's controls: re-read on a repass, composite an empty-to-empty solve, re-check
## the base during a run's member passes.
var no_repass_reuse: bool = false
var no_empty_skip: bool = false
var no_run_fresh: bool = false
## Test hook for LB-F's rect control: a member's rect bake asks `base_is_stale` before `bake_base`, as it used to.
var stale_check_first: bool = false
## Work counters the gates read: `_base_inputs` calls, full below reads, profile builds, base composites.
var base_input_builds: int = 0
var base_below_reads: int = 0
var base_profile_builds: int = 0
var base_composites: int = 0
## Pass 1's reads, reused by this run's driver repasses. Not persisted; cleared when the run ends.
var _repass_memo: Dictionary = {}
## True between this run's base commit and its end: member passes find the base already answered.
var _base_committed_in_run: bool = false


## ---- Whole Region (§7.1, §7.5, phase 3b) ---------------------------------------------------------------

## Region grid coordinates the stack runs over in Whole Region mode. Sorted and de-duplicated on assign.
## Entries naming no existing region stay listed, are ignored, and are named in the configuration warnings.
@export var selected_regions: Array[Vector2i] = []:
	set(v):
		_selection_raw = v.duplicate()
		var seen := {}
		var out: Array[Vector2i] = []
		for r: Vector2i in v:
			if not seen.has(r):
				seen[r] = true
				out.append(r)
		out.sort_custom(func(a: Vector2i, b: Vector2i) -> bool: return a.y < b.y or (a.y == b.y and a.x < b.x))
		if out == selected_regions:
			return
		selected_regions = out
		update_configuration_warnings()
		_update_region_overlay()
		if extent_mode == ExtentMode.WHOLE_REGION:
			_schedule_refresh()

## Selected regions the REGION tool removed, so undoing that removal re-selects them (D12). Stored, because the
## undo can come after a save.
@export_storage var _dropped_regions: Array[Vector2i] = []

## Click a region in the viewport to toggle it; drag to paint. Esc or deselecting the node exits.
@export_tool_button("Select Regions") var _select_regions_btn = toggle_select_regions
## Shown in place of Select Regions while the tool is on: press it to stop selecting. The two buttons swap in
## `_validate_property`, so the inspector always says which state the tool is in.
@export_tool_button("Done Selecting Regions") var _stop_select_regions_btn = toggle_select_regions

## True while the viewport Select Regions interaction is active. Not stored.
var select_regions_active: bool = false
signal select_regions_toggled(active: bool)

## The list as assigned, before sorting. Only LB-M's control keys on it.
var _selection_raw: Array = []
var _overlay_selected: bool = false
var _overlay: MeshInstance3D = null
## Test hooks: LB-M key on the unsorted list, LB-M flip from any mode, LB-N profile 1 over the whole extent,
## LB-O never restore a dropped region.
var key_unsorted_selection: bool = false
var flip_any_mode: bool = false
var profile_full_extent: bool = false
var no_dropped_restore: bool = false


func _region_world() -> float:
	return float(terrain.region_size) * terrain.vertex_spacing


## The selected regions that exist, sorted.
func _valid_selection() -> Array[Vector2i]:
	var out: Array[Vector2i] = []
	if not is_instance_valid(terrain) or terrain.data == null:
		return out
	var locs := {}
	for l: Vector2i in terrain.data.region_locations:
		locs[l] = true
	for r in selected_regions:
		if locs.has(r):
			out.append(r)
	return out


## §7.2 Whole Region: 1 inside the selection, smoothstep 1 -> 0 over the margin outside it. The selection is a
## union of axis-aligned squares, so the distance is exact: no JFA, no approximation. Native: it spans the extent.
func _region_profile(p_inp: Dictionary) -> PackedFloat64Array:
	var regions := PackedVector2Array()
	for loc in _valid_selection():
		regions.append(Vector2(loc))
	return Pasture3DUtil.layer_region_profile(regions, _region_world(), p_inp["gw"], p_inp["gh"], p_inp["min_x"],
			p_inp["min_z"], p_inp["vs"], _effective_modifier_margin())


func _connect_region_signal() -> void:
	if is_instance_valid(terrain) and terrain.data != null and not terrain.data.region_map_changed.is_connected(_on_region_map_changed):
		terrain.data.region_map_changed.connect(_on_region_map_changed)


## D12. A selected region that no longer exists is dropped with a warning and remembered; one that comes back
## (the REGION tool's undo) is re-selected. A plain property write, not an undo action of its own.
func _on_region_map_changed() -> void:
	if not is_instance_valid(terrain) or terrain.data == null:
		return
	var locs := {}
	for l: Vector2i in terrain.data.region_locations:
		locs[l] = true
	var keep: Array[Vector2i] = []
	var changed := false
	for r in selected_regions:
		if locs.has(r):
			keep.append(r)
		else:
			if not _dropped_regions.has(r):
				_dropped_regions.append(r)
			push_warning("Pasture3D Layer brush '%s': selected region %s was removed; dropped it from the selection." % [name, r])
			changed = true
	if not no_dropped_restore:
		var still: Array[Vector2i] = []
		for r in _dropped_regions:
			if locs.has(r):
				if not keep.has(r):
					keep.append(r)
					changed = true
			else:
				still.append(r)
		_dropped_regions = still
	if changed:
		selected_regions = keep


func toggle_select_regions() -> void:
	set_select_regions_active(not select_regions_active)


func set_select_regions_active(p_on: bool) -> void:
	if p_on == select_regions_active:
		return
	select_regions_active = p_on
	_update_region_overlay()
	# Swap Select Regions / Done Selecting Regions in the inspector.
	notify_property_list_changed()
	if Engine.is_editor_hint() and is_inside_tree():
		EditorInterface.get_editor_toaster().push_toast(
				"Select Regions on: click or drag regions, then press Done Selecting Regions (or Esc)." if p_on
				else "Select Regions off.", EditorToaster.SEVERITY_INFO)
	select_regions_toggled.emit(p_on)


## The region tile under a world position, or null where there is no region. Never adds or removes one.
func region_at(p_world: Vector3) -> Variant:
	if not is_instance_valid(terrain) or terrain.data == null or not terrain.data.has_regionp(p_world):
		return null
	var rsw := _region_world()
	return Vector2i(floori(p_world.x / rsw), floori(p_world.z / rsw))


## The selection after painting `p_tiles` to `p_state` (on or off). Pure: assigning it is the caller's undo action.
func painted_selection(p_tiles: Array, p_state: bool) -> Array[Vector2i]:
	var out: Array[Vector2i] = selected_regions.duplicate()
	for t: Vector2i in p_tiles:
		if p_state and not out.has(t):
			out.append(t)
		elif not p_state:
			out.erase(t)
	return out


## ---- Overlay: an INTERNAL child, never saved, shown while the tool is active or the node is selected ----

func set_overlay_selected(p_on: bool) -> void:
	_overlay_selected = p_on
	_update_region_overlay()


func _update_region_overlay() -> void:
	show_region_overlay(selected_regions, null)


## Draw `p_selection` filled and `p_hover` outlined, draped over the surface.
func show_region_overlay(p_selection: Array, p_hover: Variant) -> void:
	var want := Engine.is_editor_hint() and is_inside_tree() and (select_regions_active or _overlay_selected) \
			and extent_mode == ExtentMode.WHOLE_REGION and is_instance_valid(terrain) and terrain.data != null
	if not want:
		if _overlay != null:
			_overlay.visible = false
		return
	if _overlay == null:
		_overlay = MeshInstance3D.new()
		_overlay.top_level = true
		_overlay.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_OFF
		var mat := StandardMaterial3D.new()
		mat.shading_mode = BaseMaterial3D.SHADING_MODE_UNSHADED
		mat.transparency = BaseMaterial3D.TRANSPARENCY_ALPHA
		mat.no_depth_test = true
		mat.cull_mode = BaseMaterial3D.CULL_DISABLED
		mat.vertex_color_use_as_albedo = true
		_overlay.material_override = mat
		add_child(_overlay, false, Node.INTERNAL_MODE_BACK)
	_overlay.global_transform = Transform3D.IDENTITY
	_overlay.visible = true
	var im := ImmediateMesh.new()
	var rsw := _region_world()
	const STEPS := 16
	var fill := Color(0.3, 0.7, 1.0, 0.25)
	if not p_selection.is_empty():
		im.surface_begin(Mesh.PRIMITIVE_TRIANGLES)
		for loc: Vector2i in p_selection:
			var o := Vector2(loc.x * rsw, loc.y * rsw)
			var st := rsw / STEPS
			for j in range(STEPS):
				for i in range(STEPS):
					var a := _drape(o + Vector2(i, j) * st)
					var b := _drape(o + Vector2(i + 1, j) * st)
					var c := _drape(o + Vector2(i + 1, j + 1) * st)
					var d := _drape(o + Vector2(i, j + 1) * st)
					for p in [a, b, c, a, c, d]:
						im.surface_set_color(fill)
						im.surface_add_vertex(p)
		im.surface_end()
	if p_hover != null:
		var hv: Vector2i = p_hover
		var o := Vector2(hv.x * rsw, hv.y * rsw)
		var corners := [o, o + Vector2(rsw, 0), o + Vector2(rsw, rsw), o + Vector2(0, rsw), o]
		im.surface_begin(Mesh.PRIMITIVE_LINE_STRIP)
		for k in range(4):
			for s in range(STEPS):
				im.surface_set_color(Color(1.0, 0.9, 0.2, 1.0))
				im.surface_add_vertex(_drape(corners[k].lerp(corners[k + 1], float(s) / STEPS)))
		im.surface_set_color(Color(1.0, 0.9, 0.2, 1.0))
		im.surface_add_vertex(_drape(o))
		im.surface_end()
	_overlay.mesh = im


func _drape(p_xz: Vector2) -> Vector3:
	var h: float = terrain.data.get_height(Vector3(p_xz.x, 0.0, p_xz.y))
	return Vector3(p_xz.x, (h if is_finite(h) else 0.0) + 0.5, p_xz.y)


## First member into an empty Whole Terrain Layer switches it to Children Footprints (D2). Only from Whole
## Terrain, only for the first, and only on a join: `_sync_layer_host` does not call this on load.
func _on_member_joined(_p_member: Node) -> void:
	var from_ok := extent_mode == ExtentMode.WHOLE_TERRAIN or (flip_any_mode and extent_mode != ExtentMode.CHILDREN_FOOTPRINTS)
	if from_ok and member_count() == 1:
		extent_mode = ExtentMode.CHILDREN_FOOTPRINTS


func _ready_flip_check() -> void:
	if flip_on_load and member_count() == 1:
		_on_member_joined(null)


## A Layer bake: stage 1, then every member through the shared-layer bake (which runs stage 1 again and
## finds the key matching). With no members the base still runs (D15).
func bake_layer(p_record_undo: bool = false) -> void:
	if not is_configured():
		return
	var owner := layer_owner_id()
	var can_undo := p_record_undo and _editor_undo() != null
	var before: Dictionary = _snapshot_owner(owner) if can_undo else {}
	var mem := members()
	if children_before_base and not mem.is_empty():
		_hold_base = true
		_log_children()
		mem[0]._refresh_owner(owner, false, [])
		_hold_base = false
		_base_pass()
	else:
		_base_pass()
		if not mem.is_empty():
			_log_children()
			mem[0]._refresh_owner(owner, false, [])
	_base_change = AABB()
	_commit_deferred_undo(owner, before, can_undo)


## Drop every row this Layer owns and bake it again from the node tree: the base re-solved, the members that
## still exist repainted. The Layers dock's Clear, and a member deleted from under the Layer, both land here;
## a plain bake cannot, because it clears only the footprints of members that are still there.
func rebuild_layer() -> void:
	if not is_configured() or _layer_run_active or _erosion_running:
		return
	ensure_rows()
	var stack := _stack()
	if stack == null:
		return
	var regions := {}
	for i in _owned_row_indices():
		var l := stack.get_layer(i)
		for loc in l.get_region_locations():
			regions[loc] = true
		l.set_tiles({})
	_base_key = ""
	_base_box = AABB()
	_base_change = AABB()
	for loc in regions:
		terrain.data.composite_region(loc, Rect2i(), false)
	terrain.data.update_maps()
	# Not awaited, as `_refresh_consumers` does: an await would make every caller a coroutine.
	if _wants_deferred_bake():
		bake_layer_run(false)
	else:
		bake_layer(false)


## Wipe both rows of this Layer and drop every cache that could paint them back, WITHOUT re-baking. Unlike
## `rebuild_layer`, which repaints the members straight away (and so serves a frozen solve or a stale stamp
## right back into the rows), this leaves the Layer empty until Bake All Brushes or the next edit. Undo
## lives with the caller (the Layers dock snapshots the tiles), so this is the bare operation.
func clear_layer_data() -> void:
	if not is_configured() or _layer_run_active or _erosion_running:
		return
	ensure_rows()
	var stack := _stack()
	if stack == null:
		return
	for b in ([self] as Array) + members():
		if not is_instance_valid(b):
			continue
		b.clear_erosion_caches()
		b.clear_relief_growth()
		b._stamp_cache.clear()
		b._curve_cache.clear()
	var regions := {}
	for i in _owned_row_indices():
		var l := stack.get_layer(i)
		for loc in l.get_region_locations():
			regions[loc] = true
		l.set_tiles({})
	_base_key = ""
	_base_box = AABB()
	_base_change = AABB()
	for loc in regions:
		terrain.data.composite_region(loc, Rect2i(), false)
	terrain.data.update_maps()


func refresh(record_undo: bool = false) -> void:
	if not Engine.is_editor_hint() or not is_configured():
		return
	if _wants_deferred_bake():
		await bake_layer_run(record_undo)
		return
	bake_layer(record_undo)


## The refresh tick's non-painting branch lands here; a Layer brush has no graph consumers of its own.
func _refresh_consumers() -> void:
	if _wants_deferred_bake():
		bake_layer_run(false)
	else:
		bake_layer(false)


## ---- The run (§9, phase 4) ------------------------------------------------------------------------------

## Stage order, appended by every bake: "clear" (Bake All), "base_solve" per stage-1 solve pass,
## "base_commit" when stage 1 is done, "child:<name>" per member bake pass, "cancelled" when a cancel ended
## the run before its members baked. Gates read it; not persisted.
var work_log: Array[String] = []
## Gate control (LB-L, LB-S): the members bake, and collect their pending solves, before the base commits.
var children_before_base: bool = false
## Set while members bake ahead of the base under the control, so their inline `bake_base` writes nothing.
var _hold_base: bool = false
var _layer_run_active: bool = false


## The Layer is the run owner: its own stack defers, or any member's does.
func _wants_deferred_bake() -> bool:
	if not (Engine.is_editor_hint() or force_deferred_erosion):
		return false
	if _erosion_running or _layer_run_active or _task_id != -1 or not is_inside_tree():
		return false
	if _stack_defers():
		return true
	for mbr in members():
		if is_instance_valid(mbr) and mbr._stack_defers():
			return true
	return false


## One deferred run over the Layer (§9). Stage 1 runs its whole driver (LIVE_ROUNDS included) and commits
## before any member's pass 1, so every member solve reads THIS run's base. `p_lead` and `p_member_bake` are
## the member that asked and its bake (full or rect); by default the first member bakes the whole owner.
func bake_layer_run(p_record_undo: bool = false, p_lead: Node = null, p_member_bake: Callable = Callable()) -> void:
	if not is_configured() or _layer_run_active or _erosion_running:
		return
	_layer_run_active = true
	var owner := layer_owner_id()
	var can_undo := p_record_undo and _editor_undo() != null
	var before: Dictionary = _snapshot_owner(owner) if can_undo else {}
	var mem := members()
	var lead: Node = p_lead if p_lead != null else (mem[0] if not mem.is_empty() else null)
	var bake := p_member_bake
	if not bake.is_valid() and lead != null:
		bake = lead._refresh_owner.bind(owner, false, [])
	_cancel = false
	_base_committed_in_run = false
	_repass_memo = {}
	if children_before_base and lead != null:
		_hold_base = true
		await _run_members(lead, bake, owner)
		_hold_base = false
		await _run_base()
	else:
		await _run_base()
		# Members cannot move anything stage 1 reads while they bake, so the base this run just committed
		# answers every member pass; asking again re-read and re-hashed the whole extent per pass.
		_base_committed_in_run = not _cancel and not no_run_fresh
		if not _cancel and lead != null and is_instance_valid(lead):
			await _run_members(lead, bake, owner)
		elif _cancel:
			work_log.append("cancelled")
	_base_committed_in_run = false
	_repass_memo = {}
	_layer_run_active = false
	# Every pass of the member stage has repainted what the base moved; the next edit starts from nothing.
	_base_change = AABB()
	_commit_deferred_undo(owner, before, can_undo)


## Bake All Brushes, the editor front end: drops the caches, then runs the Layer deferred so the editor keeps
## drawing and Cancel can reach the brush that is actually solving.
func bake_all_brushes() -> void:
	var ctx := _bake_all_begin()
	if not bool(ctx["ok"]):
		last_bake_report = ctx["report"]
		return
	if _wants_deferred_bake():
		await bake_layer_run(true)
	else:
		bake_layer(true)
	var rep: Dictionary = ctx["report"]
	rep["cancelled"] = _cancel
	last_bake_report = rep
	print(("%s: Bake All Brushes %s — the base and %d member brush(es), %d frozen solve(s) and %d grown "
		+ "relief field(s) cleared.")
		% [name, "CANCELLED" if bool(rep["cancelled"]) else "done", int(rep["members"]),
			int(rep["cleared"]), int(rep["grown"])])


## The scripted entry point, so gates and tools get a report back and no frames are yielded.
##
## `{ok, reason, members, cleared, grown, cancelled}`. Separate from the button for the same reason the
## SimManager's `bake_all_brushes_now` is: a coroutine that finishes some frames later cannot be asserted on,
## and `EditorUndoRedoManager` does not exist headless, so the undo has to be reachable without it.
func bake_all_brushes_now(p_record_undo: bool = false) -> Dictionary:
	var ctx := _bake_all_begin()
	if not bool(ctx["ok"]):
		last_bake_report = ctx["report"]
		return ctx["report"]
	bake_layer(p_record_undo)
	var rep: Dictionary = ctx["report"]
	rep["cancelled"] = _cancel
	last_bake_report = rep
	return rep


## Validate, then drop every cache that would let the bake serve an old answer. `ok` false means nothing was
## touched and `report.reason` says why.
##
## Unlike the SimManager's loop there is nothing to clear incrementally: a Layer brush is ONE layer owner, so
## there is no second owner that a cancel could leave half-cleared. Everything under this Layer is dropped up
## front, and a cancel then leaves this Layer showing its un-eroded shape -- which it reports.
func _bake_all_begin() -> Dictionary:
	var report := {"ok": false, "reason": "", "members": 0, "cleared": 0, "grown": 0, "cancelled": false}
	if not is_configured():
		report["reason"] = "no Pasture3D terrain assigned"
		push_warning("%s: %s." % [name, report["reason"]])
		return {"ok": false, "report": report}
	if _layer_run_active or _erosion_running:
		report["reason"] = "a solve is already running"
		push_warning("%s: %s." % [name, report["reason"]])
		return {"ok": false, "report": report}
	ensure_rows()
	_cancel = false
	var mem := members()
	report["members"] = mem.size()
	# The Layer itself first: its own stack is the base stage, so its frozen solves are the base's.
	for b in ([self] as Array) + mem:
		if not is_instance_valid(b):
			continue
		report["cleared"] = int(report["cleared"]) + b.clear_erosion_caches()
		# A grown DLA mountain is frozen for the same reason a solve is, so it needs the same clear: without
		# it Bake All serves the field it already had.
		report["grown"] = int(report["grown"]) + b.clear_relief_growth()
		# Bake All is never a preview: full resolution until the brush is next edited.
		b._preview_full_res = true
		b._stamp_cache.clear()
	# Stage 1 skips on a matching key, so the key has to go or the base does not re-solve at all.
	_base_key = ""
	work_log.append("clear")
	report["ok"] = true
	return {"ok": true, "report": report}


func cancel_erosion() -> void:
	_cancel = true
	super()
	for mbr in members():
		if is_instance_valid(mbr):
			mbr.cancel_erosion()


func _run_base() -> void:
	if _stack_defers():
		await _bake_deferred(_base_pass, base_owner_id(), false)
	else:
		_base_pass()
	work_log.append("base_commit")


func _base_pass() -> void:
	_clear_region_edited_flags()
	if bake_base():
		terrain.data.update_maps(PASTURE_3D_MAPTYPE_HEIGHT, false, false)


func _run_members(p_lead: Node, p_bake: Callable, p_owner: String) -> void:
	var logged := func() -> void:
		_log_children()
		p_bake.call()
	if p_lead._stack_defers_on_owner():
		await p_lead._bake_deferred(logged, p_owner, false)
	else:
		logged.call()


func _log_children() -> void:
	for mbr in members():
		work_log.append("child:%s" % mbr.name)


func base_is_stale() -> bool:
	var t0 := Time.get_ticks_usec()
	_input_laps = []
	var inp := _base_inputs()
	if Pasture3DBakeTrace.enabled:
		Pasture3DBakeTrace.mark("%s base_is_stale: inputs %.1f ms" % [name, (Time.get_ticks_usec() - t0) / 1000.0])
	return not inp.is_empty() and inp["key"] != _base_key


## Run stage 1 when its key changed. True when the base row was rewritten.
func bake_base() -> bool:
	if _hold_base:
		last_base_decision = "held"
		return false
	if _base_committed_in_run and not _deferred_repass:
		last_base_decision = "fresh"
		return false
	if layer_type != LayerType.HEIGHT:
		# The stack solves heights. A Control or Color Layer has no stage 1: its base row stays empty and its
		# members paint over the rows below as any free layer's would.
		last_base_decision = "not_height"
		return false
	ensure_rows()
	_connect_region_signal()
	var t0 := Time.get_ticks_usec()
	_input_laps = []
	var inp := _base_inputs()
	_base_laps = ["inputs %.1f%s" % [(Time.get_ticks_usec() - t0) / 1000.0,
			(" (" + ", ".join(_input_laps) + ")") if not _input_laps.is_empty() else ""]]
	if inp.is_empty():
		return false
	# A driver repass must run even on a matching key: pass 1 recorded the key with the un-solved base.
	if inp["key"] == _base_key and not _deferred_repass:
		last_base_decision = "skip"
		return false
	var row: int = inp["row"]
	var box: AABB = inp["box"]
	# No stack and nothing held: the base is empty before and after, so there is nothing to clear, composite or
	# diff. Without this a Layer with no modifiers cleared, recomposited and cell-diffed the whole members'
	# extent on every member edit (6.6 s per point on the demo island) to arrive where it started.
	if not no_empty_shortcut and not inp.has("below") and _stack().get_layer(row).get_region_locations().is_empty():
		_base_box = AABB()
		_base_key = inp["key"]
		base_cell_count = 0
		last_base_decision = "clear"
		return false
	# An empty row has nothing to clear, and the ground above it IS the ground below it, which the inputs
	# already read: the pre-solve read is `below`, and a solve that holds nothing changes nothing at all.
	var was_empty: bool = (not no_empty_skip and inp.has("below")
			and _stack().get_layer(row).get_region_locations().is_empty())
	var clear := _base_box
	if was_empty:
		clear = box
	elif box.size.x > 0.0 and box.size.z > 0.0:
		clear = box if clear.size == Vector3.ZERO else clear.merge(box)
	# The ground members stand on, before, so the solve can report where it actually moved (§6.3).
	var t1 := Time.get_ticks_usec()
	var pre: PackedFloat32Array = inp["below"] if was_empty else _read_main_below(clear)
	_base_lap("read pre", t1)
	t1 = Time.get_ticks_usec()
	if clear.size != Vector3.ZERO and not was_empty:
		terrain.data.clear_layer_in_area(row, clear, false)
	_base_lap("clear", t1)
	_base_box = box if box.size.x > 0.0 and box.size.z > 0.0 else AABB()
	_base_key = inp["key"]
	base_cell_count = 0
	if not inp.has("below"):
		last_base_decision = "clear"
	else:
		last_base_decision = "solve"
		base_solve_count += 1
		work_log.append("base_solve")
		_solve_base(inp)
	if clear.size != Vector3.ZERO and not (was_empty and base_cell_count == 0):
		base_composites += 1
		t1 = Time.get_ticks_usec()
		terrain.data.composite_area(clear, false)
		_base_lap("composite", t1)
		t1 = Time.get_ticks_usec()
		_note_base_change(clear, pre)
		_base_lap("diff", t1)
	if Pasture3DBakeTrace.enabled:
		Pasture3DBakeTrace.mark("%s bake_base %s over %dx%d cells, %d held: %s ms" % [name, last_base_decision,
				int(inp.get("gw", 0)), int(inp.get("gh", 0)), base_cell_count, ", ".join(_base_laps)])
	return true


## Phase timings of the last `bake_base`, for the bake trace.
var _base_laps: PackedStringArray = []
## The inputs' own split (below read, below hash, member paths), folded into the "inputs" lap.
var _input_laps: PackedStringArray = []
## Trace only: the extent and below hash of the last read, and the last stack result over that extent.
var _trace_below_key := ""
var _trace_result_extent := ""
var _trace_result := PackedFloat32Array()


func _base_lap(p_label: String, p_since: int) -> void:
	_base_laps.append("%s %.1f" % [p_label, (Time.get_ticks_usec() - p_since) / 1000.0])


## ---- Changed-box clipping (§6.3) ----------------------------------------------------------------------------

## Where the ground under the members moved in base solves that no member bake has repainted yet. A member's
## rect bake clears and repaints it with the spline's own box; a full bake or a finished Layer run drops it.
var _base_change: AABB = AABB()


func base_change() -> AABB:
	return _base_change


func clear_base_change() -> void:
	_base_change = AABB()


## The ground below the main row (ground + base) over a box, or empty.
func _read_main_below(p_box: AABB) -> PackedFloat32Array:
	var stack := _stack()
	if stack == null or p_box.size.x <= 0.0 or p_box.size.z <= 0.0:
		return PackedFloat32Array()
	var main_row: int = stack.find_layer_by_owner(layer_owner_id())
	if main_row < 0:
		return PackedFloat32Array()
	var vs: float = terrain.vertex_spacing
	return terrain.data.composite_height_below(main_row, p_box.position.x, p_box.position.z, vs,
			roundi(p_box.size.x / vs), roundi(p_box.size.z / vs))


## Merge the cells that differ between `p_pre` and now into `_base_change`. Unreadable → the whole box.
func _note_base_change(p_box: AABB, p_pre: PackedFloat32Array) -> void:
	var post := _read_main_below(p_box)
	var vs: float = terrain.vertex_spacing
	var gw := roundi(p_box.size.x / vs)
	var chg := AABB()
	if post.is_empty() or post.size() != p_pre.size() or gw <= 0:
		chg = AABB(Vector3(p_box.position.x, 0.0, p_box.position.z), Vector3(p_box.size.x, 0.0, p_box.size.z))
	else:
		var r: Rect2i = Pasture3DUtil.grid_changed_bounds(p_pre, post, gw)
		if r.size.x <= 0:
			return
		chg = AABB(Vector3(p_box.position.x + r.position.x * vs, 0.0, p_box.position.z + r.position.y * vs),
				Vector3(r.size.x * vs, 0.0, r.size.y * vs))
	_base_change = chg if _base_change.size == Vector3.ZERO else _base_change.merge(chg)


func _solve_base(p_inp: Dictionary) -> void:
	var gw: int = p_inp["gw"]
	var gh: int = p_inp["gh"]
	var n := gw * gh
	var below: PackedFloat32Array = p_inp["below"]
	var stack: Dictionary = p_inp["stack"]
	var amp := PackedFloat64Array()
	amp.resize(n)
	amp.fill(0.0)
	var params := {"min_x": p_inp["min_x"], "min_z": p_inp["min_z"], "vs": p_inp["vs"], "gw": gw, "gh": gh,
			"blend": BLEND_REPLACE, "modifiers": stack["list"], "op_selectors": stack["op_selectors"],
			"need_fields": stack["need_fields"], "need_host_fields": false, "base_below": below}
	var t1 := Time.get_ticks_usec()
	var prof: PackedFloat64Array = p_inp["profile"] if p_inp.has("profile") else _base_profile(p_inp)
	if not p_inp.has("profile"):
		base_profile_builds += 1
		if _repass_memo.get("key", "") == p_inp["key"]:
			_repass_memo["profile"] = prof
	_base_lap("profile", t1)
	t1 = Time.get_ticks_usec()
	var result: PackedFloat32Array = terrain.data.brush_run_stack_on_field(params, below, amp, prof)
	_base_lap("stack", t1)
	if Pasture3DBakeTrace.enabled:
		_trace_result_locality(p_inp, result)
	t1 = Time.get_ticks_usec()
	# NaN below epsilon (§6.1): the base is absolute REPLACE, so a held cell freezes the ground beneath it.
	var filtered: Array = Pasture3DUtil.layer_base_filter(result, below, MODIFIER_MARGIN_EPS, hold_every_cell)
	var vals: PackedFloat32Array = filtered[0]
	base_cell_count += int(filtered[1])
	_base_lap("filter", t1)
	t1 = Time.get_ticks_usec()
	if base_cell_count > 0:
		terrain.data.stamp_grid(int(p_inp["row"]), vals, p_inp["min_x"], p_inp["min_z"], p_inp["vs"], gw, gh, BLEND_REPLACE)
	_base_lap("stamp", t1)
	t1 = Time.get_ticks_usec()
	_commit_modifier_caches(stack, p_inp["extent"])
	_base_lap("commit", t1)


## Trace only: where this stack result differs from the last one over the same extent, against the extent
## and the stack's edit reach. A change box much smaller than the extent says a re-solve near the edited
## outline would have been enough; one as large as the extent says the stack is not local.
func _trace_result_locality(p_inp: Dictionary, p_result: PackedFloat32Array) -> void:
	var gw: int = p_inp["gw"]
	var gh: int = p_inp["gh"]
	var vs: float = p_inp["vs"]
	var ext := str(p_inp["extent"])
	var what := "no earlier result over this extent"
	if ext == _trace_result_extent and _trace_result.size() == p_result.size():
		var r: Rect2i = Pasture3DUtil.grid_changed_bounds(_trace_result, p_result, gw)
		if r.size.x <= 0:
			what = "result unchanged"
		else:
			what = "changed x[%.1f..%.1f] z[%.1f..%.1f] (%.0f x %.0f m, %.1f%% of the extent)" % [
					float(p_inp["min_x"]) + r.position.x * vs, float(p_inp["min_x"]) + r.end.x * vs,
					float(p_inp["min_z"]) + r.position.y * vs, float(p_inp["min_z"]) + r.end.y * vs,
					r.size.x * vs, r.size.y * vs, 100.0 * float(r.size.x * r.size.y) / maxf(1.0, float(gw * gh))]
	Pasture3DBakeTrace.mark("%s bake_base locality over %dx%d cells (%.0f x %.0f m): %s; stack edit reach %.1f m" % [
			name, gw, gh, gw * vs, gh * vs, what, _stack_edit_reach()])
	_trace_result_extent = ext
	_trace_result = p_result


## Everything stage 1 is a function of, and its key (§6.2). Empty when the rows are not there.
func _base_inputs() -> Dictionary:
	var stack := _stack()
	if stack == null:
		return {}
	var row: int = stack.find_layer_by_owner(base_owner_id())
	if row < 0:
		return {}
	var vs: float = terrain.vertex_spacing
	var box := _base_extent(row)
	var inp := {"row": row, "vs": vs, "box": box}
	base_input_builds += 1
	var h := HashingContext.new()
	h.start(HashingContext.HASH_MD5)
	# The effective Bake Scale changes the result, so it is part of what the base is a function of.
	var head := "%d|%s|%d" % [extent_mode, str(_modifier_signature()), _effective_bake_scale()]
	if extent_mode == ExtentMode.WHOLE_REGION:
		# The SORTED valid selection (§7.1): a reordered list is the same base.
		head += str(_selection_raw if key_unsorted_selection else _valid_selection())
	h.update(head.to_utf8_buffer())
	if box.size.x > 0.0 and box.size.z > 0.0:
		var gw := roundi(box.size.x / vs)
		var gh := roundi(box.size.z / vs)
		inp["min_x"] = box.position.x
		inp["min_z"] = box.position.z
		inp["gw"] = gw
		inp["gh"] = gh
		inp["extent"] = _extent_key(box.position.x, box.position.z, vs, gw, gh)
		head += str(inp["extent"])
		h.update(str(inp["extent"]).to_utf8_buffer())
		# Compiled fresh on every pass: it is how a driver repass picks up the solve phase B filed.
		var comp := _compile_modifiers(inp["extent"])
		if int(comp["count"]) > 0:
			inp["stack"] = comp
			# A driver repass inside this Layer's run reads the same ground and the same outlines pass 1 read
			# (members sit above the base and cannot move mid-run), so it reuses pass 1's reads, key and
			# profile rather than reading and hashing the whole extent again. The memo dies with the run.
			if _deferred_repass and not no_repass_reuse and _repass_memo.get("head", "") == head:
				inp["below"] = _repass_memo["below"]
				if _repass_memo.has("paths"):
					inp["paths"] = _repass_memo["paths"]
				if _repass_memo.has("profile"):
					inp["profile"] = _repass_memo["profile"]
				inp["key"] = _repass_memo["key"]
				return inp
			base_below_reads += 1
			var t1 := Time.get_ticks_usec()
			var below: PackedFloat32Array = terrain.data.composite_height_below(row, box.position.x, box.position.z, vs, gw, gh)
			inp["below"] = below
			_input_laps.append("below read %.1f" % ((Time.get_ticks_usec() - t1) / 1000.0))
			t1 = Time.get_ticks_usec()
			if not key_without_below:
				h.update(below.to_byte_array())
			_input_laps.append("below hash %.1f" % ((Time.get_ticks_usec() - t1) / 1000.0))
			if Pasture3DBakeTrace.enabled:
				# What a lower-layer change counter would have decided: did the ground under the extent move
				# since the last read of this same extent? Hashed separately, so only while tracing.
				var bh := below.to_byte_array()
				var bkey := "%s|%d" % [str(inp["extent"]), hash(bh)]
				_input_laps.append("below %s" % ("CHANGED" if bkey != _trace_below_key else "unchanged"))
				_trace_below_key = bkey
			t1 = Time.get_ticks_usec()
			if extent_mode == ExtentMode.CHILDREN_FOOTPRINTS:
				var paths := _member_paths()
				inp["paths"] = paths
				for p: Pasture3DGraphPath in paths:
					h.update(("%s|%s" % [p.source_label, p.closed]).to_utf8_buffer())
					h.update(p.points.to_byte_array())
			_input_laps.append("paths %.1f" % ((Time.get_ticks_usec() - t1) / 1000.0))
	inp["key"] = h.finish().hex_encode()
	if inp.has("below") and _layer_run_active:
		_repass_memo = {"head": head, "key": inp["key"], "below": inp["below"]}
		if inp.has("paths"):
			_repass_memo["paths"] = inp["paths"]
	return inp


## §7.1. The union of every region, of the members' footprints ⊕ margin, or of the selected regions ⊕ margin.
func _base_extent(p_row: int) -> AABB:
	var out := AABB()
	match extent_mode:
		ExtentMode.WHOLE_REGION:
			var rsw: float = float(terrain.region_size) * terrain.vertex_spacing
			for loc: Vector2i in _valid_selection():
				var r := AABB(Vector3(loc.x * rsw, 0.0, loc.y * rsw), Vector3(rsw, 0.0, rsw))
				out = r if out.size == Vector3.ZERO else out.merge(r)
			# The margin may cross into unselected or missing neighbours; missing ones read NaN below.
			if out.size != Vector3.ZERO:
				out = _snap_aabb_to_tiles(out.grow(_effective_modifier_margin()), _layer_tile_world(p_row))
		ExtentMode.WHOLE_TERRAIN:
			var rs: float = float(terrain.region_size) * terrain.vertex_spacing
			for loc: Vector2i in terrain.data.region_locations:
				var r := AABB(Vector3(loc.x * rs, 0.0, loc.y * rs), Vector3(rs, 0.0, rs))
				out = r if out.size == Vector3.ZERO else out.merge(r)
		ExtentMode.CHILDREN_FOOTPRINTS:
			for mbr in members():
				for fp: AABB in mbr._own_footprints():
					if fp.size != Vector3.ZERO:
						out = fp if out.size == Vector3.ZERO else out.merge(fp)
			if out.size != Vector3.ZERO:
				out = _snap_aabb_to_tiles(out.grow(_effective_modifier_margin()), _layer_tile_world(p_row))
	return out


func _member_paths() -> Array:
	var out: Array = []
	for mbr in members():
		for i in range(mbr.graph_shape_count()):
			var p: Pasture3DGraphPath = mbr.graph_shape_path(i)
			if p.points.size() >= 2:
				out.append(p)
	return out


## §7.2. Whole Terrain: 1. Children Footprints: 1 inside the outline union, smoothstep 1 -> 0 over the margin,
## through the same path mask kernel the graph's shape nodes use.
func _base_profile(p_inp: Dictionary) -> PackedFloat64Array:
	var gw: int = p_inp["gw"]
	var gh: int = p_inp["gh"]
	var vs: float = p_inp["vs"]
	var min_x: float = p_inp["min_x"]
	var min_z: float = p_inp["min_z"]
	if extent_mode == ExtentMode.WHOLE_TERRAIN or profile_full_extent:
		var full := PackedFloat64Array()
		full.resize(gw * gh)
		full.fill(1.0)
		return full
	if extent_mode == ExtentMode.WHOLE_REGION:
		return _region_profile(p_inp)
	var margin := _effective_modifier_margin()
	if profile_from_aabbs:
		var prof := PackedFloat64Array()
		prof.resize(gw * gh)
		prof.fill(0.0)
		for mbr in members():
			for fp: AABB in mbr._own_footprints():
				for iz in range(gh):
					for ix in range(gw):
						var x := min_x + ix * vs
						var z := min_z + iz * vs
						if x >= fp.position.x and x <= fp.end.x and z >= fp.position.z and z <= fp.end.z:
							prof[iz * gw + ix] = 1.0
		return prof
	# The same path mask kernel the graph's shape nodes use, folded and smoothed natively: the profile spans
	# every member's footprint, and a GDScript pass over it was most of a member edit (3.6 s on the demo island).
	var pts: Array = []
	var widths: Array = []
	var closed := PackedByteArray()
	for p: Pasture3DGraphPath in p_inp.get("paths", []):
		pts.append(p.points)
		widths.append(p.half_widths)
		closed.append(1 if p.closed else 0)
	return Pasture3DUtil.layer_footprint_profile(pts, widths, closed, gw, gh, min_x, min_z, vs, margin)


const _HEIGHT_ONLY_PROPERTIES: Array[StringName] = [
	&"extent_mode", &"modifier_margin", &"live_preview_resolution", &"bake_scale", &"modifiers",
	&"selected_regions", &"_select_regions_btn", &"_stop_select_regions_btn",
]


const _HIDDEN_BRUSH_PROPERTIES: Array[StringName] = [
	&"corner_radius", &"crease_smoothing", &"snap_to_surface", &"surface_offset", &"_snap_btn",
	&"_add_spline_btn", &"_add_water_btn", &"_add_layer_btn", &"_toggle_tangents_btn", &"_make_unique_btn",
	&"force_gdscript_raster", &"log_bake_timing",
]


func _validate_property(property: Dictionary) -> void:
	super._validate_property(property)
	if StringName(property.name) in _HIDDEN_BRUSH_PROPERTIES:
		property.usage &= ~PROPERTY_USAGE_EDITOR
	# Whole Terrain has nothing beyond it to skirt into (§7.1).
	if property.name == "modifier_margin" and extent_mode == ExtentMode.WHOLE_TERRAIN:
		property.usage &= ~PROPERTY_USAGE_EDITOR
	if property.name in ["selected_regions", "_select_regions_btn", "_stop_select_regions_btn"] and extent_mode != ExtentMode.WHOLE_REGION:
		property.usage &= ~PROPERTY_USAGE_EDITOR
	if property.name == "_select_regions_btn" and select_regions_active:
		property.usage &= ~PROPERTY_USAGE_EDITOR
	if property.name == "_stop_select_regions_btn" and not select_regions_active:
		property.usage &= ~PROPERTY_USAGE_EDITOR
	# The stack and everything that shapes it are height-only (stage 1).
	if layer_type != LayerType.HEIGHT and StringName(property.name) in _HEIGHT_ONLY_PROPERTIES:
		property.usage &= ~PROPERTY_USAGE_EDITOR


func _get_configuration_warnings() -> PackedStringArray:
	var w := PackedStringArray()
	if not is_instance_valid(terrain):
		w.append("Place this Layer brush under a Pasture3D terrain (or assign one) so it has a layer to own.")
	elif terrain.data == null or terrain.data.region_locations.size() == 0:
		w.append("The Pasture3D terrain has no regions yet — add regions in Pasture3D first.")
	for v in _violations:
		w.append("Refused: %s" % v["message"])
	if layer_type != LayerType.HEIGHT and not modifiers.is_empty():
		w.append("Only a Height Layer runs its own modifier stack; this %s Layer ignores its %d modifier(s)."
				% ["Control" if layer_type == LayerType.CONTROL else "Color", modifiers.size()])
	if extent_mode == ExtentMode.WHOLE_REGION and is_instance_valid(terrain) and terrain.data != null:
		var valid := _valid_selection()
		if valid.is_empty():
			w.append("Whole Region mode with no regions selected: the stack does not run. Use Select Regions.")
		for r in selected_regions:
			if not valid.has(r):
				w.append("Selected region %s does not exist and is ignored." % r)
	return w


## ---- Rows -----------------------------------------------------------------------------------------------

func _stack() -> Pasture3DLayerStack:
	if not is_instance_valid(terrain) or terrain.data == null or not terrain.data.has_layer_stack():
		return null
	return terrain.data.get_layer_stack()


func _row_for(p_owner: String) -> Pasture3DLayer:
	var stack := _stack()
	if stack == null:
		return null
	var idx: int = stack.find_layer_by_owner(p_owner)
	return stack.get_layer(idx) if idx >= 0 else null


## Create (or bind to) both rows, then make sure the base sits directly beneath the main row. Idempotent:
## `create_owned_layer_typed` returns an existing owner's row, so a reload and every member bake can call it.
func ensure_rows() -> void:
	if not is_instance_valid(terrain) or terrain.data == null or not terrain.data.has_method("create_owned_layer_typed"):
		return
	var d: Pasture3DData = terrain.data
	var existed: bool = d.find_layer_by_owner(layer_owner_id()) >= 0 and d.find_layer_by_owner(base_owner_id()) >= 0
	var mt := layer_map_type()
	# Base first: `add_layer` appends, so a fresh pair is created already adjacent and in the right order.
	if d.create_owned_layer_typed(base_owner_id(), str(name), BLEND_REPLACE, mt) < 0:
		return
	if d.create_owned_layer_typed(layer_owner_id(), str(name), int(_blend_mode) if not existed else BLEND_REPLACE, mt) < 0:
		return
	# `create_owned_layer_typed` returns an existing owner's row whatever its type, so rows made before a Layer
	# Type change (or by an older scene) are retyped here.
	_retype_rows()
	_repair_pair(existed)


## Stage 2 (phase 3) reads the base as "the row beneath the main row", so adjacency is an invariant. A script
## `move_layer` or an older scene can still break it; put the base back and say so.
func _repair_pair(p_warn: bool) -> void:
	var stack := _stack()
	if stack == null:
		return
	var b: int = stack.find_layer_by_owner(base_owner_id())
	var m: int = stack.find_layer_by_owner(layer_owner_id())
	if b < 0 or m < 0 or b == m - 1:
		return
	if p_warn:
		push_warning("Pasture3D Layer brush '%s': its base row was separated from its layer row; moved it back beneath." % name)
	# Removing b first shifts m down when b is below it, so the insert index differs by side.
	terrain.data.layer_move(b, m - 1 if b < m else m)


func _queue_rename_sync() -> void:
	if _rename_queued:
		return
	_rename_queued = true
	_sync_row_names.call_deferred()


## Name both rows after the node. Deferred from `renamed` so a rename in progress finishes first. On a
## collision with any other row the NODE is renamed to a de-duplicated name (D5): the node name is the truth,
## so the two must match, and it is the node the user can see being renamed.
func _sync_row_names() -> void:
	_rename_queued = false
	var stack := _stack()
	if stack == null:
		return
	var want := str(name)
	if _row_name_taken(want):
		var unique := _unique_row_name(want)
		push_warning("Pasture3D Layer brush: a layer named '%s' already exists; renamed this node to '%s'." % [want, unique])
		name = unique # fires `renamed` again; that sync finds the name free
		want = str(name)
	var changed := false
	for owner in [base_owner_id(), layer_owner_id()]:
		var l := _row_for(owner)
		if l != null and l.get_layer_name() != want:
			l.set_layer_name(want)
			changed = true
	if changed:
		terrain.data.emit_signal("layers_changed")
	for mbr in members():
		mbr._update_label_text()


func _row_name_taken(p_name: String) -> bool:
	var stack := _stack()
	if stack == null:
		return false
	var mine := layer_owner_id()
	for i in range(stack.get_layer_count()):
		var l := stack.get_layer(i)
		if l != null and l.get_owner_id().get_slice("#", 0) != mine and l.get_layer_name() == p_name:
			return true
	return false


func _unique_row_name(p_base: String) -> String:
	var n := 2
	while _row_name_taken("%s %d" % [p_base, n]):
		n += 1
	return "%s %d" % [p_base, n]


## ---- Members ---------------------------------------------------------------------------------------------

## Every brush whose nearest Layer brush ancestor is this one and which may join (§4.1). Derived from the
## tree on every call; nothing about membership is stored except each member's `_layer_owner`.
func members() -> Array:
	var out: Array = []
	if not is_inside_tree():
		return out
	for n in get_tree().get_nodes_in_group(BRUSH_GROUP):
		if n != self and is_instance_valid(n) and is_ancestor_of(n) and n._hosted_by() == self:
			out.append(n)
	return out


func member_count() -> int:
	return members().size()


## Gate control: a brush entering or leaving this Layer full-bakes the Layer, as it did before the hand-off.
var member_join_full_bake: bool = false


## A child entering or leaving. The base class full-bakes, which for a Layer is stage 1 plus every member: a
## Ctrl+D'd member cost 16.6 s that way (trace 2026-10-30). Only the arriving members' own footprints are
## new, so each takes a rect bake of its own instead. Leaving needs nothing here: a delete is caught by the
## member's `_check_member_deleted`, and a move out rebinds through `_sync_layer_host`.
func _on_child_changed(node: Node) -> void:
	var joining := _joining_members(node)
	if joining.is_empty() or member_join_full_bake:
		super(node)
		return
	if _tree_settling:
		return
	for b: Node in joining:
		if node.is_inside_tree() and not node.is_queued_for_deletion():
			b._schedule_join_refresh.call_deferred()


## The members `node` brings with it, when every brush in its subtree is one of this Layer's members; empty
## otherwise (a nested Layer brush, a road that refuses membership, no brush at all), and the full bake
## stands. Split out so a headless gate can assert the decision; the scheduling it feeds is editor-only.
func _joining_members(node: Node) -> Array:
	var out: Array = []
	var todo: Array[Node] = [node]
	while not todo.is_empty():
		var n: Node = todo.pop_back()
		if n is Pasture3DTerrainBrush:
			if not n._paints() or n._hosted_by() != self:
				return []
			out.append(n)
		todo.append_array(n.get_children())
	return out


## Bring every member's binding in line with the tree. Run on ready (children are ready before their parent,
## so a member that synced first may still hold a uid this node has since replaced) and after a duplicate.
func adopt_members() -> void:
	ensure_rows()
	for mbr in members():
		mbr._sync_layer_host()


func _note_violation(p_node: Node, p_owner: String, p_message: String) -> void:
	_violations.append({
		"node": str(p_node.get_path()) if p_node.is_inside_tree() else str(p_node.name),
		"owner": p_owner, "message": p_message, "time": Time.get_ticks_msec(),
	})
	while _violations.size() > MAX_VIOLATIONS:
		_violations.pop_front()
	update_configuration_warnings()


func violations() -> Array:
	return _violations.duplicate()


## A duplicate carries the uid it was copied from; the later arrival takes a fresh one and re-adopts.
func _claim_unique_uid() -> void:
	if not is_inside_tree():
		return
	for n in get_tree().get_nodes_in_group(LAYER_GROUP):
		if n != self and is_instance_valid(n) and n._layer_uid == _layer_uid:
			_layer_uid = _new_uid()
			return


## ---- Delete and undo (D6) ----------------------------------------------------------------------------------

## Deferred from EXIT_TREE, because only a frame later can a delete be told from its look-alikes. A reparent
## is back in the tree by then. A scene-tab switch leaves this node under a scene root that is still open.
## What remains is a subtree removed from its scene: the editor keeps it for undo, and its rows go now.
func _check_deleted() -> void:
	if is_inside_tree() or not _removed_rows.is_empty():
		return
	var top: Node = self
	while top.get_parent() != null:
		top = top.get_parent()
	if top != self and _is_open_scene_root(top):
		return
	_remove_rows()


func _is_open_scene_root(p_node: Node) -> bool:
	if not Engine.is_editor_hint():
		return false
	if EditorInterface.has_method("get_open_scene_roots"):
		return p_node in EditorInterface.get_open_scene_roots()
	return p_node.scene_file_path != ""


## Every row this node owns: the pair and any `owner#…` row a later phase affiliates with it.
func _owned_row_indices() -> PackedInt32Array:
	var out := PackedInt32Array()
	var stack := _stack()
	if stack == null:
		return out
	var mine := layer_owner_id()
	for i in range(stack.get_layer_count()):
		var l := stack.get_layer(i)
		if l != null and l.get_owner_id().get_slice("#", 0) == mine:
			out.append(i)
	return out


func _remove_rows() -> void:
	var stack := _stack()
	if stack == null:
		return
	var idxs := _owned_row_indices()
	if idxs.is_empty():
		return
	var layers: Array = stack.get_layers().duplicate()
	var regions := {}
	_removed_rows.clear()
	for i in idxs:
		_removed_rows.append([layers[i], i])
		for loc in layers[i].get_region_locations():
			regions[loc] = true
	for k in range(idxs.size() - 1, -1, -1):
		layers.remove_at(idxs[k])
	_swap_layers(stack, layers, regions)


func _restore_rows() -> void:
	var stack := _stack()
	if stack == null:
		return
	var layers: Array = stack.get_layers().duplicate()
	var regions := {}
	for entry in _removed_rows:
		layers.insert(mini(int(entry[1]), layers.size()), entry[0])
		for loc in entry[0].get_region_locations():
			regions[loc] = true
	_removed_rows.clear()
	_swap_layers(stack, layers, regions)


func _swap_layers(p_stack: Pasture3DLayerStack, p_layers: Array, p_regions: Dictionary) -> void:
	var active: int = p_stack.get_active_layer()
	p_stack.set_layers(p_layers)
	p_stack.set_active_layer(clampi(active, 0, p_layers.size() - 1))
	for loc in p_regions:
		terrain.data.composite_region(loc, Rect2i(), false)
	# Full push: a whole-row swap is the same risk class as a bake undo (see `_restore_owner`).
	terrain.data.update_maps()
	terrain.data.emit_signal("layers_changed")


## ---- The dock's view of a pair (§8.4). Static, so the gate tests the code the dock runs. ------------------

## The main owner of the Layer brush pair a row belongs to, or "" for any other row.
static func pair_owner_of(p_layer: Pasture3DLayer) -> String:
	if p_layer == null:
		return ""
	var oid: String = p_layer.get_owner_id()
	return oid.get_slice("#", 0) if oid.begins_with(LAYER_BRUSH_OWNER_PREFIX) else ""


## The main owner when `p_layer` is one of a Layer brush's OWN two rows (main or `#base`), else "". Narrower
## than `pair_owner_of`, which also answers for affiliated rows such as the members' `#graph_color` row: those
## belong to the Layer (rename and remove are still refused) but hold a different map type, so they are listed
## and toggled on their own. Grouping them into the pair hid the colour row behind the Height entry, and that
## entry's eye then hid the colour.
static func unit_owner_of(p_layer: Pasture3DLayer) -> String:
	var po := pair_owner_of(p_layer)
	if po == "":
		return ""
	var oid: String = p_layer.get_owner_id()
	return po if (oid == po or oid == po + LAYER_BASE_SUFFIX) else ""


## Gate control (LayerBrushGate [S]): group every row under the Layer's prefix, affiliated rows included.
static var group_affiliated_rows := false


## Movement units, bottom to top, as [first, last] index ranges. A Layer brush's own adjacent rows (main and
## base) are one unit; every other row, an affiliated `#graph_color` row included, is its own. Index 0 (the
## terrain's Base) is always alone.
static func stack_units(p_stack: Pasture3DLayerStack) -> Array:
	var key := func(p_l: Pasture3DLayer) -> String:
		return pair_owner_of(p_l) if group_affiliated_rows else unit_owner_of(p_l)
	var out: Array = []
	var n: int = p_stack.get_layer_count()
	var i := 0
	while i < n:
		var j := i
		var po: String = key.call(p_stack.get_layer(i))
		if i > 0 and po != "":
			while j + 1 < n and key.call(p_stack.get_layer(j + 1)) == po:
				j += 1
		out.append([i, j])
		i = j + 1
	return out


static func unit_index_of(p_units: Array, p_idx: int) -> int:
	for u in range(p_units.size()):
		if p_idx >= int(p_units[u][0]) and p_idx <= int(p_units[u][1]):
			return u
	return -1


## Every row in `p_idx`'s unit — what a dock action on the shown row must also reach.
static func unit_rows(p_stack: Pasture3DLayerStack, p_idx: int) -> PackedInt32Array:
	var units := stack_units(p_stack)
	var u := unit_index_of(units, p_idx)
	var out := PackedInt32Array()
	if u < 0:
		return out
	for r in range(int(units[u][0]), int(units[u][1]) + 1):
		out.append(r)
	return out


## The row the dock lists for a unit. A pair shows its base row while its Layer brush has no members and its
## main row once it has any. `p_member_counts` maps main owner -> member count; an owner absent from it has
## no Layer brush node, and shows main (with the dock's orphan badge).
static func shown_row(p_stack: Pasture3DLayerStack, p_unit: Array, p_member_counts: Dictionary) -> int:
	var a := int(p_unit[0])
	var b := int(p_unit[1])
	if a == b:
		return a
	var po := pair_owner_of(p_stack.get_layer(a))
	var base_i := -1
	var main_i := -1
	for k in range(a, b + 1):
		var oid: String = p_stack.get_layer(k).get_owner_id()
		if oid == po:
			main_i = k
		elif oid == po + LAYER_BASE_SUFFIX:
			base_i = k
	if main_i < 0:
		return b
	if base_i >= 0 and p_member_counts.has(po) and int(p_member_counts[po]) == 0:
		return base_i
	return main_i


## `layer_move` steps that swap `p_idx`'s unit with its neighbour unit in direction `p_dir` (+1 up, -1 down).
## Empty when it cannot move: the Base, or already at that end.
static func unit_move_steps(p_stack: Pasture3DLayerStack, p_idx: int, p_dir: int) -> Array:
	var units := stack_units(p_stack)
	var u := unit_index_of(units, p_idx)
	var v := u + p_dir
	if u <= 0 or v <= 0 or v >= units.size():
		return []
	var order: Array = units.duplicate()
	order[u] = units[v]
	order[v] = units[u]
	return _steps_for_unit_order(p_stack, units, order)


## `layer_move` steps that move `p_from`'s unit into the slot of `p_to`'s unit — drag-and-drop. It lands above
## the target when dragged up and below it when dragged down, as a single-row `move_layer` does.
static func unit_drop_steps(p_stack: Pasture3DLayerStack, p_from: int, p_to: int) -> Array:
	var units := stack_units(p_stack)
	var u := unit_index_of(units, p_from)
	var v := unit_index_of(units, p_to)
	if u <= 0 or v <= 0 or u == v:
		return []
	var order: Array = units.duplicate()
	var moving = order[u]
	order.remove_at(u)
	order.insert(v, moving)
	return _steps_for_unit_order(p_stack, units, order)


static func _steps_for_unit_order(p_stack: Pasture3DLayerStack, _p_units: Array, p_order: Array) -> Array:
	var current: Array = range(p_stack.get_layer_count())
	var target: Array = []
	for unit in p_order:
		for r in range(int(unit[0]), int(unit[1]) + 1):
			target.append(r)
	return steps_to_order(current, target)


## Single-element moves (`remove_at` then `insert`, exactly `Pasture3DLayerStack.move_layer`) that turn
## `p_current` into `p_target`. Positions below t are settled before t is, so every step moves an item down to t.
static func steps_to_order(p_current: Array, p_target: Array) -> Array:
	var cur := p_current.duplicate()
	var steps: Array = []
	for t in range(p_target.size()):
		var f := cur.find(p_target[t])
		if f != t:
			steps.append([f, t])
			var item = cur[f]
			cur.remove_at(f)
			cur.insert(t, item)
	return steps


## Apply `p_steps` through `Pasture3DData.layer_move` (which recomposites), or undo them. The inverse of
## move(f, t) is move(t, f), and the inverses must run in REVERSE order: replaying them forward brings a pair
## back swapped.
static func apply_steps(p_data: Pasture3DData, p_steps: Array, p_inverse: bool = false) -> void:
	if p_inverse:
		for i in range(p_steps.size() - 1, -1, -1):
			p_data.layer_move(int(p_steps[i][1]), int(p_steps[i][0]))
	else:
		for s in p_steps:
			p_data.layer_move(int(s[0]), int(s[1]))

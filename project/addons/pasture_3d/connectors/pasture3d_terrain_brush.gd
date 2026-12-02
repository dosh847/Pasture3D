# Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.
#
# Pasture3DTerrainBrush — shared base for the spline-driven landscape brushes
# (Pasture3DMound / Pasture3DPlow / Pasture3DSpline). See PASTURE3D_LANDSCAPE_TOOLS_SPEC.md and
# PASTURE3D_TOOL_LAYER_ASSIGNMENT_SPEC.md.
#
# A brush node paints N child Path3D splines into ONE reserved, non-destructive height layer. Tools
# bind to a layer BY NAME: the layer owner_id is "pasture3d_brush:<name>", so two tools that target
# the same name share one layer automatically (create_owned_layer is idempotent by owner). A refresh
# is layer-granular — it repaints every tool bound to the layer — so co-located tools survive each
# other's edits, and re-running is idempotent. Binding is by owner_id, so renaming the layer in the
# Layers dock never breaks the tools pointing at it (the inspector dropdown shows the live name).
#
# GDScript-only: it calls the already-bound C++ Tool API (create_owned_layer / set_height_on_layer /
# add_height_on_layer / clear_layer_in_area / composite_region / update_maps), so no engine rebuild is
# required. On a build without that API it falls back to destructive set_height (works, not idempotent).
@tool
@icon("res://addons/pasture_3d/icons/brush_terrain.svg")
class_name Pasture3DTerrainBrush
extends Node3D

## Map type / blend-mode indices, matching Pasture3DData.MapType and Pasture3DLayer.BlendMode.
## Hardcoded as ints so this script does not hard-depend on the enum bindings.
const PASTURE_3D_MAPTYPE_HEIGHT: int = 0  # Pasture3DData.MapType.TYPE_HEIGHT
const PASTURE_3D_MAPTYPE_CONTROL: int = 1 # Pasture3DData.MapType.TYPE_CONTROL
const PASTURE_3D_MAPTYPE_COLOR: int = 2   # Pasture3DData.MapType.TYPE_COLOR
const BLEND_REPLACE: int = 0 # Pasture3DLayer.BlendMode.REPLACE
## Reserved _snapshot_owner key holding the region generations the snapshot was taken at.
const SNAPSHOT_GENERATIONS_KEY := "@generations"
const BLEND_ADD: int = 1     # Pasture3DLayer.BlendMode.ADD
const BLEND_MAX: int = 2     # Pasture3DLayer.BlendMode.MAX
const BLEND_MIN: int = 3     # Pasture3DLayer.BlendMode.MIN

## owner_id namespace marking a layer as a brush tool layer (vs hand layers / road-connector layers).
## This brush's contribution to the terrain has been rebaked and pushed to the GPU.
##
## Exists for water. A Pasture3DStream reads its surface height out of the BANKS -- terrain
## heights, not the spline -- so a Trough edit silently invalidates every stream on it, and
## before this there was no signal on a brush at all to notice by. Anything else deriving
## geometry from baked height has the same problem and can use the same hook.
##
## Emitted on every tool the bake touched, not only the one whose edit triggered it: a bake
## repaints all of its layer-mates (see _refresh_owner), so a stream fed by a Trough that
## was repainted as somebody else's sibling has to hear about it too.
signal baked

const BRUSH_OWNER_PREFIX: String = "pasture3d_brush:"
## owner_id namespace of the rows a Pasture3DLayerBrush owns (PASTURE3D_LAYER_BRUSH_SPEC.md §3.1). Deliberately
## NOT under BRUSH_OWNER_PREFIX, so `_brush_layers()` never offers a Layer brush's rows to a free brush.
const LAYER_BRUSH_OWNER_PREFIX: String = "pasture3d_layerbrush:"
## Group every brush node joins so siblings can find each other for layer-granular refresh.
const BRUSH_GROUP: StringName = &"pasture3d_brush"

## Mark a child a brush adds to ITSELF for presentation or bookkeeping — never a spline, never part of
## the footprint. Adding or removing one must not schedule a re-bake: `_on_child_changed` treats any new
## child as a structural edit, which for Pasture3DSim means the refresh cycle clears its footprint and
## the erosion silently leaves the layer. The nameplate is exempted by identity below; anything else
## (Sim's Generated folder, its water-feature overlay) says so with this.
const INTERNAL_CHILD_META: StringName = &"_brush_internal_child"

## ---- THE TWO RUNGS OF `pick_brush_screen_distance` ----
##
## `Pasture3DEditorPlugin._pick_brush_screen` compares one distance across EVERY brush in the scene and
## takes the smallest, so the scale has to mean the same thing everywhere. It has two rungs:
##
## `POINT_PICK_DISTANCE` — the cursor is on a CONTROL POINT of this brush. A point is a more specific
## target than the surface it belongs to, so it must beat any surface hit, including one at zero pixels.
## `SURFACE_PICK_FLOOR` — the least a SURFACE hit (spline line, ribbon, origin marker) may report, so
## that a surface directly under the cursor still loses to somebody's control point. Without the floor a
## road ribbon answered 0.0 anywhere along the road and tied with every point in the scene, and the tie
## went to whichever brush the group happened to list first.
const POINT_PICK_DISTANCE: float = 0.0
const SURFACE_PICK_FLOOR: float = 1.0

# Debounce for auto-refresh while dragging spline handles (seconds).
const REFRESH_DELAY: float = 0.1

## The Pasture3D terrain this brush paints into.
@export var terrain: Pasture3D:
	set(value):
		# Leaving a terrain (reparent or an inspector re-assignment): lift our contribution off the old
		# one first — otherwise our baked footprint is stranded on it. `terrain` still holds the old
		# value here, so the detach resolves the old terrain's layer.
		if Engine.is_editor_hint() and value != terrain and is_instance_valid(terrain) and terrain.data != null:
			_detach_from_current()
		terrain = value
		update_configuration_warnings()
		# Rebuild dynamic property hints (e.g. the material/texture dropdown) now that a terrain — and
		# thus its texture list — is known, so they populate without needing to reselect the node.
		notify_property_list_changed()
		_schedule_refresh()

## Re-paint automatically while editing the splines / moving the node.
@export var auto_refresh: bool = true

## Print a per-bake timing breakdown (clear / snap / paint / GPU push, in µs) to Output while editing
## this brush. Diagnostic for the partial-redraw bottleneck — leave off in normal use.
@export var log_bake_timing: bool = false

## Force the GDScript reference rasteriser even when the native C++ one is available. For A/B correctness
## checks (toggle and compare shape + timing on the same brush). Leave off in normal use.
@export var force_gdscript_raster: bool = false

@export_tool_button("Refresh") var _refresh_btn = _refresh_button
@export_tool_button("Add Spline") var _add_spline_btn = add_spline
## Reverse the point order of every child spline, so an open spline runs the other way. The gizmo
## draws an open spline's FIRST point red and its LAST point green, so the direction is visible.
@export_tool_button("Reverse Direction") var _reverse_btn = reverse_splines
## Fill this brush's closed spline(s) with a Pasture3DPool — the one-press path from "I carved a
## basin" to "there is water in it". Asks first if this brush RAISES terrain, because water authored
## inside a landform is water you cannot see. See PASTURE3D_WATER_BODIES_SPEC.md §7.8.
@export_tool_button("Add Water") var _add_water_btn = add_pool
## Create a brand-new tool layer named after this node and assign this node to it.
@export_tool_button("Add New Layer") var _add_layer_btn = add_new_layer
## Show/hide the floating "Name — Layer" nameplate over EVERY brush at once (an editor-only label that
## makes brushes easy to find/select in a busy scene). The selected brush always shows its own.
@export_tool_button("Toggle Labels") var _toggle_labels_btn = _toggle_all_labels
## Show/hide the in/out curve-tangent handles for EVERY loop point at once. Off by default — only the
## selected point shows its tangents — to keep dense loops readable.
@export_tool_button("Toggle Tangents") var _toggle_tangents_btn = _toggle_all_tangents
## Give every spline of THIS brush that shares its Curve3D with another spline a private copy, so
## editing this brush stops editing the others. Only shown while the shared-curve warning is up (see
## `_validate_property`) — the button and the warning are driven by the same `_shared_curve_spline_names`
## call, so a visible button always has something to do.
@export_tool_button("Make Splines Unique") var _make_unique_btn = make_splines_unique

## Metres of corner rounding on the BAKED loop outline. 0 keeps the sharp corners this brush has always
## stamped. Each spline point you have left as a corner (both tangents zero — the same corner/smooth
## distinction double-clicking a point toggles) is replaced at bake time by a circular arc of this
## radius. Points you have already smoothed by hand keep the shape you gave them.
##
## The fillet is applied to a COPY of the curve, so your authored points do not move and the gizmo still
## shows the polygon you drew — only the footprint that gets stamped is rounded. The radius is clamped
## so it can never eat more than half of either adjacent segment, which is why a large radius on a small
## loop stops growing rather than turning the loop inside out. Shown only on the closed-loop brushes.
@export_range(0.0, 100.0, 0.1, "or_greater", "suffix:m") var corner_radius: float = 0.0:
	set(v):
		corner_radius = maxf(v, 0.0)
		_schedule_refresh()

## Metres of smoothing on the creases this brush's shape makes. It softens two of them, with the same
## kernel, and they are different creases in different places:
##
##   THE MEDIAL AXIS — the FOLD LINES running inward from each spline point, where two edges of the loop
##       are equidistant. The height is a function of distance, so it inherits that fold; `corner_radius`
##       moves where the fold starts but cannot remove it, because the fold is not at the corner, it
##       radiates in from it. Smoothed by blurring the distance field.
##   THE FOOTPRINT — the crease around the outline itself, where the brush meets the surrounding ground.
##       That one is not in the distance field (across the rim the field is linear, and a symmetric blur
##       is the identity on a linear function, which is why field smoothing leaves it alone). It is in the
##       height profile, which is flat 0 outside and starts rising at the rim. Smoothed by blurring that
##       profile against distance.
##
## Because the second half rounds the join, the brush now reaches this far PAST its outline — a rounded
## foot has to land somewhere — and the footprint it stamps grows to match. Straight runs, plateaus and a
## cone's flanks still do not move: the kernel is symmetric, so it is the identity wherever the shape is
## already flat or linear over its reach. Cost does not grow with the radius (three box passes, not a
## Gaussian), so a large value on a large mound is no more expensive than a small one.
@export_range(0.0, 100.0, 0.5, "or_greater", "suffix:m") var crease_smoothing: float = 0.0:
	set(v):
		crease_smoothing = maxf(v, 0.0)
		_schedule_refresh()

@export_group("Surface")
## Keep this brush's spline points glued to the terrain surface while editing (their Y follows the
## ground). Leave off for free vertical control. See PASTURE3D_SPLINE_SURFACE_SNAP_SPEC.md.
@export var snap_to_surface: bool = true:
	set(v):
		snap_to_surface = v
		_schedule_refresh()
## Metres above the surface to sit the snapped points at (0 = on the surface). A small lift keeps the
## loop visible above the brush falloff while still tracking the terrain.
@export var surface_offset: float = 1.0:
	set(v):
		surface_offset = v
		if snap_to_surface:
			_schedule_refresh()
## Drop every spline point onto the terrain once, now (works whether or not snap_to_surface is on).
@export_tool_button("Snap Points to Surface") var _snap_btn = snap_points_to_surface

## Stable binding to a tool layer = its owner_id ("pasture3d_brush:<name>"). Persisted (hidden); shown
## in the inspector via the `tool_layer` dropdown (which displays the layer's live name). Empty until
## _ready defaults it to the subclass layer name, so a fresh tool auto-attaches to e.g. "Mounds".
var _layer_owner: String = ""

var _layer_id: int = -1               # Reserved layer index for the current paint; -1 = destructive fallback
var _blend: int = BLEND_REPLACE       # Blend mode used by _paint_height for the current paint
var _last_paint_aabb: Dictionary = {} # spline instance_id -> world AABB last painted (idempotent clear)
var _timer: SceneTreeTimer = null
var _full_dirty: bool = false   # A queued refresh needs the whole layer (param/transform/structural change)
var _dirty_splines: Dictionary = {} # Path3D instance_id -> true: splines whose curve changed (partial redraw)
var _moved_node: bool = false   # A queued refresh is a node-transform move (dirty-rect, but re-snap all points)
var _dirty_boxes: Array = []    # World AABBs a queued refresh must regrade though no spline moved (dirty-rect)
var _arm_gen: int = 0

## The tile-grown box the last `_refresh_owner_rect` cleared and repainted. Read by RectBakeJunctionGate to
## know which junctions a partial bake could have touched; nothing in the bake path reads it.
var _last_rect_clips: Array = []    # Every clip the last rect bake cleared, cluster 0 first (RectBakeSplitGate)
var _last_rect_decision: String = "" # "rect", "skip" (armed, nothing changed) or "full" (fell back), for gates
var _last_rect_clip: AABB = AABB()           # Bumped by every scheduler; lets a layer bake tell "armed before me" from "armed during me"
var _last_baked_xform: Transform3D = Transform3D() # Global xform baked into the terrain; guards no-op transform refreshes (tab-switch churn)
var _clip_aabb: AABB = AABB()   # When non-empty, _paint_* writes only cells inside this world box (dirty-rect)
var _defer_composite: bool = false # When true, _paint_* write samples without compositing (caller composites the box once)
var _curve_cache: Dictionary = {}   # spline instance_id -> flat [pos, in, out] triples at last bake
var _stamp_cache: Dictionary = {}   # spline instance_id -> { key, min_x, min_z, vs, gw, gh, vals, bounds }
var _suspend_auto: bool = false # Blocks auto-refresh while we mutate curves programmatically (undo)
var _ready_done: bool = false   # True once _ready ran — gates re-parent auto-assign off scene-load
## Test hook for LayerBrushFixesGate [R]'s control: the base-change re-seat leaves each mate's `_layer_id` as it was.
var reseat_keeps_layer_id: bool = false
var _exit_host: Node = null # The Layer brush this member left, between EXIT_TREE and its deferred delete check
var _left_host: Node = null # The Layer brush a delete took this member out of, so its undo can rebuild it
var _exit_boxes: Array = [] # A deleted brush's painted footprints, between EXIT_TREE and its deferred delete check
var _deleted_from_scene: bool = false # A delete lifted this brush's footprint; its undo bakes it again
## Standalone delete detection is editor-only, like the Layer's: at runtime a brush leaving the tree is a
## scene being unloaded. Gates turn this on.
var detect_brush_delete_headless: bool = false
var _membership_transition: bool = false # A tree-driven Layer brush join/leave is under way; §5's refusal lets it through
var _last_layer_refusal: String = ""      # The last layer assignment this brush refused, for its configuration warnings
var _tree_settling: bool = false # True during the node's own tree enter/exit churn (tab switch) — suppresses no-op child-refresh

## Editor-only floating nameplate (internal child → never saved, hidden from the Scene dock).
var _name_label: Label3D = null
## Shared across every brush: the "Toggle Labels" button flips this so all nameplates show/hide together.
static var _show_all_labels: bool = false
## Shared across every brush: the "Toggle Tangents" button flips this so the gizmo (brush_gizmo.gd) draws
## every loop point's tangent handles instead of just the selected point's.
static var _show_all_tangents: bool = false
## The loop point last selected in the viewport, as [brush instance id, running point index, total point
## count when it was taken]. Written by the gizmo (brush_handles.gd), read by inspector buttons that act on
## "the selected point" -- a road segment's "Start at Selected Point". The count is there for the reason
## brush_handles gives `_sel_count`: a selection taken before a point was added names a neighbour now.
static var _editor_selected_point: Array = [0, -1, -1]
## Reentrancy guard: true while ANY brush is programmatically snapping curve points to the surface.
## Prevents brushes that share a Curve3D resource from ping-ponging re-bakes off each other's snaps.
static var _snap_in_progress: bool = false


func _init() -> void:
	# Per-subclass default for the surface-snap toggle. Runs before scene deserialization, so a value
	# stored in a scene still overrides it; new nodes get the subclass default (line brushes default OFF).
	snap_to_surface = _default_snap_to_surface()


func _ready() -> void:
	# An empty owner is a brush that has never been bound: a join, not a load. The flip waits for the group.
	var joined: Node = null
	if _layer_owner == "" and _paints():
		var host := _hosted_by()
		_layer_owner = host.layer_owner_id() if host != null else BRUSH_OWNER_PREFIX + _default_layer_name()
		joined = host
	add_to_group(BRUSH_GROUP)
	if joined != null:
		joined._on_member_joined(self)
	set_notify_transform(true)
	if not child_entered_tree.is_connected(_on_child_changed):
		child_entered_tree.connect(_on_child_changed)
	if not child_exiting_tree.is_connected(_on_child_changed):
		child_exiting_tree.connect(_on_child_changed)
	for s in _get_splines():
		_connect_spline(s)
	# Convenience: when a brush is first added under a Pasture3D (at any depth), auto-target it — but
	# never clobber a terrain the user picked, and only in the editor.
	if Engine.is_editor_hint() and terrain == null:
		var anc := _terrain_ancestor()
		if anc != null:
			terrain = anc
	# Baseline the footprint cache to the loaded poses (without painting) so the first edit of the
	# session clears where a spline WAS, not just where it ends up — no stale flattening trail.
	_seed_cache()
	# Baseline the baked-transform guard to the loaded pose so a tab-switch TRANSFORM_CHANGED that
	# re-notifies the SAME transform is recognised as a no-op (see _schedule_transform_refresh).
	_last_baked_xform = global_transform
	_ready_done = true
	# A stored owner that disagrees with the tree (a hand-edited scene) is put right, with a warning.
	_sync_layer_host(true)
	# A freshly added/duplicated brush may have made an existing brush's curve newly shared — refresh all.
	_refresh_group_warnings()
	# A duplicated brush shares its modifier RESOURCES with the original (Godot shares sub-resources), so
	# its parameter values, Live/Frozen and modifier cache were the original's. Each brush gets its own graph
	# modifier here, still pointing at the same GRAPH, which is the thing meant to be shared. On load as
	# well as on duplicate: a scene saved with a share is split the first time it opens. On LOAD it is
	# silent (no re-bake): the copy bakes what the shared one did, and re-baking every split brush on open
	# froze the editor for over a minute on the demo island. A duplicate into a live scene re-bakes, since
	# it may now read its own spline.
	if Engine.is_editor_hint():
		var root := get_tree().edited_scene_root
		var loading := root == null or not root.is_node_ready()
		Pasture3DBrushGraphRow.unshare_graph_mods(self, loading)
	# A scene saved with a preview toggle on should show its overlay on load, not on the next edit.
	_queue_mask_preview()
	# Most shape properties are plain @export (no setter), so they wouldn't auto-refresh on inspector edit.
	# Hook the inspector's property_edited signal instead (gated to the selected brush) — one hook covers
	# every brush's every property without per-property setters.
	if Engine.is_editor_hint():
		_connect_inspector_refresh()
		_ensure_label()
		var sel := EditorInterface.get_selection()
		if not sel.selection_changed.is_connected(_on_editor_selection_changed):
			sel.selection_changed.connect(_on_editor_selection_changed)
		if not renamed.is_connected(_update_label_text):
			renamed.connect(_update_label_text)


# ---- The worker ------------------------------------------------------------------------------------
#
# Hoisted up from Pasture3DSimBase when the brush's own erosion modifier needed it too
# (PASTURE3D_BRUSH_EROSION_SPEC.md §14). TWO USERS, ONE IMPLEMENTATION: a Pasture3DSim solving its loops
# and a Mound solving its Pasture3DNodeErosion are the same problem — a long PURE computation that must
# not block the editor — and the parts that are hard to get right (the join on teardown, the one-way
# cancel flag) are identical for both. What each user brings is its own CHUNK callable, and nothing else.
#
# ---- §20's original note, which is still the thing that makes it safe ----------------------------
#
# §20.2's third driver. `_begin` / `_solve_chunk` / `_finish` was built as a state machine so there could
# be two drivers over identical work — straight through for gates, frame-yielding for the button. A
# THREADED driver fits the same seam, which is why this phase adds no restructuring: the pure half of the
# solve moves to a WorkerThreadPool task and the terrain-touching half stays exactly where it was.
#
# Both front ends share this because their solve loops are the same shape — a list of independent states,
# each advanced by `_solve_chunk` until it reports done. Pasture3DSim's states are loops; the manager's
# are clusters.
#
# WHAT MAKES THIS SAFE is not this function. It is that `_solve_chunk` reads nothing the main thread owns:
# every `terrain.data.*` call in it copies its arguments into std::vectors and copies results back out,
# and the three GDScript reads that did touch shared state — the erodability image, the falloff Curve and
# the loop polygons — were hoisted into `_begin` first. Warnings are collected rather than pushed. That
# work is the phase; this is the plumbing.

## A solve is running. Blocks a second press and lets Cancel find something to cancel. Lives here
## rather than on each front end because `_join_worker` and `_solve_on_worker` both need them, and
## two copies of a cancel flag is one copy too many.
var _running: bool = false
## Read by the worker at every chunk boundary, written only by the main thread. A monotonic
## one-way flag, which is why a plain bool is enough and a Mutex would be ceremony.
var _cancel: bool = false
## The pool task's id while a solve is in flight, -1 otherwise. Also the flag `_join_worker` keys on.
var _task_id: int = -1

# ---- The deferred erosion solve (PASTURE3D_BRUSH_EROSION_SPEC.md §14) -----------------------------
#
# A Pasture3DNodeErosion is the one modifier whose cost is measured in SECONDS, and it ran on the main
# thread inside the rasteriser — so a bake that had to solve froze the editor for the length of the
# solve, with no progress and no way out. On a kilometre-scale Mound that is tens of seconds of a window
# that does not repaint.
#
# THE SOLVE CANNOT SIMPLY MOVE TO A WORKER, because it does not sit at the top of anything: it is one
# step in the middle of a rasteriser that is a single synchronous C++ call, and there is no `await` to be
# had inside `stamp_mound_loop`. Restructuring the rasteriser around a coroutine would put a thread
# boundary through the middle of the terrain writes, which is the one place it must not go.
#
# SO THE BAKE HAPPENS TWICE, and the solve happens between them:
#
#   1. Bake with `_erosion_defer` set. The erosion step does NOT solve: it hands the surface it WOULD
#      have solved back through its `out` slot and leaves the grid alone, so the pass is an ordinary
#      cheap bake and the viewport shows the brush's un-eroded shape.
#   2. Solve every captured surface on a WorkerThreadPool task — ONE call per grid — while the main
#      thread yields frames, so the editor stays live throughout. Store each result in the modifier's
#      own frozen cache, under the key pass 1 computed.
#   3. Bake again. Every erosion step now finds a cache whose key MATCHES and serves it, which is a
#      memcpy. Nothing else in the stack knows a thread was involved.
#
# WHY THE KEY MATCHES, which is the whole reason this is sound rather than hopeful. The key is a hash of
# the exact surface handed to the solver, and that surface is `basey + vals` at the erosion step's own
# position: `basey` is the ground BELOW this brush's layer, and `vals` is what the modifiers ABOVE the
# erosion produced. Neither depends on whether the erosion ran. So pass 3 hands the solver the same grid
# pass 1 did, byte for byte, and the cache hits. This is the same convergence argument the seed-surface
# capture makes, and it fails in the same single way — something upstream changing BETWEEN the two
# passes — which is a re-bake, not a wrong answer.
#
# WHAT THIS COSTS is one extra cheap bake, and only on a bake that would have solved anyway: a pass-1
# bake that finds every cache already matching produces no pending work and returns before pass 3.
#
# ---- WHY THE SOLVE IS NOT CHUNKED, which was tried first ----------------------------------------
#
# A Pasture3DSim advances its solve CHUNK_ITERATIONS at a time so cancel and progress have somewhere to
# land, and §4.5 says that is free: the solver is stateless between calls, so N chunks of k iterations is
# one call of N·k. THE SOLVER IS STATELESS. THE ROUND TRIP IS NOT. `erode_heightfield` takes and returns
# a PackedFloat32Array, so every chunk boundary rounds the working surface through float32, and the D8
# receiver choice downstream of that is a comparison between neighbours — a rounding that flips one tie
# moves a channel, and the next iterations deepen it.
#
# MEASURED, on gate DC's fixture: twelve chunks of five iterations against one call of sixty differed by
# 9.59 m at worst, on a fixture whose mean cut is 59 m. The same gate with the chunk size raised to the
# full iteration count reads 0.00000000 m. So the brush solves in ONE call and gets its progress from a
# counter inside the solver's own loop instead (`Pasture3DData.erosion_progress`).
#
# THE PRICE IS CANCEL GRANULARITY: a solve can only be abandoned between grids, so a single-loop brush
# cannot be cancelled mid-solve. That is the right trade — the editor stays interactive either way, and
# the alternative buys a Cancel button by changing the terrain the button was going to produce.
#
# THIS ALSO SAYS SOMETHING ABOUT THE SIM, which does chunk: a chunked Sim solve is not bitwise the same
# as an unchunked one, and §4.5 claims it is. Nothing here depends on that and it has not been chased.
#
# LIVE SOLVES DEFER TOO. They used to run synchronously on the main thread inside pass 1, on the grounds
# that a Live modifier has no cache to deliver a deferred answer into. It has one now, owned by the run
# rather than the modifier: `_live_solved`, filled by the solve phases and dropped when the run ends. Two
# rules differ from FROZEN, and both follow from that cache being an answer for ONE surface:
#   - a Live step defers on EVERY bake of the run, not only pass 1, and never serves a stale entry
#     (`serve_stale` false). A Live graph above a Live erosion hands the erosion a new surface once the
#     graph lands, so the driver loops — solve, bake, solve what that bake asked for — up to LIVE_ROUNDS.
#   - newest edit wins: an edit arriving while only Live solves are in flight cancels the run
#     (`_superseded`) and the re-armed refresh starts over. A run holding a FROZEN solve is never
#     superseded, because that solve would be thrown away and repeated for nothing.

## Take the deferred path where `Engine.is_editor_hint()` is false. A gate's only way in: the driver
## exists so the EDITOR stays live, and a headless run has no editor to be live — but the answer it
## produces has to be the same one, and that is exactly what a gate must be able to ask. Mirrors
## `force_gdscript_raster`, which is there for the same reason.
var force_deferred_erosion: bool = false

## Set for the duration of pass 1. Read by `_compile_modifiers`, which passes it to both rasterisers.
var _erosion_defer: bool = false

## Suppress every erosion step outright, frozen or Live, for one bake. `_erosion_defer` only reaches the
## FROZEN ones, because only they have a cache to deliver a deferred answer into; this is the stronger
## thing the manager's Clear Simulation On All Brushes needs — the layer holding the shape the brushes
## make BEFORE they erode, whatever each modifier's Evaluation happens to be.
var _erosion_suppress: bool = false
## What pass 1 asked to have solved: one entry per erosion modifier per bake grid.
var _pending_erosion: Array = []

## §9.9, the growth half of the same driver. A Pasture3DReliefDLA grows a cluster on a 512² grid in
## GDScript, which is seconds, and it grows it INSIDE compile() — so it has exactly the erosion
## modifier's problem and takes exactly the erosion modifier's cure. Set for the duration of a growth
## pass; read by `_compile_modifiers`, which offers it to every relief material it compiles.
var _growth_defer: bool = false
## Materials that took the offer up, deduplicated: one entry per MATERIAL, not per bake grid, because a
## grown field belongs to the material and a brush with four loops must not grow the same mountain four
## times.
var _pending_growth: Array = []
## Deferred driver support for Pasture3DNodeGraph (evaluates graphs off-thread).
var _graph_defer: bool = false
var _pending_graph: Array = []
## Guards the three-pass driver against re-entry — a refresh scheduled by pass 1 must not start a second
## driver on top of this one. `_running` is not enough: a Pasture3DSim uses that for its own solve.
##
## DERIVED, not stored, and that is the fix rather than a tidier spelling. As a bare bool every write
## lived inside `_bake_deferred`, so either teardown path — EXIT_TREE, PREDELETE — left it set with no
## owner to clear it: `_on_refresh_timer` then re-armed and returned forever, and the brush silently
## stopped responding to spline drags for the rest of the session. Reading it off the run that owns it
## makes that desynchronisation unrepresentable; `_end_deferred_run` is the only way back to false.
## Set by `_join_worker` so a `_solve_on_worker` that is resumed AFTER the join can tell that its task
## was already waited for, rather than polling an id that no longer exists.
var _joined: bool = false
var _deferred_run: int = 0
var _erosion_running: bool:
	get:
		return _deferred_run != 0


## Claim the driver. Returns 0 when one is already running, otherwise this run's id.
func _begin_deferred_run() -> int:
	if _deferred_run != 0:
		return 0
	_deferred_run_seq += 1
	_deferred_run = _deferred_run_seq
	return _deferred_run


## Release the driver, and with it every phase flag the run set. Safe to call when nothing is running,
## and safe to call from teardown: `p_run` of 0 means "whatever is running", which is what a notification
## wants, while a driver passing its own id cannot end a run that already ended and was replaced.
func _end_deferred_run(p_run: int = 0) -> void:
	if _deferred_run == 0 or (p_run != 0 and p_run != _deferred_run):
		return
	_deferred_run = 0
	_live_solved = {}
	_run_supersedable = false
	# The three phase flags belong to the run, not to the frame. Left set by an abort they make every
	# later synchronous bake behave as though a driver were about to redo it, and nothing ever does.
	_erosion_defer = false
	_growth_defer = false
	_graph_defer = false


var _deferred_run_seq: int = 0

## Live solves the run has finished, keyed by `_live_key`. Same entry shape as a modifier's frozen cache,
## and never written into the modifier: a Live modifier must not come out of a bake holding a cache.
var _live_solved: Dictionary = {}
## The last Live answers, kept ACROSS runs: modifier instance id -> {extent: entry}, each entry tagged with
## the run that filed it so a new run replaces the set rather than piling extents up. Never solved from and
## never saved: pass 1 of the next run paints it, fitted to the new extent and rebased onto the edited
## surface (`requeue_stale`), while the fresh solve is queued — so an edit shows the previous solve rather
## than the brush without its Live modifiers. Pass 2 replaces it. Sanitised when filed: a cell either entry
## grid holds as NaN becomes 0/0, which the rebase reads as "no change", so a loop that grew paints its
## new cells un-solved instead of punching NaN holes.
var _live_last: Dictionary = {}
## True while every solve in flight is Live, so an edit may cancel the run and start over.
var _run_supersedable: bool = false
## Set when an edit cancelled the run; the driver then ends without a final bake or a "cancelled" print.
var _superseded: bool = false

## How many solve-then-bake rounds a run gives Live steps that feed each other (a Live graph over a Live
## erosion needs two). Capped so a stack that never settles yields a slow bake, not a run that never ends.
const LIVE_ROUNDS := 4


func _live_key(p_mod: Object, p_extent: String) -> String:
	return "%d|%s" % [p_mod.get_instance_id(), p_extent]


## File one finished solve: into the run's transient cache for a Live step, the modifier's own for FROZEN.
func _file_solved(p_mod: Object, p_extent: String, p_entry: Dictionary, p_live: bool) -> void:
	if p_live:
		_live_solved[_live_key(p_mod, p_extent)] = p_entry
		_keep_live_answer(p_mod, p_extent, p_entry)
	else:
		p_mod.store_cache(p_extent, p_entry)


func _keep_live_answer(p_mod: Object, p_extent: String, p_entry: Dictionary) -> void:
	var grid: PackedFloat32Array = p_entry.get("grid", PackedFloat32Array())
	var z: PackedFloat32Array = p_entry.get("z", PackedFloat32Array())
	if p_extent == "" or grid.is_empty() or z.size() != grid.size():
		return
	var g := grid.duplicate()
	var zz := z.duplicate()
	for i in range(g.size()):
		if not (is_finite(g[i]) and is_finite(zz[i])):
			g[i] = 0.0
			zz[i] = 0.0
	var id: int = p_mod.get_instance_id()
	var per: Dictionary = _live_last.get(id, {})
	for ext in per.keys():
		if int(per[ext].get("run", 0)) != _deferred_run:
			per.erase(ext)
	per[p_extent] = {"run": _deferred_run, "key": int(p_entry.get("key", 0)), "grid": g, "z": zz}
	_live_last[id] = per


## The kept Live answer for `p_mod` fitted to `p_extent` at cell scale `p_scale` (the step's preview scale),
## or {} when there is none. Exact extent and size: served as kept. Otherwise the kept extent overlapping
## most is shifted onto the new grid, nearest cell, with 0/0 (no change) where it does not reach. A kept
## answer at a different scale (Live Preview Resolution changed) is not fitted: the solve is seconds away.
func _live_preview_entry(p_mod: Object, p_extent: String, p_scale: int) -> Dictionary:
	var per: Dictionary = _live_last.get(p_mod.get_instance_id(), {})
	var ne := _parse_extent(p_extent)
	if per.is_empty() or ne.is_empty():
		return {}
	var s := maxi(p_scale, 1)
	var cgw := ceili(float(ne[2]) / s)
	var cgh := ceili(float(ne[3]) / s)
	if per.has(p_extent) and (per[p_extent]["grid"] as PackedFloat32Array).size() == cgw * cgh:
		return per[p_extent]
	var best := ""
	var best_area := 0
	for ext: String in per.keys():
		var oe := _parse_extent(ext)
		if oe.is_empty() or _grid_scale(oe[2], oe[3], (per[ext]["grid"] as PackedFloat32Array).size()) != s:
			continue
		var w := mini(ne[0] + ne[2], oe[0] + oe[2]) - maxi(ne[0], oe[0])
		var h := mini(ne[1] + ne[3], oe[1] + oe[3]) - maxi(ne[1], oe[1])
		if w > 0 and h > 0 and w * h > best_area:
			best_area = w * h
			best = ext
	if best == "":
		return {}
	var oe := _parse_extent(best)
	var old: Dictionary = per[best]
	var ocgw := ceili(float(oe[2]) / s)
	var ocgh := ceili(float(oe[3]) / s)
	var offx := roundi(float(ne[0] - oe[0]) / s)
	var offz := roundi(float(ne[1] - oe[1]) / s)
	# Key 0, never the kept one: a graph that ignores its input keys on content alone, so a fitted answer
	# would match, be served as a hit, and never be solved — leaving zeros wherever the old grid did not reach.
	return {"key": 0, "grid": _shift_grid(old["grid"], ocgw, ocgh, cgw, cgh, offx, offz),
			"z": _shift_grid(old["z"], ocgw, ocgh, cgw, cgh, offx, offz)}


## `p_src` (`p_sw` x `p_sh`) moved onto a `p_dw` x `p_dh` grid whose cell (0,0) is source cell
## (`p_offx`, `p_offz`); zero where the source does not reach. Row slices, so no per-cell loop.
func _shift_grid(p_src: PackedFloat32Array, p_sw: int, p_sh: int, p_dw: int, p_dh: int,
		p_offx: int, p_offz: int) -> PackedFloat32Array:
	var zero := PackedFloat32Array()
	zero.resize(p_dw)
	var out := PackedFloat32Array()
	var x0 := clampi(-p_offx, 0, p_dw)
	var x1 := clampi(p_sw - p_offx, x0, p_dw)
	for cz in range(p_dh):
		var sz := cz + p_offz
		if sz < 0 or sz >= p_sh or x1 <= x0:
			out.append_array(zero)
			continue
		if x0 > 0:
			out.append_array(zero.slice(0, x0))
		out.append_array(p_src.slice(sz * p_sw + x0 + p_offx, sz * p_sw + x1 + p_offx))
		if x1 < p_dw:
			out.append_array(zero.slice(0, p_dw - x1))
	return out


## `_extent_key`'s four integers (min x and z in cells, gw, gh), or empty for anything else.
func _parse_extent(p_extent: String) -> PackedInt32Array:
	var parts := p_extent.split(",")
	if parts.size() != 4:
		return PackedInt32Array()
	return PackedInt32Array([int(parts[0]), int(parts[1]), int(parts[2]), int(parts[3])])


## The block scale a `p_gw` x `p_gh` extent was solved at, read off the answer's cell count; 0 if none fits.
func _grid_scale(p_gw: int, p_gh: int, p_size: int) -> int:
	for s in range(1, 17):
		if ceili(float(p_gw) / s) * ceili(float(p_gh) / s) == p_size:
			return s
	return 0


## Whether an edit arriving now should cancel the run and start over (newest edit wins). Its own function
## so a headless gate can ask the decision; the timer that acts on it is editor-only.
func _should_supersede() -> bool:
	return _erosion_running and _run_supersedable and not _cancel


func _all_live(p_pending: Array) -> bool:
	for st: Dictionary in p_pending:
		if not bool(st.get("live", false)):
			return false
	return true


## Run `p_states` to completion on a worker, yielding frames here until it finishes. Returns false when
## the run was abandoned — cancelled, or the node left the tree — in which case the caller must _abort.
##
## §20.3: the chunking stays on the worker, so Cancel still lands on a chunk boundary and §4.5's "N chunks
## of k iterations is the same solve as one call of N·k" carries over untouched. An atomic cancel flag
## checked inside the C++ iteration loop would be a new C++ contract bought for nothing.
## `p_chunk` advances one state and returns true when that state is finished, and every caller passes its
## own. There is no default: a Sim's state is a loop and the brush's is an erosion grid, and the two have
## nothing in common but the word "state" — a single `_solve_chunk` virtual serving both would be a
## dispatcher on which subclass it happened to be, declared on a base class that should not know.
func _solve_on_worker(p_states: Array, p_label: String, p_progress: Callable,
		p_chunk: Callable) -> bool:
	_joined = false
	_task_id = WorkerThreadPool.add_task(_worker_body.bind(p_states, p_chunk), true, p_label)
	# `_task_id != -1` is not decoration. `_join_worker` runs from EXIT_TREE and PREDELETE and ends by
	# clearing the id, and this coroutine is suspended on `process_frame` when it does. On a REPARENT
	# (EXIT_TREE then ENTER_TREE in one frame) the resumed loop used to call `is_task_completed(-1)`,
	# which errors and returns false — one error per frame, forever, and this function never returned.
	# `_joined` is what separates "somebody joined the task for us" from "it was never started", which
	# the id alone cannot say.
	while _task_id != -1 and not WorkerThreadPool.is_task_completed(_task_id):
		# Teardown is watched from HERE rather than from the worker: `is_inside_tree` is a scene-tree
		# query and the worker must not make one. The worker only ever READS `_cancel`.
		if not is_inside_tree() or not is_configured():
			_cancel = true
		if p_progress.is_valid():
			p_progress.call()
		# A detached node has no tree to yield on, and awaiting a null tree's signal kills the coroutine
		# outright — taking the driver's cleanup with it. Leave through the cancelled path instead.
		var tree := get_tree()
		if tree == null:
			_cancel = true
			break
		await tree.process_frame
	if _joined:
		# Already waited for, and the id is gone; joining again would wait on -1.
		return false
	if _task_id == -1:
		return false
	# Always join, even when cancelled: `is_task_completed` false plus a cancel flag still leaves a task
	# holding this node's arrays, and freeing the node under it is the crash §20.4 is about.
	WorkerThreadPool.wait_for_task_completion(_task_id)
	_task_id = -1
	return not _cancel


## The task body. Runs on a pool thread — nothing in here may touch the tree, the servers, or push a
## warning (§20.4). It reads `_cancel` and calls the chunk, and that is deliberately all it does.
func _worker_body(p_states: Array, p_chunk: Callable) -> void:
	for st in p_states:
		# Tested at the TOP of the state loop, not only inside the chunk loop. All three of the brush's
		# own chunk callables return true on their first call, so the inner body never ran and `_cancel`
		# was never read: Cancel could not abandon BETWEEN grids, and the user waited out every remaining
		# grid to be handed nothing. The results were never wrong — the driver still honours `_cancel`
		# through `return not _cancel` — but the header's "Cancel lands on a chunk boundary" was false
		# for exactly the callables that matter here.
		if _cancel:
			return
		while not p_chunk.call(st):
			if _cancel:
				return


## Join any live worker before this node stops being a valid thing for it to write into. Called from both
## teardown paths; safe to call when nothing is running.
##
## §20.4 lists this as "the part that will bite", and it is: every one of these is reachable in an editor
## and none exists on the synchronous path. The node leaving the tree, the scene closing, the editor
## reloading a @tool script — all of them free the arrays the task is halfway through.
func _join_worker() -> void:
	# §3.3: the driver may be suspended inside `_bake_deferred` with no way to reach its own cleanup —
	# this IS the teardown, and it owns ending the run. Done first, and unconditionally, so a join that
	# finds no task still clears a flag an earlier abort stranded.
	_end_deferred_run()
	if _task_id == -1:
		return
	_cancel = true
	WorkerThreadPool.wait_for_task_completion(_task_id)
	_task_id = -1
	# Tells `_solve_on_worker`, which is suspended on a frame it will never be resumed on in the detached
	# case and WILL be resumed on in the reparent case, that the task it is polling has already been
	# waited for. Without it the resumed loop polls a cleared id forever.
	_joined = true
	_running = false


func _notification(what: int) -> void:
	if what == NOTIFICATION_TRANSFORM_CHANGED:
		_schedule_transform_refresh()
	elif what == NOTIFICATION_ENTER_TREE:
		# Re-join the group on every enter (a reparent exits + re-enters the tree, and _ready only runs
		# once) so layer-sharing keeps seeing this brush after it has been moved.
		add_to_group(BRUSH_GROUP)
		# A tab switch re-attaches the whole scene: our child splines re-enter the tree and fire
		# child_entered_tree, which _on_child_changed would treat as a structural edit and full-bake the
		# layer (the multi-second scene-tab-switch freeze). This ENTER_TREE fires BEFORE those child
		# signals, so flag the churn now and clear it after the frame settles. Gate on _ready_done so this
		# only suppresses RE-entries (tab switch / reparent, already baked) — a fresh duplicate/paste/open
		# has _ready_done == false and still bakes its new footprint normally.
		if _ready_done:
			_tree_settling = true
			_clear_tree_settling.call_deferred()
			# ENTER_TREE and not PARENTED: dragging a folder of brushes under a Layer brush re-enters every
			# descendant, but only the folder itself is re-parented. Deferred so the move has settled; a tab
			# switch re-enters too and finds its binding already correct.
			_sync_layer_host.call_deferred()
		# Undoing a member delete: the lift cleared this brush's footprint, so bake it back -- a rect bake over
		# that footprint, as a join is. Only a brush that cannot arm a tick (Auto Refresh off) or the gate's
		# control rebuilds the whole Layer, which used to cost as much as the delete did.
		if is_instance_valid(_left_host):
			if _left_host.member_join_full_bake or not auto_refresh:
				_left_host.rebuild_layer.call_deferred()
			else:
				_schedule_join_refresh.call_deferred()
		_left_host = null
		# Undoing a standalone delete: the footprint was lifted, so bake it back. Same rect, same fallback.
		if _deleted_from_scene:
			_deleted_from_scene = false
			_stamp_cache.clear()
			if auto_refresh and not delete_full_bake:
				_schedule_join_refresh.call_deferred()
			else:
				refresh.call_deferred(false)
			_on_restored_to_scene.call_deferred()
	elif what == NOTIFICATION_EXIT_TREE:
		# A member deleted in the editor is kept for undo and never freed, so PREDELETE's detach cannot lift its
		# stamp. Remember the host now, while the tree still says who it is; a frame later tells delete from move.
		if _ready_done and _exit_host == null:
			var host := _hosted_by()
			# The boxes are what the last bake PAINTED: the child splines have already left the tree by now,
			# so their footprints cannot be measured, and what was painted is exactly what has to come off.
			_exit_boxes = _painted_boxes()
			# Editor-only, like the Layer's own delete check, and switched on headless by the same hook.
			if host != null and (Engine.is_editor_hint() or host.detect_delete_headless):
				_exit_host = host
				_check_member_deleted.call_deferred()
			# Not a Layer member: the same delete, with no host.
			elif host == null and _paints() and is_configured() \
					and not _layer_owner.begins_with(LAYER_BRUSH_OWNER_PREFIX) \
					and (Engine.is_editor_hint() or detect_brush_delete_headless):
				_check_standalone_deleted.call_deferred()
		remove_from_group(BRUSH_GROUP)
		# Before anything else: the task is holding this node's arrays.
		_join_worker()
		_cancel_refresh_timer()
		_clear_mask_preview() # §18.5: a preview owned by a node that has left the scene is orphaned
	elif what == NOTIFICATION_PREDELETE:
		_join_worker()
		_cancel_refresh_timer()
		# Freed while still attached (e.g. queue_free in the editor): lift our contribution off the layer
		# so we don't strand a baked footprint. The is_inside_tree() guard inside _detach_from_current
		# makes a node already removed from the tree (editor delete keeps it in undo history; placement
		# undo removes it explicitly) a safe no-op, and reparent — which frees nothing — never reaches here.
		if Engine.is_editor_hint() and is_inside_tree() and is_configured():
			_clear_mask_preview()
			_detach_from_current()
	elif what == NOTIFICATION_PARENTED:
		# Re-parented under a different terrain after creation → follow it. Deferred so the reparent has
		# fully settled (node back in the tree) before we detach/rebind. _ready_done gates this so it
		# never fires during initial scene load (PARENTED precedes _ready then).
		if Engine.is_editor_hint() and _ready_done:
			_auto_assign_terrain.call_deferred()


## Deferred from EXIT_TREE. Back in the tree means a move (`_sync_layer_host` handles leaving a Layer). A host
## that is out of the tree too means a tab switch or the Layer itself going, which the Layer handles. What is
## left is this member deleted from under a live Layer: lift what it painted. A member left on the Layer clears
## those boxes and repaints whoever overlaps them (stage 1 included, which reports a shrunk extent through its
## changed box); the whole Layer used to be rebuilt for it, as costly as the 16.6 s duplicate. A Layer with
## no member left rebuilds, which is cheap then.
func _check_member_deleted() -> void:
	var host := _exit_host
	var boxes := _exit_boxes
	_exit_host = null
	_exit_boxes = []
	if is_inside_tree() or not is_instance_valid(host) or not host.is_inside_tree():
		return
	_left_host = host
	var mates: Array = host.members()
	if mates.is_empty() or boxes.is_empty() or host.member_join_full_bake:
		host.rebuild_layer()
	else:
		_lift_boxes_via(mates[0], host.layer_owner_id(), boxes)


## The world boxes this brush's last bake painted, one per spline.
func _painted_boxes() -> Array:
	var out: Array = []
	for box: AABB in _last_paint_aabb.values():
		if box.size != Vector3.ZERO:
			out.append(box)
	return out


## Gate control: a standalone delete (and its undo) bakes the whole layer, as it did before the rect lift.
var delete_full_bake: bool = false


## Clear `p_boxes` off `p_owner` and repaint the tools overlapping them, as `p_mate`'s rect bake, driven the way
## the refresh tick drives one: inside the Layer's run when it has one, else the deferred driver, else inline.
static func _lift_boxes_via(p_mate: Node, p_owner: String, p_boxes: Array) -> void:
	var bake: Callable = p_mate._refresh_owner_rect.bind(p_owner, {}, false, p_boxes)
	var run_host: Node = p_mate._layer_run_host()
	if run_host != null:
		run_host.bake_layer_run(false, p_mate, bake)
	elif p_mate._wants_deferred_bake():
		p_mate._bake_deferred(bake, p_owner, false)
	else:
		bake.call()


## Deferred from EXIT_TREE for a brush outside any Layer. An editor delete keeps the node for undo and never
## frees it, so PREDELETE's detach never runs and the footprint used to stay on the terrain until the layer
## was cleared by hand. Back in the tree means a move; a terrain out of the tree too means a tab switch or
## the scene closing. What is left is a delete: clear the footprint and repaint the layer-mates under it.
func _check_standalone_deleted() -> void:
	var boxes := _exit_boxes
	_exit_boxes = []
	if is_inside_tree() or not is_instance_valid(terrain) or not terrain.is_inside_tree() or terrain.data == null:
		return
	var owner := _layer_owner
	var mate: Pasture3DTerrainBrush = null
	for n in terrain.get_tree().get_nodes_in_group(BRUSH_GROUP):
		if (n != self and n is Pasture3DTerrainBrush and is_instance_valid(n) and n.terrain == terrain
				and n._layer_owner == owner and n._paints()):
			mate = n
			break
	if mate != null and not delete_full_bake and not boxes.is_empty():
		# The mate's rect bake clears these boxes on every layer of the owner and repaints the tools over them.
		_lift_boxes_via(mate, owner, boxes)
	elif mate != null:
		mate._refresh_owner(owner, false, boxes)
	else:
		# The last tool on its layer: clear and repaint nobody. Blanking the owner keeps this brush out of
		# its own sibling set, as `_detach_from_current` does.
		_layer_owner = ""
		_refresh_owner(owner, false, boxes)
		_layer_owner = owner
	_last_paint_aabb.clear()
	_stamp_cache.clear()
	_deleted_from_scene = true
	_on_deleted_from_scene()


## Hooks for a subclass with work of its own outside the layer (a road's network). Both run deferred.
func _on_deleted_from_scene() -> void:
	pass


func _on_restored_to_scene() -> void:
	pass


## Follow a reparent: bind to the nearest Pasture3D ancestor (the setter detaches from the old one).
## Moving the brush out from under any terrain leaves its current target as-is rather than clearing it.
func _auto_assign_terrain() -> void:
	if not Engine.is_editor_hint() or not _ready_done or not is_inside_tree():
		return
	var anc := _terrain_ancestor()
	if anc != null and terrain != anc:
		terrain = anc


## ---- THE BRUSH AS GRAPH GEOMETRY (§8.1) --------------------------------------------------------------
##
## A brush already owns an outline. Before this, a graph that wanted to mask the region a Mound shapes had
## to have that region drawn a SECOND time as a Plow — two splines meaning one thing, which drift apart the
## moment either is edited and give no sign that they have. `graph_shape_path` hands the brush's own
## outline to the graph as a closed PATH, so the shape is authored once.
##
## Deliberately NOT named `graph_path`: Pasture3DRoadBrush overrides that with its road centreline, and
## the two are different questions. A road's `graph_path` is a solved alignment with a vertical profile; a
## shape's is an outline with neither. Sharing the name would make a road brush answer the outline
## question with a centreline, which is exactly the closed-vs-open confusion §8.1 exists to prevent.


## How many outlines this brush can offer, one per spline.
func graph_shape_count() -> int:
	return _get_splines().size()


## This brush's name for graph nodes to hold, relative to its terrain. Mirrors Pasture3DRoadBrush.road_key
## — derived, never stored, so renaming a brush renames its key and a stale key resolves to nothing rather
## than to the wrong brush.
func shape_key() -> String:
	var anc := _terrain_ancestor()
	if anc == null:
		return str(get_path())
	return str(anc.get_path_to(self))


## Spline `p_index` as a PATH in world XZ, closed iff the brush treats it as a ring.
##
## The Y of every control point is DROPPED, not carried into `heights`. A shape source exists to say WHERE,
## and the closed-path rule (§8.1) is even-odd winding over XZ, which never reads a height. Handing over the
## spline's Y would offer a vertical profile that no consumer honours and that would go stale silently the
## first time the brush re-seats its points on the surface.
##
## The ring is left OPEN here even when `closed` is true: closing it is `path_close_ring`'s job, in exactly
## one place, so the CPU query, the mask and the oracle cannot each decide differently whether the last
## vertex repeats the first.
func graph_shape_path(p_index: int = 0) -> Pasture3DGraphPath:
	var path := Pasture3DGraphPath.new()
	path.source_label = shape_key()
	var splines := _get_splines()
	if p_index < 0 or p_index >= splines.size():
		return path
	var sp: Path3D = splines[p_index]
	var c: Curve3D = sp.curve if is_instance_valid(sp) else null
	if c == null or c.point_count < 2:
		return path
	var pts := PackedVector2Array()
	var xf := sp.global_transform if sp.is_inside_tree() else sp.transform
	for i in range(c.point_count):
		var w := xf * c.get_point_position(i)
		pts.append(Vector2(w.x, w.z))
	path.points = pts
	path.closed = _is_closed()
	return path


## This brush's own area as a closed PATH in world XZ, for a graph node reading an empty loop socket (the
## Leveler). Unlike `graph_shape_path`, which hands over the authored control points, this is the BAKED
## outline — fillet and curve handles included — so the ring the walls are measured from is the same one
## the brush's footprint is rasterised from. Null when the brush is not a closed ring or has no usable
## spline: an open line has no inside to level.
func graph_host_loop(p_index: int = 0) -> Pasture3DGraphPath:
	if not _is_closed():
		return null
	var splines := _get_splines()
	if p_index < 0 or p_index >= splines.size():
		return null
	var sp: Path3D = splines[p_index]
	if not is_instance_valid(sp) or sp.curve == null or sp.curve.point_count < 3:
		return null
	var pts := PackedVector2Array()
	for w in _baked_world_points(sp):
		pts.append(Vector2(w.x, w.z))
	if pts.size() < 3:
		return null
	var path := Pasture3DGraphPath.new()
	path.source_label = shape_key()
	path.points = pts
	path.closed = true
	return path


## Nearest Pasture3D ancestor (direct parent first), or null. Drives the auto-terrain assignment.
func _terrain_ancestor() -> Pasture3D:
	var n := get_parent()
	while n != null:
		if n is Pasture3D:
			return n
		n = n.get_parent()
	return null


## Lift our contribution off the CURRENT terrain's tool layer, repainting any layer-mates so we don't
## punch a hole in their overlapping footprints. Used before switching terrains. Excludes self from the
## repaint by blanking _layer_owner for the duration (mirrors how _rebind excludes a departing tool).
func _detach_from_current() -> void:
	if not is_configured() or not is_inside_tree():
		return
	var saved_owner := _layer_owner
	_layer_owner = ""
	_refresh_owner(saved_owner, false, _own_footprints())
	_layer_owner = saved_owner
	_last_paint_aabb.clear()
	_stamp_cache.clear()


func _get_configuration_warnings() -> PackedStringArray:
	var warnings: PackedStringArray = []
	if not is_instance_valid(terrain):
		warnings.append("Assign a Pasture3D terrain for this brush to paint into." if _paints()
			else ("Assign a Pasture3D terrain so this spline can derive its key and snap to the "
				+ "surface."))
	elif not terrain.data or terrain.data.region_locations.size() == 0:
		warnings.append("The Pasture3D terrain has no regions yet — add regions in Pasture3D first.")
	if _get_splines().is_empty() and _wants_own_splines():
		warnings.append("Add at least one spline (press Add Spline, or add a Path3D child).")
	if _blocked_by_unloaded:
		warnings.append("This brush reaches a region that is not loaded, so it does not update live. "
			+ "Bake it with a scope (Selected / All regions) to load its neighbours and apply it.")
	warnings.append_array(_mask_preview_warnings())
	warnings.append_array(_modifier_warnings())
	warnings.append_array(_layer_brush_membership_warnings())
	var shared := _shared_curve_spline_names()
	if not shared.is_empty():
		warnings.append(("These splines share a Curve3D with another spline, so editing one edits "
			+ "(and re-bakes) them all: %s. Press Make Splines Unique on this brush (or select each "
			+ "Path3D and use the Curve property's dropdown → Make Unique).") % ", ".join(shared))
	return warnings


## Does a brush of this kind draw its own area? True for every stamp brush and for a standalone Sim.
##
## FALSE for Pasture3DSimManager, whose loops live on its child passes (§19.2) — a manager with no spline
## of its own is correctly configured, and telling the user to add one sends them to make a Path3D that
## nothing will ever read. Also hides the Add Spline / Add Water buttons there.
func _wants_own_splines() -> bool:
	return true


## Names of this brush's child splines whose Curve3D is also referenced by another spline anywhere in the
## scene's brushes. Duplicating a brush copies the child Path3D but SHARES its Curve3D by reference, so a
## single edit drives every clone's bake — a silent performance trap. Counts curve instances across every
## brush in the group, then flags ours that appear more than once.
func _shared_curve_spline_names() -> PackedStringArray:
	var out := PackedStringArray()
	if not is_inside_tree():
		return out
	var counts := {}
	for n in get_tree().get_nodes_in_group(BRUSH_GROUP):
		if n is Pasture3DTerrainBrush:
			for s in n._get_splines():
				if s.curve != null:
					var id: int = s.curve.get_instance_id()
					counts[id] = int(counts.get(id, 0)) + 1
	for s in _get_splines():
		if s.curve != null and int(counts.get(s.curve.get_instance_id(), 0)) > 1:
			out.append(String(s.name))
	return out


func is_configured() -> bool:
	return is_instance_valid(terrain) and terrain.data != null


## Splines = direct Path3D children. (A NodePath-list override could be added later.)
func _get_splines() -> Array:
	var out: Array = []
	for c in get_children():
		if c is Path3D:
			out.append(c)
	return out


## Per-Path3D receiver for its Curve3D's `changed`. See `_connect_spline` for why this is an object and
## not a bound Callable.
class _SplineRelay extends RefCounted:
	var brush: Pasture3DTerrainBrush
	var path: Path3D
	var curve: Curve3D

	func on_changed() -> void:
		if is_instance_valid(brush) and is_instance_valid(path):
			brush._schedule_spline_refresh(path)


## Path3D instance id -> _SplineRelay. Retains the relays; see `_connect_spline`.
var _spline_relays: Dictionary = {}


func _connect_spline(path: Path3D) -> void:
	# React to the Path3D swapping its Curve3D resource itself (Make Unique / assigning a new curve) so we
	# rebind to the new curve and the shared-curve warning re-evaluates. Idempotent (bound Callable compares
	# equal). Connected even when curve is null so a later assignment is caught.
	var pc := _on_path_curve_changed.bind(path)
	if not path.curve_changed.is_connected(pc):
		path.curve_changed.connect(pc)
	if path.curve == null:
		return
	# One relay OBJECT per Path3D, rather than one bound Callable per Path3D.
	#
	# `CallableCustomBind` equality compares the base callable and the bind COUNT, not the bind VALUES —
	# which is exactly what makes the `curve_changed` connect above idempotent, and exactly what broke this
	# one. Godot shares a Curve3D between duplicated Path3Ds by default (the brush warns about it at ~530),
	# so for a Ctrl+D'd spline B, `is_connected(_schedule_spline_refresh.bind(B))` compared equal to A's
	# entry on the SAME curve and B was never connected: dragging the shared curve marked only A dirty, and
	# B — if it sat outside A's dirty box — kept its old stamp on the terrain.
	#
	# Two relays are two different objects, so their Callables are genuinely unequal and both connections
	# live. Relays are retained here because a signal does not keep a RefCounted receiver alive.
	var pid := path.get_instance_id()
	var relay: _SplineRelay = _spline_relays.get(pid)
	if relay != null and relay.curve != path.curve:
		if is_instance_valid(relay.curve) and relay.curve.changed.is_connected(relay.on_changed):
			relay.curve.changed.disconnect(relay.on_changed)
		relay = null
	if relay == null:
		relay = _SplineRelay.new()
		relay.brush = self
		relay.path = path
		relay.curve = path.curve
		_spline_relays[pid] = relay
	if not path.curve.changed.is_connected(relay.on_changed):
		path.curve.changed.connect(relay.on_changed)


## The Path3D swapped its Curve3D resource (e.g. Make Unique). Rebind to the new curve's change signal,
## re-evaluate the shared-curve warnings across all brushes, and re-bake so the swap takes effect.
func _on_path_curve_changed(path: Path3D) -> void:
	if not is_instance_valid(path):
		return
	# Path3D re-emits `curve_changed` for every edit to the curve's CONTENT, not only for a resource swap,
	# so a plain point move arrived here AND through the relay -- two arms per edit, seen in a bake trace.
	# The relay owns content edits; this handler owns swaps.
	if not _curve_swapped(path):
		return
	_connect_spline(path)
	_refresh_group_warnings()
	_schedule_spline_refresh(path)


## True when `path` holds a different Curve3D than the one its relay listens to (or has no relay), i.e. the
## resource itself was swapped rather than edited. Split out so a headless gate can assert the decision;
## the scheduling it guards is editor-only.
func _curve_swapped(path: Path3D) -> bool:
	var relay: _SplineRelay = _spline_relays.get(path.get_instance_id())
	return relay == null or relay.curve != path.curve


func _clear_tree_settling() -> void:
	_tree_settling = false


func _on_child_changed(node: Node) -> void:
	if node == _name_label or node.has_meta(INTERNAL_CHILD_META):
		return # presentation/bookkeeping children are not splines and must not trigger a refresh
	if _tree_settling:
		# Child splines entering/leaving the tree because the whole scene (re)attached — not a real
		# structural edit. The baked terrain data is already correct; skip the redundant full bake.
		return
	if node is Path3D:
		_connect_spline(node)
	# Broadcast, not just self: adding/removing a spline can make another brush's curve newly (non-)shared.
	_refresh_group_warnings()
	_schedule_refresh()


## Ask every brush in the scene to re-evaluate its configuration warnings, so the shared-curve warning
## appears/clears on ALL affected brushes at once (e.g. both the duplicate and its original) rather than
## only the one being edited. No-op outside the editor.
func _refresh_group_warnings() -> void:
	if not Engine.is_editor_hint() or not is_inside_tree():
		return
	for n in get_tree().get_nodes_in_group(BRUSH_GROUP):
		if n is Pasture3DTerrainBrush:
			n.update_configuration_warnings()
			# The Make Splines Unique button's visibility is a property-list decision
			# (`_validate_property`), and a property list is only re-read when it is told to be.
			n.notify_property_list_changed()


## Connect (idempotently) to the editor inspector's property_edited signal so editing a shape property
## re-bakes. EditorInterface is a @tool-accessible singleton in Godot 4.2+. Safe no-op if unavailable.
func _connect_inspector_refresh() -> void:
	if not Engine.is_editor_hint():
		return
	var inspector := EditorInterface.get_inspector()
	if inspector and not inspector.property_edited.is_connected(_on_inspector_property_edited):
		inspector.property_edited.connect(_on_inspector_property_edited)


## A property was edited in the inspector. Re-bake only when THIS brush is the one being edited (the
## signal is global; get_edited_object() disambiguates). Spline edits go through curve.changed instead.
func _on_inspector_property_edited(_property: StringName) -> void:
	if not is_inside_tree():
		return
	var inspector := EditorInterface.get_inspector()
	if inspector and inspector.get_edited_object() == self:
		# A property that reaches past this brush's own paint (`terrain`, the layer binding) schedules its
		# own full bake or rebind from its setter; the full flag wins over the rect path at the tick.
		_schedule_shape_refresh()


## ---- Inspector: the tool-layer dropdown (bind by owner_id, display live name) ----

func _get_property_list() -> Array[Dictionary]:
	var props: Array[Dictionary] = []
	# The real binding: persisted, hidden from the inspector (shown via `tool_layer`).
	#
	# Skipped whole for a brush that paints nothing. Not merely hidden: an unlisted STORAGE property is
	# one a scene cannot carry, so a Pasture3DSpline can never save an owner string that nothing reads and
	# that a later change to `_paints()` would silently act on.
	if _paints():
		props.append({"name": "_layer_owner", "type": TYPE_STRING, "usage": PROPERTY_USAGE_STORAGE})
		props.append({"name": "Layer", "type": TYPE_NIL, "usage": PROPERTY_USAGE_GROUP,
				"hint_string": ""})
		var cur := _layer_display_name()
		# A Layer brush member offers only its own layer: moving it elsewhere is refused (§5), so any other
		# entry would offer nothing but an error.
		var names := PackedStringArray([cur]) if _hosted_by() != null else _brush_layer_names()
		if not names.has(cur):
			names.append(cur)
		props.append({
			"name": "tool_layer",
			"type": TYPE_STRING,
			"hint": PROPERTY_HINT_ENUM,
			"hint_string": ",".join(names),
			"usage": PROPERTY_USAGE_EDITOR,
		})
	# The modifier stack (PASTURE3D_BRUSH_EROSION_SPEC.md §6), on the hosts whose rasteriser runs it.
	# Declared here rather than as an @export for the reason in the comment above: a dynamic property lands
	# AFTER the script's own exports, which is where a pipeline belongs — below the shape properties it
	# consumes, not above them.
	if _supports_modifiers():
		props.append({"name": "Modifiers", "type": TYPE_NIL, "usage": PROPERTY_USAGE_GROUP,
				"hint_string": ""})
		# A stack-wide setting, so it sits at the top of the group, above the ordered list it applies to.
		# Declared here rather than as an @export for the same reason `modifiers` is (see its note): only a
		# host that actually runs the stack should show it.
		props.append({
			"name": "modifier_margin",
			"type": TYPE_FLOAT,
			"hint": PROPERTY_HINT_RANGE,
			"hint_string": "0,200,0.5,or_greater,suffix:m",
			"usage": PROPERTY_USAGE_DEFAULT,
		})
		props.append({
			"name": "live_preview_resolution",
			"type": TYPE_INT,
			"hint": PROPERTY_HINT_ENUM,
			"hint_string": "Full,Half,Quarter",
			"usage": PROPERTY_USAGE_DEFAULT,
		})
		props.append({"name": "_preview_coarse_baked", "type": TYPE_BOOL, "usage": PROPERTY_USAGE_STORAGE})
		props.append({
			"name": "bake_scale",
			"type": TYPE_INT,
			"hint": PROPERTY_HINT_ENUM,
			"hint_string": _bake_scale_hint(),
			"usage": PROPERTY_USAGE_DEFAULT,
		})
		props.append({
			"name": "modifiers",
			"type": TYPE_ARRAY,
			"hint": PROPERTY_HINT_TYPE_STRING,
			"hint_string": "%d/%d:Pasture3DNode" % [TYPE_OBJECT, PROPERTY_HINT_RESOURCE_TYPE],
			"usage": PROPERTY_USAGE_DEFAULT,
		})
	# §18.6: the mask overlay and the selector it shows. Both are declared HERE rather than as plain
	# @export on the subclasses so they sit together under one group — a dynamic property appended by
	# `_get_property_list` always lands after the script's own exports, so a toggle declared beside
	# `relief` and a dropdown declared here would end up in different sections of the inspector, which is
	# exactly where the first build put them.
	#
	# Only offered when this brush has a relief material. `Pasture3DSim` has none, and its own mask stacks
	# multiply into one field that IS what the bake applies, so there is nothing to choose there — its
	# `mask_preview` stays a plain export and this block never runs for it.
	var relief = _preview_relief_material()
	if relief != null:
		props.append({"name": "Mask Preview", "type": TYPE_NIL, "usage": PROPERTY_USAGE_GROUP,
				"hint_string": "mask_preview"})
		props.append({"name": "mask_preview", "type": TYPE_BOOL, "usage": PROPERTY_USAGE_EDITOR})
		var labels := PackedStringArray()
		for e in _preview_selector_sources(relief):
			labels.append(String(e[0]).replace(",", " ").replace(":", " "))
		props.append({
			"name": "mask_preview_source",
			"type": TYPE_INT,
			"hint": PROPERTY_HINT_ENUM,
			"hint_string": ",".join(labels),
			"usage": PROPERTY_USAGE_EDITOR,
		})
	# The Brush Stats readout (see `_brush_stats`). Last in the list, because it describes the settings
	# above it. The group's hint_string is the `stats_` prefix, which Godot strips off the displayed names.
	props.append({"name": "Brush Stats", "type": TYPE_NIL, "usage": PROPERTY_USAGE_GROUP,
			"hint_string": STATS_PREFIX})
	var stats_closed := _is_closed()
	_stats_listed_closed = stats_closed
	var stat_names := [
		"stats_splines",
		"stats_perimeter" if stats_closed else "stats_length",
		"stats_footprint",
		"stats_area" if stats_closed else "stats_corridor_area",
		"stats_elevation",
		"stats_mean_slope",
		"stats_cells",
	]
	for stat_name in stat_names:
		props.append({
			"name": stat_name,
			"type": TYPE_STRING,
			"usage": PROPERTY_USAGE_EDITOR | PROPERTY_USAGE_READ_ONLY,
		})
	return props


func _get(property: StringName) -> Variant:
	if property == &"tool_layer":
		return _layer_display_name()
	if property == &"mask_preview_source":
		return _mask_preview_layer + 1
	if property == &"mask_preview" and _preview_relief_material() != null:
		return _mask_preview_on
	var stat = _get_stat(property)
	if stat != null:
		return stat
	return null


func _set(property: StringName, value: Variant) -> bool:
	if property == &"tool_layer":
		_assign_layer_by_name(str(value))
		return true
	if property == &"mask_preview_source":
		_mask_preview_layer = int(value) - 1
		_update_mask_preview()
		update_configuration_warnings()
		return true
	if property == &"mask_preview" and _preview_relief_material() != null:
		_mask_preview_on = bool(value)
		_update_mask_preview()
		update_configuration_warnings()
		return true
	return false


## Point this tool at the brush layer whose live name is `display_name` (or a new owner for that name).
func _assign_layer_by_name(display_name: String) -> void:
	var owner := _owner_for_layer_name(display_name)
	if owner == "":
		owner = BRUSH_OWNER_PREFIX + str(name)
	_set_layer_owner(owner)


## Create a new tool layer named after this node and assign this node to it (de-duplicated so it is
## always a fresh layer rather than silently joining an existing same-named one).
func add_new_layer() -> void:
	_set_layer_owner(BRUSH_OWNER_PREFIX + _unique_brush_layer_name(name))


## ---- Layer brush membership (PASTURE3D_LAYER_BRUSH_SPEC.md §4, §5) ----
##
## Pasture3DLayerBrush EXTENDS this script, so it is found by duck typing on `layer_owner_id` rather than by
## `is Pasture3DLayerBrush`: a base class naming its own subclass is a cyclic reference.

## Nearest Layer brush ancestor, whether or not this brush may join it.
func _layer_brush_host() -> Node:
	var n := get_parent()
	while n != null:
		if n.has_method(&"layer_owner_id"):
			return n
		n = n.get_parent()
	return null


## The Layer brush this node belongs to, or null. A pure function of the tree (§4.1).
func _hosted_by() -> Node:
	if _layer_brush_refusal_reason() != "":
		return null
	var host := _layer_brush_host()
	if host != null and layer_type_membership_enabled and _layer_type_mismatch(host) != "":
		return null
	return host


## Gate control (LayerBrushTypeGate): off, a Layer brush hosts brushes of any map type.
static var layer_type_membership_enabled := true


## Why this brush cannot join a Layer brush, or "" when it can. Overridden by Pasture3DRoadBrush (D13).
## The map-type rule depends on the host, so it is `_layer_type_mismatch`, not here.
func _layer_brush_refusal_reason() -> String:
	if not _paints():
		return "It paints nothing."
	return ""


const _MAP_TYPE_NAMES: PackedStringArray = ["height", "control", "color"]


## "" when this brush paints the map type `p_host`'s rows hold, else why not. A Layer brush hosts brushes of
## its own Layer Type only: a Height Layer the height brushes, a Control Layer the Splats, a Color Layer the
## Color brushes.
func _layer_type_mismatch(p_host: Node) -> String:
	var want: int = p_host.layer_map_type() if p_host.has_method(&"layer_map_type") else PASTURE_3D_MAPTYPE_HEIGHT
	var mt := _map_type()
	if mt == want:
		return ""
	return "Layer brush '%s' is a %s layer and this brush paints %s." % [p_host.name,
			_MAP_TYPE_NAMES[clampi(want, 0, 2)], _MAP_TYPE_NAMES[clampi(mt, 0, 2)]]


func _layer_brush_membership_warnings() -> PackedStringArray:
	var out := PackedStringArray()
	if not _paints():
		return out
	var host := _layer_brush_host()
	var reason := _layer_brush_refusal_reason()
	if host != null and reason == "":
		reason = _layer_type_mismatch(host)
	if host != null and reason != "":
		out.append("Not a member of Layer brush '%s': %s This brush keeps its own layer." % [host.name, reason])
	if _last_layer_refusal != "":
		out.append("Refused: %s" % _last_layer_refusal)
	return out


## Bring `_layer_owner` in line with the tree. A member takes its host's layer; a brush that has left every
## Layer brush gets a fresh free layer of its own. Neither is a violation — moving a node is how membership is
## meant to change — so both run as a membership transition, which §5's refusal lets through.
func _sync_layer_host(p_on_load: bool = false) -> void:
	if not _paints() or not is_inside_tree():
		return
	var host := _hosted_by()
	var want := ""
	if host != null:
		if is_instance_valid(host.terrain) and terrain != host.terrain:
			terrain = host.terrain
		want = host.layer_owner_id()
	elif _layer_owner.begins_with(LAYER_BRUSH_OWNER_PREFIX):
		want = BRUSH_OWNER_PREFIX + _unique_brush_layer_name(name)
	if want == "" or want == _layer_owner:
		return
	if p_on_load:
		push_warning("Pasture3D brush '%s': its stored layer disagreed with its place in the tree; rebound it to '%s'."
				% [name, _owner_display_name(want)])
	_membership_transition = true
	_set_layer_owner(want)
	_membership_transition = false
	# Joining, never loading: a loaded member's stored owner already matches and returned above (LB-G). Not
	# gated on `p_on_load`, which a brush newly added under a Layer also arrives with, from its own `_ready`.
	if host != null and _layer_owner == want:
		host._on_member_joined(self)


## §5. False, with a push_error naming both nodes, when `p_owner` would break Layer brush membership: a member
## leaving its host's layer, or a non-member entering a Layer brush's layer.
func _layer_owner_allowed(p_owner: String) -> bool:
	var host := _hosted_by()
	var layer_node: Node = null
	var msg := ""
	if host != null and p_owner != host.layer_owner_id():
		layer_node = host
		msg = ("'%s' is a member of Layer brush '%s' and cannot be moved to layer '%s'. Move the node out of the Layer brush first."
				% [_node_label(self), _node_label(host), _owner_display_name(p_owner)])
	elif host == null and p_owner.begins_with(LAYER_BRUSH_OWNER_PREFIX):
		layer_node = _layer_brush_for_owner(p_owner)
		msg = ("'%s' cannot be assigned to layer '%s': it belongs to Layer brush '%s'. Make this brush a child of that node instead."
				% [_node_label(self), _owner_display_name(p_owner), _node_label(layer_node)])
	else:
		return true
	push_error("Pasture3D: " + msg)
	_last_layer_refusal = msg
	if layer_node != null and layer_node.has_method(&"_note_violation"):
		layer_node._note_violation(self, p_owner, msg)
	# The inspector's enum already shows the rejected value, and a dynamic hint does not repaint without this
	# (`property-hints-need-notifying`).
	notify_property_list_changed()
	update_configuration_warnings()
	return false


func _node_label(p_node: Node) -> String:
	if p_node == null:
		return "(missing)"
	return str(p_node.get_path()) if p_node.is_inside_tree() else str(p_node.name)


## The Layer brush whose pair `p_owner` names (main or `#…` row), or null.
func _layer_brush_for_owner(p_owner: String) -> Node:
	if not is_inside_tree():
		return null
	var main := p_owner.get_slice("#", 0)
	for n in get_tree().get_nodes_in_group(BRUSH_GROUP):
		if is_instance_valid(n) and n.has_method(&"layer_owner_id") and n.layer_owner_id() == main:
			return n
	return null


## A human name for any owner: the live row name when the row exists, else what the owner points at.
func _owner_display_name(p_owner: String) -> String:
	var l := _resolve_layer_for(p_owner)
	if l != null:
		return l.get_layer_name()
	if p_owner.begins_with(LAYER_BRUSH_OWNER_PREFIX):
		var lb := _layer_brush_for_owner(p_owner)
		return str(lb.name) if lb != null else "(missing Layer brush)"
	return p_owner.trim_prefix(BRUSH_OWNER_PREFIX)


## Re-bind to a different tool layer: lift our contribution off the old layer, then bake into the new.
func _set_layer_owner(owner: String) -> void:
	if owner == _layer_owner:
		return
	if not _membership_transition and not _layer_owner_allowed(owner):
		return
	_last_layer_refusal = ""
	var old := _layer_owner
	_layer_owner = owner
	notify_property_list_changed()
	update_configuration_warnings()
	_update_label_text() # nameplate shows the layer name → keep it current on a re-bind
	if Engine.is_editor_hint() and is_inside_tree() and is_configured():
		_rebind(old)


func _rebind(old_owner: String) -> void:
	# Clear our footprint off the OLD layer (we're no longer one of its tools) and repaint whoever is
	# left on it, then bake into the new layer.
	if old_owner != "":
		_refresh_owner(old_owner, false, _own_footprints())
	_last_paint_aabb.clear()
	refresh()


## ---- Refresh scheduling (debounced; defers while a handle is being dragged) ----

## True when auto-refresh may queue work: not mid-programmatic-edit, enabled, in the editor and tree.
## Set by `_can_auto_refresh` when the footprint reaches an unloaded region (the "needs bake" flag).
var _blocked_by_unloaded: bool = false

## Set when an auto-refresh was skipped because this brush's layer is hidden; the dock rebakes on show.
var _hidden_pending: bool = false


## True when this brush's own layer exists and is switched off in the Layers dock.
func _layer_hidden() -> bool:
	var layer := _resolve_layer_for(_layer_owner)
	return layer != null and not layer.is_visible()


func _can_auto_refresh() -> bool:
	if _suspend_auto or _snap_in_progress or not auto_refresh or not Engine.is_editor_hint() or not is_inside_tree():
		return false
	# §F live editing: a brush reaching an unloaded region never runs live (a partial solve would be a
	# different result that seams at the unloaded edge); it waits for a scoped bake instead.
	var blocked := reaches_unloaded_region()
	if blocked != _blocked_by_unloaded:
		_blocked_by_unloaded = blocked
		update_configuration_warnings()
	return not blocked


## The live-editing rule: true when a footprint box touches a region that exists (is indexed) but is not
## loaded. Such a brush waits for a scoped bake (connectors/pasture3d_scoped_bake.gd).
func reaches_unloaded_region() -> bool:
	if not is_instance_valid(terrain) or terrain.data == null:
		return false
	var data = terrain.data
	var index = data.get_region_index()
	if index == null:
		return false
	var size := float(terrain.get_region_size()) * float(terrain.get_vertex_spacing())
	for box: AABB in _own_footprints():
		for r: Vector2i in footprint_regions(box, size):
			if index.has_entry(r) and not data.is_region_loaded(r):
				return true
	return false


## Regions a world box touches, for a region `p_size` metres on a side. The far edge is exclusive: a box
## ending exactly on a region border does not reach the next region.
static func footprint_regions(p_box: AABB, p_size: float) -> Array:
	var out: Array = []
	var x0 := int(floor(p_box.position.x / p_size))
	var z0 := int(floor(p_box.position.z / p_size))
	var x1 := int(ceil(p_box.end.x / p_size)) - 1
	var z1 := int(ceil(p_box.end.z / p_size)) - 1
	for z in range(z0, maxi(z0, z1) + 1):
		for x in range(x0, maxi(x0, x1) + 1):
			out.append(Vector2i(x, z))
	return out


## Whole-layer refresh scheduler — for param / transform / structural changes (anything that isn't a
## single spline's curve edit). Marks the queued bake as needing a full repaint.
func _schedule_refresh() -> void:
	if not _can_auto_refresh():
		return
	_full_dirty = true
	# Traced HERE and not in `_arm_refresh_timer`, even though all three schedulers funnel through it:
	# the timer arms at most once per REFRESH_DELAY, so a brush woken five times in that window would
	# record one cause and hide four. Which scheduler ran is also only known at this level.
	_arm_gen += 1
	Pasture3DBakeTrace.arm(self, "full")
	_arm_refresh_timer()


## Shape scheduler — a property of THIS brush changed (slope angle, falloff, blend, ...), no curve moved. What
## the brush paints can only change inside what it painted before ∪ what it paints now, so take the rect
## path over every spline's whole footprint instead of `_schedule_refresh`'s whole layer: a trace showed a
## slope-angle edit repainting all 9 tools on a Layer (2.05 s) for one Mound's footprint (0.80 s rect).
## Arms like a modifier edit: no point moved, so `_stack_dirty` stops the rect path's "nothing changed" skip.
func _schedule_shape_refresh() -> void:
	if not _can_auto_refresh():
		return
	for s in _get_splines():
		_dirty_splines[s.get_instance_id()] = true
	_stack_dirty = true
	_arm_gen += 1
	Pasture3DBakeTrace.arm(self, "shape")
	_arm_refresh_timer()


## Member-join scheduler — this brush has just entered a Layer brush (a duplicate, a paste, a drag in). Only
## its own footprint is new on the layer; the Layer used to full-bake itself and every member for it (trace
## 2026-10-30: 16.6 s per Ctrl+D). Deferred by the caller past `_ready`, whose `_seed_cache` gives the rect
## path a previous footprint to union with.
func _schedule_join_refresh() -> void:
	if not is_inside_tree() or not _paints():
		return
	_schedule_shape_refresh()


## Node-transform scheduler — the whole brush moved/rotated/scaled. Every child spline shifts together,
## so only this node's old∪new footprint is affected: take the dirty-rect path (clip to that box, repaint
## just the overlapping layer-mates) instead of redrawing the entire layer (the many-brushes-on-one-layer
## slowdown). The points didn't move in local space, so flag a full re-snap of this node's points.
func _schedule_transform_refresh() -> void:
	if not _can_auto_refresh() or not _ready_done:
		return
	# A tab switch re-attaches the scene and re-notifies TRANSFORM_CHANGED with an IDENTICAL transform
	# (the terrain also resets its own transform to identity on enter, propagating to children). That is
	# not a real move — re-baking here is a scene-tab-switch freeze. Skip it.
	if global_transform.is_equal_approx(_last_baked_xform):
		return
	for s in _get_splines():
		_dirty_splines[s.get_instance_id()] = true
	_moved_node = true
	_arm_gen += 1
	Pasture3DBakeTrace.arm(self, "transform")
	_arm_refresh_timer()


## Per-spline scheduler — a single child curve changed, so only its footprint needs reworking. Records
## which spline moved; the bake takes the dirty-rect path unless a full refresh was also queued.
func _schedule_spline_refresh(path: Path3D) -> void:
	if not _can_auto_refresh():
		return
	if is_instance_valid(path):
		_dirty_splines[path.get_instance_id()] = true
	_arm_gen += 1
	Pasture3DBakeTrace.arm(self, "spline")
	_arm_refresh_timer()


## Area scheduler — something this brush paints depends on changed inside `p_box`, but no curve moved: a
## road's junction pins, or the part of its alignment a clipped bake found had moved outside its own clip.
## Takes the dirty-rect path over the box, where `_schedule_refresh` would repaint the whole layer — a trace
## showed every junction rebake costing 1.4-2.8 s that way, for a change a few hundred metres across.
func _schedule_box_refresh(p_box: AABB) -> void:
	if not _can_auto_refresh() or (p_box.size.x <= 0.0 and p_box.size.z <= 0.0):
		return
	_dirty_boxes.append(p_box)
	_arm_gen += 1
	Pasture3DBakeTrace.arm(self, "box")
	_arm_refresh_timer()


func _arm_refresh_timer() -> void:
	# Every edit scheduler funnels through here, so this is "the next edit" that ends a Bake's full-res
	# hold and puts a Live Preview Resolution back into effect.
	_preview_full_res = false
	if is_instance_valid(_timer):
		return
	# Never arm a timer while detached (scene load / tree churn): the timer would fire and bake a node
	# that isn't in the tree, spamming node_3d.cpp:649 transform errors and re-baking pointlessly. Also
	# avoids calling the node's get_tree() when detached (which spams node.h:559). is_inside_tree() is
	# the cheap, non-erroring check; the next real edit re-arms once we're settled back in the tree.
	if not is_inside_tree():
		return
	_timer = get_tree().create_timer(REFRESH_DELAY)
	_timer.timeout.connect(_on_refresh_timer)


## Drop a pending refresh. `_arm_refresh_timer` refuses to arm while detached, but nothing cancelled a
## timer that was ALREADY armed when the node left the tree — and a SceneTreeTimer holds its connection
## regardless of what happens to the node. The tick then reached `_on_refresh_timer` on a detached node,
## whose `_tools_on_owner` group scan is wrapped in `if is_inside_tree()` and so returned only `[self]`:
## `clear_layer_in_area` wiped the recorded box and NO layer-mate was repainted, punching a permanent
## hole in a neighbouring brush sharing that layer. Deleting a brush within REFRESH_DELAY of editing a
## spline was enough. The dirty state is deliberately left standing: re-entering the tree re-arms.
func _cancel_refresh_timer() -> void:
	if is_instance_valid(_timer):
		if _timer.timeout.is_connected(_on_refresh_timer):
			_timer.timeout.disconnect(_on_refresh_timer)
	_timer = null


func _on_refresh_timer() -> void:
	_timer = null
	if Input.is_mouse_button_pressed(MOUSE_BUTTON_LEFT):
		# Still dragging — repaint once on release rather than every frame (keep accumulated dirty state).
		_arm_refresh_timer()
		return
	# §14. A deferred solve is in flight and the main thread is yielding frames — which is exactly when a
	# timer gets to fire. Baking now would find no cache and solve SYNCHRONOUSLY, putting back the freeze
	# the driver exists to remove, on top of a bake the driver is about to redo anyway. Keep the dirty
	# state and come back after it lands.
	if _erosion_running:
		# Newest edit wins, when nothing but Live solves would be lost: cancel, and the re-armed tick
		# bakes this edit once the run has wound down.
		if _should_supersede():
			_superseded = true
			_cancel = true
		_arm_refresh_timer()
		return
	# EVERY guard first, and only then the snapshot. `is_inside_tree()` is the one the bake actually
	# depends on and the one that was missing: `is_configured()` is only `is_instance_valid(terrain) and
	# terrain.data != null`, which a detached node passes. And the snapshot used to sit ABOVE these
	# returns, so a tick the guards rejected had already discarded the queued dirty state — the edit that
	# armed the timer was forgotten rather than deferred. Nothing may clear dirty state on a path that
	# does not bake.
	if not Engine.is_editor_hint() or not is_inside_tree() or not is_configured():
		return
	# A hidden layer composites nothing, so baking it is wasted work while the user reshapes a brush with its
	# layer switched off. The dirty state stands, and the Layers dock rebakes the layer when it is shown again.
	if _paints() and _layer_hidden():
		_hidden_pending = true
		return
	# Snapshot + clear the queued dirty state so a refresh that re-enters scheduling is coherent.
	var full := _full_dirty
	var splines := _dirty_splines
	var moved_node := _moved_node
	var boxes := _dirty_boxes
	var stack_changed := _stack_dirty
	_full_dirty = false
	_dirty_splines = {}
	_moved_node = false
	_dirty_boxes = []
	_stack_dirty = false
	# The non-painting branch sits AFTER the snapshot deliberately: a brush that returned before the
	# clear above would carry a permanently-set dirty flag and re-arm the timer forever.
	if not _paints():
		_refresh_consumers()
		_last_baked_xform = global_transform
		if is_inside_tree():
			update_gizmos()
		return
	var bake: Callable = (_refresh_owner.bind(_layer_owner, false, []) if full or (splines.is_empty() and boxes.is_empty())
			else _refresh_owner_rect.bind(_layer_owner, splines, moved_node, boxes, stack_changed))
	# §14. Both bake paths go through the same driver, because either can be the one that has no cache
	# yet: dragging a spline on a freshly created Mound reaches the dirty-rect path first.
	var run_host := _layer_run_host()
	if run_host != null:
		await run_host.bake_layer_run(false, self, bake)
	elif _wants_deferred_bake():
		await _bake_deferred(bake, _layer_owner, false)
	else:
		bake.call()
	# Record the transform this bake reflects, so a later no-op TRANSFORM_CHANGED (tab switch) is skipped.
	_last_baked_xform = global_transform


## ---- The paint cycle (layer-granular: repaint every tool bound to the layer) ----

## The Refresh button. Records an undoable action so Ctrl+Z reverts the bake — needed for the
## auto_refresh-off / manual-bake workflow (and harmless when auto_refresh is on). Auto-refresh and
## property-driven repaints DON'T record their own action: their undoable cause (the spline gizmo edit
## or the inspector property change) re-triggers auto-refresh on undo, so the terrain follows.
func _refresh_button() -> void:
	refresh(true)


func refresh(record_undo: bool = false) -> void:
	if not Engine.is_editor_hint() or not is_configured():
		return
	# A brush that paints nothing has nothing of its own to bake. What its edit changed is an INPUT to
	# somebody else's graph, so the refresh walks outward instead of inward.
	if not _paints():
		_refresh_consumers()
		return
	# Before the bake, so the grid this bake builds is the grown one and not the clipped one. The curve
	# edits it makes are handed to `_refresh_owner` through `_pending_fit_undo` rather than committing
	# their own action: a grow that undid separately from the bake it caused would leave the loop and the
	# terrain disagreeing about where the rim is, which is a state neither of them can be blamed for.
	if auto_fit_loop and not _fitting:
		_fitting = true
		auto_fit_loop_now(true)
		_fitting = false
	var run_host := _layer_run_host()
	if run_host != null:
		await run_host.bake_layer_run(record_undo, self)
		return
	if _wants_deferred_bake():
		await _bake_deferred(_refresh_owner.bind(_layer_owner, false, []), _layer_owner, record_undo)
		return
	_refresh_owner(_layer_owner, record_undo, [])


## Force every child spline to repaint and re-evaluate modifiers immediately.
##
## `p_own_footprint` bakes only this brush: a rect bake over its footprint, in which the layer-mates it overlaps
## repaint from their own caches. The full layer bake repainted (and, with a shared modifier's cache dropped,
## re-solved) every tool on the layer, so a Bake to Brush on one Plow baked every Plow using the graph.
func force_bake_modifiers(p_own_footprint: bool = false) -> void:
	if not Engine.is_editor_hint() or not is_configured():
		return
	for s in _get_splines():
		if is_instance_valid(s):
			_dirty_splines[s.get_instance_id()] = true
	_stamp_cache.clear()
	# An explicit Bake is always full resolution, and stays so until the next edit.
	_preview_full_res = true
	if p_own_footprint and _paints():
		bake_own_footprint()
		return
	refresh(false)


## Rect-bake this brush's whole footprint now, driven as the refresh tick drives a rect bake. Every spline is
## armed with the stack flag, so the rect path neither skips ("nothing moved") nor narrows to moved spans.
func bake_own_footprint() -> void:
	var ids := {}
	for s in _get_splines():
		if is_instance_valid(s):
			ids[s.get_instance_id()] = true
	_dirty_splines = {}
	var bake := _refresh_owner_rect.bind(_layer_owner, ids, false, [], true)
	var run_host := _layer_run_host()
	if run_host != null:
		await run_host.bake_layer_run(false, self, bake)
	elif _wants_deferred_bake():
		await _bake_deferred(bake, _layer_owner, false)
	else:
		bake.call()
	_last_baked_xform = global_transform


## Refresh a whole tool layer: clear every bound tool's footprints (+ any extras), repaint every bound
## tool's splines, then one GPU push. Sharing means editing one tool must repaint its layer-mates so an
## overlapping mate isn't left wiped (the road-connector partial-refresh hazard); with the O(cells)
## rasteriser each bake is cheap. `extra_clears` lets a rebind also drop a departing tool's footprint.
##
## `p_only` restricts the bake to those of the layer's tools, in the order the full bake paints them: the
## scoped bake's chunks (PASTURE3D_BAKE_MEMORY_SPEC.md M5). It is only correct for a set no other tool on the
## layer overlaps, because clearing the set's footprints erases whatever else painted there.
func _refresh_owner(owner: String, record_undo: bool, extra_clears: Array, p_only: Array = []) -> void:
	if not is_configured():
		return
	# Also reached by the detach and rebind paths, not only by refresh(). A brush that paints nothing owns
	# no layer, so there is nothing to clear and nothing to repaint — and `_ensure_layer_for` below would
	# otherwise CREATE a layer for it as a side effect of asking which one it has.
	if not _paints():
		return
	var sibs := _tools_on_owner(owner)
	if not p_only.is_empty():
		sibs = sibs.filter(func(s) -> bool: return p_only.has(s))
	var sib_gens := _arm_gens(sibs)
	var _trace_tok := Pasture3DBakeTrace.bake_begin(self, "full")
	var layer_id := _ensure_layer_for(owner, owner == _layer_owner)
	var can_undo := record_undo and is_configured() and layer_id >= 0
	var ur: EditorUndoRedoManager = _editor_undo() if can_undo else null
	var before: Dictionary = _snapshot_owner(owner) if (ur != null) else {}

	# Targeted GPU push (only the regions this bake touches) for the common refresh/placement/edit paths —
	# this is what removed the multi-second freeze when placing a brush. The DETACH/rebind paths (undo,
	# terrain-change, predelete) pass a non-empty extra_clears: those repaint the WHOLE layer's worth of
	# tools and rely on the all-regions rebuild to refresh every region's GPU slice — the targeted per-region
	# push left distant tools visually stale ("cut off") on undo, so they keep the original full push.
	var targeted_push := layer_id >= 0 and extra_clears.is_empty()
	if layer_id >= 0:
		if targeted_push:
			# Clean edited-flag slate so the targeted push uploads EXACTLY the regions this bake touches
			# (the clear/paint/composite below re-flag them via composite_region). Mirrors the dirty-rect path.
			_clear_region_edited_flags()
		# Layer brush stage 1 (§6.1): the base row beneath this layer, before any member clears or snaps, so every
		# "below" read in stage 2 sees it. After the edited-flag reset, so the targeted push carries its regions.
		var lb_host := _layer_brush_for_owner(owner) if owner.begins_with(LAYER_BRUSH_OWNER_PREFIX) else null
		if lb_host != null:
			lb_host.bake_base()
			# A full bake repaints every member, so nothing the base moved is left to clip to — except inside a
			# driver run, whose later passes (rect or full) still need it.
			if not _erosion_running:
				lb_host.clear_base_change()
		var blend := _layer_blend_for(layer_id)
		# Union of everything this bake will write, so the deferred composite below covers all of it.
		var painted_box := AABB()
		var aff_layers := _clearable_layers_for_owner(owner)
		for box: AABB in extra_clears:
			if box.size != Vector3.ZERO:
				for lyr_idx in aff_layers:
					terrain.data.clear_layer_in_area(lyr_idx, box, false)
				painted_box = box if painted_box.size == Vector3.ZERO else painted_box.merge(box)
		for s in sibs:
			for box: AABB in s._own_footprints():
				if box.size != Vector3.ZERO:
					for lyr_idx in aff_layers:
						terrain.data.clear_layer_in_area(lyr_idx, box, false)
					painted_box = box if painted_box.size == Vector3.ZERO else painted_box.merge(box)
			s._last_paint_aabb.clear()
		if painted_box.size != Vector3.ZERO:
			terrain.data.composite_area(painted_box, false)
		# (B) Snap AFTER the clear: with this tool's influence removed and the region recomposited,
		# get_height reads the BASE the points should sit on — not the tool's own ridge — so points
		# can't climb their own contribution on each refresh. Snapping moves Y only, so the footprints
		# just cleared (XZ) stay valid, and unchanged points are skipped (idempotent).
		for s in sibs:
			s._layer_id = layer_id # set before snap reads the below-layer height
			if s.snap_to_surface:
				s._apply_surface_snap()
		# Defer the composite exactly as the dirty-rect path does. Without this the rasteriser takes its
		# per-cell write path and calls composite_region on a 1x1 rect FOR EVERY CELL
		# ([pasture_3d_brush_raster.cpp:362](src/pasture_3d_brush_raster.cpp:362)) — an Image allocation, a
		# get_data, a set_data and a blit_rect each time — which also disables the batched raw-tile apply.
		# That is O(cells) heap traffic and was the whole cost of a large bake: a 2 km pond spent 13.3 s
		# here, ~3.4 us per cell, against 34 ms for a 100 m one. See PASTURE3D_POND_LARGE_LAKE_SPEC.md §3.
		#
		# Safe because it makes the full refresh behave like the dirty-rect refresh, which has shipped this
		# way since Round 2: brushes read the ground BELOW their own layer (composite_height_below), which
		# does not depend on this layer being composited, and two tools on one layer are combined by
		# _stamp_write's same-layer blend rather than by reading each other back through get_height.
		for s in sibs:
			s._defer_composite = true
		var prev_cleared = _begin_sink_clear_scope(aff_layers)
		for s in sibs:
			s._paint_into(layer_id, blend)
		_end_sink_clear_scope(prev_cleared)
		for s in sibs:
			s._defer_composite = false
		if painted_box.size != Vector3.ZERO:
			terrain.data.composite_area(painted_box, false)
	else:
		# Fallback: no layers Tool API → destructive writes (no own-layer to clear). Snap against the
		# live surface as a best effort; the non-destructive path above is the supported one.
		for s in sibs:
			s._layer_id = layer_id # set before snap reads the below-layer height
			if s.snap_to_surface:
				s._apply_surface_snap()
		for s in sibs:
			s._paint_into(-1, _get_blend_mode())

	# Every curve this bake painted is now the one the terrain reflects. Only a rect bake used to record that, so
	# after a full bake the cache still held the curve from the last rect bake — which the moved-point diff then
	# compared against, and which `_refresh_owner_rect` reads as "nothing changed" when an edit (an undo, say)
	# puts the curve back to exactly that shape. RectBakeSplitGate [F].
	for s in sibs:
		for sp in s._get_splines():
			s._update_curve_cache(sp)

	# GPU push — targeted (edited-regions-only) for placement/edit, full all-regions for detach/rebind and
	# the destructive fallback (see targeted_push above).
	var stack = terrain.data.get_layer_stack() if (terrain and terrain.data and terrain.data.has_method("get_layer_stack")) else null
	if targeted_push:
		terrain.data.update_maps(_map_type(), false, false)
		if stack != null:
			if stack.has_overlay_of_type(PASTURE_3D_MAPTYPE_COLOR):
				terrain.data.update_maps(PASTURE_3D_MAPTYPE_COLOR, false, false)
			if stack.has_overlay_of_type(PASTURE_3D_MAPTYPE_CONTROL):
				terrain.data.update_maps(PASTURE_3D_MAPTYPE_CONTROL, false, false)
	else:
		terrain.data.update_maps(_map_type())
		if stack != null:
			if stack.has_overlay_of_type(PASTURE_3D_MAPTYPE_COLOR):
				terrain.data.update_maps(PASTURE_3D_MAPTYPE_COLOR)
			if stack.has_overlay_of_type(PASTURE_3D_MAPTYPE_CONTROL):
				terrain.data.update_maps(PASTURE_3D_MAPTYPE_CONTROL)
	update_gizmos() # re-float the origin marker onto the new surface height

	if ur != null:
		var after := _snapshot_owner(owner)
		ur.create_action("Pasture3D %s Bake" % _spline_basename())
		# The auto-fit's curve edits go in FIRST on the do side and are undone with the terrain on the
		# other, so one Ctrl+Z puts both back. See `auto_fit_loop_now`.
		for e in _pending_fit_undo:
			ur.add_do_method(self, "_restore_loop_points", e[0], e[2])
			ur.add_undo_method(self, "_restore_loop_points", e[0], e[1])
		ur.add_do_method(self, "_restore_owner", owner, after)
		ur.add_undo_method(self, "_restore_owner", owner, before)
		ur.commit_action(false)
	_pending_fit_undo.clear()

	# After the GPU push, so a listener that reads get_height() sees this bake and not the
	# previous one.
	_emit_baked(sibs)
	# §18.5: the preview is built from the surface below this layer, which this bake may have moved.
	for s in sibs:
		s._queue_mask_preview()
	_drop_covered_refreshes(sibs, sib_gens)
	# `sibs.size()` and not 1: the count is what makes a shared layer legible in the trace — one edit
	# repainting fourteen Contour brushes reads as fourteen here and as a single bake anywhere else.
	Pasture3DBakeTrace.bake_end(_trace_tok, sibs.size())


## True when a bake from here might have to BUILD something expensive rather than serve it — solve an
## erosion modifier, or grow a DLA's cluster — and so should go through the deferred driver instead of
## freezing the editor for the length of it.
##
## Deliberately optimistic: it does not try to predict whether the caches will hit, because the only
## honest way to know is to hash the surface (or the growth inputs), which means baking. Pass 1 answers
## it for real — a bake that finds everything already built produces no pending work and the driver
## returns after one pass.
## Opens a bake-wide cleared set for the channel sinks the coming repaint runs, seeded with the layers the
## bake has just cleared, and returns the previous set for the caller to restore. Every member of a Layer
## brush writes its colour into one shared row; a sink that cleared that row again over its own rect would
## erase the members painted before it in the same bake (Pasture3DGraphChannelSinks.bake_cleared). Layers the
## pre-clear skipped (a frozen graph's) are not seeded, so the first sink to name one still clears it once.
## Off (null) unless `sink_clear_scope_enabled`, which only a gate's control turns off.
static var sink_clear_scope_enabled := true
## Gate control: off, `_frozen_sink_owners` reads only this brush's graphs.
static var shared_row_writers_enabled := true
func _begin_sink_clear_scope(p_cleared_layers) -> Variant:
	var prev = Pasture3DGraphChannelSinks.bake_cleared
	if not sink_clear_scope_enabled:
		return prev
	var d := {}
	if prev is Dictionary:
		d = (prev as Dictionary).duplicate()
	for lyr in p_cleared_layers:
		d[int(lyr)] = true
	Pasture3DGraphChannelSinks.bake_cleared = d
	return prev


## Closes a scope opened by `_begin_sink_clear_scope`.
func _end_sink_clear_scope(p_prev) -> void:
	Pasture3DGraphChannelSinks.bake_cleared = p_prev

func _wants_deferred_bake() -> bool:
	if not (Engine.is_editor_hint() or force_deferred_erosion):
		return false
	if _erosion_running or _task_id != -1:
		return false
	if not is_inside_tree():
		return false # `_solve_on_worker` yields on the scene tree, and a detached node has none
	for s in _tools_on_owner(_layer_owner):
		if is_instance_valid(s) and s._stack_defers():
			return true
	return false


## True when this brush's own stack holds work the driver solves off the main thread.
func _stack_defers() -> bool:
	# Live as well as Frozen: a Live erosion solves on the worker too.
	for m in erosion_modifiers():
		if m.is_active():
			return true
	return _has_growing_relief() or _has_graph_modifier()


## `_wants_deferred_bake` without the editor gate: whether any tool on this owner has deferrable work.
func _stack_defers_on_owner() -> bool:
	if _erosion_running or not is_inside_tree():
		return false
	for s in _tools_on_owner(_layer_owner):
		if is_instance_valid(s) and s._stack_defers():
			return true
	return false


## The Layer brush that owns a deferred run of this member's bake (§9), or null to run it here.
func _layer_run_host() -> Node:
	if not _layer_owner.begins_with(LAYER_BRUSH_OWNER_PREFIX):
		return null
	var host := _layer_brush_for_owner(_layer_owner)
	return host if host != null and host._wants_deferred_bake() else null


## True when any relief modifier here carries a material with an expensive build in it (a DLA, at any
## depth in a stack). Asked before the bake, so it answers "could this need growing", not "does it now".
func _has_growing_relief() -> bool:
	if not _supports_modifiers():
		return false
	for m in modifiers:
		if m is Pasture3DNodeRelief and m.enabled and m.material != null and m.material.has_growth():
			return true
	return false


## True when any active modifier here is a Pasture3DNodeGraph that requires deferred solving.
func _has_graph_modifier() -> bool:
	if not _supports_modifiers():
		return false
	for m in modifiers:
		if m is Pasture3DNodeGraph and m.is_active():
			# Nothing to solve off the main thread: its step only records a surface.
			if m.is_sinks_only():
				continue
			if m.evaluation == Pasture3DNode.Evaluation.FROZEN and m.has_cache():
				continue
			return true
	return false


## Bake, solve off the main thread, bake again. `p_bake` is the ordinary synchronous bake with its
## arguments already bound, so the dirty-rect path and the whole-layer path share this driver and neither
## of them learns anything about threads.
##
## Records the undo action ITSELF, around all three passes: `_refresh_owner`'s own snapshot pair would
## take "before" from pass 3, which is the un-eroded terrain pass 1 left — so Ctrl+Z would restore the
## intermediate state rather than the one the user was looking at.
func _bake_deferred(p_bake: Callable, p_owner: String, p_record_undo: bool) -> void:
	var run := _begin_deferred_run()
	if run == 0:
		return
	# §3.5: the cancel is reset ONCE, here, at the top of the driver that owns it. It used to be cleared
	# at the top of each phase, so a Cancel pressed during the graph phase was erased by the erosion phase
	# and the multi-minute solve the user was abandoning ran to completion. A phase must never clear a
	# cancel it did not set.
	_cancel = false
	_superseded = false
	_run_supersedable = false # growth is never superseded; set per round below
	var can_undo := p_record_undo and is_configured()
	var before: Dictionary = _snapshot_owner(p_owner) if can_undo else {}

	# ---- Phase A: grow every outstanding relief field & collect graph solves
	var pending_erosion: Array = []
	var pending_graph: Array = []
	for _round in range(GROWTH_ROUNDS):
		_pending_erosion = []
		_pending_growth = []
		_pending_graph = []
		_erosion_defer = true
		_growth_defer = true
		_graph_defer = true
		# Spec §5: driver passes are expected repeats; marked so they cannot be mistaken for redundant bakes.
		Pasture3DBakeTrace.mark("%s: deferred driver pass 1 (round %d)" % [name, _round])
		_deferred_repass = _round > 0
		p_bake.call()
		_deferred_repass = false
		_erosion_defer = false
		_growth_defer = false
		_graph_defer = false
		pending_erosion = _pending_erosion
		pending_graph = _pending_graph
		_pending_erosion = []
		_pending_graph = []
		var grows := _dedup_growth(_pending_growth)
		_pending_growth = []
		if grows.is_empty():
			break
		if not await _grow_pending(grows):
			_end_deferred_run(run)
			_commit_deferred_undo(p_owner, before, can_undo)
			print("%s: growth cancelled — the brush is showing the mountain it already had." % name)
			return

	# ---- Phases B and C, then a bake; repeated while that bake asks Live steps for more (LIVE_ROUNDS).
	# Frozen steps only defer on pass 1, so every round after the first solves Live work alone.
	var ok := true
	for live_round in range(LIVE_ROUNDS):
		if pending_graph.is_empty() and pending_erosion.is_empty():
			break
		_run_supersedable = _all_live(pending_graph) and _all_live(pending_erosion)

		# ---- Phase B: solve pending graphs on worker thread
		if not pending_graph.is_empty():
			var ok_graph := await _solve_graph_pending(pending_graph)
			if not ok_graph:
				if _superseded:
					_end_superseded(run, p_owner, before, can_undo)
					return
				# §3.5. This used to fall through with no else and no return: nothing was stored, the erosion
				# phase reset the cancel and solved to completion, and the final bake then re-evaluated the
				# WHOLE graph on the main thread — the exact freeze Cancel was pressed to abandon, with
				# nothing said. Same shape as the growth phase above, and said out loud for the same reason.
				_end_deferred_run(run)
				_commit_deferred_undo(p_owner, before, can_undo)
				print("%s: graph evaluation cancelled — the brush is showing its un-graphed shape." % name)
				return
			for st: Dictionary in pending_graph:
				# The worker could only report what a FROZEN solver inside the graph served or solved; filing
				# it into the node is main-thread work, and this is the first main-thread moment after it.
				if st.has("node_freeze") and st["mod"].graph != null:
					st["mod"].graph.adopt_native_freeze(st["node_freeze"], get_instance_id())
				if st.has("zo"):
					_file_solved(st["mod"], st["extent"], {"key": st["key"], "grid": st["zo"], "z": st["z"],
							"host": st.get("host", 0)},
							bool(st.get("live", false)))
				st["mod"].adopt_sink_taps(st)

		# ---- Phase C: the erosion solve, against the surface phase A & B finished.
		if not pending_erosion.is_empty():
			ok = await _solve_erosion_pending(pending_erosion)
			if not ok and _superseded:
				_end_superseded(run, p_owner, before, can_undo)
				return
			if ok:
				for st: Dictionary in pending_erosion:
					_store_solved_erosion(st)

		# Pass 1 painted each graph's last answer, rebased onto the edited surface. When every solve came back
		# as exactly that, pass 2 would clear and repaint the same ground (trace 2026-10-25: Mound6, 0.95 s,
		# 0 of 2304 samples moved), so the run ends here.
		if ok and live_round == 0 and not repass_always and _solves_match_preview(pending_graph, pending_erosion):
			Pasture3DBakeTrace.mark("%s: deferred driver pass 2 skipped: %d graph solve(s) match what pass 1 painted" % [
					name, pending_graph.size()])
			repass_skips += 1
			pending_graph = []
			pending_erosion = []
			if p_owner.begins_with(LAYER_BRUSH_OWNER_PREFIX):
				var lb_host := _layer_brush_for_owner(p_owner)
				if lb_host != null:
					lb_host.clear_base_change() # pass 1 repainted it; held only for the pass now skipped
			break
		Pasture3DBakeTrace.mark("%s: deferred driver pass 2 (round %d)" % [name, live_round])
		_pending_erosion = []
		_pending_graph = []
		# Pass 1 already recorded the moved curve, so a rect bake repeated here would read "nothing changed"
		# and skip — leaving the section cleared and unsolved. A repass is never a double commit.
		_deferred_repass = true
		p_bake.call()
		_deferred_repass = false
		pending_erosion = _pending_erosion
		pending_graph = _pending_graph
		_pending_erosion = []
		_pending_graph = []
		if not ok:
			break
		if live_round == LIVE_ROUNDS - 1 and not (pending_graph.is_empty() and pending_erosion.is_empty()):
			push_warning(("%s: Live modifiers were still asking for solves after %d rounds, so the brush "
					+ "is showing part of the stack un-solved. Bake again, or freeze one of them.")
					% [name, LIVE_ROUNDS])
	_run_supersedable = false
	_end_deferred_run(run)
	_commit_deferred_undo(p_owner, before, can_undo)
	if not ok:
		# The layer holds the UN-ERODED shape now, which is what pass 1 painted. Said out loud rather
		# than left to be discovered: a cancelled solve that quietly looked like a finished one would be
		# the worst outcome of the whole feature.
		print("%s: erosion cancelled — the brush is showing its un-eroded shape. Bake again to solve."
				% name)


## An edit cancelled the run (newest edit wins). No final bake and no "cancelled" print: the re-armed
## refresh is about to bake the edit, and anything said here would describe a state that lasts a frame.
func _end_superseded(p_run: int, p_owner: String, p_before: Dictionary, p_can_undo: bool) -> void:
	Pasture3DBakeTrace.mark("%s: deferred driver superseded by a newer edit" % name)
	_end_deferred_run(p_run)
	_commit_deferred_undo(p_owner, p_before, p_can_undo)


## One action over the whole three-pass bake, or none when there was nothing undoable to record.
func _commit_deferred_undo(p_owner: String, p_before: Dictionary, p_can_undo: bool) -> void:
	if not p_can_undo:
		return
	var ur: EditorUndoRedoManager = _editor_undo()
	if ur == null:
		return
	var after := _snapshot_owner(p_owner)
	ur.create_action("Pasture3D %s Bake" % _spline_basename())
	ur.add_do_method(self, "_restore_owner", p_owner, after)
	ur.add_undo_method(self, "_restore_owner", p_owner, p_before)
	ur.commit_action(false)


## How many grow-then-bake rounds the driver's phase A will run before giving up on reaching a steady
## state. Two is enough for everything that exists — one to grow, one to discover nothing more is asked —
## and a seeded DLA under a second seeded DLA would want three. The cap is here so a material that never
## reported itself satisfied would produce a slow bake rather than an editor that never comes back.
const GROWTH_ROUNDS := 4


## One entry per MATERIAL. `collect_growth` is called once per bake grid, so a brush with four loops asks
## four times for the one mountain its material holds — and a grown field belongs to the material, not to
## the grid it was asked for on.
func _dedup_growth(p_requests: Array) -> Array:
	var seen := {}
	var out: Array = []
	for m in p_requests:
		if m == null or seen.has(m):
			continue
		seen[m] = true
		out.append(m)
	return out


## Grow every outstanding relief field on a worker, yielding frames here. Returns false when it was
## cancelled or the node stopped being a valid thing to write into.
func _grow_pending(p_mats: Array) -> bool:
	var states: Array = []
	for m in p_mats:
		states.append({"mat": m, "done": 0})
	print("%s: growing %d relief field(s) — the mountain appears when it lands…" % [name, states.size()])
	var t0 := Time.get_ticks_msec()
	_running = true
	var last_bucket := -1
	var ok: bool = await _solve_on_worker(states, "%s: growing relief" % name,
			func() -> void:
				# WHICH ONE and HOW LONG, on a five-second heartbeat. A percentage is not available and
				# would have to be invented: a DLA's growth is a particle walk with no iteration counter
				# to read, unlike the erosion solver, which bumps one from inside its own loop. A made-up
				# bar that jumps from 0 to 100 tells the user less than the truth does.
				var done := 0
				for st: Dictionary in states:
					done += int(st["done"])
				var secs := (Time.get_ticks_msec() - t0) / 1000
				if secs / 5 == last_bucket / 5:
					return
				last_bucket = secs
				print("%s: growing relief field %d of %d (%ds)" % [name, mini(done + 1, states.size()),
						states.size(), secs]),
			_grow_one)
	_running = false
	if not ok:
		return false
	# MAIN THREAD, and the only place a grown field is written back. Skips a state the worker never
	# reached, which cancellation above has already returned on — belt and braces against a partial run
	# being filed as a complete one.
	var grown := 0
	for st: Dictionary in states:
		if not st.has("field"):
			continue
		(st["mat"] as Pasture3DReliefMaterial).store_growth(st)
		grown += 1
	print("%s: grew %d relief field(s), %d ms." % [name, grown, Time.get_ticks_msec() - t0])
	return true


## Grow one material, in ONE call. RUNS ON A POOL THREAD: `grow_into` writes into the state dictionary
## and never into the material, so nothing here races a compile on the main thread.
func _grow_one(p_state: Dictionary) -> bool:
	if int(p_state["done"]) > 0:
		return true
	(p_state["mat"] as Pasture3DReliefMaterial).grow_into(p_state)
	p_state["done"] = 1
	return true


## Run every pending terrain graph solve on a worker, yielding frames here.
func _solve_graph_pending(p_pending: Array) -> bool:
	print("%s: evaluating terrain graph on %d grid(s)…" % [name, p_pending.size()])
	var t0 := Time.get_ticks_msec()
	_running = true
	var ok: bool = await _solve_on_worker(p_pending, "%s: evaluating graph" % name,
			Callable(), _graph_solve_one)
	_running = false
	if ok:
		print("%s: evaluated %d terrain graph grid(s), %d ms." % [name, p_pending.size(), Time.get_ticks_msec() - t0])
	return ok


## RUNS ON A WORKER THREAD. It may touch nothing but the state dictionary and the stateless native entry
## point — the same contract graph_editor.gd already works to: compile on the main thread, solve here.
##
## This used to call `Pasture3DTerrainGraph.evaluate()`, which MUTATES the shared graph resource on both
## of its routes — `store_cache`, `_global_access_tick += 1`, `node._last_access_tick`,
## `_evict_cache_if_needed()`. The driver exists precisely so the main thread keeps running, so with the
## Terrain Graph dock open on the same resource the user adding or deleting a node wrote `graph.nodes`
## from the main thread underneath this loop's read of it: concurrent refcount traffic on the same Array
## and Dictionary, which is an out-of-range index, a corrupted cache grid, or an editor crash. Reachable
## without the dock too, whenever a second brush bakes synchronously against a graph modifier that
## references the same resource.
##
## `graph_eval_grid` is a free function over a compiled program: it holds no reference to the resource
## and cannot write to it, which is what makes this thread-safe by construction rather than by timing.
func _graph_solve_one(p_state: Dictionary) -> bool:
	if int(p_state.get("done", 0)) > 0:
		return true
	var prog: Dictionary = p_state["prog"]
	if p_state.has("taps_prog"):
		# One pass for the height AND every field the channel sinks read (see make_pending's tap program).
		var tres: Dictionary = Pasture3DUtil.graph_eval_grid_taps(p_state["taps_prog"], p_state["gw"],
				p_state["gh"], p_state["rect"], p_state["z"], p_state["tap_slots"], p_state["tap_chans"])
		var fields: Array = tres.get("fields", [])
		var unserved: PackedInt32Array = tres.get("unserved", PackedInt32Array())
		if fields.size() == (p_state["tap_slots"] as PackedInt32Array).size() and not unserved.has(0):
			p_state["zo"] = fields[0]
			p_state["node_freeze"] = tres.get("frozen", [])
			var sf := {}
			var keys: Array = p_state["tap_keys"]
			for k in range(keys.size()):
				if not unserved.has(k + 1):
					sf[keys[k]] = fields[k + 1]
			p_state["sink_fields"] = sf
			p_state["done"] = 1
			return true
		# The tap program could not serve the output; solve the height alone, and the sinks tap for themselves.
	if Pasture3DTerrainGraph.program_has_freeze(prog):
		# A FROZEN solver inside: served or solved here, adopted by the driver on the main thread.
		var res: Dictionary = Pasture3DUtil.graph_eval_grid_frozen(prog, p_state["gw"], p_state["gh"],
				p_state["rect"], p_state["z"])
		p_state["zo"] = res.get("field", PackedFloat32Array())
		p_state["node_freeze"] = res.get("frozen", [])
	else:
		p_state["zo"] = Pasture3DUtil.graph_eval_grid(prog, p_state["gw"], p_state["gh"],
				p_state["rect"], p_state["z"])
	p_state["done"] = 1
	return true


## Drop every relief material's grown field, so the next bake grows it again. The relief counterpart to
## `clear_erosion_caches`, and what Bake All Brushes needs for the same reason: a DLA defaults to FROZEN,
## so a bake that did not clear first would serve the mountain it already had and the button would appear
## to do nothing. Returns how many were cleared.
func clear_relief_growth() -> int:
	var n := 0
	if not _supports_modifiers():
		return n
	for m in modifiers:
		if m is Pasture3DNodeRelief and m.material != null:
			n += m.material.clear_growth()
	return n


## Run every pending solve on a worker, yielding frames here. Returns false when it was cancelled or the
## node stopped being a valid thing to write into.
func _solve_erosion_pending(p_pending: Array) -> bool:
	var cells := 0
	var iters := 0
	for st: Dictionary in p_pending:
		cells += int(st["gw"]) * int(st["gh"])
		iters += int(st["iterations"])
	print("%s: solving erosion on %d grid(s), %d cells, %d iteration(s)…"
			% [name, p_pending.size(), cells, iters])
	var t0 := Time.get_ticks_msec()
	_running = true
	var last_pct := -1
	var ok: bool = await _solve_on_worker(p_pending, "%s: eroding" % name,
			func() -> void:
				# Two sources, because neither is enough alone: the finished states contribute whole
				# iteration counts, and the one in flight contributes a counter the SOLVER bumps from
				# inside its own loop. Clamped, because right after a grid finishes both briefly claim
				# the same iterations and a percentage that goes past 100 reads as a bug.
				var done := 0
				for st: Dictionary in p_pending:
					done += int(st["done"])
				var cur: Vector2i = terrain.data.erosion_progress()
				done = mini(done + cur.x, iters)
				var pct := int(100.0 * float(done) / float(maxi(iters, 1)))
				# Bucketed, not per frame. The Sim prints every frame it yields, which on a long solve
				# buries everything else in the Output panel; a line that repeats is a line nobody reads.
				if pct / 5 == last_pct / 5:
					return
				last_pct = pct
				print("%s: eroding %d%% (%d of %d iterations)" % [name, pct, done, iters]),
			_erosion_solve_one)
	_running = false
	if not ok:
		return false
	var failed := 0
	for st: Dictionary in p_pending:
		if bool(st["failed"]):
			failed += 1
	if failed > 0:
		push_warning(("%s: the erosion solver rejected %d of %d grid(s), so those were left un-eroded. "
			+ "Nothing was silently half-solved.") % [name, failed, p_pending.size()])
	print("%s: eroded %d grid(s), %d cells, %d ms." % [name, p_pending.size() - failed, cells,
			Time.get_ticks_msec() - t0])
	return true


## Solve one pending grid, in ONE call — see the driver's header for why it is not chunked.
##
## RUNS ON A POOL THREAD: it may touch nothing but its own state dictionary and
## `terrain.data.erode_heightfield`, which copies its arguments into std::vectors and copies the result
## back out. Returns true always, because one call is the whole solve; the shape is `_solve_on_worker`'s.
func _erosion_solve_one(p_state: Dictionary) -> bool:
	if bool(p_state["failed"]) or int(p_state["done"]) > 0:
		return true
	var params: Dictionary = (p_state["params"] as Dictionary).duplicate()
	params["gw"] = p_state["gw"]
	params["gh"] = p_state["gh"]
	var cell := float(p_state.get("cell", -1.0))
	params["cell_size"] = cell if cell > 0.0 else terrain.vertex_spacing
	params["time_step"] = 1.0
	params["iterations"] = p_state["iterations"]
	params["want_diagnostics"] = p_state["want_diagnostics"]
	var res: Dictionary = terrain.data.erode_heightfield(p_state["z"], params,
			params.get("erodability_lut", PackedFloat32Array()))
	if not bool(res.get("ok", false)):
		p_state["failed"] = true
		p_state["done"] = p_state["iterations"]
		return true
	p_state["z"] = res["z"]
	p_state["res"] = res
	p_state["done"] = p_state["iterations"]
	return true


## Put one finished solve into its modifier's frozen cache, in exactly the shape a cache HIT expects.
##
## The four channels are computed here rather than taken from the solver because two of them are not the
## solver's to give: erosion and deposition are the difference between the surface that went in and the
## one that came out, over the WHOLE solve rather than the last chunk. Same conversions
## `_publish_erosion_fields` makes — positive metres removed, positive metres gained — so a FLOW or
## EROSION band means the same thing whether it was solved on this thread or that one.
func _store_solved_erosion(p_state: Dictionary) -> void:
	if bool(p_state["failed"]):
		return
	var m: Pasture3DNodeErosion = p_state["mod"]
	var z0: PackedFloat32Array = p_state["z0"]
	var zo: PackedFloat32Array = p_state["z"]
	var entry := {"key": int(p_state["key"]), "grid": zo, "z": z0, "host": p_state.get("host", 0),
			"flow": PackedFloat32Array(), "ero": PackedFloat32Array(),
			"dep": PackedFloat32Array(), "wet": PackedFloat32Array()}
	var res: Dictionary = p_state["res"]
	var n := zo.size()
	var flow: PackedFloat32Array = res.get("flow", PackedFloat32Array())
	var wet: PackedFloat32Array = res.get("lake_depth", PackedFloat32Array())
	if m.publish_fields and flow.size() == n and wet.size() == n:
		var ero := PackedFloat32Array()
		var dep := PackedFloat32Array()
		ero.resize(n)
		dep.resize(n)
		for i in range(n):
			var d: float = zo[i] - z0[i]
			if not is_finite(d):
				d = 0.0
			ero[i] = maxf(-d, 0.0)
			dep[i] = maxf(d, 0.0)
		entry["flow"] = flow
		entry["ero"] = ero
		entry["dep"] = dep
		entry["wet"] = wet
	_file_solved(m, String(p_state["extent"]), entry, bool(p_state.get("live", false)))


## Bake this brush's layer with every erosion modifier suppressed, so the layer holds the shape the
## brushes on it make BEFORE they erode, and drop the frozen solves that were holding the old answer.
##
## This is pass 1 of the deferred driver with the captured surfaces thrown away instead of solved — the
## same bake, minus the two steps that put the erosion back. Returns how many frozen solves it dropped.
##
## NOT a state the brush remembers: the next ordinary bake solves again. That is deliberate and it is what
## makes the button safe to press — it takes the erosion off what is on the ground right now, and Bake
## All Brushes (or any refresh) puts it back. A persistent "eroded: off" would be a second, invisible copy
## of the `enabled` checkbox that is already on every modifier.
func bake_without_erosion(p_owner: String) -> int:
	var dropped := clear_erosion_caches()
	_pending_erosion = []
	_erosion_suppress = true
	_refresh_owner(p_owner, false, [])
	_erosion_suppress = false
	# Whatever pass 1 captured is discarded here, unsolved. That IS the clear.
	_pending_erosion = []
	return dropped


## Abandon a deferred solve in flight. The layer is left holding pass 1's un-eroded shape, and
## `_bake_deferred` says so.
func cancel_erosion() -> void:
	if _erosion_running:
		_cancel = true


## Dirty-rect refresh (Stage 1 partial redraw): one or more of THIS node's splines moved. Rework only the
## box they touched instead of the whole layer. The box = ∪ of each changed spline's previous∪current
## footprint; we clear just that box, then repaint every tool on the layer whose footprint intersects it,
## with each paint CLIPPED to the box. Tools/splines outside the box are untouched. Repainting overlapping
## layer-mates inside the box (not just the moved spline) is what keeps shared cells correct — the same
## reason the full refresh repaints mates. Auto-refresh only (no undo action; the gizmo edit is the
## undoable cause). Falls back to a full refresh when there's no layers Tool API or nothing locatable.
func _refresh_owner_rect(owner: String, changed_ids: Dictionary, snap_all: bool = false, p_boxes: Array = [],
		p_stack_changed: bool = false) -> void:
	if not is_configured():
		return
	var layer_id := _ensure_layer_for(owner, owner == _layer_owner)
	if layer_id < 0:
		# Destructive fallback has no per-area clear — the whole-layer path is the only correct option.
		_refresh_owner(owner, false, [])
		return
	_layer_id = layer_id # set before the snap below reads it (paint sets it again per tool)
	# Layer brush stage 1 (§6.3). A skipped base leaves the rect bake exactly as it was. A re-solved base
	# reports the box where the ground actually moved, and that box joins the rect: every member overlapping
	# it repaints there, and its snapped points inside it re-seat. Kept until a bake outside a run (or the
	# end of the Layer's run) has repainted it, so the driver's later passes repaint it too.
	var base_change := AABB()
	if owner.begins_with(LAYER_BRUSH_OWNER_PREFIX):
		var lb_host := _layer_brush_for_owner(owner)
		if lb_host != null:
			# `bake_base` skips a matching key itself. Asking `base_is_stale` first built the stage 1 inputs
			# (a read and hash of the whole extent) twice whenever the base was stale, and once for nothing
			# when it was not.
			if lb_host.stale_check_first and not lb_host.base_is_stale():
				lb_host.last_base_decision = "skip"
			else:
				lb_host.bake_base()
			var was_stale: bool = lb_host.last_base_decision in ["solve", "clear"]
			if not rect_ignores_base_change:
				base_change = lb_host.base_change()
			if not _erosion_running:
				lb_host.clear_base_change()
			# The rect the bake ends up clearing is the union of the moved splines and THIS box, so a box
			# that grows between two passes of one drag grows the clear with it. Nothing else in the trace
			# says where that box came from, so record it before it is merged: whether the base re-solved
			# on this pass, and whether the box was carried over from an earlier one (`_erosion_running`
			# holds it across the driver's passes instead of clearing it).
			if Pasture3DBakeTrace.enabled:
				Pasture3DBakeTrace.mark("%s rect base_change: %s (stage 1 %s, %s, repass=%s, ignored=%s)" % [
					name,
					("x[%.1f..%.1f] z[%.1f..%.1f]" % [base_change.position.x, base_change.end.x,
						base_change.position.z, base_change.end.z]) if base_change.size.x > 0.0 or base_change.size.z > 0.0 else "none",
					"re-solved" if was_stale else "skipped",
					"held (erosion running)" if _erosion_running else "cleared",
					_deferred_repass, rect_ignores_base_change])

	# Union the previous (cached) and current footprint of changed sections into one world box.
	#
	# The previous box goes to `_spline_dirty_aabb` rather than being merged here, because only IT knows
	# whether it needed it: the partial-section path re-derives its own previous component from
	# `_curve_cache` and must stay narrow, while the whole-spline fallback has no way to know where the
	# brush was and would otherwise leave the old cut uncleared. See the note on that function.
	_last_rect_clips = []
	_last_rect_decision = ""
	var dirty := AABB()
	var have := false
	var unchanged := 0
	for sid in changed_ids:
		var path := _find_spline_by_id(sid)
		var prev: AABB = _last_paint_aabb.get(sid, AABB())
		if path != null:
			var moved := _moved_point_indices(path) if not snap_all else PackedInt32Array()
			# ---- AN EDIT THAT CHANGED NOTHING BAKES NOTHING ----
			# The gizmo commits a drag twice when the undo action re-applies the final curve after the drag's own
			# bake has already cached it (trace 2026-09-13, 66992 ms). The diff then finds no moved point, and
			# `_spline_dirty_aabb` reads "no moved points" as "the whole spline": a 1 km x 2 km rect bake,
			# 1035 ms, that repainted exactly what was already there.
			#
			# Except when the STACK changed. A graph or modifier edit arms every spline with no point moved, and
			# skipping it here dropped the edit: a Live graph updated only on an explicit Bake.
			#
			# And never on the deferred driver's later passes: pass 1 cached the curve they are re-baking.
			if (not snap_all and not p_stack_changed and not _deferred_repass and moved.is_empty()
					and _curve_cache.has(sid)):
				unchanged += 1
				continue
			var curr := _spline_dirty_aabb(path, moved, prev)
			# What the spline's box is built from. A one-point drag should give a box a few spans wide; the
			# whole-spline fallback (no moved points known, or an infinite edit reach) and a large edit reach or
			# padding are the three ways it grows to the brush's whole footprint.
			if Pasture3DBakeTrace.enabled:
				var reach := 0.0 if rect_ignores_edit_reach else _edit_reach()
				var n_pts := path.curve.point_count if path.curve != null else 0
				var whole := moved.is_empty() or moved.size() >= n_pts or n_pts < 2 or is_inf(reach)
				Pasture3DBakeTrace.mark("%s rect spline box %s: %s, %d of %d point(s) moved, edit reach %.1f m, padding %.1f m, previous painted %s -> %s" % [
						name, path.name,
						"WHOLE SPLINE" + (" (infinite edit reach)" if is_inf(reach) else (" (no moved points)" if moved.is_empty() else " (every point moved)")) if whole else "moved spans",
						moved.size(), n_pts, reach, _total_padding(), _aabb_xz_str(prev), _aabb_xz_str(curr)])
			if curr.size != Vector3.ZERO:
				dirty = curr if not have else dirty.merge(curr)
				have = true
		elif prev.size != Vector3.ZERO:
			dirty = prev if not have else dirty.merge(prev)
			have = true
	# Areas queued by `_schedule_box_refresh`: no curve moved there, so there is no previous footprint to union.
	# Kept apart from the spline's box, and from each other; see `_cluster_rect_boxes`.
	var pieces: Array = []
	if have:
		pieces.append(dirty)
	for bx: AABB in p_boxes:
		if bx.size.x > 0.0 or bx.size.z > 0.0:
			pieces.append(bx)
	if base_change.size.x > 0.0 or base_change.size.z > 0.0:
		pieces.append(base_change)
	if pieces.is_empty():
		if unchanged > 0 and unchanged == changed_ids.size():
			_last_rect_decision = "skip"
			if Pasture3DBakeTrace.enabled:
				Pasture3DBakeTrace.mark("%s rect bake skipped: %d spline(s) armed, none changed since the last bake" % [name, unchanged])
			return
		# Splines vanished (e.g. removed) — let the full path reconcile the layer.
		_last_rect_decision = "full"
		_refresh_owner(owner, false, [])
		return

	# CRITICAL: clear_layer_in_area drops WHOLE tiles (tile_size verts) that the box touches, so the area
	# actually cleared is the box grown out to tile boundaries — larger than `dirty`. Clip the repaint to
	# that SAME grown box, or a neighbour's samples in a dropped tile outside `dirty` are erased and never
	# repainted (the far-away "cut"). Tile boundaries sit at world multiples of tile_size * vertex_spacing.
	var clips := _cluster_rect_boxes(pieces, _layer_tile_world(layer_id))
	_last_rect_decision = "rect"
	if Pasture3DBakeTrace.enabled:
		var parts := PackedStringArray()
		if have:
			parts.append("splines %s" % _aabb_xz_str(dirty))
		for bx: AABB in p_boxes:
			if bx.size.x > 0.0 or bx.size.z > 0.0:
				parts.append("queued box %s" % _aabb_xz_str(bx))
		if base_change.size.x > 0.0 or base_change.size.z > 0.0:
			parts.append("base change %s" % _aabb_xz_str(base_change))
		var cl := PackedStringArray()
		for c: AABB in clips:
			cl.append(_aabb_xz_str(c))
		Pasture3DBakeTrace.mark("%s rect pieces: [%s] -> %d clip(s) [%s] (tiles of %.1f m)" % [
				name, "; ".join(parts), clips.size(), "; ".join(cl), _layer_tile_world(layer_id)])

	var blend := _layer_blend_for(layer_id)
	var _trace_tok := Pasture3DBakeTrace.bake_begin(self, "rect")
	# Start from a clean edited-flag slate so the targeted update_maps below uploads EXACTLY the regions
	# this bake touches. composite_region sets is_edited but update_maps never clears it, so without this
	# every later partial would re-push every region edited this session (the far-spline slowdown).
	_clear_region_edited_flags()
	var painted := 0
	# The tools that actually painted, accumulated as we go. `_emit_baked` below used to re-run the group
	# scan AND `_overlaps_box` — a walk over every baked point of every spline on the layer — twenty lines
	# after this loop had already established exactly the same answer.
	var painted_tools: Array = []
	for ci in clips.size():
		var clip_box: AABB = clips[ci]
		var t_start := Time.get_ticks_usec()
		# What this bake CHANGES, sampled before the clear and again after the composite. A bake is a
		# function of the scene, so re-baking an unmoved edit must leave the ground where it was: any
		# non-zero reading here IS the build-up, measured in the scene that has it rather than in a
		# fixture that does not. The worst cell's position says whether it sits in the overlap, in a
		# mate's own area, or out at the box rim.
		var probe_before := _box_probe_samples(clip_box)
		var ring_pts := _ring_probe_points(clip_box)
		var ring_before := _ring_probe_heights(ring_pts)
		# Clear the dropped tiles across all affiliated layers and composite the (tile-bounded) box back to base.
		# This composite is required before painting: the rasterisers read get_height per cell for
		# relative_to_terrain / follow_spline_height, so they must see the cleared base (not this tool's
		# own previous dome) or the feature climbs each edit.
		var rect_aff := _clearable_layers_for_owner(owner)
		for lyr_idx in rect_aff:
			terrain.data.clear_layer_in_area(lyr_idx, clip_box, false)
		terrain.data.composite_area(clip_box, false)
		# Split the ring reading in two. The clear drops WHOLE TILES, so it can reach past the box on its
		# own; the paint is clipped to the box and should not reach past it at all. One number for the pair
		# cannot say which of them left the ring moved, and they call for opposite fixes -- grow the box to
		# the tiles the clear actually drops, versus stop a write escaping its clip.
		var ring_after_clear := _ring_probe_heights(ring_pts)
		_report_ring_probe(ring_pts, ring_before, " (the CLEAR alone)")
		var t_clear := Time.get_ticks_usec()
		# Re-seat ONLY the points the user actually moved, against the freshly-cleared base inside the box.
		# Snapping every point here is the snap-to-self regression: an unmoved point elsewhere reads terrain
		# the box clear didn't touch (its own ridge) and climbs. A whole-spline / node move instead takes the
		# full-refresh path, which clears everything first and re-snaps all points. Snap is world-Y only, so
		# the XZ box just cleared stays valid. The spline's own box is always cluster 0.
		if snap_to_surface and have and ci == 0:
			for sid in changed_ids:
				var sp := _find_spline_by_id(sid)
				if sp != null:
					# A node move shifts every point's world XZ but leaves the local curve unchanged, so the
					# moved-point diff finds nothing — re-snap all points against the freshly-cleared base.
					var idxs := _all_point_indices(sp) if snap_all else _moved_point_indices(sp)
					_apply_surface_snap_points(sp, idxs)
		# The base moved under points nobody dragged: re-seat the snapped points inside the changed box, against
		# the ground this clip just cleared. Only inside it — a point outside reads ground that did not move.
		if base_change.size != Vector3.ZERO and clip_box.position.x < base_change.end.x \
				and base_change.position.x < clip_box.end.x and clip_box.position.z < base_change.end.z \
				and base_change.position.z < clip_box.end.z:
			for s in _tools_on_owner(owner):
				if not s.snap_to_surface:
					continue
				for sp: Path3D in s._get_splines():
					if sp == null or sp.curve == null:
						continue
					var idxs := PackedInt32Array()
					for i in range(sp.curve.point_count):
						var w: Vector3 = sp.global_transform * sp.curve.get_point_position(i)
						if w.x >= base_change.position.x and w.x <= base_change.end.x \
								and w.z >= base_change.position.z and w.z <= base_change.end.z:
							idxs.append(i)
					if not idxs.is_empty():
						# The snap reads the ground below `_layer_id`. A mate that has not baked this session (or holds an
						# index a row insert has since shifted) reads the full composite, its own stamp included, and climbs.
						if not reseat_keeps_layer_id:
							s._layer_id = layer_id
						s._apply_surface_snap_points(sp, idxs)
						s._update_curve_cache(sp) # a re-seat is not an edit to re-bake on
		var t_snap := Time.get_ticks_usec()
		var box_tools: Array = []
		var prev_cleared = _begin_sink_clear_scope(rect_aff)
		for s in _tools_on_owner(owner):
			if not s._overlaps_box(clip_box):
				continue
			box_tools.append(s)
			if not painted_tools.has(s):
				painted_tools.append(s)
			s._clip_aabb = clip_box
			s._defer_composite = true # write samples only; we composite the whole box once below
			s._paint_into(layer_id, blend)
			s._defer_composite = false
			s._clip_aabb = AABB()
			painted += 1
		_end_sink_clear_scope(prev_cleared)
		if ci == 0:
			_last_rect_clip = clip_box
		_last_rect_clips.append(clip_box)
		# Which layer-mates this partial bake repainted and which it skipped, and the box it CLEARED. The clear
		# drops whole tiles on every affiliated layer, while the repaint is gated on each mate's spline footprint,
		# so a mate whose paint reaches into the box without its footprint doing so is erased until a full bake.
		# A junction reverting between resolves (Road+Road1@96,-1, trace 2026-09-13) is only explicable with both.
		if Pasture3DBakeTrace.enabled:
			var repainted := PackedStringArray()
			for s in box_tools:
				repainted.append(String(s.name))
			var skipped := PackedStringArray()
			for s in _tools_on_owner(owner):
				if not box_tools.has(s):
					skipped.append(String(s.name))
			Pasture3DBakeTrace.mark("%s rect bake%s: cleared x[%.1f..%.1f] z[%.1f..%.1f] (tiles of %.1f m); repainted [%s]; skipped, footprint outside box [%s]" % [
					name, "" if clips.size() == 1 else " box %d of %d" % [ci + 1, clips.size()],
					clip_box.position.x, clip_box.end.x, clip_box.position.z, clip_box.end.z,
					_layer_tile_world(layer_id), ", ".join(repainted), ", ".join(skipped)])
		var t_paint := Time.get_ticks_usec()
		# Composite the whole footprint ONCE instead of per painted pixel — the big win for large edits.
		terrain.data.composite_area(clip_box, false)
		_report_box_probe(clip_box, probe_before)
		_report_ring_probe(ring_pts, ring_before, " (clear and paint together)")
		_report_ring_probe(ring_pts, ring_after_clear, " (the PAINT alone)")
		var t_composite := Time.get_ticks_usec()
		if log_bake_timing:
			_log_bake_timing(clip_box, box_tools.size(), t_start, t_clear, t_snap, t_paint, t_composite, Time.get_ticks_usec())
	# Remember the (possibly snapped) point layout so the next edit only re-snaps what changes again.
	for sid in changed_ids:
		var cp := _find_spline_by_id(sid)
		if cp != null:
			_update_curve_cache(cp)
	# Push only the regions this bake actually edited. (The bound default is all_regions=TRUE, which
	# rebuilds the whole height texture array from every region — the reason a far-away spline was slow.)
	terrain.data.update_maps(_map_type(), false, false)
	var stack = terrain.data.get_layer_stack() if (terrain and terrain.data and terrain.data.has_method("get_layer_stack")) else null
	if stack != null:
		if stack.has_overlay_of_type(PASTURE_3D_MAPTYPE_COLOR):
			terrain.data.update_maps(PASTURE_3D_MAPTYPE_COLOR, false, false)
		if stack.has_overlay_of_type(PASTURE_3D_MAPTYPE_CONTROL):
			terrain.data.update_maps(PASTURE_3D_MAPTYPE_CONTROL, false, false)
	update_gizmos() # re-float the origin marker onto the new surface height
	# Only the tools that were actually repainted inside the box: the rest of the layer's
	# height is untouched, so waking their listeners would be a rebuild for nothing.
	_emit_baked(painted_tools)
	# §18: a spline drag takes THIS path, not the full refresh, and moving the loop moves the preview's
	# area mask — so the overlay has to follow the handle rather than waiting for the next full bake.
	_queue_mask_preview()
	Pasture3DBakeTrace.bake_end(_trace_tok, painted_tools.size())
	_verify_rect_against_full(owner, clips)


## ---- ONE BOUNDING BOX PAINTS THE GROUND BETWEEN ----
##
## A rect bake used to merge everything it was asked to regrade into a single AABB. A spill half a kilometre up
## the road and a junction at its far end made x[-64..704] z[1536..2752]: 385-411 ms, where the junction box on its
## own took 91 ms (trace 2026-09-13). Each box is snapped to tiles; two are merged only when they overlap, or when
## the merged box wastes little (area no more than RECT_MERGE_SLACK times the pair). The spline's own box stays
## cluster 0, because the snap step belongs to it. Clusters come back disjoint, so each can clear, paint and
## composite on its own.
const RECT_MERGE_SLACK: float = 1.25

func _cluster_rect_boxes(p_pieces: Array, p_tile: float) -> Array:
	var out: Array = []
	for bx: AABB in p_pieces:
		var t := _snap_aabb_to_tiles(bx, p_tile)
		out.append(AABB(Vector3(t.position.x, -10000.0, t.position.z), Vector3(t.size.x, 20000.0, t.size.z)))
	var merged := true
	while merged:
		merged = false
		for i in out.size():
			for j in range(i + 1, out.size()):
				var a: AABB = out[i]
				var b: AABB = out[j]
				var m := a.merge(b)
				if a.intersects(b) or m.size.x * m.size.z <= RECT_MERGE_SLACK * (a.size.x * a.size.z + b.size.x * b.size.z):
					out[i] = m
					out.remove_at(j)
					merged = true
					break
			if merged:
				break
	return out


## Emit `baked` on each tool in p_tools. Guarded per tool because this reaches across nodes:
## a layer-mate that has left the tree between the bake starting and finishing must not take
## the whole bake down with it.
## Each layer-mate's arm generation at the start of a layer bake, for `_drop_covered_refreshes`.
func _arm_gens(p_sibs: Array) -> Dictionary:
	var out := {}
	for s in p_sibs:
		if s != self and is_instance_valid(s):
			out[s] = s._arm_gen
	return out


## A full layer bake repaints every layer-mate, so a mate whose refresh was ALREADY pending when the bake
## started has nothing left to do: its own timer would repaint the same layer again. A bake trace showed a
## junction resolve arming seven roads and the layer then baking seven times in a row, six of them redundant.
##
## A mate re-armed DURING the bake keeps its refresh. That is not hypothetical: `_rebake_if_corridor_outgrew`
## schedules from inside the paint, because the bake just learned the corridor it painted was too narrow,
## and dropping that second pass would leave sheer walls. The generation counter tells the two apart.
## Returns how many refreshes were dropped.
func _drop_covered_refreshes(p_sibs: Array, p_gens: Dictionary) -> int:
	var n := 0
	for s in p_sibs:
		if s == self or not is_instance_valid(s) or not p_gens.has(s):
			continue
		if s._arm_gen != int(p_gens[s]) or not is_instance_valid(s._timer):
			continue
		s._cancel_refresh_timer()
		s._full_dirty = false
		s._dirty_splines = {}
		s._moved_node = false
		s._dirty_boxes = []
		s._last_baked_xform = s.global_transform
		Pasture3DBakeTrace.mark("%s: pending refresh dropped, already repainted by %s's layer bake" % [s.name, name])
		n += 1
	return n


func _emit_baked(p_tools) -> void:
	for s in p_tools:
		if s != null and is_instance_valid(s):
			s.baked.emit()
			s._refresh_stats_display()


## Clear the per-region "edited" GPU-push flag on every active region. update_maps(all_regions=false)
## pushes flagged regions but doesn't reset the flag, so the dirty-rect bake clears the slate first and
## lets its own clear/paint re-flag exactly what it touched. Safe to clear globally: the brush's undo uses
## layer-tile snapshots (not this flag), and the editor's sculpt brush sets+clears it within one operation.
func _clear_region_edited_flags() -> void:
	if not terrain or not terrain.data or not terrain.data.has_method("get_region_locations") \
			or not terrain.data.has_method("get_region"):
		return
	for loc in terrain.data.get_region_locations():
		var r = terrain.data.get_region(loc)
		if r and r.has_method("set_edited"):
			r.set_edited(false)


## Print the partial-bake timing breakdown to Output (enabled by log_bake_timing). Splits the µs spent in
## the layer clear (now a tile-bounded recomposite), point snap + rasterise, the per-cell sample writes,
## the single box composite, and the GPU push, plus the box size and how many regions the box spans.
func _log_bake_timing(box: AABB, painted: int, t_start: int, t_clear: int, t_snap: int, t_paint: int, t_composite: int, t_push: int) -> void:
	var region_span := 1
	if terrain and terrain.data and terrain.data.has_method("get_region_location"):
		var rl0: Vector2i = terrain.data.get_region_location(box.position)
		var rl1: Vector2i = terrain.data.get_region_location(box.position + box.size)
		region_span = (absi(rl1.x - rl0.x) + 1) * (absi(rl1.y - rl0.y) + 1)
	print("[Pasture3D bake] %s | total %d us = clear %d + snap %d + paint %d + composite %d + push %d | box %.0fx%.0fm, %d region(s), %d tool(s)" % [
		name, t_push - t_start, t_clear - t_start, t_snap - t_clear, t_paint - t_snap, t_composite - t_paint, t_push - t_composite,
		box.size.x, box.size.z, region_span, painted])


## A direct Path3D child of this node by instance id, or null (e.g. it was removed before the bake ran).
func _find_spline_by_id(id: int) -> Path3D:
	for c in get_children():
		if c is Path3D and c.get_instance_id() == id:
			return c
	return null


## True if any of this node's spline footprints overlaps `box` (XZ; footprint Y spans are nominal). Drives
## which layer-mates a dirty-rect refresh must repaint.
func _overlaps_box(box: AABB) -> bool:
	for s in _get_splines():
		var fp := _spline_footprint_aabb(s)
		if fp.size != Vector3.ZERO and fp.intersects(box):
			return true
	return false


## Grow a world box outward in XZ to the layer's tile grid (multiples of `step`), so it coincides exactly
## with the set of tiles clear_layer_in_area will drop. Y (the nominal footprint span) is left untouched.
func _snap_aabb_to_tiles(box: AABB, step: float) -> AABB:
	if step <= 0.0:
		return box
	var min_x := floorf(box.position.x / step) * step
	var min_z := floorf(box.position.z / step) * step
	var max_x := ceilf((box.position.x + box.size.x) / step) * step
	var max_z := ceilf((box.position.z + box.size.z) / step) * step
	return AABB(Vector3(min_x, box.position.y, min_z), Vector3(max_x - min_x, box.size.y, max_z - min_z))


## World size of one layer tile edge = tile_size (verts) * vertex_spacing. Tile boundaries land on world
## multiples of this (region_size is a multiple of tile_size, so the grid is global with no half-offset).
func _layer_tile_world(layer_id: int) -> float:
	var vs: float = terrain.vertex_spacing if terrain else 1.0
	var layer := _layer_at(layer_id)
	var ts := 64
	if layer and layer.has_method("get_tile_size"):
		ts = layer.get_tile_size()
	return float(ts) * vs


## Paint this node's splines into the given layer (-1 = destructive). Records the per-spline footprint
## cache. Driven by _refresh_owner for self and every layer-mate.
func _paint_into(layer_id: int, blend: int) -> void:
	_layer_id = layer_id
	_blend = blend
	var clipping := _clip_aabb.size != Vector3.ZERO
	# The modifier signature is spline-INVARIANT — it walks the stack, not the curve — and it was rebuilt
	# inside `_compute_stamp_key` once per spline. Held for the duration of this bake instead, and dropped
	# at the end so nothing can serve it across a stack edit.
	_sig_memo = _modifier_signature()
	for path in _get_splines():
		if not _spline_paintable(path):
			continue
		# One footprint per spline. It used to be built here for the clip test and AGAIN below for the
		# paint record — the same walk over every baked point, twice, for a value that cannot change in
		# between.
		var fp := _spline_footprint_aabb(path)
		# Dirty-rect repaint: a spline that doesn't touch the box contributes nothing inside it — skip its
		# whole rasterise (its cached footprint outside the box is untouched and stays valid).
		if clipping and not fp.intersects(_clip_aabb):
			continue
		var sid: int = path.get_instance_id()
		var skey: int = _compute_stamp_key(path)
		var sc: Dictionary = _stamp_cache.get(sid, {})
		if layer_id >= 0 and not sc.is_empty() and not _dirty_splines.has(sid) and int(sc.get("key", 0)) == skey:
			# The cache holds this brush's own values. What is under them changes with its layer-mates, so the
			# blend runs on every replay rather than being cached.
			var replay := _blend_over_row(sc["min_x"], sc["min_z"], sc["vs"], sc["gw"], sc["gh"], sc["vals"],
					sc.get("weights", PackedFloat32Array()), sc.get("below", PackedFloat32Array()))
			terrain.data.apply_sim_block(layer_id, sc["min_x"], sc["min_z"], sc["vs"], sc["gw"], sc["gh"], replay, blend)
			_last_paint_aabb[sid] = sc["bounds"]
			continue
		_paint_spline(path)
		if layer_id >= 0:
			# NOT `fp`: `_paint_spline` may move the surface the footprint is measured against, and the
			# recorded box is what a later clear must cover.
			_last_paint_aabb[sid] = _spline_footprint_aabb(path)
	_sig_memo = []


## ---- Brush Stamp Caching ----

func _compute_stamp_key(path: Path3D) -> int:
	if not is_instance_valid(path) or path.curve == null:
		return 0
	return hash([
		# Plain global_transform. This read `global_transform if is_inside_tree() else transform` to
		# silence the detached-node error the timer defect above produced — which never prevented the
		# detached bake and did make one brush compute two different stamp keys depending on tree state.
		# With the timer cancelled and the tick guarded, the detached branch is unreachable.
		global_transform,
		path.curve.get_baked_points(),
		_brush_param_signature(),
		_modifier_signature(),
		_below_signature(path),
	])


## Hash of the ground below this brush's row over the spline's footprint. A cached stamp holds ABSOLUTE heights
## (a relative mound is basey + amplitude), so a stamp replayed after a road or another layer moved that ground
## kept the old heights until an explicit Bake — the brush read as gaining whatever was cut beneath it.
func _below_signature(path: Path3D) -> int:
	if stamp_key_ignores_below or not is_configured():
		return 0
	var fp := _spline_footprint_aabb(path)
	var vs: float = terrain.vertex_spacing
	var gw := int(ceil(fp.size.x / vs)) + 1
	var gh := int(ceil(fp.size.z / vs)) + 1
	if fp.size.x <= 0.0 or fp.size.z <= 0.0 or gw * gh > 4096 * 4096:
		return 0
	var g := _base_below_grid(snappedf(fp.position.x, vs), snappedf(fp.position.z, vs), vs, gw, gh)
	return hash(g)


func _brush_param_signature() -> Array:
	# `modifier_margin` changes the grid extent, so a cached stamp keyed without it would be reused at the
	# wrong size after a margin edit (the setter also clears the cache; this covers the undo/redo path).
	return [snap_to_surface, surface_offset, force_gdscript_raster, _effective_modifier_margin()]


## Stable, hashable signature of a 1D Curve for stamp-cache invalidation.
## Curve (unlike Curve2D/Curve3D) does not have get_baked_points().
static func _curve_signature(c: Curve, samples: int = 32) -> Array:
	if c == null:
		return []
	var sig: Array = [c.min_value, c.max_value, c.get_point_count()]
	for i in range(samples + 1):
		sig.append(c.sample_baked(float(i) / float(samples)))
	return sig



## Held for the length of one `_paint_into` only — see there. Empty means "not in a bake, compute it".
var _sig_memo: Array = []


func _modifier_signature() -> Array:
	if not _sig_memo.is_empty():
		return _sig_memo
	var sig := []
	if _supports_modifiers():
		for m in modifiers:
			if m != null and m.is_active():
				# A graph modifier's key depends on WHICH host it is stamped for (a PATH parameter reads the
				# host's own spline), and a duplicated brush shares the modifier.
				if m is Pasture3DNodeGraph:
					(m as Pasture3DNodeGraph).stamp_params(self)
				var ck: int = m.content_key() if m.has_method("content_key") else 0
				sig.append([m.display_name(), m.to_params(), ck])
	return sig


## True when the last `_commit_modifier_caches` queued a deferred solve, i.e. that bake's grid is an
## intermediate the driver will bake over. Read by `_store_stamp_cache`, which every host calls right after.
var _commit_left_pending: bool = false


## A REPLACE member's grid faded in over what earlier members of its row wrote: the twin of the same step in
## stamp_mound_loop, and the same native code so the two cannot drift. Empty weights mean a brush that is not
## relative to the ground, which has no ground to measure a layer-mate's change against.
func _blend_over_row(p_min_x: float, p_min_z: float, p_vs: float, p_gw: int, p_gh: int, p_vals: PackedFloat32Array,
		p_weights: PackedFloat32Array, p_below: PackedFloat32Array) -> PackedFloat32Array:
	if _blend != BLEND_REPLACE or p_weights.is_empty():
		return p_vals
	return terrain.data.blend_replace_over_layer(_layer_id, p_min_x, p_min_z, p_vs, p_gw, p_gh, p_vals, p_weights, p_below, _clip_aabb)


func _store_stamp_cache(path: Path3D, p_key: int, p_min_x: float, p_min_z: float, p_vs: float, p_gw: int, p_gh: int, p_vals: PackedFloat32Array, p_bounds: AABB,
		p_weights: PackedFloat32Array = PackedFloat32Array(), p_below: PackedFloat32Array = PackedFloat32Array()) -> void:
	if not is_instance_valid(path) or p_vals.is_empty():
		return
	# A grid with solves still pending is not this key's answer. Cached, the driver's next pass hits the
	# stamp cache — the key is the spline and the stack's settings, neither of which a solve changes — and
	# replays the un-solved grid without running the stack, so nothing re-defers and nothing is ever applied.
	if _commit_left_pending:
		return
	_stamp_cache[path.get_instance_id()] = {
		"key": p_key,
		"min_x": p_min_x,
		"min_z": p_min_z,
		"vs": p_vs,
		"gw": p_gw,
		"gh": p_gh,
		"vals": p_vals,
		"bounds": p_bounds,
		"weights": p_weights,
		"below": p_below,
	}


func clear_stamp_cache() -> void:
	_stamp_cache.clear()


## Generate a 2D preview height grid [grid, w, h, rect] representing this brush's base spline shape.
func generate_preview_surface(w: int, h: int) -> Array:
	return []


## Every brush node bound to `owner` (same terrain). Includes self when `owner` is our binding.
func _tools_on_owner(owner: String) -> Array:
	var out: Array = []
	if is_inside_tree():
		for n in get_tree().get_nodes_in_group(BRUSH_GROUP):
			# `_paints()`: a geometry-only brush must never join a layer's sibling set, or every repaint of
			# that layer would call its empty paint and clear footprints it does not have.
			if (n is Pasture3DTerrainBrush and is_instance_valid(n) and n.terrain == terrain
					and n._layer_owner == owner and n._paints()):
				out.append(n)
	if _paints() and owner == _layer_owner and not out.has(self):
		out.append(self)
	return out


## Our current + previously-cached spline footprints (cleared off a layer before repaint / on rebind).
func _own_footprints() -> Array:
	var out: Array = []
	for s in _get_splines():
		var a := _spline_footprint_aabb(s)
		if a.size != Vector3.ZERO:
			out.append(a)
	for sid in _last_paint_aabb:
		var b: AABB = _last_paint_aabb[sid]
		if b.size != Vector3.ZERO:
			out.append(b)
	return out


## ---- Mask preview (PASTURE3D_SIM_NODE_SPEC.md §18) ----
##
## A red overlay on the terrain showing the weight a Pasture3DTerrainMask stack would apply, live, so a
## band is tuned by eye against the ground instead of by baking and inspecting. Shared here rather than on
## Pasture3DSim because the same selector resource gates the Plow's and Mound's relief materials.
##
## The rule the whole feature rests on: the preview calls `selector_mask_field`, the SAME function the bake
## calls. A GDScript approximation, a coarser field or a different source surface would mean tuning against
## a mask that will never run, which is worse than no preview at all.

## Per-axis cap on the preview texture. Beyond this the field is coarsened and `_show_mask_preview` says
## so — §18.3 asks for build resolution and means it, so the coarsening is reported rather than silent.
const MASK_PREVIEW_MAX: int = 1024
## Half-cell widening so world→uv lands on texel CENTRES. The grid is corner-aligned (§6), so without it
## the outermost row samples half a texel outside itself.
const MASK_PREVIEW_COLOR := Color(0.95, 0.15, 0.1, 0.65)

## The texture and world rect currently handed to the material, kept so the preview can be inspected
## (gate AS reads them) and so a rebuild can tell whether anything changed. Plain vars, NOT metadata and
## NOT exported: metadata is serialised with the scene, and an ImageTexture of a sim grid in a .tscn is
## megabytes of base64 for something that is rebuilt on demand anyway.
var _mask_preview_texture: ImageTexture = null
var _mask_preview_rect: Vector4 = Vector4()
## Which selector `mask_preview` shows: -1 = the relief material's own, 0..N-1 = that stack layer's.
## Persisted but hidden; the inspector shows it as the `Mask Preview Source` dropdown, whose entries are
## rebuilt from the live material so a layer added to the stack appears without reselecting the node.
@export_storage var _mask_preview_layer: int = -1
## The overlay toggle for brushes with a relief material, surfaced as `mask_preview` in the group above.
## Pasture3DSim keeps its own exported enum and never reads this.
@export_storage var _mask_preview_on: bool = false

## The selector `mask_preview` is currently pointed at, or null.
func _preview_selector(p_relief) -> Pasture3DTerrainMask:
	var sources := _preview_selector_sources(p_relief)
	var idx := _mask_preview_layer + 1
	if idx < 0 or idx >= sources.size():
		return null
	return sources[idx][1]


## Set between a change arriving and the deferred rebuild running, so a dozen property edits in one frame
## cost one rebuild. A slider drag emits roughly one change per frame, so this coalesces the burst
## without adding latency — a debounce TIMER would, and "live" is the whole point.
var _mask_preview_queued: bool = false


## Ask for a rebuild at the end of this frame. Connected to every selector's `changed`, so editing a band
## edge redraws the overlay as you drag it.
func _queue_mask_preview() -> void:
	if _mask_preview_queued:
		return
	_mask_preview_queued = true
	_run_queued_mask_preview.call_deferred()


func _run_queued_mask_preview() -> void:
	_mask_preview_queued = false
	_update_mask_preview()


## Connect (or disconnect) `changed` on every selector in a stack. A Pasture3DTerrainMask is a
## Resource, so editing Range Min in the inspector mutates it in place and fires `changed` — the node
## never hears about it otherwise, which is why the first build of §18 only updated when the toggle was
## flipped. Idempotent: a bound Callable compares equal across calls.
func _bind_mask_preview_signals(p_list: Array, p_connect: bool) -> void:
	for s in p_list:
		if s == null or not (s is Resource):
			continue
		if p_connect:
			if not s.changed.is_connected(_queue_mask_preview):
				s.changed.connect(_queue_mask_preview)
		elif s.changed.is_connected(_queue_mask_preview):
			s.changed.disconnect(_queue_mask_preview)


## Build the weight field for `p_selectors` over `p_box` (a world AABB) and hand it to the terrain
## material. Returns a one-line report, or "" when there was nothing to show.
##
## `p_sim` is the flattened Pasture3DSimResult the sim Filter Types read, or {}.
func _show_mask_preview(p_selectors: PackedFloat32Array, p_box: AABB, p_sim: Dictionary) -> String:
	if not is_configured() or p_selectors.is_empty() or p_box.size == Vector3.ZERO:
		_clear_mask_preview()
		return ""
	var mat = terrain.material
	if mat == null or not mat.has_method("set_mask_preview"):
		return "" # a build without the §18 material API; the toggle simply does nothing
	var vs: float = terrain.vertex_spacing
	var b := _snapped_bounds(p_box, vs)
	var cell := vs
	var gw := int(round((b[1] - b[0]) / cell)) + 1
	var gh := int(round((b[3] - b[2]) / cell)) + 1
	var note := ""
	if maxi(gw, gh) > MASK_PREVIEW_MAX:
		# Coarsen, and say so. A preview at a resolution the build will not use gates differently (§17.5),
		# so the one thing that must not happen is coarsening in silence.
		var s := float(maxi(gw, gh)) / float(MASK_PREVIEW_MAX)
		cell = vs * s
		gw = int(round((b[1] - b[0]) / cell)) + 1
		gh = int(round((b[3] - b[2]) / cell)) + 1
		note = " (COARSENED to %.2f m per cell, %.1fx the build's — slope and curvature bands will read differently)" % [cell, s]
	if gw < 2 or gh < 2:
		_clear_mask_preview()
		return ""

	# RESOLVE, never create. A preview that quietly adds a layer to the stack is not "leaves nothing
	# behind" — a brush that has never baked would grow one just by being looked at.
	#
	# When there is no layer yet, "below" is the WHOLE stack, not nothing: this brush will be appended at
	# the top on its first bake, so everything currently in the stack is what it will sit on. Passing -1
	# would make composite_height_below return all-NaN and the preview would come back blank on exactly
	# the brushes a first-time user is most likely to be looking at.
	var layer_id: int = terrain.data.find_layer_by_owner(_layer_owner)
	if layer_id < 0:
		var stack = terrain.data.get_layer_stack()
		layer_id = stack.get_layer_count() if stack != null else -1
	var below: PackedFloat32Array = _preview_below(layer_id, b[0], b[2], cell, gw, gh)
	if below.size() != gw * gh:
		_clear_mask_preview()
		return ""
	# Clip to where this brush actually acts. The selector weight is defined over the whole grid, but the
	# brush only applies it inside its own loop — so showing the raw weight paints the footprint RECTANGLE
	# and overstates the affected area, corners included. That is what the first editor test of this
	# feature reported, and it is a defect in the preview rather than in the mask.
	#
	# Handed to the field builder rather than multiplied in afterwards: a GDScript loop over the grid is
	# O(cells) interpreted, and this whole function runs on every frame of a slider drag.
	var field: PackedFloat32Array = terrain.data.selector_mask_field(below, {
			"gw": gw, "gh": gh, "cell_size": cell, "min_x": b[0], "min_z": b[2],
			"area_mask": _preview_area_mask(b[0], b[2], cell, gw, gh),
		}, p_selectors, p_sim)
	if field.size() != gw * gh:
		_clear_mask_preview()
		return ""

	# FORMAT_RF is one little-endian float32 per texel, which is exactly what a PackedFloat32Array already
	# is — so this is a memcpy, not gw*gh set_pixel calls. At the 1024 cap that is the difference between
	# a live preview and a slideshow.
	var img := Image.create_from_data(gw, gh, false, Image.FORMAT_RF, field.to_byte_array())
	# Half-cell widened so world→uv lands on texel CENTRES: the grid is corner-aligned, so sample (0,0)
	# sits at world (b[0], b[2]) and must map to uv 0.5/gw, not 0.
	var rect := Vector4(b[0] - cell * 0.5, b[2] - cell * 0.5, float(gw) * cell, float(gh) * cell)
	_mask_preview_texture = ImageTexture.create_from_image(img)
	_mask_preview_rect = rect
	mat.set_mask_preview(get_instance_id(), _mask_preview_texture, rect, MASK_PREVIEW_COLOR)
	return "mask preview: %dx%d cells at %.2f m over X %.0f..%.0f Z %.0f..%.0f%s" % [
			gw, gh, cell, b[0], b[1], b[2], b[3], note]


## The surface the preview evaluates its band against. The ground UNDER this brush's layer, which for
## every brush that stamps once is exactly the ground its bake will read.
##
## Overridable because §19.5's pass chain breaks that identity: pass N of a manager reads what pass N-1
## produced, not the pre-chain ground, and previewing a Slope band against a surface the chain has since
## cut by tens of metres is §21.8's D3. `Pasture3DSim` overrides this; nothing else needs to.
func _preview_below(p_layer_id: int, p_min_x: float, p_min_z: float, p_cell: float,
		p_gw: int, p_gh: int) -> PackedFloat32Array:
	return terrain.data.composite_height_below(p_layer_id, p_min_x, p_min_z, p_cell, p_gw, p_gh)


## Take the preview down, if this node still owns it. A no-op when another brush has claimed it since —
## a node cleaning up after itself must never blank somebody else's view.
func _clear_mask_preview() -> void:
	_mask_preview_texture = null
	_mask_preview_rect = Vector4()
	if not is_instance_valid(terrain):
		return
	var mat = terrain.material
	if mat != null and mat.has_method("clear_mask_preview"):
		mat.clear_mask_preview(get_instance_id())


## Why the mask overlay is showing nothing, when it is switched on and should be.
##
## Exists because the first build simply drew nothing when the chosen source had no selector — a toggle
## that does nothing with no explanation is indistinguishable from a broken one, which is the same
## defect Preview Water Features shipped with in phase 4. If the overlay is off, say why.
func _mask_preview_warnings() -> PackedStringArray:
	var out := PackedStringArray()
	var relief = _preview_relief_material()
	if relief == null or not _mask_preview_on:
		return out
	var sources := _preview_selector_sources(relief)
	var idx := _mask_preview_layer + 1
	if idx < 0 or idx >= sources.size():
		out.append(("Mask Preview is on but Mask Preview Source points at a layer that no longer exists. "
			+ "Pick another source."))
		return out
	# The dropdown deliberately follows the first Relief modifier that HAS a material, not the first
	# active one, so that the property list does not move when a slider does (see `_preview_relief_material`
	# on Pasture3DMound). The cost is that the overlay can be showing a modifier that stamps nothing, and
	# an overlay whose relief is invisible on the terrain is exactly the confusion this warning family
	# exists to prevent.
	var previewed = _preview_relief_modifier()
	if previewed != null and not previewed.is_active():
		out.append(("Mask Preview is showing '%s', which is not stamping right now — %s. The overlay is "
			+ "where its selector WOULD put relief.") % [previewed.display_name(),
			"it is disabled" if not previewed.enabled else "its Strength is 0 m"])
	if sources[idx][1] == null:
		var others := PackedStringArray()
		for i in range(sources.size()):
			if i != idx and sources[i][1] != null:
				others.append(String(sources[i][0]))
		out.append(("Mask Preview is on but '%s' has no Selector, so there is nothing to show.%s")
			% [sources[idx][0], (" These do: %s." % ", ".join(others)) if not others.is_empty() else ""])
	# One level deep (§18.6): a layer that is itself a stack contributes its own selector, not its
	# children's, and a nested selector is not reachable from this dropdown at all.
	# TESTED BY CLASS, NOT BY PROPERTY NAME. `Pasture3DReliefStrata.layers` is an INT — the number of
	# bands — and duck-typing on the name read it as a stack's Array, which threw on every inspector
	# rebuild for any brush carrying a Strata material.
	if relief is Pasture3DReliefStack:
		var nested := PackedStringArray()
		for i in range((relief as Pasture3DReliefStack).layers.size()):
			var m = (relief as Pasture3DReliefStack).layers[i]
			if m is Pasture3DReliefStack and not (m as Pasture3DReliefStack).layers.is_empty():
				nested.append("Layer %d" % i)
		if not nested.is_empty():
			out.append(("Mask Preview lists one level of this stack. %s %s nested stack(s), whose own "
				+ "layers' selectors cannot be previewed — flatten them, or move the selector you want to "
				+ "see up a level.") % [", ".join(nested), "is a" if nested.size() == 1 else "are"])
	return out


## The relief material whose selector this brush can preview, or null.
##
## Every brush that has relief now keeps it in the modifier stack, so this scans `modifiers` HERE rather
## than being overridden per subclass. It used to return null and rely on subclasses; only Mound was ever
## given the override, so Plow — named in this very comment as one of the two — silently offered no Mask
## Preview dropdown at all. `Pasture3DSim` is on a different base and never reaches this.
##
## §18.6: the material whose selectors the Mask Preview Source dropdown lists — the first Relief modifier
## in the stack WITH A MATERIAL ASSIGNED. The overlay shows one material's selectors, and a stack with two
## of them has to pick; first is the honest pick, because it is the one whose gating decides what
## everything after it lands on.
##
## NOT `is_active()`, which was the first build and was wrong twice over. `is_active()` is false at
## `strength == 0`, so this dropdown — and therefore the node's whole property list — was A FUNCTION OF A
## SLIDER: dragging Strength up from 0 made the Mask Preview group appear, which rebuilt the inspector,
## which collapsed the modifier being edited, under the cursor. Toggling `enabled` did the same. See
## `_inspector_rebuild_signature`.
##
## It is also the better rule on its own terms: the preview exists to show WHERE a selector would put
## things, which is exactly what you want to look at before you decide how many metres to ask for.
## `_mask_preview_warnings` says so when the previewed modifier is not currently stamping.
func _preview_relief_material():
	for m in modifiers:
		if m is Pasture3DNodeRelief and m.material != null:
			return m.material
	return null


## The modifier `_preview_relief_material` took its material from, on hosts that keep relief in a stack.
## Null on hosts whose relief is a plain property — there is nothing there that can be switched off
## independently of the material being assigned.
func _preview_relief_modifier():
	for m in modifiers:
		if m is Pasture3DNodeRelief and m.material != null:
			return m
	return null


## Selectors a relief material offers for preview: the material's own first, then one per stack layer.
## Returns an Array of [label, Pasture3DTerrainMask-or-null], index 0 being the material's own.
##
## ONE level deep. A layer that is itself a `Pasture3DReliefStack` contributes its own selector and not
## its children's — listing a whole tree would need a path rather than an index, and the configuration
## warning says so rather than letting a nested selector look reachable.
## Each entry is `[label, selector-or-null, structural tag]`. The LABEL is cosmetic and may carry a
## `resource_name`; the TAG deliberately may not — see `_inspector_rebuild_signature`.
func _preview_selector_sources(p_relief) -> Array:
	var out: Array = [["Material Selector", p_relief.selector if p_relief != null else null,
			_relief_class_tag(p_relief)]]
	# See the note in `_mask_preview_warnings`: only a Stack has an ARRAY called `layers`, and a Strata
	# material's `layers` is the band count.
	if not (p_relief is Pasture3DReliefStack):
		return out
	var layers: Array = (p_relief as Pasture3DReliefStack).layers
	for i in range(layers.size()):
		var m = layers[i]
		# NO COLON in the label. `,` and `:` are both structural in a PROPERTY_HINT_ENUM hint string —
		# `:` assigns an explicit integer value — so "Layer 0: Fractal" made Godot read the whole list as
		# one broken entry and the dropdown offered nothing to choose between.
		out.append(["Layer %d (%s)" % [i, _relief_type_name(m)], m.selector if m != null else null,
				_relief_class_tag(m)])
	return out


## A layer's class alone, with no `resource_name` in it. The structural half of `_relief_type_name`,
## split out because the inspector-rebuild signature must not move when someone types a name.
func _relief_class_tag(p_material) -> String:
	if p_material == null:
		return "(empty)"
	var scr: Script = p_material.get_script()
	if scr != null and scr.has_method("get_global_name"):
		var n := String(scr.get_global_name())
		if n != "":
			return n.trim_prefix("Pasture3DRelief")
	return "Layer"


## A layer's class name for the dropdown ("Pasture3DReliefFractal" → "Fractal"), falling back to its
## resource name and then to nothing. Cosmetic: the index is what identifies the layer.
func _relief_type_name(p_material) -> String:
	if p_material == null:
		return "(empty)"
	if p_material.resource_name != "":
		return p_material.resource_name
	var scr: Script = p_material.get_script()
	if scr != null and scr.has_method("get_global_name"):
		var n := String(scr.get_global_name())
		if n != "":
			return n.trim_prefix("Pasture3DRelief")
	return "Layer"


## §18.6: preview one selector from a relief material over this brush's footprint. Pass null to drop it.
##
## `Pasture3DReliefMaterial.selector` gates every op the material emits and is index 0. A stack's
## per-LAYER selectors gate only their own layer's ops, so they cannot be combined into one honest field —
## but they are where a stack gets its power, so `mask_preview_source` picks WHICH one to look at instead
## of pretending a composite exists.
func _update_relief_mask_preview(p_relief) -> void:
	var sel := PackedFloat32Array()
	var sim: Dictionary = {}
	var chosen: Pasture3DTerrainMask = _preview_selector(p_relief)
	if chosen != null:
		sel.append_array(PackedFloat32Array(chosen.to_params()))
		# §21.8 D1: resolved the way the BAKE resolves it — `_relief_sim_result`, the first non-null
		# result anywhere in the stack — and NOT from `chosen.sim_result`. The bake hands the whole
		# compiled program one dict (see `_sim_result_for`), so a stack that carries its result on layer 0
		# gates layer 1 correctly and used to preview it blank. One resolver, one answer, by construction.
		if chosen.is_sim_filter_type():
			sim = _sim_result_dict(_relief_sim_result(p_relief))
	if sel.is_empty():
		_clear_mask_preview()
		return
	var box := AABB()
	var have := false
	for s in _get_splines():
		if not _spline_paintable(s):
			continue
		var a := _spline_footprint_aabb(s)
		box = a if not have else box.merge(a)
		have = true
	if not have:
		_clear_mask_preview()
		return
	var note := _show_mask_preview(sel, box, sim)
	if note != "":
		print("Pasture3D brush '%s': %s." % [name, note])


## Where this brush actually acts, as a 0..1 field over the preview grid — multiplied into the previewed
## weight so red never appears where nothing will happen.
##
## The default is the loop POLYGON, a hard edge: inside 1, outside 0. Deliberately not a reimplementation
## of each subclass's falloff ramp — Mound alone has two flank modes and a curve, and a second copy of
## that arithmetic would drift from the real one and quietly start lying, which is the failure this whole
## feature exists to avoid. A subclass whose exact area mask is already reachable overrides this and gets
## the soft edge for free; `Pasture3DSim` does.
##
## So on a stamp brush the red shows WHERE the mask applies, not how strongly the brush feathers there.
func _preview_area_mask(p_min_x: float, p_min_z: float, p_cell: float, p_gw: int, p_gh: int) -> PackedFloat32Array:
	var out := PackedFloat32Array()
	out.resize(p_gw * p_gh)
	var any := false
	for s in _get_splines():
		if not _spline_paintable(s):
			continue
		var poly := PackedVector2Array()
		for p in _baked_world_points(s):
			poly.append(Vector2(p.x, p.z))
		if poly.size() < 3:
			continue
		var sdf: Array = _signed_distance_field(poly, p_min_x, p_min_z, p_cell, p_gw, p_gh)
		var f: PackedFloat32Array = sdf[0]
		for i in range(p_gw * p_gh):
			if f[i] > 0.0:
				out[i] = 1.0
		any = true
	return out if any else PackedFloat32Array()


## Rebuild (or drop) this node's mask preview after anything that could have moved the ground under it
## — the field comes from `composite_height_below`, so a bake invalidates it.
##
## Rebuilding rather than clearing on purpose: §18.5 requires the preview never be stale, and a preview
## that vanishes every time you press Simulate reads as broken. Both are satisfied by recomputing it.
##
## This used to be a no-op that each brush with a toggle overrode. Only Mound ever did, so on Plow the
## Mask Preview toggle set a flag and nothing else happened — a dead switch, which is precisely the defect
## §18.6 exists to prevent. Now that `_preview_relief_material` scans the modifier stack here, the body is
## the same for every relief brush and lives once. A host whose preview is not a relief selector
## (`Pasture3DSim`, whose masks multiply into one field) still overrides.
func _update_mask_preview() -> void:
	_update_relief_mask_preview(_preview_relief_material() if _mask_preview_on else null)


## True when the terrain material is currently showing THIS node's preview. The material cannot call a
## node back, so a brush that has been out-bid finds out by asking.
func _owns_mask_preview() -> bool:
	if not is_instance_valid(terrain):
		return false
	var mat = terrain.material
	if mat == null or not mat.has_method("get_mask_preview_owner"):
		return false
	return int(mat.get_mask_preview_owner()) == get_instance_id()


## ---- Layer resolution / identity ----

## Resolve (or create) the tool layer for `owner`. When `sync_blend`, push this node's blend_mode onto
## the layer so changing blend_mode re-bakes (a shared layer has one blend — last refresher wins).
## Returns the layer index, or -1 on builds/terrains without the layers Tool API (destructive fallback).
func _ensure_layer_for(owner: String, sync_blend: bool) -> int:
	if not terrain or not terrain.data:
		return -1
	# This function CREATES on demand, so merely asking it which layer we own is enough to make one. A
	# brush that paints nothing must never reserve a layer: the symptom is an empty "Splines" layer that
	# every other brush's Layer dropdown then offers as somewhere to paint.
	if not _paints():
		return -1
	var mt := _map_type()
	var nm := owner.trim_prefix(BRUSH_OWNER_PREFIX)
	if owner.begins_with(LAYER_BRUSH_OWNER_PREFIX):
		# The Layer brush names and pairs its rows (§3.1). Children are ready before their parent, so a member
		# can bake first — and must not create the main row alone, with its owner string for a name.
		var lb := _layer_brush_for_owner(owner)
		if lb != null:
			lb.ensure_rows()
			nm = str(lb.name)
	var id: int = -1
	if terrain.data.has_method("create_owned_layer_typed"):
		id = terrain.data.create_owned_layer_typed(owner, nm, _get_blend_mode(), mt)
	if id < 0:
		return -1
	var layer := _layer_at(id)
	# Owner is keyed by name only, so a same-named layer of another map type would be reused — warn.
	if layer and layer.has_method("get_map_type") and layer.get_map_type() != mt:
		push_warning("Pasture3D brush '%s': layer '%s' already exists with a different map type — give this tool a unique layer name." % [name, nm])
		# ...and then refuse it. Returning the id anyway wrote float heights into a CONTROL layer. -1 is
		# the destructive-fallback path this function's docstring already defines, and every caller
		# already branches on it.
		return -1
	# A Layer brush's rows belong to the Layer: their blend is set in the Layers dock, and a member pushing its
	# own blend_mode on every bake silently reverted that choice (last refresher wins, and members refresh).
	if owner.begins_with(LAYER_BRUSH_OWNER_PREFIX):
		sync_blend = false
	if sync_blend and layer and layer.has_method("get_blend_mode") and layer.get_blend_mode() != _get_blend_mode():
		layer.set_blend_mode(_get_blend_mode())
	return id


func _layer_at(id: int) -> Pasture3DLayer:
	if not terrain or not terrain.data or not terrain.data.has_method("get_layer_stack"):
		return null
	var stack = terrain.data.get_layer_stack()
	return stack.get_layer(id) if stack else null


func _layer_blend_for(id: int) -> int:
	var layer := _layer_at(id)
	return layer.get_blend_mode() if layer else _get_blend_mode()


func _resolve_layer_for(owner: String) -> Pasture3DLayer:
	if not terrain or not terrain.data or not terrain.data.has_method("find_layer_by_owner"):
		return null
	var idx: int = terrain.data.find_layer_by_owner(owner)
	return _layer_at(idx) if idx >= 0 else null


## Find all layer indices in the terrain data owned by or affiliated with this layer owner.
## This includes the primary height layer (`owner`) and any secondary channel/sink layers
## created by graph sinks (e.g. `owner + "#graph_color"`).
func _all_layers_for_owner(owner: String) -> PackedInt32Array:
	var out := PackedInt32Array()
	if not is_instance_valid(terrain) or not terrain.data or not terrain.data.has_method("get_layer_stack"):
		return out
	var stack = terrain.data.get_layer_stack()
	if stack == null:
		return out
	var prefix: String = owner + "#"
	for i in range(stack.get_layer_count()):
		var l = stack.get_layer(i)
		if l == null:
			continue
		var oid: String = l.get_owner_id()
		if oid == owner or oid.begins_with(prefix):
			out.append(i)
	return out


## The owner's rows a member bake may clear. A Layer brush's base row is not the members' output: it is
## stage 1's, and clearing it under a member's footprint would erase the ground that member stands on.
## Re-run the SAME edit down the full-refresh path and report where the two disagree (opt-in: the Verify
## Rect toggle beside Bake Trace). The full path clears the whole layer and repaints every tool, so it is
## the definition of the right answer; the rect path is an optimisation that must agree with it.
##
## This is the reading the before/after probe cannot give. That one measures how much a bake CHANGED the
## ground, which a real drag changes legitimately, so a large number there does not by itself mean a bug.
## This one measures whether the bake landed where a full bake would have put it, which a drag does not
## affect. Non-zero here is the build-up; zero here says the rect path is faithful and the climb is coming
## from the bake itself producing a different answer each run.
##
## The full bake's result is the correct one, so it is left in place rather than rolled back — the verify
## run repairs as it measures. Slow by construction: a full layer bake per edit.
func _verify_rect_against_full(p_owner: String, p_clips: Array) -> void:
	if not Pasture3DBakeTrace.verify_rect or not Pasture3DBakeTrace.enabled or _in_rect_verify or p_clips.is_empty():
		return
	var box: AABB = p_clips[0]
	for i in range(1, p_clips.size()):
		box = box.merge(p_clips[i])
	# GROWN past the clip on purpose. A rect bake is wrong in two ways: it can put the wrong thing inside
	# its box, and it can leave a neighbour stale OUTSIDE it — the "far-away cut" the clip comment warns
	# about. Sampling only the box can see the first and is blind to the second, which is the half the
	# report sounds like. Half a box-width of margin each side covers a mate that straddles the edge.
	box = AABB(Vector3(box.position.x - 0.5 * box.size.x, box.position.y, box.position.z - 0.5 * box.size.z),
			Vector3(box.size.x * 2.0, box.size.y, box.size.z * 2.0))
	var before := _box_probe_samples(box)
	_in_rect_verify = true
	_refresh_owner(p_owner, false, [])
	_in_rect_verify = false
	if before.size() != PROBE_N * PROBE_N:
		return
	var worst := 0.0
	var worst_w := Vector3.ZERO
	var moved := 0
	for iz in PROBE_N:
		for ix in PROBE_N:
			var w := Vector3(box.position.x + box.size.x * (float(ix) + 0.5) / PROBE_N, 0.0,
					box.position.z + box.size.z * (float(iz) + 0.5) / PROBE_N)
			var b: float = before[iz * PROBE_N + ix]
			var a: float = terrain.data.get_height(w)
			if is_nan(a) or is_nan(b):
				continue
			if absf(a - b) > 0.001:
				moved += 1
			if absf(a - b) > absf(worst):
				worst = a - b
				worst_w = w
	Pasture3DBakeTrace.mark("%s rect vs full: %s — worst %+.4f m at (%.1f, %.1f), %d of %d sample(s) disagree" % [
			name, "AGREE" if moved == 0 else "DISAGREE", worst, worst_w.x, worst_w.z, moved, PROBE_N * PROBE_N])


## True while `_verify_rect_against_full` is running the oracle bake, so that bake does not verify itself.
var _in_rect_verify: bool = false


## Heights on a coarse lattice over `p_box`, for the before/after reading in `_refresh_owner_rect`. Capped
## Sample a RING just outside `p_box` — the cells the bake cleared nothing in. Points are laid on a lattice
## over the box grown by half a box-width each side, and every point that falls INSIDE the box is dropped,
## so what is left is exactly the ground this bake has no licence to touch.
##
## This is the accumulation claim stated as an invariant, and it needs no oracle to read: a dirty-rect bake
## clears a box and repaints it, so anything it changes outside that box was added to ground that was never
## cleared. Under an ADD-blended layer that addition lands on top of the last one and the feature climbs on
## every edit, which is the reported symptom. A full bake cannot show this because it clears everything.
func _ring_probe_points(p_box: AABB) -> PackedVector3Array:
	var out := PackedVector3Array()
	if not Pasture3DBakeTrace.enabled or not Pasture3DBakeTrace.probe_ring or not is_configured() 			or p_box.size.x <= 0.0 or p_box.size.z <= 0.0:
		return out
	var grown := AABB(Vector3(p_box.position.x - 0.5 * p_box.size.x, p_box.position.y, p_box.position.z - 0.5 * p_box.size.z),
			Vector3(p_box.size.x * 2.0, p_box.size.y, p_box.size.z * 2.0))
	for iz in PROBE_N:
		for ix in PROBE_N:
			var w := Vector3(grown.position.x + grown.size.x * (float(ix) + 0.5) / PROBE_N, 0.0,
					grown.position.z + grown.size.z * (float(iz) + 0.5) / PROBE_N)
			# A cell ON the boundary belongs to the box: the clear rounds out to whole tiles, so a sample a
			# hair outside the box can still sit in a tile the clear dropped and would read as a false hit.
			if w.x >= p_box.position.x and w.x <= p_box.end.x and w.z >= p_box.position.z and w.z <= p_box.end.z:
				continue
			out.append(w)
	return out


func _ring_probe_heights(p_pts: PackedVector3Array) -> PackedFloat32Array:
	var out := PackedFloat32Array()
	out.resize(p_pts.size())
	for i in p_pts.size():
		out[i] = terrain.data.get_height(p_pts[i])
	return out


## Report any ground the bake moved OUTSIDE the box it cleared. Silent when there is none, so a trace that
## never prints this line is a trace in which every bake stayed inside its box.
func _report_ring_probe(p_pts: PackedVector3Array, p_before: PackedFloat32Array, p_phase: String = "") -> void:
	if p_pts.is_empty() or p_before.size() != p_pts.size():
		return
	var worst := 0.0
	var worst_w := Vector3.ZERO
	var moved := 0
	var total := 0.0
	var counted := 0
	for i in p_pts.size():
		var b: float = p_before[i]
		var a: float = terrain.data.get_height(p_pts[i])
		if is_nan(a) or is_nan(b):
			continue
		counted += 1
		var d: float = a - b
		total += d
		if absf(d) > 0.001:
			moved += 1
		if absf(d) > absf(worst):
			worst = d
			worst_w = p_pts[i]
	if moved == 0:
		return
	Pasture3DBakeTrace.mark("%s rect bake WROTE OUTSIDE ITS BOX%s: worst %+.4f m at (%.1f, %.1f); %d of %d ring sample(s) moved, net %+.4f m" % [
			name, p_phase, worst, worst_w.x, worst_w.z, moved, counted, total])


## at PROBE_N per side so a kilometre-wide box costs the same as a small one; the lattice is anchored to the
## box, so the two readings of one bake land on exactly the same cells. Empty unless the trace is recording.
const PROBE_N := 48
func _box_probe_samples(p_box: AABB) -> PackedFloat32Array:
	var out := PackedFloat32Array()
	if not Pasture3DBakeTrace.enabled or not Pasture3DBakeTrace.probe_ground or not is_configured():
		return out
	out.resize(PROBE_N * PROBE_N)
	for iz in PROBE_N:
		for ix in PROBE_N:
			var w := Vector3(p_box.position.x + p_box.size.x * (float(ix) + 0.5) / PROBE_N, 0.0,
					p_box.position.z + p_box.size.z * (float(iz) + 0.5) / PROBE_N)
			out[iz * PROBE_N + ix] = terrain.data.get_height(w)
	return out


## The second half of the reading above: how far this bake moved the ground, and where the worst cell is.
## NaN on either side is "no data here", not a change, so those cells are counted separately rather than
## being allowed to dominate the maximum.
func _report_box_probe(p_box: AABB, p_before: PackedFloat32Array) -> void:
	if p_before.size() != PROBE_N * PROBE_N:
		return
	var worst := 0.0
	var worst_w := Vector3.ZERO
	var moved := 0
	var nodata := 0
	var total := 0.0
	for iz in PROBE_N:
		for ix in PROBE_N:
			var w := Vector3(p_box.position.x + p_box.size.x * (float(ix) + 0.5) / PROBE_N, 0.0,
					p_box.position.z + p_box.size.z * (float(iz) + 0.5) / PROBE_N)
			var b: float = p_before[iz * PROBE_N + ix]
			var a: float = terrain.data.get_height(w)
			if is_nan(a) or is_nan(b):
				nodata += 1
				continue
			var d: float = absf(a - b)
			total += d
			if d > 0.001:
				moved += 1
			if d > worst:
				worst = d
				worst_w = w
	Pasture3DBakeTrace.mark("%s rect bake moved the ground: worst %+.4f m at (%.1f, %.1f); %d of %d sample(s) moved, mean %.4f m, %d no-data" % [
			name, worst, worst_w.x, worst_w.z, moved, PROBE_N * PROBE_N - nodata, total / maxf(1.0, float(PROBE_N * PROBE_N - nodata)), nodata])


func _clearable_layers_for_owner(owner: String) -> PackedInt32Array:
	var all := _all_layers_for_owner(owner)
	var kept := _frozen_sink_owners(owner)
	if not owner.begins_with(LAYER_BRUSH_OWNER_PREFIX) and kept.is_empty():
		return all
	var stack = terrain.data.get_layer_stack()
	var out := PackedInt32Array()
	for i in all:
		var oid: String = stack.get_layer(i).get_owner_id()
		if oid != owner + "#base" and not kept.has(oid):
			out.append(i)
	return out


## The sink layers of this brush's ACTIVE FROZEN graphs, which a bake must not clear. A frozen graph that
## serves its cache does not re-run its sinks (`_run_stack_graph_sinks`), so clearing its layers here left
## them empty; one that solves clears its own rect in the sink writer before it paints. Non-frozen graphs'
## layers are cleared as before, and so is a layer no active graph names any more -- that is how a deleted
## sink's paint goes away.
##
## A row is kept only when NO graph writing to it will run its sinks this bake. A Layer brush's members all
## write one shared row, so every member counts, not just this one: keeping the row while a sibling
## re-solved let that sibling's sink clear it over its own rect and erase the frozen members' paint, which
## they then did not repaint (three frozen PaintIslands, only one showing, 2026-11-12). A graph runs its
## sinks when it is LIVE, or FROZEN with a Bake asking for them (`sinks_requested`).
func _frozen_sink_owners(owner: String) -> Dictionary:
	var out := {}
	if owner != graph_sink_owner_base() or force_sinks_on_served:
		return out
	var writers: Array = (_tools_on_owner(owner) if owner.begins_with(LAYER_BRUSH_OWNER_PREFIX)
			and shared_row_writers_enabled else [self])
	if not writers.has(self):
		writers.append(self)
	var runs := {}
	for t in writers:
		for m in t.modifiers:
			if not (m is Pasture3DNodeGraph and m.graph != null and m.is_active()):
				continue
			var will_run: bool = (m.evaluation != Pasture3DNode.Evaluation.FROZEN or m.sinks_requested
					or t._sinks_always_run())
			for o in Pasture3DGraphChannelSinks.owners_for_graph(m.graph, owner, t.graph_color_sinks_paint_own_row()):
				if will_run:
					runs[o] = true
				else:
					out[o] = true
	for o in runs:
		out.erase(o)
	return out



## Every reserved brush tool layer in the stack (owner in the brush namespace).
func _brush_layers() -> Array:
	var out: Array = []
	if not terrain or not terrain.data or not terrain.data.has_method("get_layer_stack"):
		return out
	var stack = terrain.data.get_layer_stack()
	if not stack:
		return out
	for i in range(stack.get_layer_count()):
		var l = stack.get_layer(i)
		# Scope to brush layers of THIS tool's map type so sharing / the dropdown / de-dup don't mix
		# height and control layers (their owners are name-keyed only).
		if l and l.is_reserved() and l.get_owner_id().begins_with(BRUSH_OWNER_PREFIX) and l.get_map_type() == _map_type():
			out.append(l)
	return out


func _brush_layer_names() -> PackedStringArray:
	var out := PackedStringArray()
	for l in _brush_layers():
		out.append(l.get_layer_name())
	return out


func _owner_for_layer_name(display_name: String) -> String:
	for l in _brush_layers():
		if l.get_layer_name() == display_name:
			return l.get_owner_id()
	return ""


## Live display name of the layer we're bound to, or our owner slug if it doesn't exist yet.
func _layer_display_name() -> String:
	if _layer_owner.begins_with(LAYER_BRUSH_OWNER_PREFIX):
		return _owner_display_name(_layer_owner)
	for l in _brush_layers():
		if l.get_owner_id() == _layer_owner:
			return l.get_layer_name()
	return _layer_owner.trim_prefix(BRUSH_OWNER_PREFIX)


## Editor-only floating nameplate
##
## A billboarded Label3D added as an INTERNAL child: it isn't saved with the scene and never shows in
## the Scene dock, but it draws in the viewport so brushes are easy to find. The clickable origin marker
## (Pasture3DBrushGizmo) handles selection; this just shows "Name — Layer".


func _ensure_label() -> void:
	if not Engine.is_editor_hint() or is_instance_valid(_name_label):
		return
	_name_label = Label3D.new()
	_name_label.billboard = BaseMaterial3D.BILLBOARD_ENABLED
	_name_label.fixed_size = true        # constant on-screen size regardless of camera distance
	_name_label.no_depth_test = true     # readable even when the brush is below the surface
	_name_label.pixel_size = 0.0007
	_name_label.font_size = 64
	_name_label.outline_size = 16
	var lc := _label_colors()
	_name_label.modulate = lc[0]
	_name_label.outline_modulate = lc[1]
	_name_label.render_priority = 20
	_name_label.outline_render_priority = 19
	_name_label.position = Vector3(0.0, 2.0, 0.0) # float just above the origin marker
	add_child(_name_label, false, Node.INTERNAL_MODE_BACK)
	_update_label_text()
	_update_label_visibility()


func _update_label_text() -> void:
	if not is_instance_valid(_name_label):
		return
	_name_label.text = "%s — %s" % [name, _layer_display_name()]


## Colour of this brush's ORIGIN MARKER in the viewport. Light neon purple by default — it stands out
## against terrain greens, browns, yellows and ochres. A family of brushes that has to be told apart at a
## glance overrides it; `Pasture3DSimBase` does, because an erosion pass is the one thing in a scene you
## want to find without reading nameplates.
##
## Declared on the brush rather than in the gizmo plugin so the node owns the decision, and so the plugin
## does not have to carry a list of which class gets which colour.
func _gizmo_color() -> Color:
	return Color(0.74, 0.42, 1.0)


## Nameplate `[fill, outline]`. Warm white on black by default: the label sits over terrain of every
## brightness, so the pair matters more than either colour alone — a dark fill needs a light outline to
## survive a dark hillside, and vice versa.
func _label_colors() -> Array:
	return [Color(1.0, 0.96, 0.85), Color(0.0, 0.0, 0.0, 0.85)]


## Editor selection changed: update the nameplate, and redraw the gizmo so the loop-point handles
## appear/disappear with selection (handles are only added when this brush itself is selected).
func _on_editor_selection_changed() -> void:
	_update_label_visibility()
	update_gizmos()


func _update_label_visibility() -> void:
	if not is_instance_valid(_name_label):
		return
	_name_label.visible = _show_all_labels or _brush_is_selected()
	if _name_label.visible:
		_update_label_text() # refresh in case the node was renamed or the layer relabelled


## This brush, or one of its child splines, is the current editor selection.
func _brush_is_selected() -> bool:
	if not Engine.is_editor_hint():
		return false
	for n in EditorInterface.get_selection().get_selected_nodes():
		if n == self or (n is Node and is_ancestor_of(n)):
			return true
	return false


## "Toggle Labels" button: flip the shared flag and refresh every brush's nameplate at once.
func _toggle_all_labels() -> void:
	_show_all_labels = not _show_all_labels
	if is_inside_tree():
		get_tree().call_group(BRUSH_GROUP, "_update_label_visibility")


## "Toggle Tangents" button: flip the shared flag and redraw every brush's gizmo so all loops' tangent
## handles show/hide together (otherwise only the selected point's tangents are drawn).
func _toggle_all_tangents() -> void:
	_show_all_tangents = not _show_all_tangents
	if is_inside_tree():
		get_tree().call_group(BRUSH_GROUP, "update_gizmos")


func _unique_brush_layer_name(base: String) -> String:
	var names := _brush_layer_names()
	if not names.has(base):
		return base
	var i := 2
	while names.has("%s %d" % [base, i]):
		i += 1
	return "%s %d" % [base, i]


## Write one terrain sample. MAX/MIN/REPLACE author the absolute target surface (the layer's blend
## clamps it against what's beneath); ADD applies the signed delta. The per-pixel shape/taper is baked
## into `target`/`delta` by the subclass, so weight stays 1 (the rim eases as target → base). Falls
## back to destructive set_height when no reserved layer is available.
## True when `p` is inside the active dirty-rect clip box (XZ), or always when no clip is set. Lets a
## partial redraw rasterise a spline's full field (needed for correct distances) but only WRITE in the box.
## Max edge is EXCLUSIVE to match the tile-clear's half-open pixel span [min, max): the vertex line on the
## max boundary lives in the next (un-dropped) tile, so painting it would double-add for ADD-blend brushes.
func _clip_contains(p: Vector3) -> bool:
	if _clip_aabb.size == Vector3.ZERO:
		return true
	var lo := _clip_aabb.position
	var hi := lo + _clip_aabb.size
	return p.x >= lo.x and p.x < hi.x and p.z >= lo.z and p.z < hi.z


func _paint_height(world_pos: Vector3, target: float, delta: float) -> void:
	if not _clip_contains(world_pos):
		return
	if _layer_id < 0:
		terrain.data.set_height(world_pos, target)
		return
	var comp := not _defer_composite
	if _blend == BLEND_ADD:
		terrain.data.add_height_on_layer(_layer_id, world_pos, delta, 1.0, comp)
	else:
		# REPLACE here (last write wins). The native rasteriser combines overlapping same-layer tools by
		# blend mode (MAX/MIN) in _stamp_write; this GDScript fallback is the A/B oracle for a SINGLE
		# brush, where each pixel is written once so the distinction doesn't arise.
		terrain.data.set_height_on_layer(_layer_id, world_pos, target, 1.0, comp)


## Write a packed control value (texture ids + blend + uv) into the layer. Falls back to the
## destructive set_control path internally when _layer_id is invalid (set_control_on_layer handles it).
func _paint_control(world_pos: Vector3, control: int, weight: float) -> void:
	if not _clip_contains(world_pos):
		return
	terrain.data.set_control_on_layer(_layer_id, world_pos, control, weight, not _defer_composite)



func _seed_cache() -> void:
	for s in _get_splines():
		var a := _spline_footprint_aabb(s)
		if a.size != Vector3.ZERO:
			_last_paint_aabb[s.get_instance_id()] = a
		_curve_cache[s.get_instance_id()] = _curve_point_array(s)


## ---- Undo / redo (editor only) ----

## The editor's shared undo manager, or null outside the editor / when unavailable.
func _editor_undo() -> EditorUndoRedoManager:
	if not Engine.is_editor_hint():
		return null
	return EditorInterface.get_editor_undo_redo()


## Deep snapshot of all tool layers' tiles for owner and affiliated channels (empty Dictionary if no layer yet = the initial state).
##
## `p_exclude` ({Vector2i: true}) leaves regions out entirely: no tiles copied and no generation recorded,
## which is what a restore reads as "not part of this snapshot" and skips. Bake All passes the regions it
## loaded for the bake (PASTURE3D_BAKE_MEMORY_SPEC.md M1): it releases them before anyone can undo, the
## release bumps their generation, and a restore would skip them anyway, so copying them bought nothing.
func _snapshot_owner(owner: String, p_exclude: Dictionary = {}) -> Dictionary:
	var out := {}
	if not is_instance_valid(terrain) or not terrain.data or not terrain.data.has_method("get_layer_stack"):
		var layer := _resolve_layer_for(owner)
		return _copy_tiles(layer.get_tiles(), p_exclude) if layer else {}
	var stack = terrain.data.get_layer_stack()
	if stack == null:
		return out
	var aff_indices := _all_layers_for_owner(owner)
	for idx in aff_indices:
		var l = stack.get_layer(idx)
		if l != null:
			out[l.get_owner_id()] = _copy_tiles(l.get_tiles(), p_exclude)
	# Reserved key (owner ids never start with '@'): the region generations this snapshot belongs to, so a
	# restore skips a region unloaded or reloaded in between.
	var gens: Dictionary = terrain.data.get_region_generations()
	for loc in p_exclude:
		gens.erase(loc)
	out[SNAPSHOT_GENERATIONS_KEY] = gens
	return out


## Restore a tile snapshot into tool layers, then recomposite + push to GPU. Registered as the do/undo
## method of the bake action; re-resolves the layer by owner each call. Recomposites the UNION of the
## regions the layers covered before and after the swap — recompositing only the current regions
## would leave a region the restore *emptied* still showing the old contribution.
## Supports both legacy single-layer snapshots (keyed by Vector2i) and multi-layer snapshots (keyed by String owner_id).
func _restore_owner(owner: String, snapshot: Dictionary) -> void:
	if not is_instance_valid(terrain) or not terrain.data or not terrain.data.has_method("composite_region"):
		return
	var stack = terrain.data.get_layer_stack() if terrain.data.has_method("get_layer_stack") else null
	var generations = snapshot.get(SNAPSHOT_GENERATIONS_KEY)
	var is_legacy := false
	if not snapshot.is_empty():
		var first_key = snapshot.keys()[0]
		if first_key is Vector2i:
			is_legacy = true

	if is_legacy:
		var layer := _resolve_layer_for(owner)
		if layer:
			var regions := {}
			for loc in layer.get_tiles():
				regions[loc] = true
			for loc in snapshot:
				regions[loc] = true
			layer.set_tiles(_copy_tiles(snapshot))
			for loc in regions:
				terrain.data.composite_region(loc, Rect2i(), false)
	else:
		var regions := {}
		if stack != null:
			var aff_indices := _all_layers_for_owner(owner)
			for idx in aff_indices:
				var l = stack.get_layer(idx)
				if l == null:
					continue
				var oid: String = l.get_owner_id()
				if generations is Dictionary:
					for loc in terrain.data.restore_layer_tiles(idx, snapshot.get(oid, {}), generations):
						regions[loc] = true
					continue
				for loc in l.get_tiles():
					regions[loc] = true
				if snapshot.has(oid):
					var snap_tiles: Dictionary = snapshot[oid]
					for loc in snap_tiles:
						regions[loc] = true
					l.set_tiles(_copy_tiles(snap_tiles))
				else:
					l.set_tiles({})
		for loc in regions:
			terrain.data.composite_region(loc, Rect2i(), false)

	# Full all-regions push: this is a bake undo/redo restore (a whole-layer state swap), the same risk
	# class as the detach path — a targeted per-region push left distant regions visually stale on undo.
	terrain.data.update_maps(_map_type())
	if stack != null:
		if stack.has_overlay_of_type(PASTURE_3D_MAPTYPE_COLOR):
			terrain.data.update_maps(PASTURE_3D_MAPTYPE_COLOR)
		if stack.has_overlay_of_type(PASTURE_3D_MAPTYPE_CONTROL):
			terrain.data.update_maps(PASTURE_3D_MAPTYPE_CONTROL)


## ---- Placement undo (Place Brush tool): rect-scoped live detach ----
##
## Undoing a placement must NOT use the full live-repaint detach (_detach_from_current): that clears+repaints
## every layer-mate and re-snaps their curve points (a non-undoable mutation of OTHER brushes), and
## recomposites whole regions — which on undo could move sibling mounds, paint stray areas, or leave a region
## stale. It also must NOT do a whole-layer set_tiles + full recomposite (an earlier snapshot-restore did
## exactly that), which exposed a pre-existing drift between the raw layer tiles and the incrementally-
## composited heightmap, stacking corner mounds into a spike. detach_placement() below is the answer: it
## reverses the placement bake within only this brush's own footprint box.

## Placement undo, the robust path: clear ONLY this brush's own footprint and repaint the layer-mates that
## overlap it — the same clipped clear/paint/composite the rect placement bake uses, just with self excluded
## and no point re-snap. This is placement run in reverse. Crucially it does NOT do a whole-layer set_tiles +
## full recomposite, which would expose a pre-existing drift between the raw layer tiles and the incrementally-
## composited heightmap — overlapping mounds at a region corner would stack into a spike and others vanish on
## undo. Touching only this brush's box keeps undo byte-consistent with how placement composited, so neighbours
## are untouched and no other region is recomposited. Returns false (nothing baked) only when unconfigured or
## this brush had no footprint, so the caller can still remove it.
func detach_placement() -> bool:
	if not Engine.is_editor_hint() or not is_configured():
		return false
	var owner := _layer_owner
	var layer_id := _ensure_layer_for(owner, false)
	if layer_id < 0:
		return false
	# Union of THIS brush's own spline footprints = the area its placement could have touched.
	var box := AABB()
	var have := false
	for s in _get_splines():
		var a := _spline_footprint_aabb(s)
		if a.size != Vector3.ZERO:
			box = a if not have else box.merge(a)
			have = true
	if not have:
		return false
	var clip_box := _snap_aabb_to_tiles(box, _layer_tile_world(layer_id))
	# Clean edited-flag slate so the targeted push uploads exactly the regions this clear/repaint touches.
	_clear_region_edited_flags()
	# Drop the whole box (self + any mate samples in it), then repaint ONLY the mates back into it. Self is
	# excluded, so its contribution is gone; mates are repainted from their unchanged curves (no snap).
	var det_aff := _clearable_layers_for_owner(owner)
	for lyr_idx in det_aff:
		terrain.data.clear_layer_in_area(lyr_idx, clip_box, false)
	var blend := _layer_blend_for(layer_id)
	var prev_cleared = _begin_sink_clear_scope(det_aff)
	for s in _tools_on_owner(owner):
		if s == self or not s._overlaps_box(clip_box):
			continue
		s._clip_aabb = clip_box
		s._defer_composite = true
		s._paint_into(layer_id, blend)
		s._defer_composite = false
		s._clip_aabb = AABB()
	_end_sink_clear_scope(prev_cleared)
	terrain.data.composite_area(clip_box, false)
	terrain.data.update_maps(_map_type(), false, false)
	var stack = terrain.data.get_layer_stack() if (terrain and terrain.data and terrain.data.has_method("get_layer_stack")) else null
	if stack != null:
		if stack.has_overlay_of_type(PASTURE_3D_MAPTYPE_COLOR):
			terrain.data.update_maps(PASTURE_3D_MAPTYPE_COLOR, false, false)
		if stack.has_overlay_of_type(PASTURE_3D_MAPTYPE_CONTROL):
			terrain.data.update_maps(PASTURE_3D_MAPTYPE_CONTROL, false, false)
	_last_paint_aabb.clear()
	return true


## Deep copy of the {region_loc -> {tile_coord -> Image}} tile structure. get_tiles/set_tiles share
## the live Images by reference, so we copy each one (copy_from) to keep snapshots immutable. Regions in
## `p_exclude` are left out.
func _copy_tiles(tiles: Dictionary, p_exclude: Dictionary = {}) -> Dictionary:
	var out := {}
	for loc in tiles:
		if p_exclude.has(loc):
			continue
		var inner: Dictionary = tiles[loc]
		var inner_copy := {}
		for coord in inner:
			var img: Image = inner[coord]
			if img:
				var c := Image.new()
				c.copy_from(img)
				inner_copy[coord] = c
			else:
				inner_copy[coord] = null
		out[loc] = inner_copy
	return out


## Apply a batch of curve-point edits then repaint, as one undo step. `points` = Array of
## [curve: Curve3D, index: int, position: Vector3]. Auto-refresh is suspended during the edits so the
## programmatic set_point_position calls don't queue a second (un-undoable) repaint; we repaint once
## here. Used as the do/undo method of curve operations like Make Descend so the curve change AND the
## terrain following it live in a single, auto_refresh-independent undo action.
func _set_curve_points_and_repaint(points: Array) -> void:
	_suspend_auto = true
	_snap_in_progress = true
	for e in points:
		var c: Curve3D = e[0]
		if c:
			c.set_point_position(e[1], e[2])
	_snap_in_progress = false
	_suspend_auto = false
	if Engine.is_editor_hint() and is_configured():
		refresh()


## Reverse every child spline's point order, as one undoable action. Reversal is its own inverse, so
## the undo is the same call.
func reverse_splines() -> void:
	var ur := _editor_undo()
	if ur:
		ur.create_action("Pasture3D Reverse %s" % _spline_basename())
		ur.add_do_method(self, "_reverse_splines_and_repaint")
		ur.add_undo_method(self, "_reverse_splines_and_repaint")
		ur.commit_action()
	else:
		_reverse_splines_and_repaint()


func _reverse_splines_and_repaint() -> void:
	_suspend_auto = true
	for path: Path3D in _get_splines():
		if path.curve != null and path.curve.point_count >= 2:
			reverse_curve(path.curve)
	_suspend_auto = false
	# Re-seat every point on the ground under its NEW position. Without this the points keep heights
	# that no bake refreshes, because a full refresh does not snap and nothing registers as moved.
	if snap_to_surface and is_configured():
		_apply_surface_snap()
	_on_splines_reversed()
	if Engine.is_editor_hint() and is_configured():
		refresh()


## Hook for brushes that store data measured ALONG the spline (a road's arc-length segments). Called
## after the points are reversed; must itself be an involution, because undo calls it again.
func _on_splines_reversed() -> void:
	pass


## Reverse a curve in place: positions and tilts in reverse order, and each point's in/out handles
## swapped, so the shape is unchanged and only the direction flips. A closed curve reverses too.
static func reverse_curve(p_curve: Curve3D) -> void:
	var n := p_curve.point_count
	var pos := PackedVector3Array()
	var tin := PackedVector3Array()
	var tout := PackedVector3Array()
	var tilt := PackedFloat32Array()
	for i in n:
		pos.append(p_curve.get_point_position(i))
		tin.append(p_curve.get_point_in(i))
		tout.append(p_curve.get_point_out(i))
		tilt.append(p_curve.get_point_tilt(i))
	for i in n:
		var k := n - 1 - i
		p_curve.set_point_position(i, pos[k])
		p_curve.set_point_in(i, tout[k])
		p_curve.set_point_out(i, tin[k])
		p_curve.set_point_tilt(i, tilt[k])


## ---- Surface snapping (PASTURE3D_SPLINE_SURFACE_SNAP_SPEC.md) ----

## (A) Snap every control point of every child spline onto the terrain (+ surface_offset), as ONE
## undoable action. On-demand via the inspector button; reuses the Make Descend do/undo helper.
func snap_points_to_surface() -> void:
	if not is_configured():
		return
	var edits := _surface_snap_edits()
	var new_pts: Array = edits[1]
	if new_pts.is_empty():
		return
	var ur := _editor_undo()
	if ur:
		ur.create_action("Pasture3D Snap %s to Surface" % _spline_basename())
		ur.add_do_method(self, "_set_curve_points_and_repaint", new_pts)
		ur.add_undo_method(self, "_set_curve_points_and_repaint", edits[0])
		ur.commit_action()
	else:
		_set_curve_points_and_repaint(new_pts)


## (B) Snap points to the surface in place, with no undo action of its own — it runs inside an
## auto-refresh whose undoable cause is the user's gizmo edit. Guarded so the writes don't recurse.
func _apply_surface_snap() -> void:
	if not is_configured():
		return
	var new_pts: Array = _surface_snap_edits()[1]
	if new_pts.is_empty():
		return
	_suspend_auto = true
	_snap_in_progress = true
	for e in new_pts:
		e[0].set_point_position(e[1], e[2])
	_snap_in_progress = false
	_suspend_auto = false


## Snap a specific set of a single spline's points onto the surface (world Y only), in place, no undo
## action. The dirty-rect path uses this to re-seat ONLY the points the user moved — against the base
## inside the freshly-cleared box — instead of re-snapping the whole spline (the snap-to-self regression).
func _apply_surface_snap_points(path: Path3D, indices: PackedInt32Array) -> void:
	if not is_configured() or indices.is_empty():
		return
	var c: Curve3D = path.curve
	if c == null:
		return
	var xf: Transform3D = path.global_transform
	var inv := xf.affine_inverse()
	_suspend_auto = true
	_snap_in_progress = true
	for idx in indices:
		if idx < 0 or idx >= c.point_count:
			continue
		var local := c.get_point_position(idx)
		# Forced: this runs from the Snap Points button, which means "on the ground now" whatever the
		# toggle says. A point over the void comes back unchanged and fails the compare below.
		var world: Vector3 = editor_seat_on_surface(xf * local, true)
		var new_local: Vector3 = inv * world
		if not new_local.is_equal_approx(local):
			c.set_point_position(idx, new_local)
	_snap_in_progress = false
	_suspend_auto = false


## Local point positions of a spline's curve, for moved-point detection.
## ---- WHY THE TANGENTS ARE IN HERE ----
##
## Flat [position, in, out] TRIPLES, one per curve point, in point order — not one vector per point.
##
## The dirty-rect diff is this array's only consumer, and a tangent-only edit MUST be visible to it. A
## curve whose handles moved and whose positions did not used to diff as "nothing moved": every
## double-click smooth/sharpen and every tangent-handle drag returned an EMPTY moved-index list, which
## sent `_spline_dirty_aabb` down its whole-spline fallback and repainted the entire footprint plus
## every overlapping layer-mate. That is why dragging a point was fast and double-clicking the same
## point stalled the editor, and why it scaled with spline length rather than with the edit.
##
## Both readers (`_moved_point_indices`, `_spline_dirty_aabb`'s previous-position expansion) index in
## strides of 3. A reader that assumes one-vector-per-point produces a WRONG BOX, not an error.
func _curve_point_array(path: Path3D) -> PackedVector3Array:
	var out := PackedVector3Array()
	var c: Curve3D = path.curve if is_instance_valid(path) else null
	if c == null:
		return out
	out.resize(c.point_count * 3)
	for i in range(c.point_count):
		out[i * 3] = c.get_point_position(i)
		out[i * 3 + 1] = c.get_point_in(i)
		out[i * 3 + 2] = c.get_point_out(i)
	return out


## True when point `p_i` of `p_cur` differs from point `p_j` of `p_prev` in position or in either
## tangent. Both arrays are `_curve_point_array` triples.
static func _curve_point_differs(p_cur: PackedVector3Array, p_i: int,
		p_prev: PackedVector3Array, p_j: int) -> bool:
	for k in 3:
		if not p_cur[p_i * 3 + k].is_equal_approx(p_prev[p_j * 3 + k]):
			return true
	return false


## Indices of `path`'s curve points that moved since the last bake (vs `_curve_cache`). Returns EVERY
## index when the point count changed (add/remove/insert) or there's no cache yet — so the dirty-rect
## snap falls back to re-seating the whole spline in those cases rather than guessing.
func _moved_point_indices(path: Path3D) -> PackedInt32Array:
	var out := PackedInt32Array()
	# Both arrays are [position, in, out] triples — see `_curve_point_array`. Counts are in POINTS.
	var cur := _curve_point_array(path)
	var prev: PackedVector3Array = _curve_cache.get(path.get_instance_id(), PackedVector3Array())
	var n_cur := cur.size() / 3
	var n_prev := prev.size() / 3
	if prev.is_empty():
		for i in range(n_cur):
			out.append(i)
		return out

	# Case 1: Point inserted (n_cur == n_prev + 1)
	if n_cur == n_prev + 1:
		var ins_idx := n_prev
		for i in n_prev:
			if _curve_point_differs(cur, i, prev, i):
				ins_idx = i
				break
		out.append(ins_idx)
		return out

	# Case 2: Point removed (n_cur == n_prev - 1)
	if n_cur == n_prev - 1 and n_cur > 0:
		var rem_idx := n_cur
		for i in n_cur:
			if _curve_point_differs(cur, i, prev, i):
				rem_idx = i
				break
		out.append(rem_idx)
		return out

	# Case 3: Arbitrary count change
	if n_prev != n_cur:
		for i in range(n_cur):
			out.append(i)
		return out

	# Case 4: Same count — a point counts as moved when its POSITION or either TANGENT changed. The
	# tangents are the difference between a narrow repaint and a whole-spline one for every smooth /
	# sharpen / handle drag; see `_curve_point_array`.
	for i in range(n_cur):
		if _curve_point_differs(cur, i, prev, i):
			out.append(i)
	return out


## ---- Editor loop-point editing (driven by the plugin's 3D input when this brush is selected) ----

## The loop point nearest `screen_pos` within `radius` px → [Path3D, point_index], or [null, -1].
##
## POSITIONS ONLY, and no longer an input picker. The editor's click paths all go through the gizmo's
## `Pasture3DBrushHandles.pick_handle_at` — one traversal, one radius, tangent-aware. This survives as
## the first cheap test inside `pick_brush_screen_distance` ("is the cursor on this brush at all"),
## which is a distance query and not a handle pick. Do not route a click back through it.
func pick_point_screen(camera: Camera3D, screen_pos: Vector2, radius: float) -> Array:
	var best: Array = [null, -1]
	var best_d := radius
	for s in _get_splines():
		if s.curve == null:
			continue
		for i in s.curve.point_count:
			var wp: Vector3 = s.to_global(s.curve.get_point_position(i))
			if camera.is_position_behind(wp):
				continue
			var d := camera.unproject_position(wp).distance_to(screen_pos)
			if d < best_d:
				best_d = d
				best = [s, i]
	return best


## Distance in screen pixels from `screen_pos` to this brush, or INF if not within `margin_px`.
func pick_brush_screen_distance(camera: Camera3D, screen_pos: Vector2, margin_px: float = 24.0) -> float:
	var best_d := INF
	# A control point beats any surface — see POINT_PICK_DISTANCE.
	var pt_hit := pick_point_screen(camera, screen_pos, margin_px)
	if pt_hit[0] != null:
		return POINT_PICK_DISTANCE

	for s in _get_splines():
		if s == null or s.curve == null:
			continue
		var pts: PackedVector3Array = s.curve.get_baked_points()
		if pts.size() < 2:
			continue
		for i in range(pts.size() - 1):
			var w1: Vector3 = s.to_global(pts[i])
			var w2: Vector3 = s.to_global(pts[i + 1])
			# EITHER endpoint, not both — see the note in Pasture3DRoadBrush.pick_road_screen_distance.
			# unproject_position mirrors a point behind the near plane, so a segment straddling the camera
			# plane is measured against a screen segment that does not exist.
			if camera.is_position_behind(w1) or camera.is_position_behind(w2):
				continue
			var s1 := camera.unproject_position(w1)
			var s2 := camera.unproject_position(w2)
			var p := Geometry2D.get_closest_point_to_segment(screen_pos, s1, s2)
			var d := screen_pos.distance_to(p)
			if d <= margin_px and d < best_d:
				best_d = d

	if not camera.is_position_behind(global_position):
		var od: float = camera.unproject_position(global_position).distance_to(screen_pos)
		if od <= margin_px and od < best_d:
			best_d = od

	# Everything above this line is a SURFACE hit, so it is floored — see SURFACE_PICK_FLOOR.
	return best_d if best_d == INF else maxf(best_d, SURFACE_PICK_FLOOR)


## `p_world` with its Y moved onto the ground — THE one definition of seating a control point.
##
## Four callers had their own copy of this three-line idiom (the Snap Points button, the batch snap that
## backs it, the gizmo drag, and Ctrl-click add) and the middle-click move and Alt modifier would have made
## six. That is the shape [[component-gates-miss-wiring]] warns about: a value defined in several places is
## fixed in none, and every one of these copies has to agree about the offset, the layer and the NaN.
##
## ---- WHY THE HEIGHT COMES FROM BELOW THIS BRUSH AND NOT FROM THE SURFACE ----
##
## `_base_height_below` reads the layers UNDER this brush's own, not the composited terrain. Seating a
## point on ground this brush itself raised would let the loop climb its own contribution a little further
## on every edit — the same reason the layer refresh re-seats against the base rather than the surface.
##
## Answers `p_world` UNCHANGED when there is nothing to seat onto (no terrain, or no region beneath the
## point, where `_base_height_below` returns NaN). Callers that batch this can therefore test the result
## for "did it move" instead of testing the height for finiteness, and a point over the void keeps the
## height the user gave it rather than diving to zero.
##
## `p_force` seats regardless of the `snap_to_surface` toggle — the explicit gestures (the Snap Points
## button, holding Alt) mean "put it on the ground now", which is a different question from "keep it on
## the ground from now on".
func editor_seat_on_surface(p_world: Vector3, p_force: bool = false) -> Vector3:
	if not (p_force or snap_to_surface):
		return p_world
	var h: float = _base_height_below(Vector3(p_world.x, 0.0, p_world.z))
	if not is_finite(h):
		return p_world
	return Vector3(p_world.x, h + surface_offset, p_world.z)


## Move one loop point to `world` (undoable). Used by the middle-click "send the selected point here".
##
## One `set_point_position`, so the curve emits `changed` ONCE and the normal debounced dirty-rect path
## repaints only the spans around the point (see `_schedule_spline_refresh`). Deliberately not a
## `refresh()` — a direct bake here would repaint the whole spline for a single point and undo the
## partial-redraw win.
func editor_move_point(path: Path3D, idx: int, world: Vector3) -> void:
	if path == null or path.curve == null or idx < 0 or idx >= path.curve.point_count:
		return
	var local: Vector3 = path.to_local(world)
	var old: Vector3 = path.curve.get_point_position(idx)
	# Nothing to do, and more to the point nothing to UNDO: an action committed here would put an empty
	# step in the history that swallows one Ctrl-Z.
	if local.is_equal_approx(old):
		return
	var ur := _editor_undo()
	if ur:
		ur.create_action("Move %s Point" % _spline_basename())
		ur.add_do_method(path.curve, "set_point_position", idx, local)
		ur.add_undo_method(path.curve, "set_point_position", idx, old)
		ur.commit_action()
	else:
		path.curve.set_point_position(idx, local)
	update_gizmos() # move the marker with the point rather than on the next redraw


## Insert a point at `world` on the nearest loop's nearest segment (undoable). The curve change drives
## the rebake. Used by Ctrl-click add.
##
## `p_seated` says the CALLER has already put `world` on the ground (Alt held, or the brush snaps), so the
## crest-following fallback below must not overwrite that Y. Without it, Alt-adding a point to a brush
## whose `snap_to_surface` is off seated the point correctly in the plugin and then had it silently
## reinterpolated back onto the old crest line here — the two halves of one gesture disagreeing.
func editor_add_point(world: Vector3, p_seated: bool = false) -> void:
	var best_path: Path3D = null
	var best_d := INF
	for s in _get_splines():
		if s.curve == null:
			continue
		for i in s.curve.point_count:
			var d: float = s.to_global(s.curve.get_point_position(i)).distance_squared_to(world)
			if d < best_d:
				best_d = d
				best_path = s
	if best_path == null:
		return
	var idx := _nearest_segment_index(best_path, world)
	var local := best_path.to_local(world)
	# Keep the new point on the existing crest/bed line instead of diving to the terrain hit far below
	# (e.g. a tall follow-spline crest): an end-extension inherits the endpoint's height, a mid insert
	# interpolates between its two neighbours along the segment. Snap-to-surface brushes intentionally
	# sit on the ground, so only do this when snapping is off.
	if not snap_to_surface and not p_seated:
		var c := best_path.curve
		var n := c.point_count
		var closed := _is_closed()
		if n > 0:
			if not closed and idx <= 0:
				local.y = c.get_point_position(0).y # prepend → match the first point
			elif not closed and idx >= n:
				local.y = c.get_point_position(n - 1).y # append → match the last point
			else:
				# Between point idx-1 and idx (wrapping for a closed ring): interpolate the height
				# along that segment in the XZ plane so the point lands on the existing line.
				var a := c.get_point_position((idx - 1 + n) % n)
				var b := c.get_point_position(idx % n)
				var ab := b - a
				var t := 0.0
				var denom := ab.x * ab.x + ab.z * ab.z
				if denom > 1e-9:
					t = clampf(((local.x - a.x) * ab.x + (local.z - a.z) * ab.z) / denom, 0.0, 1.0)
				local.y = lerpf(a.y, b.y, t)
	var gpi := global_point_index(best_path, clampi(idx, 0, best_path.curve.point_count))
	var ur := _editor_undo()
	if ur:
		ur.create_action("Add %s Point" % _spline_basename())
		ur.add_do_method(best_path.curve, "add_point", local, Vector3.ZERO, Vector3.ZERO, idx)
		ur.add_undo_method(best_path.curve, "remove_point", idx)
		_editor_points_shifted(ur, gpi, 1)
		ur.commit_action()
	else:
		_editor_points_shifted(null, gpi, 1)
		best_path.curve.add_point(local, Vector3.ZERO, Vector3.ZERO, idx)
	update_gizmos() # show the new point marker right away


## Remove a loop point (undoable), refusing to drop below the brush's minimum. Used by right-click.
func editor_remove_point(path: Path3D, idx: int) -> void:
	if path == null or path.curve == null or idx < 0 or idx >= path.curve.point_count:
		return
	if path.curve.point_count <= _min_points():
		push_warning("Pasture3D: a %s needs at least %d points." % [_spline_basename(), _min_points()])
		return
	var pos := path.curve.get_point_position(idx)
	var gpi := global_point_index(path, idx)
	var ur := _editor_undo()
	if ur:
		ur.create_action("Remove %s Point" % _spline_basename())
		ur.add_do_method(path.curve, "remove_point", idx)
		ur.add_undo_method(path.curve, "add_point", pos, Vector3.ZERO, Vector3.ZERO, idx)
		_editor_points_shifted(ur, gpi, -1)
		ur.commit_action()
	else:
		_editor_points_shifted(null, gpi, -1)
		path.curve.remove_point(idx)
	update_gizmos() # drop the removed point's marker right away


## Running index of point `p_idx` of `p_path` across all of this brush's splines -- the numbering the
## gizmo selects by (brush_handles.gd `sel_gpi`). -1 when `p_path` is not one of them.
func global_point_index(p_path: Path3D, p_idx: int) -> int:
	var base := 0
	for s in _get_splines():
		if s == p_path:
			return base + p_idx
		if s != null and s.curve != null:
			base += s.curve.point_count
	return -1


## Hook for brushes that name spline points BY INDEX (a road segment picked by point). About to insert
## (`p_delta` 1) a point at running index `p_gpi`, or remove (-1) the point there. Record the renumbering
## on `p_ur` inside the open action so one undo restores both, or apply it directly when `p_ur` is null.
## Called BEFORE the curve changes, so the removed point can still be measured.
func _editor_points_shifted(_p_ur: EditorUndoRedoManager, _p_gpi: int, _p_delta: int) -> void:
	pass


## Whether a point's tangents are MIRRORED: both non-trivial, collinear and opposite, roughly equal
## length. The gizmo mirrors the partner handle while dragging exactly such a point, so this is the one
## definition of "smooth" — the double-click toggle below decides by it too.
static func tangents_mirrored(p_in: Vector3, p_out: Vector3) -> bool:
	if p_in.length() < 0.02 or p_out.length() < 0.02:
		return false
	return (p_in + p_out).length() < 0.1 * maxf(p_in.length(), p_out.length())


## Toggle a loop point between a smooth curve and a sharp corner (double-click). Undoable. Used by the
## brush gizmo.
##
## Only a point that is already smooth (`tangents_mirrored`) is sharpened. Anything else is smoothed:
## a corner (both tangents zero) gets mirrored handles seeded from the neighbour direction, and a BROKEN
## point (non-zero, not mirrored — Shift-dragged, one side zeroed, a road's corner fillet) gets mirrored
## handles along its current direction. Sharpening a broken point used to be the rule, and its zero
## tangents draw as stubs pointing at the neighbours, which look aligned but do not mirror when dragged.
func editor_smooth_point(path: Path3D, idx: int) -> void:
	if path == null or path.curve == null or idx < 0 or idx >= path.curve.point_count:
		return
	var c := path.curve
	var old_in := c.get_point_in(idx)
	var old_out := c.get_point_out(idx)
	var new_in := Vector3.ZERO
	var new_out := Vector3.ZERO
	var smoothing := not tangents_mirrored(old_in, old_out)
	if smoothing:
		new_out = _aligned_handle(path, idx, old_in, old_out)
		new_in = -new_out
	var ur := _editor_undo()
	if ur:
		ur.create_action("Smooth Loop Point" if smoothing else "Sharpen Loop Point")
		ur.add_do_method(self, "editor_set_point_tangents", path, idx, new_in, new_out)
		ur.add_undo_method(self, "editor_set_point_tangents", path, idx, old_in, old_out)
		ur.commit_action()
	else:
		editor_set_point_tangents(path, idx, new_in, new_out)
	update_gizmos()


## Zero ONE tangent of a loop point (undoable) — double-clicking a shown in/out handle sharpens that
## side only, leaving the other alone. `kind` is 1 for the in-handle, 2 for the out-handle, matching the
## gizmo's subgizmo encoding. A double-click on the POINT still toggles both (`editor_smooth_point`).
func editor_zero_tangent(path: Path3D, idx: int, kind: int) -> void:
	if path == null or path.curve == null or idx < 0 or idx >= path.curve.point_count:
		return
	if kind != 1 and kind != 2:
		return
	var c := path.curve
	var old_in := c.get_point_in(idx)
	var old_out := c.get_point_out(idx)
	if (old_in if kind == 1 else old_out).length() <= 0.02:
		return # already a corner on that side — nothing to undo and nothing to re-bake
	var new_in := Vector3.ZERO if kind == 1 else old_in
	var new_out := Vector3.ZERO if kind == 2 else old_out
	var ur := _editor_undo()
	if ur:
		ur.create_action("Sharpen Loop Handle")
		ur.add_do_method(self, "editor_set_point_tangents", path, idx, new_in, new_out)
		ur.add_undo_method(self, "editor_set_point_tangents", path, idx, old_in, old_out)
		ur.commit_action()
	else:
		editor_set_point_tangents(path, idx, new_in, new_out)
	update_gizmos()


## Set BOTH tangents of one curve point in a single mutation. Registered as one do/undo method rather
## than a pair of `set_point_in` / `set_point_out` calls so the toggle is one undo step and one
## `changed` emission — the refresh debounce collapses the pair today, but a future non-debounced
## caller would otherwise bake twice for one gesture.
func editor_set_point_tangents(path: Path3D, idx: int, p_in: Vector3, p_out: Vector3) -> void:
	if path == null or path.curve == null or idx < 0 or idx >= path.curve.point_count:
		return
	path.curve.set_point_in(idx, p_in)
	path.curve.set_point_out(idx, p_out)


## The out-handle that aligns a non-smooth point. A broken point keeps its own heading (out minus in, so
## a one-sided point follows its live side) and the mean length of its non-zero sides; a corner, or a
## point whose two sides cancel, falls back to `_smooth_handle`.
func _aligned_handle(path: Path3D, idx: int, p_in: Vector3, p_out: Vector3) -> Vector3:
	var li := p_in.length()
	var lo := p_out.length()
	var dir := p_out - p_in
	if (li <= 0.02 and lo <= 0.02) or dir.length() < 0.001:
		return _smooth_handle(path, idx)
	var n := 0
	var total := 0.0
	for l in [li, lo]:
		if l > 0.02:
			total += l
			n += 1
	return dir.normalized() * (total / float(n))


## A mirrored tangent handle (path-local) for smoothing a point: along the previous→next direction,
## scaled to a quarter of the shorter adjacent segment so the curve is gentle and doesn't overshoot.
func _smooth_handle(path: Path3D, idx: int) -> Vector3:
	var c := path.curve
	var n := c.point_count
	var p := c.get_point_position(idx)
	var closed := _is_closed()
	var prev_i := idx - 1
	if prev_i < 0:
		prev_i = (n - 1) if closed else idx
	var next_i := idx + 1
	if next_i >= n:
		next_i = 0 if closed else idx
	var prev_p := c.get_point_position(prev_i)
	var next_p := c.get_point_position(next_i)
	var dir := next_p - prev_p
	if dir.length() < 0.001:
		return Vector3.ZERO
	var s1 := (next_p - p).length()
	var s2 := (p - prev_p).length()
	var seg := minf(s1, s2) if (s1 > 0.001 and s2 > 0.001) else maxf(s1, s2)
	return dir.normalized() * (seg * 0.25)


## Insertion index so a new point lands on the loop segment nearest `world`. Closed loops (min ≥ 3
## points: Mound/Plow/Splat) also test the wrap segment so a point can be added between last and first.
func _nearest_segment_index(path: Path3D, world: Vector3) -> int:
	var c := path.curve
	var n := c.point_count
	if n < 2:
		return n
	var closed := _is_closed()
	var segs := n if closed else n - 1
	var best_i := n # default: append
	var best_d := INF
	for i in range(segs):
		var a: Vector3 = path.to_global(c.get_point_position(i))
		var b: Vector3 = path.to_global(c.get_point_position((i + 1) % n))
		var ab := b - a
		var t := 0.0
		var denom := ab.length_squared()
		if denom > 1e-9:
			t = (world - a).dot(ab) / denom
		# Open splines can grow at their ends: let the first segment project before its start
		# and the last segment past its end, so a click beyond an endpoint prepends / appends a
		# point instead of always inserting between two existing ones.
		var lo := 0.0
		var hi := 1.0
		if not closed:
			if i == 0:
				lo = -INF
			if i == segs - 1:
				hi = INF
		t = clampf(t, lo, hi)
		var d := world.distance_to(a + ab * t)
		if d < best_d:
			best_d = d
			if not closed and i == 0 and t < 0.0:
				best_i = 0 # prepend before the first point
			elif not closed and i == segs - 1 and t > 1.0:
				best_i = n # append after the last point
			else:
				best_i = i + 1 # insert between point i and i+1
	return best_i


## Every point index of a spline (for re-snapping all points after a whole-node move).
func _all_point_indices(path: Path3D) -> PackedInt32Array:
	var out := PackedInt32Array()
	if path.curve != null:
		for i in range(path.curve.point_count):
			out.append(i)
	return out


## Record a spline's current point layout as the new baseline for moved-point detection.
func _update_curve_cache(path: Path3D) -> void:
	if is_instance_valid(path):
		_curve_cache[path.get_instance_id()] = _curve_point_array(path)


## Compute the snap edits for every child spline: [old_points, new_points], each an Array of
## [curve, index, local_position]. Snaps in world space (so a transformed brush/Path3D still works);
## points with no region beneath them (get_height returns NaN) are skipped.
func _surface_snap_edits() -> Array:
	var old_pts: Array = []
	var new_pts: Array = []
	for path in _get_splines():
		var c: Curve3D = path.curve
		if c == null:
			continue
		var xf: Transform3D = path.global_transform
		var inv := xf.affine_inverse()
		for i in range(c.point_count):
			var local := c.get_point_position(i)
			var world: Vector3 = editor_seat_on_surface(xf * local, true)
			var new_local: Vector3 = inv * world
			if new_local.is_equal_approx(local):
				continue
			old_pts.append([c, i, local])
			new_pts.append([c, i, new_local])
	return [old_pts, new_pts]


## ---- Add Spline button ----

func add_spline() -> void:
	_new_spline()
	refresh()


## Create + attach a starter spline (no bake). Split out of add_spline so placement can build the spline
## and then run a rect-scoped bake (see place_bake) instead of the full refresh add_spline does.
func _new_spline() -> Path3D:
	var path := Path3D.new()
	path.name = "%s%d" % [_spline_basename(), _get_splines().size() + 1]
	path.curve = _make_starter_curve()
	# Closed-fill brushes author a polygon, so their spline node is a closed Curve3D from the start — the
	# native Path3D gizmo then draws the last→first segment and editing stays coherent (no duplicated wrap
	# point). Pasture3DSpline stays open. Curve3D.closed is Godot 4.x native.
	if path.curve and _is_closed():
		path.curve.closed = true
	add_child(path)
	# Reparent under the edited scene so the new node persists when the scene is saved.
	if Engine.is_editor_hint() and is_inside_tree():
		var root := get_tree().edited_scene_root
		if root:
			path.owner = root
	_connect_spline(path)
	return path


## Initial-placement bake (Place Brush tool). Bakes ONLY this freshly-placed brush via the dirty-rect path,
## scoped to its own splines, so it does NOT clear + re-snap + repaint every layer-mate the way the full
## refresh does. That sibling re-snap (_refresh_owner lines ~536) mutates OTHER brushes' curve points, a
## side effect the placement-undo tile snapshot can't revert — undoing a placement would otherwise corrupt
## neighbouring mounds. The rect path clears only the new brush's footprint box and repaints any siblings
## inside it from their UNCHANGED curves, so undo (set_tiles of the pre-placement snapshot) reverts cleanly.
## snap_all is true: a just-placed brush snaps all of its own points to the surface.
func place_bake() -> void:
	if not Engine.is_editor_hint() or not is_configured():
		return
	if _get_splines().is_empty():
		_new_spline()
	var ids := {}
	for s in _get_splines():
		ids[s.get_instance_id()] = true
	if ids.is_empty():
		return
	_refresh_owner_rect(_layer_owner, ids, true)


## ---- Add Water button (PASTURE3D_WATER_BODIES_SPEC.md §7.8) ----
##
## The whole point of the water work: a brush already knows the shape of the basin it carved, so
## filling it should not be a modelling job. One press per brush, one undo step, and the resulting
## Pasture3DPool is bound to the brush's Path3D — not a copy of its curve — so moving the brush or
## dragging a loop point moves the water with it.

## The water connectors, loaded by path rather than referenced as `Pasture3DPool` /
## `Pasture3DStream`. A class_name reference is a PARSE-time dependency: a syntax error in pool.gd —
## or an install without it — would stop this file compiling and take every brush in the scene down
## with it, which is exactly how the Phase 1 DLL failure presented. By path, missing water is a
## failed button press.
const POOL_SCRIPT := "res://addons/pasture_3d/connectors/pasture3d_pool.gd"
const STREAM_SCRIPT := "res://addons/pasture_3d/connectors/pasture3d_stream.gd"
## Group both of them join (mirrors Pasture3DWaterBody.POOL_GROUP), for the same reason. Named for
## the pool because it predates the split and is written into saved scenes.
const POOL_GROUP: StringName = &"pasture3d_pool"
## Group Pasture3DPoolManager joins (mirrors Pasture3DPoolManager::MANAGER_GROUP).
const WATER_MANAGER_GROUP: StringName = &"pasture3d_water_manager"
## Loop span (metres) below which a new pool is seeded with the pond profile instead of the lake
## one. A pond and a lake are different sea states, not one scaled — a 10 m pond carrying 25 m
## waves looks wrong before the user has touched anything. A starting point only: nothing
## re-derives it, so resizing the loop later never moves the profile out from under the user.
const POND_MAX_SPAN: float = 40.0
## The river preset. Not one of Pasture3DPool's Lake/Pond enum entries, because it is not
## drop-anywhere: it reads a flow direction out of ARRAY_COLOR that only a ribbon mesh writes.
const RIVER_MATERIAL := "res://addons/pasture_3d/extras/shaders/water/M_water_river.tres"

## The Add Water confirmation currently on screen for this brush, if any. See _prompt_add_pool.
var _pool_dialog: ConfirmationDialog = null


## The Add Water button.
##
## Returns the Pasture3DPool nodes created. An EMPTY return with a dialog on screen is the
## raise-brush path (§7.8): the press asks first and "Add Anyway" calls add_pool_now(). It asks
## rather than refuses, because a raised pool on a plateau is a real thing to author and the tool
## should make sure the user knows, not claim to know better.
func add_pool() -> Array:
	if not is_inside_tree():
		return []
	if brush_raises() and _prompt_add_pool():
		return []
	return add_pool_now()


## Create the pools, unconditionally — the no-raise path and the dialog's "Add Anyway" both land
## here. Idempotent per spline: pressing twice on a three-spline brush gives three pools, not six.
func add_pool_now() -> Array:
	if not is_inside_tree():
		return []
	var parent := get_parent()
	if parent == null:
		push_warning("Pasture3D: '%s' has no parent to add water beside." % name)
		return []
	if not ClassDB.class_exists("Pasture3DPoolManager"):
		push_error("Pasture3D: the water classes are missing from this build — cannot add water.")
		return []

	var targets: Array[Path3D] = []
	var skipped := PackedStringArray()
	for s in _water_source_splines():
		if pool_for_spline(s) != null:
			continue
		# The CURVE decides which kind of water this is, not the brush class: closed fills as a
		# lake, open becomes a river ribbon (§7.3). A Mound whose loop the user opened is a river,
		# and a Trough they closed is a moat, without either of them saying so anywhere else.
		var pts: int = s.curve.point_count if s.curve != null else 0
		var closed: bool = s.curve != null and s.curve.closed
		if pts < 2 or (closed and pts < 3):
			skipped.append(String(s.name))
			continue
		targets.append(s)
	if not skipped.is_empty():
		push_warning(("Pasture3D: no water added to %s — a loop needs at least 3 points and a "
			+ "river at least 2.") % ", ".join(skipped))
	if targets.is_empty():
		return []

	# Built before the pools so each one can be handed its manager directly, and so the whole
	# press — manager included — is a single undo step.
	var manager := find_pool_manager()
	var new_manager: Node = null
	if manager == null:
		new_manager = ClassDB.instantiate("Pasture3DPoolManager")
		new_manager.name = "Pasture3DPoolManager"
		manager = new_manager

	var pools: Array = []
	for s in targets:
		var p := _build_pool_for(s, manager)
		if p != null:
			pools.append(p)
	if pools.is_empty():
		return []

	var root := _water_scene_root()
	var ur := _editor_undo()
	if ur:
		ur.create_action("Add Water to %s" % name)
		ur.add_do_method(self, "_apply_add_water", pools, parent, root, new_manager)
		ur.add_undo_method(self, "_revert_add_water", pools, parent, new_manager)
		# The undo action owns the nodes while they are out of the tree, so redo re-adds these
		# same pools rather than silently rebuilding different ones.
		for p in pools:
			ur.add_do_reference(p)
		if new_manager != null:
			ur.add_do_reference(new_manager)
		ur.commit_action() # executes the do-method
	else:
		# No editor undo manager: a script driving the brush, or a headless run.
		_apply_add_water(pools, parent, root, new_manager)

	if Engine.is_editor_hint() and not pools.is_empty():
		var sel := EditorInterface.get_selection()
		sel.clear()
		sel.add_node(pools[0])
	return pools


## Put the press's nodes into the scene.
##
## One method rather than a pile of add_do_method steps, so the action has an explicit inverse
## instead of an implicit one — and so the revert can be exercised without an editor, since
## EditorUndoRedoManager does not exist in a headless run and an untestable undo is an undo that
## is wrong the first time someone presses Ctrl+Z.
##
## The manager goes in FIRST: pools register with it on entering the tree, and one that arrives to
## an empty scene registers with nothing.
func _apply_add_water(p_pools: Array, p_parent: Node, p_root: Node, p_new_manager: Node) -> void:
	if p_new_manager != null and is_instance_valid(p_new_manager) and p_new_manager.get_parent() == null:
		p_root.add_child(p_new_manager)
		p_new_manager.owner = p_root
	for p in p_pools:
		if not is_instance_valid(p) or p.get_parent() != null:
			continue
		p_parent.add_child(p)
		p.owner = p_root
		# Seeding the level reads global transforms, so it happens once the node is in the tree
		# and not on the detached one, where global_position is meaningless.
		p.fit_to_curve()


## Exact inverse of _apply_add_water. The nodes leave the tree but stay alive — the undo action
## holds them — so redo re-adds the same instances. Pools leave BEFORE the manager, so each one
## unregisters from a registry that still exists.
func _revert_add_water(p_pools: Array, p_parent: Node, p_new_manager: Node) -> void:
	for p in p_pools:
		if is_instance_valid(p) and p.get_parent() == p_parent:
			p_parent.remove_child(p)
	if p_new_manager != null and is_instance_valid(p_new_manager) and p_new_manager.get_parent() != null:
		p_new_manager.get_parent().remove_child(p_new_manager)


## The Pasture3DPool already filled from `path`, or null. What makes the button idempotent.
func pool_for_spline(path: Path3D) -> Node:
	if not is_inside_tree() or path == null:
		return null
	for n in get_tree().get_nodes_in_group(POOL_GROUP):
		if is_instance_valid(n) and n.get("source_spline") == path:
			return n
	return null


## The splines Add Water should follow. This brush's own, on every brush that carves with them.
##
## A hook rather than `_get_splines()` inline because the S6 presets do not carve with their own spline
## any more: a Ridge's or Trough's loop is the AREA and the line being carved is a child Pasture3DSpline.
## Add Water on one has to follow the line, or a Trough — whose whole documented relationship with
## Pasture3DStream is "press Add Water" — would build a moat around itself. See
## Pasture3DSplinePreset._water_source_splines and PASTURE3D_SPLINE_GRAPH_SPEC.md §12.2.
##
## What it does NOT change is the closed-versus-open rule in `_build_pool_for`. The curve still decides
## which kind of water this is; this only decides which curve is asked.
func _water_source_splines() -> Array:
	return _get_splines()


## The scene's water manager, or null. One per scene is the normal case; the first is the active
## one, which is the same rule Pasture3DPool and the C++ side use.
func find_pool_manager() -> Node:
	if not is_inside_tree():
		return null
	var found := get_tree().get_nodes_in_group(WATER_MANAGER_GROUP)
	return found[0] if not found.is_empty() else null


## True when this brush pushes terrain UP, so water authored in its loop would be buried inside the
## landform. The check is on the brush's EFFECTIVE sign and not its class, because every raise brush
## can be configured to carve and every carve brush to raise (§7.8). Public because Pasture3DPool
## re-asks it in its configuration warnings — changing a brush's blend mode AFTER the water exists
## is the case a creation-time dialog alone would miss, and it is the more likely one.
func brush_raises() -> bool:
	# A brush that writes nothing at all cannot bury anything, whatever its blend mode reads. Today this
	# is already false through the map-type test below, but only by accident of the default blend — the
	# rule is that it does not paint, so the rule is what is written.
	if not _paints():
		return false
	# A brush that does not write height cannot bury anything. Pasture3DSplat paints control/colour,
	# so it is silent here by construction rather than by being named in a list.
	if _map_type() != PASTURE_3D_MAPTYPE_HEIGHT:
		return false
	var blend := _get_blend_mode()
	if blend != BLEND_ADD and blend != BLEND_MAX:
		return false
	return not _raise_inverted()


## Whether this brush's stamp is flipped, so an ADD/MAX blend carves rather than raises. Subclasses
## whose inversion lives somewhere other than an `invert` property override this (Pasture3DPlow).
func _raise_inverted() -> bool:
	return get("invert") == true


## The `fill_offset` a pool created by this brush should start with, or NAN for "leave the default".
##
## On the base class because a brush that carves knows how deep its basin is and the water body does
## not — but only Pasture3DPond overrides it (see PASTURE3D_POND_WATER_OFFSET_SPEC.md §5). Giving
## every brush a water-level dial is a bigger decision; the hook is here for whoever makes it, the
## same way _region_coverage() is.
##
## NAN rather than -0.5 keeps the default in ONE place — Pasture3DWaterBody's own property — so a
## brush with no opinion cannot pin a stale default by restating it.
func _pool_fill_offset() -> float:
	return NAN


## Human-readable blend mode, for the dialog and the warning. Reads the subclass's own enum names so
## a brush that adds a mode does not need this updated.
func _blend_mode_name() -> String:
	const NAMES := ["REPLACE", "ADD", "MAX", "MIN"]
	var b := _get_blend_mode()
	return NAMES[b] if b >= 0 and b < NAMES.size() else str(b)


## Put the raise-brush confirmation on screen. Returns false when there is nothing to host it, in
## which case add_pool() proceeds: the dialog is a prompt, not a permission gate, and the created
## pool carries the same warning permanently (Pasture3DPool._get_configuration_warnings).
func _prompt_add_pool() -> bool:
	var host := _dialog_host()
	if host == null:
		return false
	# A second press while the first prompt is still up must re-raise that one, not stack another.
	# Godot refuses a second exclusive child of the same window outright ("the parent window
	# already has another exclusive child") and logs an error, so this is not merely tidiness.
	if is_instance_valid(_pool_dialog):
		_pool_dialog.grab_focus()
		return true
	var dlg := ConfirmationDialog.new()
	dlg.title = "Water inside a landform"
	dlg.dialog_text = ("'%s' raises terrain (blend_mode = %s).\n\nWater placed here will sit inside "
		+ "the landform and be hidden.\n\nAdd it anyway?") % [name, _blend_mode_name()]
	dlg.ok_button_text = "Add Anyway"
	dlg.cancel_button_text = "Cancel"
	dlg.confirmed.connect(add_pool_now)
	# One cleanup path, not one per way of dismissing: confirm hides the dialog too, so freeing on
	# "became invisible" covers OK, Cancel and Escape without double-freeing on any of them.
	dlg.visibility_changed.connect(func() -> void:
		if not dlg.visible:
			_pool_dialog = null
			dlg.queue_free())
	_pool_dialog = dlg
	host.add_child(dlg)
	dlg.popup_centered()
	return true


## Where a modal goes: the editor's own base control in-editor, the window root otherwise.
func _dialog_host() -> Node:
	if Engine.is_editor_hint():
		return EditorInterface.get_base_control()
	return get_tree().root if is_inside_tree() else null


## Where a newly created manager is parented, and what the new nodes are owned by so they persist
## when the scene is saved.
func _water_scene_root() -> Node:
	var root: Node = get_tree().edited_scene_root
	if root == null:
		root = get_tree().current_scene
	if root == null:
		root = get_parent()
	return root


## The water for `p_spline`, detached (the caller adds it inside the undo action).
##
## THE CURVE PICKS THE CLASS. A closed loop is a Pasture3DPool and an open channel is a
## Pasture3DStream, decided here, once, at creation. That used to be decided on every rebuild by
## the one node that could be either — so a Mound whose loop the user opened silently became a
## river, and a Trough they closed became a moat. It still does become one, but now it takes the
## Convert to Stream button rather than happening under them, and the class in the Scene dock says
## which kind of water it is.
func _build_pool_for(p_spline: Path3D, p_manager: Node) -> Node:
	var is_river: bool = p_spline.curve != null and not p_spline.curve.closed
	var path := STREAM_SCRIPT if is_river else POOL_SCRIPT
	var script: GDScript = load(path)
	if script == null:
		push_error("Pasture3D: could not load %s — cannot add water." % path)
		return null
	var pool: Node = script.new()
	pool.name = _pool_name_for(p_spline, is_river)
	pool.source_spline = p_spline
	# Above the is_river branch so it seeds BOTH kinds. A stream's fill_offset is only its
	# no-terrain fallback, but at creation there is nothing else to seed that fallback from, so the
	# brush's number is the best available answer. (Pushing it LATER is a different question — by
	# then the banks are answering; see Pasture3DPond._apply_water_offset.)
	#
	# Before the node is in the tree, which is where it has to be: _apply_add_water calls
	# fit_to_curve() on insertion and that reads fill_offset, so the seeded level comes out right
	# first time rather than needing a second press.
	var seed_fill := _pool_fill_offset()
	if is_finite(seed_fill):
		pool.fill_offset = seed_fill
	if is_river:
		# A river gets the river profile and the river shader, and its width comes from the channel
		# the brush carved — a Trough already knows how wide its bed is, so asking the user again
		# would be asking them to repeat themselves.
		# A built-in, so every manager answers it.
		pool.wave_profile = &"river_flow"
		pool.water_preset = 0 # River: a stream's presets are River / Custom, in that order
		pool.material = load(RIVER_MATERIAL)
		var bed = get("bed_half_width")
		if bed != null:
			pool.ribbon_half_width = float(bed)
		if p_manager != null:
			pool.manager = p_manager
		return pool
	pool.wave_profile = _seed_profile_for(p_spline)
	# Match the material to the sea state rather than leaving a pond on the lake preset: the pond
	# variant is a genuinely cheaper shader, not the lake one tinted differently.
	pool.water_preset = 1 if pool.wave_profile == &"pond_still" else 0
	if p_manager != null:
		pool.manager = p_manager
	return pool


## "<BrushName>Water" for a pool, "<BrushName>Stream" for a river, numbered per spline on a
## multi-spline brush so the pairing stays readable.
##
## The suffix follows the class because the Scene dock is where you look first: a Trough with a
## "TroughWater" beside it says nothing about which of the two kinds of water it is, and the two
## behave differently enough — one has banks and a flow direction, the other a level you drag —
## that the name is worth spending.
func _pool_name_for(p_spline: Path3D, p_is_river: bool) -> String:
	var suffix := "Stream" if p_is_river else "Water"
	var splines := _get_splines()
	if splines.size() <= 1:
		return "%s%s" % [name, suffix]
	return "%s%s%d" % [name, suffix, splines.find(p_spline) + 1]


## Starting profile for a new pool, chosen from the loop's size (§7.8 step 6). Both names are
## built-ins (Pasture3DPoolManager.get_builtin_profile_names()), so every manager answers them: one
## the user has re-profiled still has them, and one that overrides them answers with the override.
func _seed_profile_for(p_spline: Path3D) -> StringName:
	return &"lake_calm" if _spline_span(p_spline) >= POND_MAX_SPAN else &"pond_still"


## The larger XZ extent of a spline's loop, in metres. Taken from the footprint box with the
## brush's lateral padding removed, so it measures the loop the user drew and not its skirt.
func _spline_span(p_spline: Path3D) -> float:
	var box := _spline_footprint_aabb(p_spline)
	if box.size == Vector3.ZERO:
		return 0.0
	var pad := _total_padding() * 2.0
	return maxf(maxf(box.size.x - pad, box.size.z - pad), 0.0)


## ---- Geometry helpers (shared) ----

## Curve baked to a world-space polyline (Path3D transform applied).
##
## Falls back to the LOCAL transform when the spline is not in the tree, matching `graph_shape_path`.
## Every bake-path caller reaches this with the spline parented and live, but the Brush Stats readout does
## not: the inspector can read a property on a brush that is mid-construction or mid-duplication, and
## `Node3D.global_transform` does not merely return the wrong answer there — it pushes an error per call.
func _baked_world_points(path: Path3D) -> PackedVector3Array:
	var out := PackedVector3Array()
	if path.curve == null:
		return out
	var xf := path.global_transform if path.is_inside_tree() else path.transform
	# The FILLET lives here rather than in each brush's `_polygon_xz` so that every consumer of the
	# loop — the polygon, the footprint AABB, the dirty rects, the preview mask — sees one shape. A
	# fillet applied only where the polygon is built would stamp a rounded loop inside a square
	# footprint box, and the mismatch would show up as an unclearable rim, not as a wrong shape.
	for p in _bake_curve(path.curve).get_baked_points():
		out.append(xf * p)
	return out


## Both tangents this short (path-local metres) means the user is treating the point as a CORNER. Same
## threshold `editor_smooth_point` uses to decide which way its toggle goes, so "sharp enough to fillet"
## and "sharp enough that double-click will smooth it" are the same question.
const CORNER_TANGENT_EPS: float = 0.02


## The curve to actually bake: the authored one, or a filleted copy of it when `corner_radius` is set.
## Never the authored curve mutated — the gizmo, the undo history and the saved scene all keep the
## points the user placed, and only the stamped footprint rounds.
func _bake_curve(p_curve: Curve3D) -> Curve3D:
	if corner_radius <= 0.0 or not _has_corner_rounding():
		return p_curve
	return _filleted_curve(p_curve, corner_radius)


## A copy of `p_curve` with every sharp corner replaced by a circular arc of radius `p_radius`.
##
## Each corner point is dropped and two points take its place, one on each adjacent edge at the arc's
## tangent distance T = radius / tan(theta/2), with cubic handles of (4/3)·tan(sweep/4)·R pointing back
## at the old vertex — the standard cubic approximation of a circular arc. Points that already carry
## tangents are copied through untouched: the user shaped those, and a fillet radius is not an
## instruction to discard hand-authored curvature.
##
## T is clamped to half of each adjacent segment, so two corners sharing a short edge can never overrun
## each other and the loop cannot fold through itself at a large radius. The clamp is why the effective
## radius is recovered from the clamped T (`T * tan(theta/2)`) when sizing the handles, instead of
## trusting `p_radius`: on a clamped corner those two are different numbers.
func _filleted_curve(p_curve: Curve3D, p_radius: float) -> Curve3D:
	var closed := _is_closed()
	var pos: Array[Vector3] = []
	var tin: Array[Vector3] = []
	var tout: Array[Vector3] = []
	for i in range(p_curve.point_count):
		pos.append(p_curve.get_point_position(i))
		tin.append(p_curve.get_point_in(i))
		tout.append(p_curve.get_point_out(i))
	# ---- DROP THE WRAP DUPLICATE ----
	#
	# `_make_starter_curve` authors a closed square as FIVE points with the last repeating the first, so
	# every mound in an existing scene has one. That makes the wrap segment zero-length, and a fillet
	# that treats a zero-length neighbour as "no corner here" leaves exactly one corner sharp — the
	# shared start/end — while every other corner rounds. Adding points never fixes it, because the
	# duplicate is still there. The duplicate's `in` tangent belongs to the same corner as point 0's, so
	# it is carried over rather than discarded: a user who smoothed the closing handle keeps that shape.
	if closed:
		while pos.size() > 2 and pos[pos.size() - 1].distance_to(pos[0]) < 0.001:
			if tin[0].length() <= CORNER_TANGENT_EPS:
				tin[0] = tin[pos.size() - 1]
			pos.remove_at(pos.size() - 1)
			tin.remove_at(tin.size() - 1)
			tout.remove_at(tout.size() - 1)
	var n := pos.size()
	if n < 3:
		return p_curve
	var out := Curve3D.new()
	out.bake_interval = p_curve.bake_interval
	# `_is_closed()` is the brush's notion and it is what the rasteriser wraps on, so the filleted copy
	# follows it rather than the source curve's own flag — a loop the brush fills as a ring but whose
	# Curve3D.closed was never set would otherwise bake with a gap where the fillet joined.
	out.closed = true if closed else p_curve.closed
	for i in range(n):
		var p := pos[i]
		if tin[i].length() > CORNER_TANGENT_EPS or tout[i].length() > CORNER_TANGENT_EPS:
			out.add_point(p, tin[i], tout[i]) # already smooth; leave the user's shape alone
			continue
		# Walk past any further coincident points to find the neighbour that actually gives a direction.
		var prev_i := _fillet_neighbour(pos, i, -1, closed)
		var next_i := _fillet_neighbour(pos, i, 1, closed)
		if prev_i < 0 or next_i < 0:
			out.add_point(p, tin[i], tout[i]) # an open spline's endpoint is not a corner
			continue
		var v_prev := pos[prev_i] - p
		var v_next := pos[next_i] - p
		var l_prev := v_prev.length()
		var l_next := v_next.length()
		if l_prev < 0.001 or l_next < 0.001:
			out.add_point(p, tin[i], tout[i])
			continue
		var u_prev := v_prev / l_prev
		var u_next := v_next / l_next
		var theta := acos(clampf(u_prev.dot(u_next), -1.0, 1.0))
		if theta >= PI - 0.01 or theta <= 0.01:
			out.add_point(p, tin[i], tout[i]) # straight through, or doubled back — no corner to round
			continue
		var half := tan(theta * 0.5)
		var trim := minf(p_radius / half, minf(l_prev * 0.5, l_next * 0.5))
		if trim < 0.001:
			out.add_point(p, tin[i], tout[i])
			continue
		var eff_r := trim * half
		var k := (4.0 / 3.0) * tan((PI - theta) * 0.25) * eff_r
		var a := p + u_prev * trim
		var b := p + u_next * trim
		# `a` arrives along the straight run from the previous point (in = 0) and leaves toward the old
		# vertex; `b` arrives from the old vertex and leaves straight toward the next point (out = 0).
		out.add_point(a, Vector3.ZERO, -u_prev * k)
		out.add_point(b, -u_next * k, Vector3.ZERO)
	return out


## Index of the nearest neighbour of `p_i` in `p_dir` that is not coincident with it, or -1 when there
## is none (an open spline's endpoint). Skipping coincident points is what lets a corner survive a
## repeated vertex — the wrap duplicate above is the common one, but a double-click that dropped two
## points in the same place produces the same degenerate segment.
func _fillet_neighbour(p_pos: Array[Vector3], p_i: int, p_dir: int, p_closed: bool) -> int:
	var n := p_pos.size()
	var j := p_i
	for _step in range(n):
		j += p_dir
		if j < 0:
			if not p_closed:
				return -1
			j = n - 1
		elif j >= n:
			if not p_closed:
				return -1
			j = 0
		if j == p_i:
			return -1
		if p_pos[j].distance_to(p_pos[p_i]) >= 0.001:
			return j
	return -1


## World footprint of a spline: XZ bounds of its baked points padded by the brush's lateral reach.
## Y is given a wide nominal span; clear_layer_in_area uses XZ only.
func _spline_footprint_aabb(path: Path3D) -> AABB:
	var pts := _baked_world_points(path)
	if pts.is_empty():
		return AABB()
	var mn := Vector2(pts[0].x, pts[0].z)
	var mx := mn
	for p in pts:
		mn.x = minf(mn.x, p.x)
		mn.y = minf(mn.y, p.z)
		mx.x = maxf(mx.x, p.x)
		mx.y = maxf(mx.y, p.z)
	var pad := _total_padding()
	mn -= Vector2(pad, pad)
	mx += Vector2(pad, pad)
	return AABB(Vector3(mn.x, -10000.0, mn.y), Vector3(mx.x - mn.x, 20000.0, mx.y - mn.y))


## World footprint of only the changed sections of a spline (for fine-grained dirty-rect updates).
## When all points moved, or when point count changed, returns the whole spline footprint UNIONED with
## `p_prev_painted`. When only a subset of control points moved, bounds the curve spans surrounding those
## points in both current and previous cached positions.
##
## ---- WHY THE FALLBACK NEEDS THE PREVIOUSLY PAINTED BOX AND THE PARTIAL PATH DOES NOT ----
##
## The partial path re-derives where the spline WAS from `_curve_cache`, so it carries its own previous
## component and stays narrow — that is the whole 93x win, and unioning the last painted footprint into it
## would give the win straight back.
##
## The fallback path cannot do that. It is taken when nothing is known about which part moved, and the
## case that reaches it constantly is a NODE MOVE: `_moved_point_indices` compares LOCAL curve positions,
## which a node move leaves identical, so `_refresh_owner_rect` forces `moved_indices` empty via
## `snap_all` and lands here. `_curve_cache` cannot help either — its local positions transformed by the
## node's CURRENT transform give the new location, not the old one. So the last painted box is the only
## surviving record of where the terrain still holds this brush's cut, and without it the box clear only
## covers the new position: the brush paints correctly at its destination and leaves a full uncleared
## GHOST of itself behind, with no undo action recorded because the rect path is auto-refresh only.
func _spline_dirty_aabb(path: Path3D, moved_indices: PackedInt32Array,
		p_prev_painted: AABB = AABB()) -> AABB:
	if not is_instance_valid(path) or path.curve == null:
		return AABB()
	var n_pts := path.curve.point_count
	var reach := 0.0 if rect_ignores_edit_reach else _edit_reach()
	if moved_indices.is_empty() or moved_indices.size() >= n_pts or n_pts < 2 or is_inf(reach):
		var whole := _spline_footprint_aabb(path)
		# Neither may be merged blind: AABB.merge on a zero-size box drags the result out to the world
		# origin, which would clear half the terrain. A curve emptied of its points gives a zero `whole`
		# and the previous box is then the only thing worth clearing.
		if p_prev_painted.size == Vector3.ZERO:
			return whole
		if whole.size == Vector3.ZERO:
			return p_prev_painted
		return whole.merge(p_prev_painted)

	var pad := (0.0 if rect_ignores_padding else _total_padding()) + reach
	var mn := Vector2(INF, INF)
	var mx := Vector2(-INF, -INF)
	# A closed loop's first point also bounds the closing span from its LAST point, and clamping the
	# neighbour index at 0 left that span out of the box.
	var closed := (_is_closed() or path.curve.closed) and not rect_no_closed_wrap

	# Expand bounds from current points touching changed spans
	for idx in moved_indices:
		for k in _span_neighbours(idx, n_pts, closed):
			var wp := path.to_global(path.curve.get_point_position(k))
			mn.x = minf(mn.x, wp.x)
			mn.y = minf(mn.y, wp.z)
			mx.x = maxf(mx.x, wp.x)
			mx.y = maxf(mx.y, wp.z)
			var in_pos := path.to_global(path.curve.get_point_position(k) + path.curve.get_point_in(k))
			var out_pos := path.to_global(path.curve.get_point_position(k) + path.curve.get_point_out(k))
			mn.x = minf(mn.x, minf(in_pos.x, out_pos.x))
			mn.y = minf(mn.y, minf(in_pos.z, out_pos.z))
			mx.x = maxf(mx.x, maxf(in_pos.x, out_pos.x))
			mx.y = maxf(mx.y, maxf(in_pos.z, out_pos.z))

	# Also expand bounds from the PREVIOUS cached position AND TANGENTS of those same control points.
	# The cache holds [position, in, out] triples (see `_curve_point_array`), so the stride is 3 and the
	# bound is in points. The tangents belong here for the same reason as above and for one more: a
	# tangent that SHRANK reaches further in the old curve than in the new one, so leaving it out clears
	# less than was painted and strands the old cut.
	var prev: PackedVector3Array = _curve_cache.get(path.get_instance_id(), PackedVector3Array())
	if not prev.is_empty():
		var n_prev := prev.size() / 3
		for idx in moved_indices:
			for k in _span_neighbours(idx, n_prev, closed):
				var pp: Vector3 = prev[k * 3]
				for corner in [pp, pp + prev[k * 3 + 1], pp + prev[k * 3 + 2]]:
					var wp := path.to_global(corner)
					mn.x = minf(mn.x, wp.x)
					mn.y = minf(mn.y, wp.z)
					mx.x = maxf(mx.x, wp.x)
					mx.y = maxf(mx.y, wp.z)

	if mn.x == INF:
		return _spline_footprint_aabb(path)

	mn -= Vector2(pad, pad)
	mx += Vector2(pad, pad)
	return AABB(Vector3(mn.x, -10000.0, mn.y), Vector3(mx.x - mn.x, 20000.0, mx.y - mn.y))


## A box's XZ extent and size for trace marks, or "none" for an empty box.
func _aabb_xz_str(p_box: AABB) -> String:
	if p_box.size.x <= 0.0 and p_box.size.z <= 0.0:
		return "none"
	return "x[%.1f..%.1f] z[%.1f..%.1f] (%.0f x %.0f m)" % [p_box.position.x, p_box.end.x,
			p_box.position.z, p_box.end.z, p_box.size.x, p_box.size.z]


## Point `p_idx` and its neighbours on either side, the points bounding the spans it shapes. Wrapped on a
## closed loop, clamped on an open one. An index past the end (a removed point) is dropped.
func _span_neighbours(p_idx: int, p_n: int, p_closed: bool) -> PackedInt32Array:
	var out := PackedInt32Array()
	for k in [p_idx - 1, p_idx, p_idx + 1]:
		if p_closed and p_n > 0:
			k = posmod(k, p_n)
		if k >= 0 and k < p_n and not out.has(k):
			out.append(k)
	return out


## Snap a footprint AABB to the terrain grid → [min_x, max_x, min_z, max_z] (world XZ).
func _snapped_bounds(aabb: AABB, vs: float) -> Array:
	var min_x := floorf(aabb.position.x / vs) * vs
	var min_z := floorf(aabb.position.z / vs) * vs
	var max_x := ceilf((aabb.position.x + aabb.size.x) / vs) * vs
	var max_z := ceilf((aabb.position.z + aabb.size.z) / vs) * vs
	return [min_x, max_x, min_z, max_z]


## Increasing 0→1 ramp from an optional Curve, defaulting to smoothstep.
func _ramp(c: Curve, x: float) -> float:
	x = clampf(x, 0.0, 1.0)
	if c:
		return c.sample_baked(x)
	return smoothstep(0.0, 1.0, x)



## Number of samples in a profile LUT handed to the native rasteriser.
const RAMP_LUT_N: int = 256

## Bake `_ramp(c, x)` to a LUT so the native rasteriser evaluates the SAME ramp (curve or smoothstep
## default) without per-cell GDScript callbacks. Always full (never empty) so C++ just interpolates.
func _ramp_lut(c: Curve) -> PackedFloat32Array:
	var lut := PackedFloat32Array()
	lut.resize(RAMP_LUT_N)
	for i in range(RAMP_LUT_N):
		lut[i] = _ramp(c, float(i) / float(RAMP_LUT_N - 1))
	return lut


## NaN-aware separable 3-tap blur (returns the blurred copy — PackedFloat32Array is copy-on-write, so
## callers must reassign: `vals = _blur_grid(vals, gw, gh, passes)`).
##
## Forwards to Pasture3DGraphOps.blur_nan, which held a BYTE-IDENTICAL copy of the loop that used to live
## here. Two GDScript copies plus two C++ copies made four implementations of one kernel; the intended
## native+oracle duality is two, and this is the oracle half.
func _blur_grid(vals: PackedFloat32Array, gw: int, gh: int, passes: int) -> PackedFloat32Array:
	return Pasture3DGraphOps.blur_nan(vals, gw, gh, passes)


## Box widths approximating a Gaussian of `sigma` cells with `n` passes (Kovesi). Mirrors
## `raster_box_sizes` in src/pasture_3d_brush_raster.cpp — integers derived from sigma alone, which is
## what lets the oracle and the native rasteriser agree exactly rather than approximately.
func _blur_box_sizes(sigma: float, n: int) -> PackedInt32Array:
	var w_ideal := sqrt(12.0 * sigma * sigma / float(n) + 1.0)
	var wl := int(floor(w_ideal))
	if wl % 2 == 0:
		wl -= 1
	if wl < 1:
		wl = 1
	var wu := wl + 2
	var m_ideal := (12.0 * sigma * sigma - float(n * wl * wl) - float(4 * n * wl) - float(3 * n)) / float(-4 * wl - 4)
	var m := clampi(int(round(m_ideal)), 0, n)
	var out := PackedInt32Array()
	for i in range(n):
		out.append(wl if i < m else wu)
	return out


## A row/column sample with LINEAR EXTRAPOLATION past either end, rather than clamp-to-edge. Mirrors
## `raster_lin_sample`. This is what makes the blur inert at the grid border: a symmetric kernel is the
## identity on a linear function only if the samples read off the end continue the line. Clamping
## replicated the end value instead, which on a distance field (linear outside the loop) biased the
## border cells several metres high and left a step around the whole stamped rectangle.
func _blur_sample(vals: PackedFloat32Array, base: int, stride: int, n: int, i: int) -> float:
	if n <= 1:
		return vals[base]
	if i < 0:
		return vals[base] + float(i) * (vals[base + stride] - vals[base])
	if i >= n:
		var last := base + (n - 1) * stride
		return vals[last] + float(i - (n - 1)) * (vals[last] - vals[last - stride])
	return vals[base + i * stride]


## One separable box pass of half-width `r`. Mirrors `raster_box_pass`.
func _blur_box_pass(vals: PackedFloat32Array, gw: int, gh: int, r: int) -> PackedFloat32Array:
	if r < 1:
		return vals
	var inv := 1.0 / float(2 * r + 1)
	var tmp := PackedFloat32Array()
	tmp.resize(gw * gh)
	for y in range(gh):
		var row := y * gw
		var acc := 0.0
		for j in range(-r, r + 1):
			acc += _blur_sample(vals, row, 1, gw, j)
		# Store, THEN slide: the accumulator is seeded for the window centred on x == 0, so sliding
		# first would both double-count a sample and shift every output one cell along.
		for x in range(gw):
			if x > 0:
				acc += _blur_sample(vals, row, 1, gw, x + r)
				acc -= _blur_sample(vals, row, 1, gw, x - r - 1)
			tmp[row + x] = acc * inv
	var out := PackedFloat32Array()
	out.resize(gw * gh)
	for x in range(gw):
		var acc2 := 0.0
		for j in range(-r, r + 1):
			acc2 += _blur_sample(tmp, x, gw, gh, j)
		for y in range(gh):
			if y > 0:
				acc2 += _blur_sample(tmp, x, gw, gh, y + r)
				acc2 -= _blur_sample(tmp, x, gw, gh, y - r - 1)
			out[y * gw + x] = acc2 * inv
	return out


## Crease smoothing on a signed distance field: blur by `p_metres` and return
## [PackedFloat32Array field, float max_inside], matching `_signed_distance_field`'s shape so a caller
## can hand one straight into the other. `max_inside` is RECOMPUTED rather than carried over — the dome
## normalises on it and a smoothed field peaks lower. Oracle for `raster_blur_field`.
func _blur_field(p_field: PackedFloat32Array, gw: int, gh: int, p_metres: float, vs: float) -> Array:
	var out := p_field
	if p_metres > 0.0 and vs > 0.0 and gw * gh > 0:
		for w in _blur_box_sizes(p_metres / vs, 3):
			out = _blur_box_pass(out, gw, gh, (w - 1) / 2)
	var max_inside := 0.0
	for v in out:
		if v > max_inside:
			max_inside = v
	return [out, max_inside]


## THE FOOTPRINT CREASE, the other half of `crease_smoothing`. Oracle for `raster_crease_profile_build`.
##
## Blurring the distance field cannot round the crease where the brush meets the ground, and the reason is
## the same one that makes that blur safe: across the rim the field is LINEAR, so a symmetric kernel is the
## identity there. The rim crease is not in the field at all. It is in the profile as a function of
## distance — flat 0 outside, rising from the rim inward — and that kink, swept along the outline, is the
## hard line you see.
##
## So the profile gets blurred too, in ONE dimension, with the same three box passes. `p_raw` is tabulated
## at one sample per cell out to `p_d_hi` (the largest distance any caller will read), blurred, and read
## back by `_crease_profile_at`. Consequences worth stating, because they are the design:
##   - the brush reaches the kernel's REACH past its outline and no further — the kernel is compact, and
##     that reach is exactly what `_crease_blur_reach` already pads the grid by;
##   - where the profile is flat or linear over the kernel (a plateau, a cone's flank) the blur is again
##     the identity, so what moves is the rim and the ramp's shoulder, and nothing else;
##   - a radius whose kernel is the identity returns [] rather than a table, so 0 metres is still the
##     original bake bit for bit rather than a round trip through an interpolated table.
##
## Returns [] (no smoothing to do) or [table, d0, inv_h] for `_crease_profile_at`.
func _crease_profile_table(p_raw: Callable, p_d_hi: float, p_vs: float) -> Array:
	if crease_smoothing <= 0.0 or p_vs <= 0.0:
		return []
	var reach := 0
	for w in _blur_box_sizes(crease_smoothing / p_vs, 3):
		reach += (w - 1) / 2
	if reach < 1:
		return []
	# Two cells past the kernel's reach at both ends, so the linear extrapolation the blur reads off each
	# end only ever continues a flat zero (outside) or the profile's own tail.
	var pad := reach + 2
	var hi := maxi(int(ceil(maxf(p_d_hi, 0.0) / p_vs)), 1)
	var count := hi + 2 * pad + 1
	var tab := PackedFloat32Array()
	tab.resize(count)
	for k in range(count):
		var d := float(k - pad) * p_vs
		tab[k] = 0.0 if d <= 0.0 else float(p_raw.call(d))
	tab = _blur_field(tab, count, 1, crease_smoothing, p_vs)[0]
	return [tab, -float(pad) * p_vs, 1.0 / p_vs]


## Read a `_crease_profile_table` at a signed distance (positive inside). Mirrors `RasterCreaseProfile::at`.
func _crease_profile_at(p_table: Array, p_d: float) -> float:
	var tab: PackedFloat32Array = p_table[0]
	var t: float = (p_d - float(p_table[1])) * float(p_table[2])
	if t <= 0.0:
		return tab[0]
	var i := int(t)
	var last := tab.size() - 1
	if i >= last:
		return tab[last]
	var f := t - float(i)
	return tab[i] * (1.0 - f) + tab[i + 1] * f


## True when the native C++ rasteriser for `method` is available (post-Round-2 build). Falls back to the
## GDScript reference loop otherwise.
func _native_raster(method: String) -> bool:
	return not force_gdscript_raster and not _stack_forces_gdscript() \
			and terrain != null and terrain.data != null and terrain.data.has_method(method)


## True when the stack carries an op the native rasteriser cannot run, so the whole stamp must take the
## GDScript path. The native side now runs a Pasture3DNodeGraph (a BrushModStep::GRAPH in
## pasture_3d_brush_raster.cpp) as long as every node in the graph is one it implements — so a graph forces
## GDScript ONLY when it uses an op the native whole-graph evaluator does not know
## (`graph.native_supported()`), which would otherwise be silently dropped. See
## PASTURE3D_TERRAIN_GRAPH_SPEC.md (native grid-pass interleave).
func _stack_forces_gdscript() -> bool:
	if not _supports_modifiers():
		return false
	for m in modifiers:
		if m != null and m.is_active() and m.forces_gdscript(self):
			return true
	return false


## True when the native stamp_road_line is a COMPLETE answer for this stack: exactly one active modifier
## and it is the road grader.
##
## stamp_road_line writes the graded surface into the layer itself and returns; it has no way to compose
## with a second modifier, because the second modifier expects an amplitude/profile grid to transform and
## the native road path never materialises one. So a stack with anything else in it goes back to GDScript
## in its entirety, which is slower and correct, rather than the extra modifier being dropped in silence.
##
## Dropping it silently is exactly the failure the comment removed from _stack_forces_gdscript warned
## about: the brush paints, nothing errors, and the noise or erosion step the user added simply has no
## effect with nothing said about why.
##
## A ROAD IN A JUNCTION IS THE SAME KIND OF INCOMPLETENESS, for the same reason, and that is why it is
## answered here rather than beside the fast path. `stamp_road_line` grades the corridor and writes the
## result into the layer in one call; there is no point between the grade and the write where the
## junction footprint could be laid over it. And the footprint is not the corridor's to compute: it comes
## from `Pasture3DRoadNetwork.junction_surface`, interpolated over the same triangle fan the polygon MESH
## uses, so that ground and mesh are one definition read twice. Reimplementing that fan in the kernel
## would make it two definitions that agree to a tolerance, and a tolerance there is road surface showing
## through the terrain.
##
## So a junctioned road bakes in GDScript, entirely — slower, and correct. That is the same trade the
## modifier-stack rule above makes, and the alternative is the failure it warns about: the brush paints,
## nothing errors, and `grade_junction_footprints` simply has no effect with nothing said about why.
##
## This is the ONE place the question is answered. _paint_flat_footprint gates its fast path on it too,
## so the decision to take the native branch and the decision to allow it cannot drift apart.
func _road_native_is_complete() -> bool:
	var active := 0
	var road := 0
	for m in modifiers:
		if m != null and m.is_active():
			active += 1
			if m.op() == &"road":
				road += 1
	if active != 1 or road != 1:
		return false
	if self is Pasture3DRoadBrush:
		var rb := self as Pasture3DRoadBrush
		var net := rb.road_network()
		if net != null and not net.junctions_for(rb.road_key()).is_empty():
			return false
	return true


## Grid of the height of layers BELOW this brush's own, over the spline grid (origin min_x/min_z, step vs,
## gw*gh). The native rasterisers sample this instead of the full terrain so features don't climb each
## other / their own layer. Empty when there's no lower layer or the API is absent → the rasteriser then
## falls back to the live height (only where no lower layer covers, i.e. no terrain → nothing painted).
func _base_below_grid(min_x: float, min_z: float, vs: float, gw: int, gh: int) -> PackedFloat32Array:
	if not is_configured():
		return PackedFloat32Array()
	var lid := _layer_id_now()
	if lid > 0 and terrain.data.has_method("composite_height_below"):
		if read_past_base_row and _layer_owner.begins_with(LAYER_BRUSH_OWNER_PREFIX):
			var base_row: int = terrain.data.get_layer_stack().find_layer_by_owner(_layer_owner + "#base")
			if base_row >= 0:
				lid = base_row
		return terrain.data.composite_height_below(lid, min_x, min_z, vs, gw, gh)
	return PackedFloat32Array()


## Gate control (LB-P): a Layer member's stack reads the ground below its Layer's BASE row, skipping the base.
var read_past_base_row: bool = false
## Gate control (LB-I clipping): a rect bake ignores the box a re-solved base moved.
var rect_ignores_base_change: bool = false
## Gate control (BrushAccumulationGate [L]): trust the cached `_layer_id` even after a row delete/move shifted it.
var seat_trusts_cached_layer_id: bool = false
## Gate control ([S]): the stamp cache key leaves out the ground below, so a moved ground replays old heights.
var stamp_key_ignores_below: bool = false
## Gate control ([E]/[G]): a stale Frozen cache is served as its old absolute heights, not rebased.
var stale_cache_pins_absolute: bool = false


## This brush's row as the stack has it NOW. `_layer_id` is a stack index cached at the last bake, and a row
## deleted or moved below it since (the dock, a Layer brush pairing its rows) leaves it pointing one row off —
## at this brush's own row, whose height a "below" read then includes, and a snap climbs. After a reload it is
## -1, which read the full composite for the same result. One get_layer per call while it is right; a lookup
## by owner only when it is not. -1 when the brush has no row yet (nothing of its own to exclude).
func _layer_id_now() -> int:
	if seat_trusts_cached_layer_id or _layer_owner == "" or not is_configured() \
			or not terrain.data.has_method("get_layer_stack"):
		return _layer_id
	var st = terrain.data.get_layer_stack()
	if st == null:
		return _layer_id
	if _layer_id > 0 and _layer_id < st.get_layer_count():
		var ly = st.get_layer(_layer_id)
		if ly != null and ly.get_owner_id() == _layer_owner:
			return _layer_id
	return st.find_layer_by_owner(_layer_owner)


## Height of the layers below this brush's, at a world position (snap + the GDScript fallback rasteriser).
## Falls back to the full composited height where no lower layer covers (or the API is absent).
## Answers NAN when there is no terrain at all. A brush parented outside the Pasture3D node never gets
## one (see _terrain_ancestor), and its points are still editable — dragging one with snap_to_surface on
## reaches here from brush_gizmo._set_subgizmo_transform. Both editor callers (that one and
## editor_plugin's Ctrl-click add) already test is_finite; every other caller runs inside a bake, which
## does not start without is_configured, so NAN cannot reach it.
func _base_height_below(pos: Vector3) -> float:
	if not is_configured():
		return NAN
	var lid := _layer_id_now()
	if lid > 0 and terrain.data.has_method("get_height_below"):
		# No full-composite fallback while the row exists: the Base row covers every region, so NaN here means
		# no region, where the composite is NaN too — and any other NaN must not become this brush's own top.
		return terrain.data.get_height_below(lid, pos)
	return terrain.data.get_height(pos)


## Regions this brush's splines reach into that do not exist, and the total it spans.
## Returns [missing, spanned].
##
## Both native write paths drop cells with no region under them and neither says so
## ([pasture_3d_brush_raster.cpp:343](src/pasture_3d_brush_raster.cpp:343), and the matching skip in
## `_apply_stamp_block`). That is the right behaviour — a brush must not invent terrain — but at scale
## it is silent data loss: at the 256 m default a 2 km loop spans 121 regions, so a big water body
## reaching past the edge of the built world carves only the part that happens to be covered, and looks
## like a brush that half-works. Counting them is what lets a subclass say so.
##
## XZ only, like every other footprint test here. Returns [0, 0] when there is nothing to measure, so a
## caller can treat "no splines" and "fully covered" the same way.
func _region_coverage() -> Array:
	if terrain == null or terrain.data == null or not is_inside_tree():
		return [0, 0]
	if not terrain.data.has_method("has_regionp"):
		return [0, 0]
	var rs: float = float(terrain.region_size) * terrain.vertex_spacing
	if rs <= 0.0:
		return [0, 0]
	var seen := {}
	var missing := 0
	for s in _get_splines():
		var a := _spline_footprint_aabb(s)
		if a.size == Vector3.ZERO:
			continue
		var rx0 := int(floor(a.position.x / rs))
		var rx1 := int(floor((a.position.x + a.size.x) / rs))
		var rz0 := int(floor(a.position.z / rs))
		var rz1 := int(floor((a.position.z + a.size.z) / rs))
		for rx in range(rx0, rx1 + 1):
			for rz in range(rz0, rz1 + 1):
				var key := Vector2i(rx, rz)
				if seen.has(key):
					continue
				seen[key] = true
				if not terrain.data.has_regionp(Vector3((rx + 0.5) * rs, 0.0, (rz + 0.5) * rs)):
					missing += 1
	return [missing, seen.size()]


## ---- Relief material support (PASTURE3D_PLOW_RELIEF_MATERIAL_SPEC.md, PASTURE3D_MOUND_RELIEF_SPEC.md) ----
##
## Shared by every brush that can stamp a Pasture3DReliefMaterial. These lived on Pasture3DPlow until
## Pasture3DMound became the second host; nothing here reads a plow-specific member, and the three that
## need a material take it as an argument rather than reaching for an `relief` property the base has no
## business knowing about.

## Samples per cycle a periodic feature needs before meshing and LOD stop resolving it. Four is the
## practical floor: two is Nyquist, which reconstructs a frequency but not a recognisable profile.
const PERIOD_SAMPLES_MIN := 4.0


## True when the compiled program reads the ground beneath it — any gated op, or any SCREE. The terrain
## field grids cost O(cells) to build, so a material that ignores them must not pay for them.
func _needs_terrain_fields(ops: PackedInt32Array) -> bool:
	for i in range(ops.size() / Pasture3DReliefMaterial.OP_STRIDE):
		var o := i * Pasture3DReliefMaterial.OP_STRIDE
		if ops[o + 2] >= 0 or ops[o] == Pasture3DReliefMaterial.Op.SCREE:
			return true
		# A GROUND_ALTITUDE band reads `alt` out of the below-layer set, so it needs the fields even
		# though it carries no selector.
		if _band_source_of(ops, i) == Pasture3DReliefMaterial.BandSource.GROUND_ALTITUDE:
			return true
	return false


## True when this brush generates a shape of its own that a selector or a band op can read — a Mound's
## dome, and later a Ridge's crest section. False on the hosts whose output IS their shape (Plow, Splat)
## and on Sim, which is a transform over a surface rather than a landform.
##
## Overridden rather than sniffed from the class so a new landform host opts in deliberately: the field
## has to be BUILT by that host's rasteriser, and a host that answers yes without building it would gate
## everything to zero with no warning at all — the exact failure this method exists to report.
func _offers_host_profile() -> bool:
	return false


## The BandSource a PROFILE band op carries, or ACCUMULATOR for every op that is not one. One place that
## knows the flag packing, so the two predicates below and any future reader cannot disagree about it.
func _band_source_of(ops: PackedInt32Array, i: int) -> int:
	var o := i * Pasture3DReliefMaterial.OP_STRIDE
	if (ops[o] != Pasture3DReliefMaterial.Op.TERRACE
			and ops[o] != Pasture3DReliefMaterial.Op.STRATIFY):
		return Pasture3DReliefMaterial.BandSource.ACCUMULATOR
	return ((ops[o + 3] & Pasture3DReliefMaterial.FLAG_BAND_MASK)
			>> Pasture3DReliefMaterial.FLAG_BAND_SHIFT)


## True when the compiled program reads the HOST BRUSH'S OWN generated profile — either through a selector
## whose Field Source is Host Profile, or through a TERRACE / STRATIFY banding it.
##
## Only landform brushes can answer yes; a Pasture3DPlow never builds the field, so a program asking for it
## there reads a defined zero and the brush warns. Kept beside _needs_terrain_fields because the two are
## the same kind of question over the same program, and a caller almost always asks both.
func _needs_host_fields(ops: PackedInt32Array, op_selectors: PackedFloat32Array) -> bool:
	var stride := Pasture3DReliefMaterial.SELECTOR_STRIDE
	for i in range(ops.size() / Pasture3DReliefMaterial.OP_STRIDE):
		var o := i * Pasture3DReliefMaterial.OP_STRIDE
		# BOTH gate slots. A material selector landing in the second one (spec §16.3) reads the host
		# profile exactly as it would in the first, and a predicate that only looked at the first would
		# leave the field unbuilt — which gates everything to zero with no warning, the failure
		# _offers_host_profile exists to make loud.
		for slot in [2, Pasture3DReliefMaterial.OP_GATE_2]:
			var sid := ops[o + slot]
			if sid < 0:
				continue
			var b := sid * stride + Pasture3DReliefMaterial.SELECTOR_FIELD_SOURCE
			if (b < op_selectors.size()
					and int(op_selectors[b]) == Pasture3DTerrainMask.FieldSource.HOST_PROFILE):
				return true
		if _band_source_of(ops, i) == Pasture3DReliefMaterial.BandSource.HOST_PROFILE:
			return true
	return false



# ---------------------------------------------------------------------------------------------------
# The modifier stack (PASTURE3D_BRUSH_EROSION_SPEC.md §6). An ordered, saveable list of operations
# applied to this brush's OWN output grid, after its profile is rasterised and before that grid is
# composited into the terrain layer.
#
# See Pasture3DNode's header for the POINT / FIELD split the whole thing rests on. This half is
# the host side: compile the list once per bake, and — on the GDScript oracle path — run it.
# ---------------------------------------------------------------------------------------------------

## The stack. Declared as a plain var and surfaced through `_get_property_list` rather than as an
## `@export`, so it lands at the BOTTOM of the inspector, after the subclass's own shape properties. A
## pipeline reads in order, and the order it reads in should be the order it runs in — a base-class
## `@export` would have put it above every property it consumes.
## Replace the stack with `p_stack` (same length, graph modifiers swapped for per-brush copies) without the
## setter's re-bake. See `Pasture3DBrushGraphRow.unshare_graph_mods`.
func swap_modifiers_silently(p_stack: Array[Pasture3DNode]) -> void:
	_bind_modifiers(modifiers, false)
	modifiers.assign(p_stack)
	_bind_modifiers(modifiers, true)


var modifiers: Array[Pasture3DNode] = []:
	set(v):
		_bind_modifiers(modifiers, false)
		modifiers = v
		_bind_modifiers(modifiers, true)
		# Unconditional here, unlike `_on_modifier_changed`: the list itself changed length or contents,
		# so the rows and the Mask Preview Source dropdown both have to be rebuilt anyway.
		_stack_names_cache = _stack_names()
		_stack_ui_signature = _inspector_rebuild_signature()
		notify_property_list_changed()
		_queue_mask_preview()
		_schedule_refresh()
		update_configuration_warnings()

## Extra metres of terrain drawn into the working grid around each loop, so the modifier stack has ground
## OFF the loop to work on. The brush's own profile still stops at the loop edge (§6.8's NaN outside is
## unchanged there); this only widens the grid on every side and seeds the widened band with the REAL
## surface below. Its reason for existing is erosion: with a margin, the sediment an Erosion modifier
## carries off the flanks has somewhere to deposit, forming a skirt that blends the brush into the
## surrounding landscape instead of ending in the hard cut §6.8 leaves. 0 keeps the historical footprint
## (loop + `_padding()`'s ~2 m technical pad) and the exact no-margin, drainage-divide behaviour §6.8
## measured. Surfaced through `_get_property_list` (Modifiers group) so it only shows on hosts that run the
## stack. See PASTURE3D_BRUSH_EROSION_SPEC.md §6.8.
## Below this movement (metres) a margin cell counts as untouched by the stack and goes back to being a
## no-write, so an unworked skirt zone does not stamp the base surface across the widened box.
const MODIFIER_MARGIN_EPS := 0.001

var modifier_margin: float = 0.0:
	set(v):
		v = maxf(v, 0.0)
		if v == modifier_margin:
			return
		modifier_margin = v
		# The footprint AABB — and so the grid extent — just changed, which makes every cached stamp the
		# wrong size to reuse. Drop them and take the full-repaint path.
		_stamp_cache.clear()
		_schedule_refresh()

## LIVE PREVIEW RESOLUTION: how coarse this brush's LIVE erosion and graph modifiers solve while you edit
## (0 Full, 1 Half, 2 Quarter). Only the stack's solvers run coarse, and only their change is upsampled,
## so the outline, the profile and every Noise/Relief modifier stay full resolution. Frozen modifiers, Bake
## and Bake All Brushes always solve at full resolution. GDScript-rasteriser brushes ignore it.
var live_preview_resolution: int = 0:
	set(v):
		v = clampi(v, 0, 2)
		if v == live_preview_resolution:
			return
		live_preview_resolution = v
		_stamp_cache.clear()
		_schedule_refresh()

## Bake Scale: evaluate Noise, Relief and Terrain Graph modifiers on a grid 1x / 2x / 4x coarser and
## interpolate back. Faster bakes, and it applies to the FINAL bake too (Frozen, Bake, Bake All).
## [b]Warning:[/b] this changes the output, not just its sharpness. Fine detail below the coarse cell
## size is lost, and a graph containing a solver (Erosion, Salève, Stream Log…) routes water on the coarse
## grid, so its channels form in different places than at 1x. The brush outline and falloff stay full
## resolution. Refused when the stack holds an Erosion or Smooth modifier; Noise/Relief are capped so
## the finest period keeps PERIOD_SAMPLES_MIN samples. GDScript-rasteriser brushes ignore it.
## The index is log2 of the factor. Brushes offer up to 4x; the Layer brush also offers 8x and 16x.
var bake_scale: int = 0:
	set(v):
		v = clampi(v, 0, _max_bake_scale_index())
		if v == bake_scale:
			return
		bake_scale = v
		_stamp_cache.clear()
		_schedule_refresh()


## The lattice spacing, in cells, this stack's point modifiers are evaluated at on this bake. 1 when Bake
## Scale is off, when the stack holds anything but Noise/Relief, or when the cap leaves nothing coarser.
func _effective_bake_scale() -> int:
	return int(_bake_scale_report()["scale"])


## The coarsest Bake Scale index this host offers (log2 of the factor). A brush's stack spans one feature,
## so 4x is the limit; the Layer brush overrides it for landscape-wide noise.
func _max_bake_scale_index() -> int:
	return 2


## The inspector's Bake Scale choices, up to `_max_bake_scale_index()`.
func _bake_scale_hint() -> String:
	var names := PackedStringArray()
	for i in range(_max_bake_scale_index() + 1):
		names.append("%dx" % (1 << i))
	return ",".join(names)


## `{scale, requested, blocker, finest}` — the reasoning `_effective_bake_scale` and the warning share.
func _bake_scale_report() -> Dictionary:
	var requested := 1 << clampi(bake_scale, 0, _max_bake_scale_index())
	var rep := {"scale": 1, "requested": requested, "blocker": "", "finest": 0.0}
	if requested == 1 or not _supports_modifiers():
		return rep
	var finest := 0.0
	for m in modifiers:
		if m == null or not m.is_active():
			continue
		var period := 0.0
		if m is Pasture3DNodeRelief:
			period = _relief_finest_period(m.material)
		elif m is Pasture3DNodeNoise:
			var fnl: FastNoiseLite = m.noise
			if fnl != null and fnl.frequency > 0.0:
				period = 1.0 / fnl.frequency
		elif m is Pasture3DNodeGraph:
			pass # allowed by choice, output change and all — see `bake_scale`
		else:
			rep["blocker"] = m.display_name() if m.has_method("display_name") else str(m.op())
			return rep
		if period > 0.0 and (finest <= 0.0 or period < finest):
			finest = period
	rep["finest"] = finest
	var vs := terrain.vertex_spacing if is_instance_valid(terrain) else 1.0
	var s := requested
	while s > 1 and finest > 0.0 and float(s) * vs * PERIOD_SAMPLES_MIN > finest:
		s /= 2
	rep["scale"] = s
	return rep


## True while the deferred driver re-runs its bake after a solve (pass 2+). See `_refresh_owner_rect`.
var _deferred_repass := false
## Gate control: always run pass 2, even when every solve matches what pass 1 painted.
var repass_always := false
## How many driver runs ended after pass 1 because nothing they solved would change the ground.
var repass_skips := 0
## Largest |solve - preview| still counted as a match, in metres. Under the bake probe's 1 mm "moved".
const REPASS_MATCH_EPS := 1e-4


## True when the run's solves would paint exactly what pass 1 painted in their place: no erosion pending,
## and every graph solve equal (within REPASS_MATCH_EPS) to the stale answer pass 1 served for it. A graph
## with channel sinks never matches, since its sinks publish the new fields only on pass 2.
func _solves_match_preview(p_graph: Array, p_erosion: Array) -> bool:
	if p_graph.is_empty() or not p_erosion.is_empty():
		if Pasture3DBakeTrace.enabled:
			Pasture3DBakeTrace.mark("%s: pass 2 needed: %d graph solve(s), %d erosion solve(s) pending" % [
					name, p_graph.size(), p_erosion.size()])
		return false
	for st: Dictionary in p_graph:
		if not st.has("served_cache") or not st.has("zo") or st.has("tap_keys"):
			if Pasture3DBakeTrace.enabled:
				Pasture3DBakeTrace.mark("%s: pass 2 needed: graph %s %s" % [name,
						st["mod"].display_name() if st.has("mod") else "?",
						"has channel sinks" if st.has("tap_keys") else (
						"has no solved answer" if not st.has("zo") else
						"was not previewed on pass 1 (no stale answer to compare)")])
			return false
		var worst: float = Pasture3DUtil.stale_serve_worst(st["zo"], st["z"], st["served_cache"],
				st["served_cache_z"])
		if Pasture3DBakeTrace.enabled:
			Pasture3DBakeTrace.mark("%s: graph solve vs pass 1 preview over %dx%d cells: worst %.6f m" % [
					name, int(st.get("gw", 0)), int(st.get("gh", 0)), worst])
		if not (worst <= REPASS_MATCH_EPS):
			return false
	return true

## Set by Bake / Bake All: every step solves full-res until the next edit arms a refresh.
var _preview_full_res := false

## Whether the last bake of this brush ran any step coarse. Stored, so a scene saved mid-preview still
## warns when it is reopened.
var _preview_coarse_baked := false


## The cell-size multiplier one modifier solves at on this bake: 1 unless it is Live and previewing.
func _preview_scale_for(p_mod: Pasture3DNode) -> int:
	if (live_preview_resolution == 0 or _preview_full_res or _erosion_suppress
			or p_mod.evaluation == Pasture3DNode.Evaluation.FROZEN):
		return 1
	return 2 if live_preview_resolution == 1 else 4


func _note_preview_coarse(p_coarse: bool) -> void:
	if p_coarse == _preview_coarse_baked:
		return
	_preview_coarse_baked = p_coarse
	update_configuration_warnings()


## Last Mask Preview Source list, and last set of modifier names. Not exported — they are comparison
## caches, and a stale one after a scene load costs at most one extra rebuild.
var _stack_ui_signature: PackedStringArray = PackedStringArray()
var _stack_names_cache: PackedStringArray = PackedStringArray()


## True when this brush's rasteriser actually RUNS the stack. False hides the property entirely rather
## than shipping a slot that silently does nothing — the same reason `_offers_host_profile` is an
## opt-in override and not a class sniff.
##
## Phase 3a wires exactly one host: Pasture3DMound. The others keep their own noise / relief / smoothing
## properties until their rasterisers are converted, which is a separate piece of work with its own gates
## (§6.6 — Pasture3DPlow in particular cannot lose `relief` without losing its Source enum).
func _supports_modifiers() -> bool:
	return false


func _has_relief_modifier() -> bool:
	for m in modifiers:
		if m is Pasture3DNodeRelief and m.is_active():
			return true
	return false


## Connect or disconnect every modifier's `changed`, so editing one re-bakes. Nested resources do not
## propagate `changed` on their own; each modifier forwards its own children's (a Relief modifier's
## material, a Noise modifier's FastNoiseLite) through `_touch`.
func _bind_modifiers(p_list: Array, p_connect: bool) -> void:
	for m in p_list:
		if m == null:
			continue
		var live: bool = m.changed.is_connected(_on_modifier_changed)
		if p_connect and not live:
			m.changed.connect(_on_modifier_changed)
		elif not p_connect and live:
			m.changed.disconnect(_on_modifier_changed)
		if m is Pasture3DNodeGraph:
			var sl: bool = m.sinks_edited.is_connected(_on_graph_sinks_edited)
			if p_connect and not sl:
				m.sinks_edited.connect(_on_graph_sinks_edited)
			elif not p_connect and sl:
				m.sinks_edited.disconnect(_on_graph_sinks_edited)


## Graph modifiers whose sinks wait for `_flush_graph_sink_reruns`, keyed by instance id.
var _pending_sink_reruns: Dictionary = {}


## A colour that only a sink reads was edited (Pasture3DNodeGraph.sinks_edited). Re-run that modifier's sink
## pass over the surface its graph last read -- no raster, no solve. Coalesced to once per frame, because
## a colour picker emits per mouse move.
func _on_graph_sinks_edited(p_mod: Pasture3DNodeGraph) -> void:
	if p_mod == null or not modifiers.has(p_mod):
		return
	if p_mod.evaluation == Pasture3DNode.Evaluation.FROZEN and not force_sinks_on_served:
		# Frozen: the colour shows on the next Bake, like every other edit to a frozen graph.
		p_mod.set_stale(true)
		return
	if _pending_sink_reruns.is_empty():
		_flush_graph_sink_reruns.call_deferred()
	_pending_sink_reruns[p_mod.get_instance_id()] = p_mod


func _flush_graph_sink_reruns() -> void:
	var mods: Array = _pending_sink_reruns.values()
	_pending_sink_reruns.clear()
	for m in mods:
		_rerun_graph_sinks(m)


## Returns true when the sink pass ran; false when there was nothing to run it over. A bake in flight needs
## nothing from here: it ends in `_run_stack_graph_sinks`, which reads the colours as they are then.
func _rerun_graph_sinks(p_mod: Pasture3DNodeGraph) -> bool:
	if p_mod == null or p_mod.graph == null or not p_mod.is_active() or not modifiers.has(p_mod):
		return false
	if not terrain or not terrain.data:
		return false
	if p_mod.last_gw <= 0 or p_mod.last_gh <= 0 \
			or p_mod.last_input_surface.size() != p_mod.last_gw * p_mod.last_gh:
		# Never baked this session, so there is no surface to paint over. A normal bake records one and
		# runs the sinks with it; same gate as any other modifier edit.
		_on_modifier_changed()
		return false
	p_mod.stamp_params(self)
	_run_graph_sinks(p_mod.graph, p_mod.last_gw, p_mod.last_gh, p_mod.last_rect, p_mod.last_input_surface,
			p_mod.sink_taps_for(p_mod.last_input_surface, p_mod.last_gw, p_mod.last_gh))
	_run_graph_runtime_sinks(p_mod.graph, p_mod.last_gw, p_mod.last_gh, p_mod.last_rect,
			p_mod.last_input_surface)
	return true


func _on_modifier_changed() -> void:
	# A RENAME IS NOT A CHANGE TO THE BRUSH, and it arrives one keystroke at a time.
	#
	# `Resource.set_name` emits `changed` like every other setter, so typing into a modifier's `label`
	# fires this handler once per character. Two things must not happen then. A re-bake would raster the
	# whole brush per keystroke; and `notify_property_list_changed()` would tear down the very text field
	# being typed into, so the field closed after the first character. Both are answered by leaving early.
	var names := _stack_names()
	if names != _stack_names_cache:
		_stack_names_cache = names
		update_configuration_warnings() # warnings name the modifier they are about
		return

	# NOT an unconditional notify_property_list_changed() either. A rebuild COLLAPSES every expanded
	# sub-resource, so dragging one slider inside a modifier folded the modifier shut under the cursor,
	# once per step. Only ONE thing the inspector shows is derived from the stack rather than stored in
	# it — the Mask Preview Source dropdown, whose entries come from the first Relief modifier's material
	# — so only a change to THAT is worth a rebuild.
	#
	# And only to its STRUCTURE. See `_inspector_rebuild_signature`: the signature deliberately excludes
	# every value and every name, because both are edited continuously and a rebuild mid-edit is the bug
	# this guard exists for. The row labels are derived too and are deliberately not on the list either —
	# the inspector re-reads `resource_name` on its own refresh, and forcing it would cost the text field
	# its focus.
	var now := _inspector_rebuild_signature()
	if now != _stack_ui_signature:
		_stack_ui_signature = now
		notify_property_list_changed()
	for s in _get_splines():
		if is_instance_valid(s):
			_dirty_splines[s.get_instance_id()] = true
	# The splines are armed so the bake takes the rect path over this brush's footprint — but no curve
	# moved, and the rect path's "nothing changed" skip reads exactly that. Say what did change.
	_stack_dirty = true
	_queue_mask_preview()
	# Gated like the other three schedulers. It used to arm unconditionally, so a modifier edit on a brush
	# with Auto Refresh off (or over an unloaded region, or headless) still armed a tick, and a tick that
	# lands during a Live-only deferred run SUPERSEDES it: the run was cancelled by an edit that was never
	# going to bake. The dirty state above stays recorded either way.
	if _can_auto_refresh():
		_arm_refresh_timer()
	update_configuration_warnings()


## Set by a modifier edit, consumed by the refresh tick. Tells `_refresh_owner_rect` that an armed spline
## whose curve did not move still needs baking: the stack under it changed.
var _stack_dirty: bool = false


## Each modifier's row name, in order. Compared against `_stack_names_cache` to recognise a `changed`
## that carried nothing but a rename.
func _stack_names() -> PackedStringArray:
	var out := PackedStringArray()
	for m in modifiers:
		out.append("" if m == null else m.resource_name)
	return out


## What the derived half of `_get_property_list` actually depends on — STRUCTURE ONLY. Compared before
## and after a modifier's `changed` to decide whether the inspector has to be rebuilt.
##
## THE RULE THIS ENFORCES: a property list must never be a function of a value or of a name. Both are
## edited CONTINUOUSLY — a slider sweeps, a text field arrives one character at a time — and every
## rebuild collapses every expanded sub-resource under the cursor. So this holds only discrete facts:
## whether there is a preview material at all, what class each dropdown entry is, and whether that entry
## carries a selector. Strengths, `enabled`, and every `resource_name` are excluded by construction.
##
## The cost is that a RENAMED relief layer keeps its old text in the Mask Preview Source dropdown until
## something else rebuilds the inspector. The dropdown resolves BY INDEX, so nothing reads the wrong
## selector — the label is stale, not wrong. Gates CT and CU (bench/InspectorStabilityGate.tscn).
func _inspector_rebuild_signature() -> PackedStringArray:
	var out := PackedStringArray()
	var relief = _preview_relief_material()
	if relief == null:
		return out
	for e in _preview_selector_sources(relief):
		out.append("%s%s" % [e[2], "+" if e[1] != null else "-"])
	return out


## The erosion modifiers in this brush's stack, in stack order. Empty on a brush whose rasteriser does
## not run the stack, and empty for a stack that has none — both of which are the same answer to the only
## question the registry asks: "is there a solve here worth re-running?"
##
## `enabled` rather than `is_active()`, deliberately. `is_active()` is false at a zero erosion rate, which
## is a modifier being tuned, not a modifier that is not there — and a registry that quietly dropped a
## brush when its rate passed through 0 would be the same class of bug as a property list that follows a
## slider (see `_inspector_rebuild_signature`).
func erosion_modifiers() -> Array:
	var out: Array = []
	if not _supports_modifiers():
		return out
	for m in modifiers:
		if m is Pasture3DNodeErosion and m.enabled:
			out.append(m)
	return out


## Drop every erosion modifier's cached solve, so the next bake re-solves against the current surface.
## This is what "Bake All Brushes" does before it bakes: erosion defaults to FROZEN (§6.3), so a bake that
## did not clear first would serve the cached answer and the button would appear to do nothing on exactly
## the brushes it exists for. Returns how many were cleared.
func clear_erosion_caches() -> int:
	var n := 0
	for m in erosion_modifiers():
		m.clear_cache()
		n += 1
	# Bake All repaints frozen graphs' colour too: their sinks run only when a Bake asks (`sinks_requested`).
	# The solve itself is kept -- Bake All never dropped graph caches -- so this costs a sink pass, no solve.
	for m in modifiers:
		if m is Pasture3DNodeGraph:
			m.sinks_requested = true
	_live_last.clear() # a preview of a dropped solve is the same stale answer the clear is for
	return n


## Every active modifier's complaint, plus the one the stack itself can make.
func _modifier_warnings() -> PackedStringArray:
	var w := PackedStringArray()
	if not _supports_modifiers() or modifiers.is_empty():
		return w
	var sims := {}
	for m in modifiers:
		if m == null:
			continue
		w.append_array(m.modifier_warnings(self))
		if m is Pasture3DNodeRelief and m.is_active():
			var r := _relief_sim_result(m.material)
			if r != null:
				sims[r] = true
	# One bake resamples ONE Pasture3DSimResult onto its grid, so two relief modifiers pointing at
	# different results is not a thing this can honour. Say so rather than silently using the first: a
	# selector reading the wrong sim looks exactly like a selector whose band is mis-set.
	if sims.size() > 1:
		w.append(("Two Relief modifiers read different Sim Results. One bake can resample only one, "
			+ "so the first is used and the rest are ignored. Point them at the same result, or split "
			+ "them across two brushes."))
	if _preview_coarse_baked:
		w.append(("The terrain holds a reduced-resolution Live preview of this brush (Live Preview "
			+ "Resolution). Bake, Bake All Brushes, or set it to Full before shipping the scene."))
	var bsr := _bake_scale_report()
	if String(bsr["blocker"]) != "":
		w.append(("Bake Scale is ignored: %s is not a Noise, Relief or Terrain Graph modifier. The stack "
			+ "bakes at full resolution.")
			% bsr["blocker"])
	elif int(bsr["scale"]) < int(bsr["requested"]):
		w.append(("Bake Scale was capped to %dx: the finest period in the stack is %.1f m, and a coarser "
			+ "lattice would sample it fewer than %d times.")
			% [int(bsr["scale"]), float(bsr["finest"]), int(PERIOD_SAMPLES_MIN)])
	return w


## Compile the stack once per bake — never per cell. Returns:
##   `list`         per-modifier param blocks for the native rasteriser, in stack order
##   `gd`           the same steps for the GDScript oracle, each carrying the modifier and its slice of
##                  the selector block
##   `op_selectors` the STACK-WIDE selector block: every relief modifier's block concatenated, with its
##                  ops' selector ids rebased into it
##   `need_fields` / `need_host` / `sim`
##
## The rebasing is the one piece of bookkeeping the stack adds. Selector ids are indices into a single
## flat block, and two materials each numbering their selectors from 0 would collide in the measured-field
## slots (`ReliefFields::sel_slot`) that are keyed by id. Concatenating and offsetting keeps ONE block, so
## the native evaluator, the measured-radius grids and the mask preview all keep indexing it the way they
## already do.
## `p_ex` / `p_ez` are the LOOP'S ORIENTED HALF-EXTENTS, in metres, and they are an input to the compile
## rather than something read off it: a relief material with a baked field (a DLA) grows that field to the
## loop's proportions, inside compile(). Hosts that have no oriented frame — or whose frame is a disc —
## leave them at 1.0, which reads as "isotropic". See Pasture3DReliefMaterial.set_host_frame.
func _compile_modifiers(p_extent: String = "", p_ex: float = 1.0, p_ez: float = 1.0) -> Dictionary:
	var out := {
		"list": [], "gd": [], "op_selectors": PackedFloat32Array(),
		"need_fields": false, "need_host": false, "sim": null, "count": 0,
	}
	if not _supports_modifiers():
		return out
	var stride := Pasture3DReliefMaterial.SELECTOR_STRIDE
	var sel := PackedFloat32Array()
	var coarse := false
	var bscale := _effective_bake_scale()
	for m in modifiers:
		if m == null or not m.is_active():
			continue
		# ONE dictionary, read two ways: the native rasteriser reads the keys it knows through
		# `out["list"]` and ignores the rest (it looks every key up by name and never enumerates them),
		# while `_run_modifier_stack` reads `mod` / `grid` / `defer` / `out` through `out["gd"]`. It used
		# to be two dicts built side by side from the same modifier, which is how `defer` came to be
		# written to one and read from the other — see §3.6: a frozen erosion solved synchronously on the
		# main thread because the GDScript path's `p_step.get("defer", false)` was always false.
		var blk: Dictionary = m.to_params()
		blk["op"] = m.op()
		blk["mod"] = m
		blk["grid"] = m.needs_grid()
		if bscale > 1 and (m is Pasture3DNodeNoise or m is Pasture3DNodeRelief):
			blk["bake_scale"] = bscale
		if m._supports_freezing():
			# `out` is a plain Dictionary handed BOTH ways: the rasteriser writes the solve into it and
			# `_commit_modifier_caches` reads it back after the bake. Dictionaries are reference types,
			# which is the whole reason a void rasteriser call can return a grid.
			var slot := {}
			# A Live step inside a deferred run is compiled AS a frozen one whose cache is the run's own
			# answer for it — see the header above `force_deferred_erosion`. Not under suppression, which
			# wants the step gone, not solved.
			var live_async: bool = (m.evaluation != Pasture3DNode.Evaluation.FROZEN and _erosion_running
					and not _erosion_suppress)
			var entry: Dictionary = {}
			# Pass 1 of a Live run has no answer yet: paint the last run's, and solve anyway. Not when the
			# stale cache must pin absolute heights — an un-rebased preview would paint the old surface.
			var preview := false
			if live_async:
				entry = _live_solved.get(_live_key(m, p_extent), {})
				if entry.is_empty() and not stale_cache_pins_absolute:
					var ps := _preview_scale_for(m)
					if m is Pasture3DNodeGraph:
						ps = maxi(ps, bscale)
					entry = _live_preview_entry(m, p_extent, ps)
					preview = not entry.is_empty()
			elif p_extent != "":
				entry = m.cache_for(p_extent)
			blk["live_async"] = live_async
			blk["serve_stale"] = not live_async or preview
			blk["requeue_stale"] = preview
			blk["frozen"] = live_async or m.evaluation == Pasture3DNode.Evaluation.FROZEN
			blk["cache_key"] = int(entry.get("key", 0))
			blk["cache"] = entry.get("grid", PackedFloat32Array())
			blk["cache_z"] = PackedFloat32Array() if stale_cache_pins_absolute else entry.get("z", PackedFloat32Array())
			blk["cache_flow"] = entry.get("flow", PackedFloat32Array())
			blk["cache_ero"] = entry.get("ero", PackedFloat32Array())
			blk["cache_dep"] = entry.get("dep", PackedFloat32Array())
			blk["cache_wet"] = entry.get("wet", PackedFloat32Array())
			# §14. Pass 1 of the deferred driver: hand the surface back instead of solving it. Only
			# meaningful on a FROZEN step, because the cache is how the answer gets delivered.
			# This key only ever reached the native block — so on the GDScript path
			# `_apply_erosion_step`'s `p_step.get("defer", false)` was always false and a frozen erosion
			# solved SYNCHRONOUSLY on the main thread, with
			# `_pending_erosion` left empty so the driver's phase C had nothing to do. That path is not
			# hypothetical: `force_gdscript_raster` is an @export, and `_stack_forces_gdscript()` selects
			# it for a graph with an unsupported op or a road grader beside any other modifier. It also
			# made `bake_without_erosion()`'s `_erosion_suppress` a no-op there, so "Clear Simulation On
			# All Brushes" cleared every cache and then re-eroded on the spot.
			#
			# There is now one dictionary, so there is nowhere for the two to drift apart.
			blk["defer"] = _erosion_suppress or live_async or (_erosion_defer and bool(blk["frozen"]))
			blk["out"] = slot
			var pscale := _preview_scale_for(m)
			coarse = coarse or pscale > 1 # the preview warning tracks the Live preview only
			if m is Pasture3DNodeGraph:
				pscale = maxi(pscale, bscale)
			blk["preview_scale"] = pscale
		if m is Pasture3DNodeGraph and m.graph != null:
			# HOST-SIDE SOURCE RESOLUTION, before the program is compiled and before either rasteriser
			# runs. `_apply_graph_step` also calls this, which is where it used to live alone -- and that
			# function is the GDScript route only, so on a natively-supported graph nothing resolved a
			# Road Source, a Shape Source or a publish sink's consumer at bake at all. Doing it at compile
			# is doing it on both routes, on the main thread, once per bake per graph
			# (`graph-source-resolution-is-host-side`). The second call is then a repeat, not a
			# disagreement: one entry point still fills every scene-naming source.
			Pasture3DGraphSources.resolve(m.graph, self)
			# This host's parameter values, before the compile reads them (ports spec Â§10).
			m.stamp_params(self)
			# The native rasteriser needs the whole-graph program (Pasture3DUtil.graph_eval_grid reads it),
			# the amount, and the two freeze inputs its key folds in — reads_input decides whether the input
			# surface is in the key. GDScript's _apply_graph_step ignores these; only the native path reads them.
			blk["graph_program"] = m.graph.compile_graph_program()
			blk["strength"] = m.strength
			blk["reads_input"] = m.graph.reads_input()
			blk["reads_footprint"] = m.graph.reads_footprint()
			blk["content_key"] = m.graph_key(self)
			blk["feather_mode"] = int(m.feather_mode)
			blk["custom_falloff_width"] = m.custom_falloff_width
			blk["custom_lut"] = _ramp_lut(m.custom_falloff_curve)
			blk["full_reach"] = m.graph.outward_reach()
		if m is Pasture3DNodeRelief:
			m.material.set_host_frame(p_ex, p_ez)
			# §9.9. Offered on EVERY compile, never left set from a previous pass: the flag says what is
			# true of the bake in flight, and a material that had to remember which pass it was in would
			# be one cancelled driver away from refusing to grow for good.
			m.material.set_growth_deferred(_growth_defer)
			var prog: Array = m.material.compile()
			var ops: PackedInt32Array = prog[0]
			var mat_sel: PackedFloat32Array = prog[3]
			# A material still WAITING for its seed surface compiles to nothing, and that is exactly the
			# bake on which it has to be in the list: the capture is what gives it one. So an empty program
			# is only a no-op when nobody is listening for the surface.
			# Asked through the base-class virtual, not through has_method. The duck-typed version answered
			# "did this class implement it", which is false for a STACK holding a seeded DLA — so a stacked
			# DLA's Ridge Seeding compiled to nothing, was dropped here as a no-op, and never got a capture.
			var wants_seed: bool = m.material.wants_seed_surface()
			# Asked BEFORE the no-op test below, because a material that deferred its growth compiles to
			# nothing and IS dropped from this bake — correctly, it contributes nothing — and dropping the
			# request with it is how the driver would come to wait forever for a pass that never asks.
			m.material.collect_growth(_pending_growth)
			if ops.is_empty() and not wants_seed:
				continue # a material that compiles to nothing is not a step, it is a no-op
			# Ask the predicates BEFORE rebasing: both index the material's own selector block by the
			# ids its own ops carry, and after the rebase those ids point into the combined block.
			out["need_fields"] = bool(out["need_fields"]) or _needs_terrain_fields(ops)
			out["need_host"] = bool(out["need_host"]) or _needs_host_fields(ops, mat_sel)
			var base := int(sel.size() / stride)
			var rebased := ops.duplicate()
			for i in range(rebased.size() / Pasture3DReliefMaterial.OP_STRIDE):
				var o := i * Pasture3DReliefMaterial.OP_STRIDE
				if rebased[o + 2] >= 0:
					rebased[o + 2] += base
			sel.append_array(mat_sel)
			blk["ops"] = rebased
			blk["op_params"] = prog[1]
			blk["op_luts"] = prog[2]
			blk["op_fields"] = prog[4]
			blk["op_field_meta"] = prog[5]
			# A material that has to be BUILT from the stack above it asks for the working surface at its own
			# position in the list. `capture` splits the point run there, which costs one grid conversion --
			# only for a stack that has one, and only while it is switched on.
			if wants_seed:
				blk["capture"] = true
				blk["out"] = {}
			blk["sel_base"] = base
			blk["sel_count"] = int(mat_sel.size() / stride)
			if out["sim"] == null:
				out["sim"] = _relief_sim_result(m.material)
		out["list"].append(blk)
		out["gd"].append(blk)
	out["op_selectors"] = sel
	out["count"] = out["list"].size()
	_note_preview_coarse(coarse)
	return out


func _stack_has_staged_graphs(p_stack: Dictionary) -> bool:
	if not p_stack.has("list"):
		return false
	for blk in p_stack["list"]:
		var m = blk.get("mod", null)
		if m is Pasture3DNodeGraph and m.graph != null:
			if m.graph._native_supported_if_staged(m.graph.output_index()) or m.graph.reads_input():
				return true
	return false


## Prepares any graph modifiers in the stack that require staged compilation (e.g. derive nodes
## like PathDrape). If any graph modifier has derives that are native-supported once staged,
## this stages its paths against the current ground surface and recompiles its graph_program,
## allowing the C++ native rasteriser (stamp_mound_loop) to run at full native speed.
func _prepare_staged_graph_modifiers(p_stack: Dictionary, p_min_x: float, p_min_z: float, p_vs: float, p_gw: int, p_gh: int, p_base_in: PackedFloat32Array = PackedFloat32Array()) -> PackedFloat32Array:
	if not p_stack.has("list"):
		return p_base_in
	var rect := Rect2(p_min_x - 0.5 * p_vs, p_min_z - 0.5 * p_vs, float(p_gw) * p_vs, float(p_gh) * p_vs)
	var base_in: PackedFloat32Array = p_base_in
	for blk in p_stack["list"]:
		var m = blk.get("mod", null)
		if m is Pasture3DNodeGraph and m.graph != null:
			var g: Pasture3DTerrainGraph = m.graph
			if not g.native_supported() and g._native_supported_if_staged(g.output_index()):
				if base_in.is_empty():
					base_in = _base_below_grid(p_min_x, p_min_z, p_vs, p_gw, p_gh)
				m.stamp_params(self)
				g.stage_paths_for(g.output_index(), p_gw, p_gh, rect, base_in)
				blk["graph_program"] = g.compile_graph_program()
				blk["content_key"] = m.graph_key(self)
				blk["reads_input"] = g.reads_input()
				blk["reads_footprint"] = g.reads_footprint()
	return base_in


## Identifies one bake grid, so a brush with several loops caches one frozen solve PER LOOP rather than
## thrashing a single slot between them.
func _extent_key(p_min_x: float, p_min_z: float, p_vs: float, p_gw: int, p_gh: int) -> String:
	return "%d,%d,%d,%d" % [roundi(p_min_x / p_vs), roundi(p_min_z / p_vs), p_gw, p_gh]


## Store what the bake solved, and record which modifiers served stale data. Called after BOTH paths,
## because both fill the same `out` dictionaries.
func _commit_modifier_caches(p_stack: Dictionary, p_extent: String, p_frame: Array = []) -> void:
	_commit_left_pending = false
	var reseeded := false
	for step in p_stack["gd"]:
		if not step.has("out"):
			continue
		var out: Dictionary = step["out"]
		var m = step["mod"]
		if out.has("surface") and not p_frame.is_empty() and m != null and m.wants_seed_surface():
			# The frame travels with the grid because the two are different rectangles: the grid is the
			# spline's axis-aligned bounding box, the field is the loop's ORIENTED rect, and on a rotated
			# loop a plain rescale between them would shear the ridges off their own crest lines.
			reseeded = m.take_seed_surface({"surface": out["surface"], "gw": out.get("gw", 0),
					"gh": out.get("gh", 0), "frame": p_frame}) or reseeded
		# The Input node's footprint pin, as the native step composited it. Stamped on the graph so the
		# deferred solve, the sink pass and the preview compile it in. Before `make_pending`, which compiles.
		if out.has("sink_footprint") and m is Pasture3DNodeGraph and m.graph != null:
			m.graph.set_host_footprint(out["sink_footprint"], int(out.get("sink_gw", 0)),
					int(out.get("sink_gh", 0)), out.get("sink_rect", m.last_rect))
		if out.has("pending"):
			# §14 pass 1. Nothing was solved; the surface that WOULD have been is waiting here, with the
			# key it will be stored under. Recorded rather than solved because this is still the bake.
			#
			# The entry is built BY the modifier and filed under the queue it names. This used to be
			# `if m is Pasture3DNodeErosion` / `elif m is Pasture3DNodeGraph` — a type switch inside a
			# loop that is otherwise generic, five lines above a `has_method` check doing the same job the
			# other way. A third deferring modifier matched neither branch and was dropped in silence: it
			# would set `pending`, nothing would queue it, and phase C would finish with a surface that
			# was never solved.
			var entry: Dictionary = m.make_pending(out, p_extent)
			if not entry.is_empty():
				# Tells the solve phases which cache the answer goes back into.
				entry["live"] = bool(step.get("live_async", false))
				# Which brush this solve is for: the driver files it, and the driver is not always the host.
				# A shared modifier's cache is dropped per host (`drop_cache_for_host`) by this tag.
				entry["host"] = get_instance_id()
				# What this pass painted in the solve's place, when it painted a stale answer: the driver
				# compares the solve against it and skips a pass 2 that would repaint the same ground.
				if bool(out.get("served", false)) and bool(out.get("stale", false)):
					entry["served_cache"] = step.get("cache", PackedFloat32Array())
					entry["served_cache_z"] = step.get("cache_z", PackedFloat32Array())
				var queues := _pending_queues()
				var queue: StringName = m.pending_queue()
				if queues.has(queue):
					queues[queue].append(entry)
					_commit_left_pending = true
				else:
					push_error("Pasture3D: %s deferred a solve to the unknown queue '%s', so it will "
							% [m.display_name(), queue] + "never be solved.")
		# The native rasteriser's copy of what `_apply_graph_step` records on the GDScript side. Adopted
		# onto the modifier so that from here down there is ONE place the sink surface is read from, and
		# it does not know which evaluator produced it. See `_run_stack_graph_sinks`.
		if out.has("sink_input"):
			m.last_input_surface = out["sink_input"]
			m.last_gw = int(out.get("sink_gw", 0))
			m.last_gh = int(out.get("sink_gh", 0))
			m.last_rect = out.get("sink_rect", m.last_rect)
		# The C++ rasteriser's inline graph solve reports what a FROZEN solver INSIDE the graph served or
		# solved (the graph's own nodes, not this modifier's cache). Filed here because this is main thread.
		if out.has("node_freeze") and m is Pasture3DNodeGraph and m.graph != null:
			m.graph.adopt_native_freeze(out["node_freeze"], get_instance_id())
		# A Live step in a run never files into the modifier's cache, and has no staleness to report.
		var live_async: bool = step.get("live_async", false)
		if out.has("grid") and not live_async:
			m.store_cache(p_extent, {
				"key": out["key"], "grid": out["grid"], "z": out.get("z", PackedFloat32Array()),
				"host": get_instance_id(),
				"flow": out.get("flow", PackedFloat32Array()),
				"ero": out.get("ero", PackedFloat32Array()),
				"dep": out.get("dep", PackedFloat32Array()),
				"wet": out.get("wet", PackedFloat32Array()),
			})
		# Only an EROSION modifier has a staleness flag. Relief steps reach this loop too now that one of
		# them can ask for a surface, and asking them about staleness would be a crash rather than a
		# question with an answer.
		if m.has_method("set_stale") and not live_async:
			m.set_stale(bool(out.get("stale", false)))
	# A material that had never seen a surface stamped NOTHING on this bake, and one whose surface moved
	# stamped the previous shape. Either way the answer is one more bake, which converges because the
	# captured surface EXCLUDES the material that reads it -- the second pass captures the same grid, the
	# hash matches, and nothing more is scheduled.
	if reseeded and not _erosion_running and not _growth_defer:
		_schedule_refresh()
	# EVERY route ends here: both brushes call this after the native stamp and after the GDScript loop.
	# That is why the sink pass hangs off it rather than off either rasteriser.
	_run_stack_graph_sinks(p_stack)


## Run every graph modifier's sinks over the surface that modifier's graph actually read, whichever
## rasteriser read it.
##
## ---- WHY THIS IS NOT INSIDE EITHER RASTERISER ----
##
## It was, and only inside one of them. `_apply_graph_step` called the two sink passes directly, which
## reads as the right place until you notice that `_native_raster()` decides whether that function is
## ever entered. A graph whose every op the native evaluator implements takes `BrushModStep::GRAPH` in
## C++ instead, and every sink on it wrote nothing, cleared nothing, published nothing, and said nothing
## about it. The failure was invisible in the gates for the reason `component-gates-miss-wiring` names:
## `GraphChannelSinkGate` and `GraphRuntimeSinkGate` both call the writer directly and never bake.
##
## So the pass hangs off the one point both routes reach. `last_input_surface` and its rect are written
## by GDScript's step above its split and by the native step through its `out` slot above the same split,
## which makes them the interface rather than an implementation detail of one path.
##
## ---- WHY THE SURFACE COMES FROM THE MODIFIER AND NOT FROM THE TERRAIN ----
##
## Reading the terrain back here would tap a DIFFERENT surface: the sinks tap the graph's input, which is
## the stack partway through -- after the modifiers above this one and before this graph's own output is
## composited. Post-bake heights are neither. A sink masking on ALTITUDE would answer about ground the
## graph never saw, and it would answer differently depending on where in the stack the graph sat.
## Gate control: run a graph's sinks even when its frozen answer was served (the pre-2026-11-12 rule).
var force_sinks_on_served := false


func _run_stack_graph_sinks(p_stack: Dictionary) -> void:
	for step in p_stack.get("gd", []):
		var m = step.get("mod")
		if m == null or not (m is Pasture3DNodeGraph) or m.graph == null:
			continue
		var sout: Dictionary = step.get("out", {})
		# A row this bake has cleared lost this graph's paint too, so freezing is no reason to skip it.
		var row_cleared := _sink_rows_cleared(m)
		var frozen: bool = m.evaluation == Pasture3DNode.Evaluation.FROZEN and not force_sinks_on_served
		if frozen and not sout.has("pending") and not m.sinks_requested and not row_cleared:
			# FROZEN and no Bake asked: the sinks keep the paint of the last Bake, whether the graph served its
			# cache or re-solved because the brush moved or its spline changed. The user's rule (2026-11-12):
			# sinks bake automatically only while Live. Running them on a served answer also re-tapped the
			# whole graph on the main thread, since the taps it carries are keyed on the surface it SOLVED.
			# A fresh solve the paint no longer matches marks the graph stale, so its warning says a Bake is
			# owed. A Bake sets `sinks_requested` (drop_cache_for_bake / clear_cache) and the deferred
			# driver's pass 2 then runs them; `_clearable_layers_for_owner` keeps the layers of graphs that
			# will not run out of the pre-bake clear.
			if not bool(sout.get("served", false)):
				m.set_stale(true)
			if Pasture3DBakeTrace.enabled:
				Pasture3DBakeTrace.mark("%s sinks of %s: frozen, no Bake requested (%s); kept the last Bake's paint" % [
						name, m.display_name(), "served" if bool(sout.get("served", false)) else "re-solved"])
			continue
		if sout.has("pending"):
			# Deferred driver pass 1: the graph is queued for the worker, not solved. Tapping it now was a
			# whole synchronous solve on the main thread for paint pass 2 overwrites a moment later.
			if Pasture3DBakeTrace.enabled:
				Pasture3DBakeTrace.mark("%s sinks of %s: deferred to pass 2" % [name, m.display_name()])
			continue
		if m.last_gw <= 0 or m.last_gh <= 0 or m.last_input_surface.size() != m.last_gw * m.last_gh:
			# No surface was recorded, so no graph step ran for this modifier this bake -- a road-complete
			# stack, or a step the compiler dropped. Skipping is correct; writing from a stale surface
			# would paint last bake's answer onto this bake's ground.
			if Pasture3DBakeTrace.enabled:
				Pasture3DBakeTrace.mark("%s sinks of %s: SKIPPED, no input surface recorded (%dx%d, %d cells)" % [
						name, m.display_name(), m.last_gw, m.last_gh, m.last_input_surface.size()])
			continue
		m.sinks_requested = false
		_run_one_graph_sinks(m)


func _run_one_graph_sinks(m) -> void:
	m.stamp_params(self)
	_run_graph_sinks(m.graph, m.last_gw, m.last_gh, m.last_rect, m.last_input_surface,
			m.sink_taps_for(m.last_input_surface, m.last_gw, m.last_gh))
	_run_graph_runtime_sinks(m.graph, m.last_gw, m.last_gh, m.last_rect, m.last_input_surface)


## Whether any layer `m`'s sinks write was cleared in the current bake scope.
func _sink_rows_cleared(m) -> bool:
	var cl = Pasture3DGraphChannelSinks.bake_cleared
	if not (cl is Dictionary) or (cl as Dictionary).is_empty():
		return false
	if not is_instance_valid(terrain) or terrain.data == null or not terrain.data.has_method("get_layer_stack"):
		return false
	var owners := Pasture3DGraphChannelSinks.owners_for_graph(m.graph, graph_sink_owner_base(),
			graph_color_sinks_paint_own_row())
	if owners.is_empty():
		return false
	var stack = terrain.data.get_layer_stack()
	for i in (cl as Dictionary):
		var li := int(i)
		if li >= 0 and li < stack.get_layer_count() and owners.has(String(stack.get_layer(li).get_owner_id())):
			return true
	return false


## The deferred queues by name, so `_commit_modifier_caches` can file an entry without knowing the
## modifier's class. Built per call rather than held, because the driver REASSIGNS both lists to fresh
## arrays when it takes a batch — a dictionary cached once would go on appending to the arrays the
## previous batch left behind, and those entries would never be solved.
func _pending_queues() -> Dictionary:
	return {&"erosion": _pending_erosion, &"graph": _pending_graph}


## Run the compiled stack over the GDScript-side grids. The oracle for the native path in
## `Pasture3DData::stamp_mound_loop`, and the fallback on builds without the extension.
##
## `p_amp` is the brush's contribution in metres, NaN where it contributes nothing; `p_profile` its 0..1
## interior mask; `p_basey` the surface each cell is measured from. The first two are DOUBLE grids because
## the hard-coded pipeline kept both in double locals and only rounded once, at the store into `vals` —
## rounding either earlier would change every product they appear in and cost gate BW its claim.
## `p_basey` is float32 because it already is one: every source of it returns a C++ `float`. Returns the finished `vals` grid in
## the layer's own units — a delta under BLEND_ADD, an absolute target otherwise.
##
## WHY THERE ARE TWO REPRESENTATIONS. A point modifier adds metres to `p_amp`; a field modifier transforms
## the grid that will be written. Under a non-ADD blend those are different quantities (`vals = basey +
## amp`), so the runner tracks which one currently holds the truth and converts only when the next step
## needs the other. A stack of `Noise -> Relief -> Smooth` therefore converts exactly once, at the same
## point the hard-coded pipeline did — which is what lets gate BW ask for a BITWISE match rather than a
## tolerance.
func _run_modifier_stack(p_steps: Array, p_amp: PackedFloat64Array, p_profile: PackedFloat64Array,
		p_basey: PackedFloat32Array, p_ctx: Dictionary) -> PackedFloat32Array:
	var n: int = int(p_ctx["gw"]) * int(p_ctx["gh"])
	var add: bool = p_ctx["add"]
	p_ctx["basey"] = p_basey # a field modifier may need the absolute surface, not the delta
	p_ctx["host"] = self # `apply_field` runs on the node; the solves themselves stay here

	# ---- The Modifier Margin, applied ONCE, HERE (PASTURE3D_BRUSH_EROSION_SPEC.md §6.8.1) --------------
	#
	# THIS IS THE WHOLE FEATURE, and it is deliberately at the stack BOUNDARY rather than inside any
	# modifier. The grid was already widened by `_total_padding()`; every cell in the widened band is a cell
	# the brush itself contributes nothing to (`amp` = NaN) but which HAS real ground under it (`basey`
	# finite). Materialising those cells as `amp = 0` — "the brush adds nothing here, but this cell is in
	# play" — hands the stack a working surface that simply extends past the loop onto the real terrain.
	#
	# Every modifier then gets the margin for free and none of them knows it exists: an Erosion step reads
	# an absolute surface with ground off the loop, so its sediment has somewhere to land instead of
	# draining out of §6.8's NaN outlet at the loop edge. That is the skirt. A modifier added later inherits
	# the same behaviour without being taught anything.
	#
	# THE MARGIN MOVES THE BRUSH'S RAMP OUTWARD — it does not add a second one.
	#
	# `profile` is the brush's 0..1 mask: 1 at the loop centre, falling to 0 AT THE RIM. The band's own
	# taper runs the other way, 1 at the rim falling to 0 at the band's outer edge. They are two masks with
	# opposite boundary values over one grid, and two wrong ways to reconcile them have now been measured:
	#
	#   Storing the band's taper INTO `profile` put a step of the modifier's full amplitude one cell outside
	#   every loop — a seam ringing the brush (0.97 of full amplitude on a 30 m falloff).
	#   Zeroing the band instead removed the seam and CROPPED the brush to its own footprint, which defeats
	#   the margin: the whole point is that the stack reaches past the loop.
	#
	# What the margin actually means is that the ramp starts further out. So `profile_ext` is the host's own
	# ramp evaluated at `signed_d + margin` — the identical curve, translated. It is 0 exactly at the band's
	# outer edge, rises through the band, and is already at full strength by the rim when the margin exceeds
	# the falloff. Monotone, continuous everywhere, equal to `profile` when the margin is 0, and it moves
	# smoothly as the margin is dragged rather than snapping when it leaves 0.
	#
	#   GENERATOR (Noise, Relief, a graph with no Input node) — `profile_ext`. It reaches into the band and
	#       fades at the band's outer edge instead of at the rim, which is the footprint expansion asked for.
	#   FILTER (Erosion, a graph that reads its input) — 1 across the loop, then `margin_feather` through
	#       the band. A filter transforms ground that is already there, so it applies fully over the brush
	#       and has only the band to taper through. The margin exists for these: it is the erosion skirt.
	#
	# The reverse conversion is at the other end of this function, and is the reason materialising is safe:
	# a margin cell the stack did not actually move goes back to NaN, so the widened footprint is never
	# flooded with base terrain. Only ground the stack WORKED is written.
	var margin_m := _effective_modifier_margin()
	var margin: bool = margin_m > 0.0
	var margin_mask := PackedByteArray()
	var margin_feather := PackedFloat64Array()
	if margin:
		margin_mask.resize(n)
		margin_feather.resize(n)
		var sdf: PackedFloat32Array = p_ctx.get("sdf", PackedFloat32Array())
		var edge_off: float = p_ctx.get("edge_offset", 0.0)
		var have_sdf := sdf.size() == n
		# The host evaluates its OWN ramp at `signed_d + margin` — only it knows the curve — and hands the
		# grid over. Absent (a host that runs the stack without a ramp) falls back to the un-shifted mask,
		# which crops rather than reaching: correct, just not the point of the feature.
		var ext: PackedFloat64Array = p_ctx.get("profile_ext", PackedFloat64Array())
		if ext.size() == n:
			for k in range(n):
				p_profile[k] = ext[k]
		for k in range(n):
			if is_finite(p_amp[k]) or not is_finite(p_basey[k]):
				continue
			p_amp[k] = 0.0
			margin_mask[k] = 1
			if not have_sdf:
				continue
			# Metres OUTSIDE the loop boundary (the signed field is positive inside), feathered to 0 at the
			# outer edge of the band so the skirt has somewhere to fade rather than a second hard rim.
			var d_out: float = -(sdf[k] + edge_off)
			if d_out < 0.0:
				continue
			margin_feather[k] = smoothstep(0.0, 1.0, 1.0 - clampf(d_out / margin_m, 0.0, 1.0))
	p_ctx["profile"] = p_profile # a generator feathers its whole-grid output by the interior profile
	p_ctx["margin_mask"] = margin_mask # which cells are the band (a FILTER graph masks differently there)
	p_ctx["margin_feather"] = margin_feather # and the taper it uses there

	var vals := PackedFloat32Array()
	vals.resize(n)
	var in_vals := false
	var i := 0
	while i < p_steps.size():
		var step: Dictionary = p_steps[i]
		if step.get("capture", false):
			# Mirrors the native path exactly: the brush's own contribution in metres, at THIS step's
			# position, handed back before the step runs.
			if in_vals:
				for k in range(n):
					var cv: float = vals[k]
					p_amp[k] = NAN if not is_finite(cv) else (cv if add else cv - p_basey[k])
				in_vals = false
			var surf := PackedFloat32Array()
			surf.resize(n)
			for k in range(n):
				surf[k] = p_amp[k]
			var slot: Dictionary = step["out"]
			slot["surface"] = surf
			slot["gw"] = p_ctx["gw"]
			slot["gh"] = p_ctx["gh"]
			step["capture"] = false
			continue
		if not step["grid"]:
			# Fold the maximal RUN of cell nodes into one pass over the grid, which is what makes
			# the common stack cost exactly one cell loop.
			# The run stops in front of a CAPTURE as well as in front of a grid node. Without that the
			# capture of a step sitting mid-run is never examined at all: the fold jumps straight past it,
			# and the material it was meant to feed waits for a surface that is never taken.
			var j := i + 1
			while (j < p_steps.size() and not p_steps[j]["grid"]
					and not p_steps[j].get("capture", false)):
				j += 1
			if in_vals:
				for k in range(n):
					var v: float = vals[k]
					p_amp[k] = NAN if not is_finite(v) else (v if add else v - p_basey[k])
				in_vals = false
			_apply_point_run(p_steps.slice(i, j), p_amp, p_profile, p_ctx)
			i = j
			continue
		if not in_vals:
			for k in range(n):
				var a: float = p_amp[k]
				vals[k] = NAN if not is_finite(a) else (a if add else p_basey[k] + a)
			in_vals = true
		vals = _apply_field_step(step, vals, p_ctx)
		i += 1
	if not in_vals:
		for k in range(n):
			var a: float = p_amp[k]
			vals[k] = NAN if not is_finite(a) else (a if add else p_basey[k] + a)

	# The other half of the margin (see the note at the top). A margin cell the stack MOVED keeps its value
	# and composites through the brush's own blend — under the default MAX that means deposition raises the
	# skirt and cuts are ignored. A margin cell it did not move goes back to being a no-write, so an
	# untouched skirt zone leaves the surrounding terrain exactly as it was.
	if margin:
		for k in range(n):
			if margin_mask[k] == 0 or not is_finite(vals[k]):
				continue
			var moved: float = vals[k] if add else (vals[k] - p_basey[k])
			if absf(moved) <= MODIFIER_MARGIN_EPS:
				vals[k] = NAN
	return vals


## One run of point modifiers, evaluated cell by cell so each cell pays one pass over the run rather than
## the grid paying one pass per modifier.
func _apply_point_run(p_run: Array, p_amp: PackedFloat64Array, p_profile: PackedFloat64Array,
		p_ctx: Dictionary) -> void:
	var gw: int = p_ctx["gw"]
	var gh: int = p_ctx["gh"]
	var min_x: float = p_ctx["min_x"]
	var min_z: float = p_ctx["min_z"]
	var vs: float = p_ctx["vs"]
	for iz in range(gh):
		var z := min_z + iz * vs
		var row := iz * gw
		for ix in range(gw):
			var fi := row + ix
			if not is_finite(p_amp[fi]):
				continue
			var x := min_x + ix * vs
			var profile: float = p_profile[fi]
			var acc: float = p_amp[fi]
			for step in p_run:
				var m = step["mod"]
				if step["op"] == &"noise":
					acc += m.strength * m.noise.get_noise_2d(x, z) * profile
				elif step["op"] == &"relief":
					acc += (m.strength * _eval_relief_step(step, x, z, fi, p_ctx)
							* profile * m.material.strength)
			p_amp[fi] = acc


## One relief modifier's material evaluated at one cell, with the field context the host built.
func _eval_relief_step(p_step: Dictionary, p_x: float, p_z: float, p_fi: int, p_ctx: Dictionary) -> float:
	var m: Pasture3DNodeRelief = p_step["mod"]
	var dx: float = p_x - float(p_ctx["fit_cx"])
	var dz: float = p_z - float(p_ctx["fit_cz"])
	var lx: float = dx * float(p_ctx["fit_cos"]) + dz * float(p_ctx["fit_sin"])
	var lz: float = -dx * float(p_ctx["fit_sin"]) + dz * float(p_ctx["fit_cos"])
	var inv_ex: float = p_ctx["inv_ex"]
	var inv_ez: float = p_ctx["inv_ez"]
	var f: Array = p_ctx["fields"]
	var s: Array = p_ctx["sim_fields"]
	var h: Array = p_ctx["host_fields"]
	var use_fields := not f.is_empty()
	var use_host := not h.is_empty()
	var f_alt := 0.0
	var f_slope := 0.0
	var f_curv := 0.0
	var f_gx := 0.0
	var f_gz := 0.0
	var f_flow := 0.0
	var f_ero := 0.0
	var f_dep := 0.0
	var f_wet := 0.0
	if use_fields:
		f_alt = f[0][p_fi]
		f_slope = f[1][p_fi]
		f_curv = f[2][p_fi]
		f_gx = f[3][p_fi]
		f_gz = f[4][p_fi]
		if not s.is_empty():
			f_flow = s[0][p_fi]
			f_ero = s[1][p_fi]
			f_dep = s[2][p_fi]
			f_wet = s[3][p_fi]
	var h_alt := 0.0
	var h_slope := 0.0
	var h_curv := 0.0
	var h_norm := 0.0
	if use_host:
		h_alt = h[0][p_fi]
		h_slope = h[1][p_fi]
		h_curv = h[2][p_fi]
		h_norm = h_alt / float(p_ctx["host_div"])
	# The measured grids are keyed by STACK-WIDE selector id; the material's own eval numbers its
	# selectors from 0, so hand it its own slice.
	var lo: int = p_step["sel_base"]
	var hi: int = lo + int(p_step["sel_count"])
	var measured: Array = p_ctx["measured"]
	var host_measured: Array = p_ctx["host_measured"]
	return m.material.eval(p_x, p_z, lx * inv_ex, lz * inv_ez, inv_ex, inv_ez,
			f_alt, f_slope, f_curv, f_gx, f_gz, f_flow, f_ero, f_dep, f_wet,
			measured.slice(lo, hi) if not measured.is_empty() else [],
			p_fi if (use_fields or use_host) else -1,
			h_alt, h_slope, h_curv, h_norm, use_host,
			host_measured.slice(lo, hi) if not host_measured.is_empty() else [])


## One grid node over the whole grid, run by the node itself.
##
## This was a hardcoded `if`-chain on `p_step["op"]` — smooth / erosion / graph / road — falling through
## to `return p_vals`. A new grid modifier that forgot to edit the chain did NOTHING, with no error: the
## brush painted, the stack listed the step, and its pass never ran. The same op-string set was
## re-enumerated for the native-bail decision, so the list of grid ops and the list of ops that can bail
## were two lists that had to agree. Both now live on `Pasture3DNode` — `apply_field` and
## `forces_gdscript` — where a subclass that does not override them has SAID it has no grid pass.
func _apply_field_step(p_step: Dictionary, p_vals: PackedFloat32Array,
		p_ctx: Dictionary) -> PackedFloat32Array:
	return p_step["mod"].apply_field(p_step, p_vals, p_ctx)


## One Pasture3DNodeRoad over the whole grid: solve the run's vertical alignment, then grade the working
## surface into the corridor around it.
##
## Like the erosion and graph steps this reads and writes an ABSOLUTE surface, so the working grid's
## delta is lifted before the grader sees it and dropped back after — the grader's whole job is stated in
## world heights (the road is at 412 m here), and a delta has no answer to that question.
##
## NaN passthrough is the grader's own contract rather than something applied here: cells outside the
## brush loop stay NaN through the kernel, so the road never invents ground the brush does not own.
func _apply_road_step(p_step: Dictionary, p_vals: PackedFloat32Array,
		p_ctx: Dictionary) -> PackedFloat32Array:
	var m: Pasture3DNodeRoad = p_step["mod"]
	if not (self is Pasture3DRoadBrush):
		return p_vals # warned about in modifier_warnings; silently doing nothing here would be worse
	var gw: int = p_ctx["gw"]
	var gh: int = p_ctx["gh"]
	var n := gw * gh
	var vs: float = p_ctx["vs"]
	var add: bool = p_ctx["add"]
	var basey: PackedFloat32Array = p_ctx["basey"]

	var z := PackedFloat32Array()
	z.resize(n)
	for i in range(n):
		var v: float = p_vals[i]
		z[i] = (basey[i] + v) if add else v

	var res: Dictionary = (self as Pasture3DRoadBrush).grade_surface(m, z, gw, gh,
			float(p_ctx["min_x"]), float(p_ctx["min_z"]), vs)
	if res.is_empty():
		return p_vals
	var graded: PackedFloat32Array = res["height"]

	var out := PackedFloat32Array()
	out.resize(n)
	for i in range(n):
		var g: float = graded[i]
		if not is_finite(g):
			out[i] = p_vals[i]
			continue
		out[i] = (g - basey[i]) if add else g
	return out


## One Pasture3DNodeGraph over the whole grid, as a FILTER (input → output paradigm): feed the graph the
## working surface entering this step (an Input node reads it), evaluate at THIS brush's exact per-cell
## world coords, and composite the graph's output back over the surface — feathered by the interior profile
## so the rim stays clean, scaled by Strength as an amount (0 = no change, 1 = full effect at the centre).
## A pure generator (no Input node) still runs: its output simply does not depend on the surface, so the
## graph replaces toward it. To ADD relief on top of the brush, wire Input → Blend(ADD) ← Noise → Output.
##
## Like the erosion step, the graph reads and writes an ABSOLUTE surface, so the working grid's delta (under
## ADD) is lifted to absolute before the graph sees it and dropped back after. The world mapping must match
## the cell loop's (`min_x + ix*vs`), NOT the graph's own cell-centre helper, or a graph baked through a
## brush would land half a cell off the terrain it sits on; a half-cell-shifted rect makes
## Pasture3DTerrainGraph.cell_to_world reproduce `min_x + ix*vs` exactly.
## Run the graph's B1 channel sinks over this bake grid. Split out of `_apply_graph_step` only so the
## bake path reads as one line; every rule about what a sink does lives in Pasture3DGraphChannelSinks.
##
## The owner base is THIS brush's layer owner, so a sink's reserved layer belongs to the brush and
## `bake_all_brushes()`'s per-layer-owner clearing keeps working unchanged (§9.1 rule 2). That is also
## what makes one undo restore a graph paint: it is one brush's layer, like every other brush layer.
## The owner id this brush's graph sink layers are named from (Pasture3DGraphChannelSinks.owner_of).
func graph_sink_owner_base() -> String:
	return _layer_owner if _layer_owner != "" else BRUSH_OWNER_PREFIX + str(name)


## True when this brush's keyless Color Sinks write its OWN row rather than a `#graph_color` row beside it
## (Pasture3DGraphChannelSinks.owner_of). Pasture3DColorBrush, whose row is a colour row.
func graph_color_sinks_paint_own_row() -> bool:
	return false


## True when this brush runs its graphs' sinks on every bake whatever their Evaluation, so a Frozen graph
## never keeps its row out of the pre-bake clear (`_frozen_sink_owners`). Pasture3DColorBrush: the sinks
## are its paint, and a cleared row that was not repainted would be a hole.
func _sinks_always_run() -> bool:
	return false


func _run_graph_sinks(p_graph, p_gw: int, p_gh: int, p_rect: Rect2, p_z: PackedFloat32Array,
		p_pretapped: Dictionary = {}) -> void:
	if p_graph == null or not terrain or not terrain.data:
		return
	if Pasture3DGraphChannelSinks.sinks_of(p_graph).is_empty():
		return
	var owner := graph_sink_owner_base()
	var report: Dictionary = Pasture3DGraphChannelSinks.run(p_graph, terrain, owner,
			p_gw, p_gh, p_rect, p_z, p_pretapped)
	# A refusal is NAMED. A sink that wrote nothing because its index was negative or its mask unwired
	# looks identical, on the terrain, to a sink that was never there -- which is the failure mode §4.4
	# is about, and the reason this is a warning rather than a silent zero.
	for msg in report.get("skipped", []):
		push_warning("Pasture3D graph sink on '%s': %s" % [name, msg])
	if Pasture3DBakeTrace.enabled:
		Pasture3DBakeTrace.mark("%s channel sinks over %dx%d cells, rect %s: %d sink(s) wrote %d cell(s) into layer(s) %s%s" % [
				name, p_gw, p_gh, p_rect, int(report.get("sinks", 0)), int(report.get("written", 0)),
				report.get("layers", PackedInt32Array()),
				"" if (report.get("skipped", []) as Array).is_empty() else "; skipped: " + "; ".join(report["skipped"])])


# ---- B3 RUNTIME PUBLISH SINKS (PASTURE3D_GRAPH_VISUALIZATION_SPEC.md §9.3) ----
#
# Same placement rule as `_run_graph_sinks` above and for the same reason: the frozen hit, the deferred
# queue and the synchronous miss are all bakes, and a publish that only fired on the miss path would stop
# republishing the moment its graph was set to Frozen — leaving a road runtime answering `locate()` from an
# alignment the graph no longer produces, with nothing on screen to say so.
#
# `self` is the host, which is how the sink's consumer KEY becomes a node: a graph is a Resource and cannot
# reach the scene (`graph-source-resolution-is-host-side`). It needs no grid and no surface — a publish
# hands over a resolved PATH, not a field — so unlike the channel sinks it is not passed the tap context.
#
# The staleness sweep runs AFTER the publish, where it finds everything it just wrote fresh. That is not
# wasted work: a graph can hold a publish sink whose consumer key names nothing this bake, or one whose
# `path` port is unwired, and those consumers keep whatever they were published from last time. The sweep
# is what notices they have drifted, and it is the same call an editor or a gate makes out of band.
func _run_graph_runtime_sinks(p_graph, p_gw: int, p_gh: int, p_rect: Rect2,
		p_z: PackedFloat32Array) -> void:
	if p_graph == null:
		return
	if Pasture3DGraphRuntimeSinks.sinks_of(p_graph).is_empty():
		return
	# The tap domain, so a Path Drape resolves against THIS bake's surface and not the last one's. The
	# same grid the channel sinks tap, for the same reason: a sink reads the bake it is part of.
	var ctx := {"gw": p_gw, "gh": p_gh, "rect": p_rect, "input": p_z}
	var report: Dictionary = Pasture3DGraphRuntimeSinks.run(p_graph, self, ctx)
	for msg in report.get("skipped", []):
		push_warning("Pasture3D graph publish on '%s': %s" % [name, msg])
	for msg in Pasture3DGraphRuntimeSinks.check_staleness(p_graph, self, ctx):
		push_warning("Pasture3D graph publish on '%s': %s" % [name, msg])


func _apply_graph_step(p_step: Dictionary, p_vals: PackedFloat32Array,
		p_ctx: Dictionary) -> PackedFloat32Array:
	var m: Pasture3DNodeGraph = p_step["mod"]
	var g: Pasture3DTerrainGraph = m.graph
	if g == null:
		return p_vals
	# A Road Source names a road and a Shape Source names a brush; the HOST resolves both, because a graph
	# is a Resource and cannot reach the scene. Done HERE rather than inside `evaluate` so the deferred
	# worker path gets a resolved graph too: that solve runs off the main thread and must not be walking
	# the scene tree looking for brushes while it does.
	#
	# Through Pasture3DGraphSources rather than calling the two resolvers directly, so that this site, the
	# preview and the inspector cannot end up resolving different sets — which would show as a graph that
	# previews correctly and bakes empty.
	Pasture3DGraphSources.resolve(g, self)
	m.stamp_params(self)
	var gw: int = p_ctx["gw"]
	var gh: int = p_ctx["gh"]
	var n := gw * gh
	var vs: float = p_ctx["vs"]
	var min_x: float = p_ctx["min_x"]
	var min_z: float = p_ctx["min_z"]
	var profile: PackedFloat64Array = p_ctx["profile"]
	var add: bool = p_ctx["add"]
	var basey: PackedFloat32Array = p_ctx["basey"]
	var amount := clampf(m.strength, 0.0, 1.0)

	# The absolute surface the graph reads and writes (§6.8, as the erosion step): the working grid holds a
	# delta under ADD. NaN outside the loop stays NaN — an Input node's Smooth is NaN-aware and every write
	# back below skips those cells. (A Modifier Margin has already turned the margin band into ordinary
	# finite ground before this step runs — see `_run_modifier_stack` — so there is nothing to do here.)
	var z := PackedFloat32Array()
	z.resize(n)
	for i in range(n):
		var v: float = p_vals[i]
		z[i] = (basey[i] + v) if add else v

	var rect := Rect2(min_x - 0.5 * vs, min_z - 0.5 * vs, float(gw) * vs, float(gh) * vs)
	m.last_input_surface = z.duplicate()
	m.last_rect = rect
	m.last_gw = gw
	m.last_gh = gh
	# ---- THE SINK SURFACE IS RECORDED HERE; THE SINKS THEMSELVES RUN AFTER THE RASTER ----
	#
	# The four assignments above are not bookkeeping for the preview. They are the sink pass's input, and
	# they are written above the three-way split below for the reason the sinks need: the frozen-cache
	# hit, the deferred queue and the synchronous miss are every one of them a bake, and a sink that only
	# ran on the miss path would stop painting the moment its graph was set to Frozen -- silently, and
	# looking exactly like paint the user had asked for.
	#
	# The sinks used to be CALLED here, which made them a property of this function -- and this function
	# is only one of the two rasterisers. `brush_mod_graph` in src/pasture_3d_brush_raster.cpp is the
	# other, it is the one a natively-supported graph takes, and it does not call GDScript. So every sink
	# was inert on exactly the graphs that lower cleanly. The native step now records the same surface
	# through its `out` slot, and `_commit_modifier_caches` -- which BOTH routes reach -- runs the pass
	# once from whichever one wrote it. See `_run_stack_graph_sinks`.
	# A FILTER graph (an Input node feeds the output) depends on the surface, so the cache must key on it —
	# a drag changes the surface and the entry goes stale, exactly as the erosion cache does. A pure
	# generator is world-fixed, so its key is just the content revision and the cache serves across drags.
	var reads: bool = g.reads_input()

	# ---- HYBRID FEATHERING WITH MODIFIER MARGIN INTEGRATION ----
	# feather_mode on Pasture3DNodeGraph determines how the graph blends near the boundary:
	#   USE_BRUSH_MASK (default): feathers over the host brush's falloff_width and falloff_curve.
	#   CUSTOM: feathers over m.custom_falloff_width and m.custom_falloff_curve.
	#   OFF: applies at 100% across the whole loop interior (tapering only across modifier margin).
	var fmode: int = m.feather_mode if "feather_mode" in m else 0
	var custom_fw: float = maxf(m.custom_falloff_width, 0.001) if "custom_falloff_width" in m else 15.0
	var custom_curve: Curve = m.custom_falloff_curve if "custom_falloff_curve" in m else null
	var host_fw: Variant = p_ctx.get("falloff_width", get("falloff_width"))
	var brush_fw: float = maxf(float(host_fw if host_fw != null else 10.0), 0.001)
	var brush_curve: Curve = p_ctx.get("falloff_curve", get("falloff_curve")) as Curve
	var sdf: PackedFloat32Array = p_ctx.get("sdf", PackedFloat32Array())
	var edge_off: float = p_ctx.get("edge_offset", 0.0)
	var mm: PackedByteArray = p_ctx.get("margin_mask", PackedByteArray())
	var mf: PackedFloat64Array = p_ctx.get("margin_feather", PackedFloat64Array())

	# The Modifier Margin belongs IN this mask, and it is one rule for every feather mode — see
	# `_graph_feather_mask`, which is also what the gate asks rather than restating.
	var mask := _graph_feather_mask(n, sdf, edge_off, _effective_modifier_margin(), fmode,
			custom_fw if fmode == 1 else brush_fw, custom_curve if fmode == 1 else brush_curve,
			mm, mf, profile, g.outward_reach())
	# The Input node's footprint pin is this mask: stamped before anything below compiles or evaluates.
	g.set_host_footprint(PackedFloat32Array(Array(mask)), gw, gh, rect)
	# A paint-only graph (sinks, no Output) has no height to composite. The surface and footprint its sinks
	# read are recorded above; `_run_stack_graph_sinks` runs them after the raster.
	if m.is_sinks_only():
		return p_vals

	# ---- FROZEN cache (mirrors _apply_erosion_step §6.3) ----
	#
	# The cache holds the graph's ABSOLUTE output, keyed by extent. A MISS evaluates; a cached extent is
	# SERVED, and served ANYWAY when its key no longer matches (reported stale) rather than cleared mid-edit.
	# The output is composited per bake below, so Strength and the profile — which move with the footprint —
	# reuse a cached evaluation for free.
	var out_slot: Dictionary = p_step.get("out", {})
	# A Live step in a deferred run carries the run's answer on the step and never serves it stale.
	var live_async: bool = p_step.get("live_async", false)
	var frozen: bool = live_async or m.evaluation == Pasture3DNode.Evaluation.FROZEN
	var extent: String = p_ctx.get("extent", "")
	var gk: int = m.graph_key(self)
	var key: int = hash([gk, z]) if reads else gk
	if g.reads_footprint():
		key = hash([key, g._footprint_sig()]) # a feather or margin edit moves the footprint, not the surface
	var entry: Dictionary = {}
	if live_async:
		entry = {"key": p_step.get("cache_key", 0), "grid": p_step.get("cache", PackedFloat32Array()),
				"z": p_step.get("cache_z", PackedFloat32Array())}
	elif frozen and extent != "":
		entry = m.cache_for(extent)
	var zo: PackedFloat32Array = entry.get("grid", PackedFloat32Array())
	var requeue: bool = p_step.get("requeue_stale", false)
	var requeued := false
	var unserved := p_vals.duplicate() if requeue else PackedFloat32Array()
	if zo.size() == n and (not live_async or requeue or int(entry.get("key", 0)) == key):
		var czs: PackedFloat32Array = entry.get("z", PackedFloat32Array())
		if int(entry.get("key", 0)) != key and czs.size() == n and not stale_cache_pins_absolute:
			# Stale: carry the cached CHANGE onto today's surface, not the old absolute heights.
			zo = zo.duplicate()
			for k in range(n):
				if is_finite(czs[k]) and is_finite(z[k]):
					zo[k] += z[k] - czs[k]
		_composite_graph(p_vals, z, zo, mask, amount, basey, add, n)
		out_slot["stale"] = int(entry.get("key", 0)) != key
		out_slot["served"] = true
		Pasture3DBakeTrace.graph(self, frozen, extent, "STALE" if out_slot["stale"] else "HIT")
		if not (out_slot["stale"] and requeue):
			return p_vals
		requeued = true # the last Live answer is painted; still queue the solve below

	# Deferred driver pass 1: queue the solve for worker thread and return current surface
	# Compiled on the main thread, and the deferral is conditional on it: a graph the native evaluator
	# cannot run has no program, and the only other way to solve it is `evaluate()`, which may not be
	# called off the main thread. Such a graph falls through to the synchronous MISS path below — slower,
	# and correct — rather than being handed to a worker that would have to touch the resource.
	var prog: Dictionary = {}
	if g.native_supported():
		prog = g.compile_graph_program()
	elif g._native_supported_if_staged(g.output_index()):
		g.stage_paths_for(g.output_index(), gw, gh, rect, z)
		prog = g.compile_graph_program()
	if (bool(p_step.get("defer", false)) or _graph_defer) and frozen and not prog.is_empty():
		out_slot["pending"] = z.duplicate()
		out_slot["pending_key"] = key
		out_slot["pending_gw"] = gw
		out_slot["pending_gh"] = gh
		out_slot["pending_rect"] = rect
		out_slot["stale"] = requeued
		out_slot["served"] = true
		# Queued by `_commit_modifier_caches` from `out_slot`, as the native route's is. This used to ALSO
		# append to `_pending_graph` here, so on this route every deferred graph was solved twice.
		Pasture3DBakeTrace.graph(self, frozen, extent, "DEFERRED")
		return p_vals

	# MISS: evaluate, handing the graph the absolute surface for its Input node.
	if requeued:
		# The preview could not be deferred: undo it in place, so the fresh answer is composited once.
		for k in range(n):
			p_vals[k] = unserved[k]
	var _trace_us := Time.get_ticks_usec()
	zo = g.evaluate(gw, gh, rect, null, z)
	Pasture3DBakeTrace.graph(self, frozen, extent, "MISS", Time.get_ticks_usec() - _trace_us)
	_composite_graph(p_vals, z, zo, mask, amount, basey, add, n)
	if p_step.has("out"):
		out_slot["key"] = key
		out_slot["grid"] = zo
		out_slot["z"] = z
		out_slot["stale"] = false
		out_slot["served"] = false
	return p_vals


## Composite the graph's absolute output `p_zo` over the absolute input surface `p_z`, masked by `p_mask`
## and scaled by `p_amount` (0 = no change, 1 = full effect where the mask is 1), then
## write it back into the working grid in that grid's own units (a delta under ADD). Cells the brush does
## not contribute to (NaN) pass through untouched. `p_zo == p_z` (a bare Input → Output) is the identity.
func _composite_graph(p_vals: PackedFloat32Array, p_z: PackedFloat32Array, p_zo: PackedFloat32Array,
		p_mask: PackedFloat64Array, p_amount: float, p_basey: PackedFloat32Array,
		p_add: bool, p_n: int) -> void:
	for k in range(p_n):
		var v: float = p_vals[k]
		if not is_finite(v):
			continue
		var t: float = p_amount * p_mask[k]
		var abs_out: float = p_z[k] + (p_zo[k] - p_z[k]) * t
		p_vals[k] = (abs_out - p_basey[k]) if p_add else abs_out


## The 0..1 mask a GRAPH modifier composites through, one cell at a time.
##
## THE FALLOFF STARTS AT THE OUTER EDGE OF THE MODIFIER MARGIN, not at the loop rim: `p_margin` is added to
## the signed distance before the ramp reads it — the identical curve, translated outward. That is the rule
## the host already applies to the mask a POINT generator sees (`profile_ext` in Mound and Plow, and the
## margin note on `_run_modifier_stack`); a graph never got it, and this is that omission closed.
##
## WHAT IT LOOKED LIKE BEFORE, and why it reads as a cut. The band's taper runs 1 AT THE RIM down to 0 at
## the band's outer edge; the un-translated brush ramp runs the other way, 0 AT THE RIM up to 1 over the
## falloff. Taking the first outside the loop and the second inside it stepped the mask across its FULL
## RANGE at the boundary, so a graph modifier wrote nothing at the rim and its whole amplitude one cell
## outside it — a ring cut into the terrain across the margin band, which is the band the margin exists to
## smooth. One translated ramp is monotone from the band's outer edge all the way in, and continuous by
## construction rather than by tuning.
##
## OFF is the exception and keeps the band taper: it means "full strength across the loop", so the loop
## interior is 1 and only the band has anywhere to fade — already continuous, and translating it would
## take strength away from the interior the mode exists to cover.
##
## At margin 0 every expression here is the historical one, cell for cell.
func _graph_feather_mask(p_n: int, p_sdf: PackedFloat32Array, p_edge_off: float, p_margin: float,
		p_fmode: int, p_fw: float, p_curve: Curve, p_margin_mask: PackedByteArray,
		p_margin_feather: PackedFloat64Array, p_profile: PackedFloat64Array,
		p_full_reach: float = 0.0) -> PackedFloat64Array:
	var mask := PackedFloat64Array()
	mask.resize(p_n)
	var have_sdf := p_sdf.size() == p_n
	var have_mm := p_margin_mask.size() == p_n and p_margin_feather.size() == p_n
	var fw := maxf(p_fw, 0.001)
	for k in range(p_n):
		if not have_sdf:
			# A host that runs the stack without a signed field (the road brush) has no rim to translate a
			# ramp away from; its own profile is the only mask there is.
			mask[k] = p_profile[k] if p_profile.size() == p_n else 1.0
			continue
		# A graph that builds its own falloff past the outline (the Leveler's OUTSIDE wall) composites at
		# full strength out to that reach; the brush's ramp on top would taper the wall a second time.
		if p_full_reach > 0.0 and (p_sdf[k] + p_edge_off + p_full_reach) > 0.0:
			mask[k] = 1.0
			continue
		if p_fmode == 2: # OFF
			if have_mm and p_margin_mask[k] == 1:
				mask[k] = p_margin_feather[k]
			else:
				mask[k] = 1.0 if (p_sdf[k] + p_edge_off) > 0.0 else 0.0
			continue
		# USE_BRUSH_MASK / CUSTOM: the caller already picked which falloff this is; the margin moves where it
		# starts, and the ramp reaches 0 on its own at the band's outer edge.
		var signed_d: float = p_sdf[k] + p_edge_off + p_margin
		mask[k] = 0.0 if signed_d <= 0.0 else _ramp(p_curve, clampf(signed_d / fw, 0.0, 1.0))
	return mask


## The erosion FIELD step: solve over the brush's own surface, and optionally publish the four channels
## the modifiers after it can gate on.
##
## The GDScript oracle and the native rasteriser call the SAME `erosion_solve` — GDScript through the
## `erode_heightfield` binding, C++ directly — so there is no second implementation of the solver to keep
## in step, and the A/B question here is only about the grids handed to it.
func _apply_erosion_step(p_step: Dictionary, p_vals: PackedFloat32Array,
		p_ctx: Dictionary) -> PackedFloat32Array:
	var m: Pasture3DNodeErosion = p_step["mod"]
	var gw: int = p_ctx["gw"]
	var gh: int = p_ctx["gh"]
	var n := gw * gh
	var add: bool = p_ctx["add"]
	var basey: PackedFloat32Array = p_ctx["basey"]

	# §6.8 fact 1: the solver needs an ABSOLUTE surface and the working grid holds a delta under ADD.
	# §6.8 fact 2: NaN outside the loop passes straight through and becomes the boundary condition —
	# `erosion_solve` turns non-finite input into a fixed outlet at the field minimum, which for a mound
	# is exactly right: the ground off the loop is where the mountain's water goes.
	#
	# A Modifier Margin does not appear here. It is applied ONCE at the stack boundary
	# (`_run_modifier_stack`), so by the time this step runs the margin band is already ordinary finite
	# ground in `p_vals` and this code cannot tell the difference. See `modifier_margin`.
	var z := PackedFloat32Array()
	z.resize(n)
	for i in range(n):
		var v: float = p_vals[i]
		z[i] = (basey[i] + v) if add else v

	# ---- FROZEN (§6.3), the same three-way split the rasteriser makes ----
	#
	# A MISSING cache solves (reopening a scene must not lose the erosion), a MATCHING one is served, and
	# a cache for a DIFFERENT surface is served AND reported stale — clearing on edit would throw away a
	# multi-second solve at the moment you were mid-comparison.
	#
	# The key is `hash()` of the exact surface handed to the solver, folded with the settings that
	# surface does not capture. Hashing the input rather than enumerating what fed it makes staleness
	# detection complete: the spline, the shape properties and every modifier above are all in there.
	# It deliberately does NOT match the native path's key — each path only compares keys it wrote
	# itself, and switching rasterisers costs one extra solve.
	var out: Dictionary = p_step.get("out", {})
	var live_async: bool = p_step.get("live_async", false)
	var frozen: bool = live_async or m.evaluation == Pasture3DNode.Evaluation.FROZEN
	var extent: String = p_ctx.get("extent", "")
	var key := hash([z, m.iterations, m.erosion_rate, m.area_exponent, m.hillslope_diffusion,
			m.deposition, m.erodability_range, m.publish_fields])
	var entry: Dictionary = {}
	var requeue: bool = p_step.get("requeue_stale", false)
	if live_async:
		# The run's own answer, and only for this exact surface: a mismatch is a miss, which defers again.
		# Except the last run's answer on pass 1 (`requeue`), which is painted stale and solved anyway.
		if requeue or int(p_step.get("cache_key", 0)) == key:
			entry = {"key": int(p_step.get("cache_key", 0)), "grid": p_step.get("cache", PackedFloat32Array()),
					"z": p_step.get("cache_z", PackedFloat32Array()),
					"flow": p_step.get("cache_flow", PackedFloat32Array()),
					"ero": p_step.get("cache_ero", PackedFloat32Array()),
					"dep": p_step.get("cache_dep", PackedFloat32Array()),
					"wet": p_step.get("cache_wet", PackedFloat32Array())}
	elif frozen and extent != "":
		entry = m.cache_for(extent)
	var cached: PackedFloat32Array = entry.get("grid", PackedFloat32Array())
	# A cached surface is not enough on its own: if a modifier BELOW this one now reads the published
	# channels and the entry does not carry them, the cache is unusable however well its key matches.
	# Adding a flow-gated modifier does not change the surface handed to the solver, so the key WOULD
	# still match and the new modifier would quietly read zeros.
	var want_channels: bool = m.publish_fields and not (p_ctx["fields"] as Array).is_empty()
	if want_channels and (entry.get("flow", PackedFloat32Array()) as PackedFloat32Array).size() != n:
		cached = PackedFloat32Array()
	if cached.size() == n:
		if m.publish_fields and entry.has("flow"):
			p_ctx["sim_fields"] = [entry["flow"], entry["ero"], entry["dep"], entry["wet"]]
		var czs: PackedFloat32Array = entry.get("z", PackedFloat32Array())
		var rebase: bool = int(entry.get("key", 0)) != key and czs.size() == n and not stale_cache_pins_absolute
		for i in range(n):
			if not is_finite(p_vals[i]):
				continue
			var served: float = cached[i]
			if rebase and is_finite(czs[i]) and is_finite(z[i]):
				served += z[i] - czs[i]
			p_vals[i] = (served - basey[i]) if add else served
		out["stale"] = int(entry.get("key", 0)) != key
		out["served"] = true
		if not (out["stale"] and requeue and bool(p_step.get("defer", false)) and p_step.has("out")):
			return p_vals
		# The last Live answer is painted; the surface still goes out to be solved below.

	# §14 pass 1: hand the surface out and leave the grid un-eroded. `out` is non-empty exactly when the
	# step is frozen and someone is listening, which is the same condition `defer` was compiled under.
	if bool(p_step.get("defer", false)) and p_step.has("out"):
		out["pending"] = z
		out["pending_key"] = key
		out["pending_gw"] = gw
		out["pending_gh"] = gh
		return p_vals

	var params: Dictionary = m.to_params()
	params["gw"] = gw
	params["gh"] = gh
	params["cell_size"] = p_ctx["vs"]
	params["time_step"] = 1.0
	# The four channels come out of the solver's diagnostics, so they cost nothing unless asked for.
	params["want_diagnostics"] = m.publish_fields
	var res: Dictionary = terrain.data.erode_heightfield(z, params,
			params.get("erodability_lut", PackedFloat32Array()))
	if not bool(res.get("ok", false)):
		push_warning(("%s '%s': the erosion solver rejected the %dx%d grid, so this modifier did "
			+ "nothing. Nothing was silently eroded.") % [get_class(), name, gw, gh])
		return p_vals
	var zo: PackedFloat32Array = res["z"]

	if m.publish_fields:
		_publish_erosion_fields(z, zo, res, p_ctx)

	# Write back only where the brush actually contributes. Every no-data cell came back as a real
	# number (the outlet level), and copying those in would paint the brush's footprint over the whole
	# bounding box.
	for i in range(n):
		if not is_finite(p_vals[i]):
			continue
		p_vals[i] = (zo[i] - basey[i]) if add else zo[i]

	# `p_step.has("out")`, NOT `out.is_empty()`. The slot arrives EMPTY — filling it is what this block is
	# for — so emptiness says nothing about whether anyone is listening. Asking the wrong one meant that
	# on a cache MISS the solve was never handed back, and so the oracle's frozen cache never filled at
	# all: a FROZEN modifier on `force_gdscript_raster` re-solved every bake and never raised a stale
	# warning. The native side has said this in a comment since it was written; only this copy asked the
	# other question.
	if p_step.has("out"):
		out["key"] = key
		out["grid"] = zo
		out["z"] = z
		out["stale"] = false
		out["served"] = false
		var pub: Array = p_ctx["sim_fields"]
		if m.publish_fields and pub.size() == 4:
			out["flow"] = pub[0]
			out["ero"] = pub[1]
			out["dep"] = pub[2]
			out["wet"] = pub[3]
	return p_vals


## Put this solve's flow / erosion / deposition / wetness into the stack's field context, in the units
## and signs a Pasture3DTerrainMask expects — the same conversions `relief_fields_add_sim` makes on
## the way out of a Pasture3DSimResult, so a FLOW band means here exactly what it means there.
##
## POSITIONAL BY CONSTRUCTION (§6.4): this runs at the erosion modifier's own place in the list, so a
## modifier ABOVE it has already been evaluated against the defined zero and a modifier below it reads
## the real numbers. Nothing has to enforce the invariant because nothing can violate it.
func _publish_erosion_fields(p_before: PackedFloat32Array, p_after: PackedFloat32Array,
		p_res: Dictionary, p_ctx: Dictionary) -> void:
	var n := p_after.size()
	var flow: PackedFloat32Array = p_res.get("flow", PackedFloat32Array())
	var wet: PackedFloat32Array = p_res.get("lake_depth", PackedFloat32Array())
	if flow.size() != n or wet.size() != n:
		return # want_diagnostics was off, or the solver returned a short grid: publish nothing
	var ero := PackedFloat32Array()
	var dep := PackedFloat32Array()
	ero.resize(n)
	dep.resize(n)
	for i in range(n):
		# Erosion is reported POSITIVE metres removed and deposition positive metres gained, which is
		# what a band reads as "5 to 50 m stripped" rather than "-50 to -5".
		var d: float = p_after[i] - p_before[i]
		if not is_finite(d):
			d = 0.0
		ero[i] = maxf(-d, 0.0)
		dep[i] = maxf(d, 0.0)
	p_ctx["sim_fields"] = [flow, ero, dep, wet]


## Shortest repeat distance, in metres, over the ops that have one (DUNES wavelength, FURROWS spacing —
## both in param slot 1). 0 when the material has no periodic op. Fractal ops are excluded on purpose:
## their high octaves are *meant* to fall below the vertex spacing and simply stop contributing, whereas a
## periodic op set too fine produces nothing at all and reads as "the material is broken".
func _relief_finest_period(mat: Pasture3DReliefMaterial) -> float:
	if mat == null:
		return 0.0
	var prog: Array = mat.compile()
	var ops: PackedInt32Array = prog[0]
	var params: PackedFloat32Array = prog[1]
	var finest := 0.0
	for i in range(ops.size() / Pasture3DReliefMaterial.OP_STRIDE):
		var op := ops[i * Pasture3DReliefMaterial.OP_STRIDE]
		if op != Pasture3DReliefMaterial.Op.DUNES and op != Pasture3DReliefMaterial.Op.FURROWS:
			continue
		var period := params[i * Pasture3DReliefMaterial.PARAM_STRIDE + 1]
		if period > 0.0 and (finest <= 0.0 or period < finest):
			finest = period
	return finest


## The one Pasture3DSimResult this material's selectors read, or null. §9 puts the reference on the
## SELECTOR, not on the brush, so it is resolved from the compiled material tree. A bake takes ONE result;
## the first wins and the host warns by name (see _relief_sim_warnings).
func _relief_sim_result(mat: Pasture3DReliefMaterial) -> Pasture3DSimResult:
	if mat == null:
		return null
	for r in mat.sim_results():
		if r != null:
			return r
	return null


## True when every one of this brush's splines sits inside the result's extent. Drives the "the relief
## will stop at the edge of what was simulated" warning; XZ only, like every other footprint test here.
func _sim_result_covers_splines(r: Pasture3DSimResult) -> bool:
	if r == null or not r.is_valid() or not is_inside_tree():
		return true # nothing to say; the other warnings cover these cases
	var b := r.world_bounds()
	for s in _get_splines():
		var a := _spline_footprint_aabb(s)
		if a.size == Vector3.ZERO:
			continue
		if (a.position.x < b[0] or a.position.z < b[2]
				or a.position.x + a.size.x > b[1] or a.position.z + a.size.z > b[3]):
			return false
	return true


## The shared half of a relief host's configuration warnings: the material's own complaint, the sim-result
## diagnostics, and the periodic-resolution guard. Hosts append whatever their own mapping surface needs.
##
## Silent garbage from a missing sim result would be very hard to diagnose, so an unassigned or unbuilt
## result is said out loud rather than gating to 0 quietly — "the material stamped nothing" and "the mask
## is missing" look identical on the terrain and have completely different fixes.
func _relief_warnings(mat: Pasture3DReliefMaterial) -> PackedStringArray:
	var warnings := PackedStringArray()
	if mat == null:
		return warnings
	var w := mat._configuration_warning()
	if not w.is_empty():
		warnings.append(w)
	# Host Profile on a host that has none. Said out loud for the same reason the missing sim result is:
	# the field reads a defined 0, which produces relief that is uniformly gated out or a single unbroken
	# band, and "gated to nothing" is indistinguishable from "material is broken" by looking at it.
	if mat.wants_host_profile() and not _offers_host_profile():
		warnings.append(("A relief selector or Band Source reads the Host Profile, but a %s has no "
			+ "generated profile of its own — its shape IS its output. That field reads zero everywhere, "
			+ "so the gate excludes everything (or the bands collapse onto one). Use Below Layer here, or "
			+ "move the material to a Pasture3DMound.") % get_class())
	if mat.wants_sim_result():
		var distinct: Array = []
		for r in mat.sim_results():
			if r != null and not distinct.has(r):
				distinct.append(r)
		if distinct.is_empty():
			warnings.append(("A relief selector reads the erosion sim (Flow / Erosion / Deposition / "
				+ "Wetness) but no Sim Result is assigned to it, so it gates to zero everywhere. Point "
				+ "the selector at the Sim Result of the Pasture3DSim that eroded this ground."))
		else:
			var first: Pasture3DSimResult = distinct[0]
			if not first.is_valid():
				warnings.append(("The Sim Result a relief selector reads is empty — the Sim has not been "
					+ "run, or its simulation was cleared. Press Simulate on it."))
			elif not _sim_result_covers_splines(first):
				warnings.append(("The Sim Result a relief selector reads does not cover this brush's whole "
					+ "area. Outside it the gate reads zero, so the relief will stop at the edge of what "
					+ "was simulated."))
			if distinct.size() > 1:
				warnings.append(("This material's selectors read %d different Sim Results; only the first "
					+ "is used, so the others gate on the wrong sim's channels. Give the layers one Sim "
					+ "Result, or split them across brushes.") % distinct.size())
	# §21.5: an inverted band gates NOTHING through, on every Kind, and nothing about that is visible —
	# the evaluator's min(rise, fall) is 0 everywhere and the material simply never appears. Said out loud
	# for the same reason the Sim says it about River Width Min.
	var inverted := 0
	for s in mat.selectors():
		if s != null and s.is_inverted_band():
			inverted += 1
	if inverted > 0:
		warnings.append(("%d relief selector(s) have Range Min above Range Max, so the band is inverted and "
			+ "passes nothing anywhere — the material will not appear at all. Swap the two values.")
			% inverted)
	var finest := _relief_finest_period(mat)
	if finest > 0.0 and is_instance_valid(terrain):
		var limit := terrain.vertex_spacing * PERIOD_SAMPLES_MIN
		if finest < limit:
			warnings.append(("This Relief Material has a repeating feature every %.1f m, but the terrain "
				+ "samples height every %.1f m — under about %.1f m a cycle has too few vertices to "
				+ "survive meshing and will barely show. Increase the spacing / wavelength, or lower the "
				+ "terrain's Vertex Spacing.") % [finest, terrain.vertex_spacing, limit])
	return warnings


## Flatten a Pasture3DSimResult to the dictionary the native rasterisers take. C++ cannot see the GDScript
## class, and the extent has to travel with the data because the result is at SIM resolution over the
## SIMULATED area and shares no grid with the bake. Empty when there is nothing valid to send.
func _sim_result_dict(r: Pasture3DSimResult) -> Dictionary:
	if r == null or not r.is_valid():
		return {}
	return {"min_x": r.min_x, "min_z": r.min_z, "cell_size": r.cell_size,
			"width": r.width, "height": r.height, "flow": r.flow, "erosion": r.erosion,
			"deposition": r.deposition, "wetness": r.wetness}


## The sim channels resampled onto the bake grid, in the units a selector band is written in.
## Returns [flow_m2, erosion_m, deposition_m, wetness_m], each gw*gh. MUST agree with
## relief_fields_add_sim in C++ — the parity gate compares the two paths' finished height.
##
## Outside the result's extent every channel is its defined 0 (§9): nothing is invented, and nothing is
## smeared outwards from the edge. Note flow's 0 is 0 m² here rather than the resource's 1 m² floor;
## no band an artist would write distinguishes the two, and 0 is the honest "no data" value.
func _sim_fields(r: Pasture3DSimResult, min_x: float, min_z: float, vs: float, gw: int, gh: int) -> Array:
	var n := gw * gh
	var flow := PackedFloat32Array()
	var ero := PackedFloat32Array()
	var dep := PackedFloat32Array()
	var wet := PackedFloat32Array()
	flow.resize(n)
	ero.resize(n)
	dep.resize(n)
	wet.resize(n)
	if r == null or not r.is_valid():
		return [flow, ero, dep, wet]
	for iz in range(gh):
		var row := iz * gw
		var z := min_z + iz * vs
		for ix in range(gw):
			var p := Vector3(min_x + ix * vs, 0.0, z)
			if not r.covers(p):
				continue
			# The two unit conversions: exp() the log-scaled flow, and flip erosion to a positive depth.
			flow[row + ix] = exp(r.sample(Pasture3DSimResult.Channel.FLOW, p))
			ero[row + ix] = maxf(-r.sample(Pasture3DSimResult.Channel.EROSION, p), 0.0)
			dep[row + ix] = maxf(r.sample(Pasture3DSimResult.Channel.DEPOSITION, p), 0.0)
			wet[row + ix] = maxf(r.sample(Pasture3DSimResult.Channel.WETNESS, p), 0.0)
	return [flow, ero, dep, wet]


## Per-cell description of the ground BELOW this brush's layer, over the bake grid: height, steepness in
## degrees, curvature (METRES this cell sits below the ring of its four neighbours — positive is a hollow,
## negative a ridge, §21.6) and the height gradient. Returns [alt, slope_deg, curv, gx, gz], each gw*gh.
##
## The source is `composite_height_below`, NOT the finished terrain: reading the final composite would
## feed this brush's own relief into its own mask and drift on every re-bake. Where no lower layer covers
## a cell, that grid holds NaN and we fall back to the live height, which is what the rasterisers already
## do for base_y. Derivatives use central differences with clamped edges.
func _terrain_fields(min_x: float, min_z: float, vs: float, gw: int, gh: int) -> Array:
	var n := gw * gh
	var alt := PackedFloat32Array()
	alt.resize(n)
	var below := _base_below_grid(min_x, min_z, vs, gw, gh)
	var has_below := below.size() == n
	for iz in range(gh):
		var row := iz * gw
		for ix in range(gw):
			var h: float = below[row + ix] if has_below else NAN
			if not is_finite(h):
				h = _base_height_below(Vector3(min_x + ix * vs, 0.0, min_z + iz * vs))
			alt[row + ix] = h if is_finite(h) else 0.0
	return _derive_fields(alt, vs, gw, gh)


## Slope / curvature / gradients from ANY altitude grid, in that grid's own units. Split out of
## _terrain_fields so the host-profile set (_host_profile_fields) is derived by the same arithmetic as the
## below-layer one — two copies of this would be a silent way for the two field sets to stop being
## comparable, and a selector's whole job is to compare them.
##
## Mirrors relief_fields_build in C++, which is the path an actual bake takes; this one is the oracle.
func _derive_fields(alt: PackedFloat32Array, vs: float, gw: int, gh: int) -> Array:
	var n := gw * gh
	var slope := PackedFloat32Array()
	slope.resize(n)
	var curv := PackedFloat32Array()
	curv.resize(n)
	var gxs := PackedFloat32Array()
	gxs.resize(n)
	var gzs := PackedFloat32Array()
	gzs.resize(n)
	var inv2 := 1.0 / (2.0 * vs)
	for iz in range(gh):
		var row := iz * gw
		var zm := maxi(iz - 1, 0) * gw
		var zp := mini(iz + 1, gh - 1) * gw
		for ix in range(gw):
			var xm := maxi(ix - 1, 0)
			var xp := mini(ix + 1, gw - 1)
			var c := alt[row + ix]
			var gx := (alt[row + xp] - alt[row + xm]) * inv2
			var gz := (alt[zp + ix] - alt[zm + ix]) * inv2
			gxs[row + ix] = gx
			gzs[row + ix] = gz
			slope[row + ix] = rad_to_deg(atan(sqrt(gx * gx + gz * gz)))
			# §21.6: METRES of deviation — the one-cell ring's mean height minus this cell's. The old form
			# divided by vs² instead of 4, so the same hollow read 16x smaller on a 4x coarser grid.
			curv[row + ix] = (alt[row + xp] + alt[row + xm] + alt[zp + ix] + alt[zm + ix]
					- 4.0 * c) * 0.25
	return [alt, slope, curv, gxs, gzs]


## The wider slope / curvature grids a selector's `measure_radius` asks for (§21.6), one entry per SELECTOR
## id: `[]` for a selector that left the radius at 0 — which reads the one-cell fields above, bit for bit
## what it read before this phase — and `[slope_grid, curv_grid]` otherwise. Selectors sharing a radius
## share one pair of grids, so N slope bands over 20 m cost one build.
##
## MUST agree with relief_fields_add_measured in C++, which is the path an actual bake takes; this one is
## the oracle. `alt` is _terrain_fields' first return, so the two measurements are of the same ground.
func _measured_fields(alt: PackedFloat32Array, curv_base: PackedFloat32Array,
		op_selectors: PackedFloat32Array, vs: float, gw: int, gh: int,
		field_source: int = Pasture3DTerrainMask.FieldSource.BELOW_LAYER) -> Array:
	var stride := Pasture3DReliefMaterial.SELECTOR_STRIDE
	var n_sel := op_selectors.size() / stride
	var out: Array = []
	out.resize(n_sel)
	out.fill([])
	if n_sel < 1:
		return out
	var by_radius := {}
	for s in range(n_sel):
		var b := s * stride
		var r := op_selectors[b + Pasture3DReliefMaterial.SELECTOR_RADIUS]
		if not (r > 0.0):
			continue # 0 = one cell = the base fields; NaN lands here too
		# This radius belongs to the OTHER field set — a host-source selector must not make the
		# below-layer set build a pair it will never read, and vice versa.
		if int(op_selectors[b + Pasture3DReliefMaterial.SELECTOR_FIELD_SOURCE]) != field_source:
			continue
		if not by_radius.has(r):
			by_radius[r] = _measure_at(alt, curv_base, r, vs, gw, gh)
		out[s] = by_radius[r]
	return out


## One [slope_grid, curv_grid] pair measured over `r` metres. Slope is the same central difference the
## one-cell field takes, over ±R cells instead of ±1; curvature is the mean of the ring of cells at radius
## r, minus the centre. Both clamp at the grid edge, as every derivative here does.
func _measure_at(alt: PackedFloat32Array, curv_base: PackedFloat32Array, r: float,
		vs: float, gw: int, gh: int) -> Array:
	var n := gw * gh
	var slope := PackedFloat32Array()
	slope.resize(n)
	var curv := PackedFloat32Array()
	curv.resize(n)
	var rc := maxi(1, int(round(r / vs)))
	var inv2 := 1.0 / (2.0 * float(rc) * vs)
	# The ring, built once. At r = vs it is the 4 axial and 4 diagonal neighbours — close to, and
	# deliberately not identical to, the one-cell field: `measure_radius = 0` is the preserved path.
	var rr := maxi(1, int(ceil(r / vs)))
	var ring_dx := PackedInt32Array()
	var ring_dz := PackedInt32Array()
	for dz in range(-rr, rr + 1):
		for dx in range(-rr, rr + 1):
			if absf(sqrt(float(dx * dx + dz * dz)) * vs - r) <= vs * 0.5:
				ring_dx.append(dx)
				ring_dz.append(dz)
	var inv_ring := 0.0 if ring_dx.is_empty() else 1.0 / float(ring_dx.size())
	for iz in range(gh):
		var row := iz * gw
		var zm := maxi(iz - rc, 0) * gw
		var zp := mini(iz + rc, gh - 1) * gw
		for ix in range(gw):
			var xm := maxi(ix - rc, 0)
			var xp := mini(ix + rc, gw - 1)
			var gx := (alt[row + xp] - alt[row + xm]) * inv2
			var gz := (alt[zp + ix] - alt[zm + ix]) * inv2
			slope[row + ix] = rad_to_deg(atan(sqrt(gx * gx + gz * gz)))
			if ring_dx.is_empty():
				# A radius under half a cell has no ring; the one-cell field IS the answer there.
				curv[row + ix] = curv_base[row + ix]
				continue
			var acc := 0.0
			for i in range(ring_dx.size()):
				var sx := clampi(ix + ring_dx[i], 0, gw - 1)
				var sz := clampi(iz + ring_dz[i], 0, gh - 1)
				acc += alt[sz * gw + sx]
			curv[row + ix] = acc * inv_ring - alt[row + ix]
	return [slope, curv]


## Oriented frame of the loop: [cx, cz, cos, sin, ex, ez] — centre, the unit X axis of the minimum-area
## enclosing rectangle, and its half-extents. FIT maps the source onto this rect, so the relief follows
## the loop's rotation instead of the world axes; every mode uses it for the normalised nu,nv that radial
## ops read. Computed once per bake from the already-decimated polygon (the hull of a decimated loop is
## small, so the O(h²) rotating-callipers sweep is cheap). Degenerate loops fall back to axis-aligned bounds.
func _loop_frame(poly: PackedVector2Array) -> Array:
	var hull := Geometry2D.convex_hull(poly)
	# convex_hull repeats the first point as the last; drop it so edges aren't double-counted.
	if hull.size() > 1 and hull[0].is_equal_approx(hull[hull.size() - 1]):
		hull.remove_at(hull.size() - 1)
	if hull.size() >= 3:
		var best_area := INF
		var best: Array = []
		for i in range(hull.size()):
			var e: Vector2 = hull[(i + 1) % hull.size()] - hull[i]
			var elen := e.length()
			if elen < 0.000001:
				continue
			var ux := e / elen
			var uy := Vector2(-ux.y, ux.x)
			var min_u := INF
			var max_u := -INF
			var min_v := INF
			var max_v := -INF
			for p in hull:
				var du := p.dot(ux)
				var dv := p.dot(uy)
				min_u = minf(min_u, du)
				max_u = maxf(max_u, du)
				min_v = minf(min_v, dv)
				max_v = maxf(max_v, dv)
			var area := (max_u - min_u) * (max_v - min_v)
			if area < best_area:
				best_area = area
				var centre: Vector2 = ux * ((min_u + max_u) * 0.5) + uy * ((min_v + max_v) * 0.5)
				best = [centre.x, centre.y, ux.x, ux.y, (max_u - min_u) * 0.5, (max_v - min_v) * 0.5]
		if not best.is_empty() and best[4] > 0.001 and best[5] > 0.001:
			return best
	# Fallback: axis-aligned bounds of the polygon.
	var mn := poly[0]
	var mx := poly[0]
	for p in poly:
		mn.x = minf(mn.x, p.x)
		mn.y = minf(mn.y, p.y)
		mx.x = maxf(mx.x, p.x)
		mx.y = maxf(mx.y, p.y)
	return [(mn.x + mx.x) * 0.5, (mn.y + mx.y) * 0.5, 1.0, 0.0,
			maxf((mx.x - mn.x) * 0.5, 0.001), maxf((mx.y - mn.y) * 0.5, 0.001)]


## ---- Rasterisation acceleration (PASTURE3D_LANDSCAPE_TOOLS_SPEC.md §9 performance) ----
##
## Curve3D bakes at ~0.2 m, so a simple loop becomes 1000s of edges — 5× finer than the 1 m terrain
## grid and the source of the O(cells × edges) freeze. Decimate the baked polyline down to roughly the
## terrain resolution before rasterising; the chamfer distance field below then runs in O(cells).

## 3-D version of _decimate, preserving XYZ for height. Written for the old Ridge/Trough rasterisers;
## after S6 its one caller is Pasture3DSpline, which decimates the line it publishes to the graph.
func _decimate3(pts: PackedVector3Array, step: float) -> PackedVector3Array:
	var n := pts.size()
	if n < 3:
		return pts
	var out := PackedVector3Array()
	out.append(pts[0])
	var acc := 0.0
	for i in range(1, n):
		var d := Vector2(pts[i].x - pts[i - 1].x, pts[i].z - pts[i - 1].z).length()
		acc += d
		if acc >= step:
			out.append(pts[i])
			acc = 0.0
	if out[out.size() - 1] != pts[n - 1]:
		out.append(pts[n - 1])
	return out


## Decimate a world-space point list, keeping a point about every `step` metres (drops the dense
## in-between bakes). Used for both closed loops (Mound) and open polylines (Ridge/Trough).
func _decimate(pts: PackedVector2Array, step: float) -> PackedVector2Array:
	var n := pts.size()
	if n < 3:
		return pts
	var out := PackedVector2Array()
	out.append(pts[0])
	var acc := 0.0
	for i in range(1, n):
		acc += pts[i].distance_to(pts[i - 1])
		if acc >= step:
			out.append(pts[i])
			acc = 0.0
	# Always keep the final point so an open polyline reaches its real end.
	if out[out.size() - 1] != pts[n - 1]:
		out.append(pts[n - 1])
	return out


## Exact analytic signed distance field of a closed world-space polygon over the grid. Positive inside,
## negative outside, in metres. Returns [PackedFloat32Array field, float max_inside_distance]. Inside is
## determined via exact scanline fill, and Euclidean boundary distances are evaluated analytically per cell,
## eliminating discrete chamfer discretization banding and octagonal facets.
func _signed_distance_field(poly: PackedVector2Array, min_x: float, min_z: float, vs: float, gw: int, gh: int) -> Array:
	var n := gw * gh
	var pc := poly.size()
	if pc < 3 or gw < 1 or gh < 1:
		return [Pasture3DGraphOps.zeros(n), 0.0]

	var inside := PackedByteArray()
	inside.resize(n)
	# Even-odd scanline fill (half-open edge rule avoids double-counting shared vertices).
	for iz in range(gh):
		var zc := min_z + iz * vs
		var xs := PackedFloat32Array()
		for e in range(pc):
			var pa := poly[e]
			var pb := poly[(e + 1) % pc]
			if (pa.y <= zc and pb.y > zc) or (pb.y <= zc and pa.y > zc):
				var tt := (zc - pa.y) / (pb.y - pa.y)
				xs.append(pa.x + tt * (pb.x - pa.x))
		xs.sort()
		var row := iz * gw
		var k := 0
		while k + 1 < xs.size():
			var ix0 := int(ceil((xs[k] - min_x) / vs))
			var ix1 := int(floor((xs[k + 1] - min_x) / vs))
			if ix0 < 0:
				ix0 = 0
			if ix1 > gw - 1:
				ix1 = gw - 1
			for ix in range(ix0, ix1 + 1):
				inside[row + ix] = 1
			k += 2

	# Precompute box-local polygon segments for fast analytic distance evaluation
	var seg_ax := PackedFloat32Array()
	var seg_ay := PackedFloat32Array()
	var seg_abx := PackedFloat32Array()
	var seg_aby := PackedFloat32Array()
	var seg_inv_len2 := PackedFloat32Array()
	var seg_min_x := PackedFloat32Array()
	var seg_min_y := PackedFloat32Array()
	var seg_max_x := PackedFloat32Array()
	var seg_max_y := PackedFloat32Array()
	seg_ax.resize(pc)
	seg_ay.resize(pc)
	seg_abx.resize(pc)
	seg_aby.resize(pc)
	seg_inv_len2.resize(pc)
	seg_min_x.resize(pc)
	seg_min_y.resize(pc)
	seg_max_x.resize(pc)
	seg_max_y.resize(pc)

	for e in range(pc):
		var pa := poly[e]
		var pb := poly[(e + 1) % pc]
		var ax := float(pa.x - min_x)
		var ay := float(pa.y - min_z)
		var bx := float(pb.x - min_x)
		var by := float(pb.y - min_z)
		var abx := bx - ax
		var aby := by - ay
		var len2 := abx * abx + aby * aby
		seg_ax[e] = ax
		seg_ay[e] = ay
		seg_abx[e] = abx
		seg_aby[e] = aby
		seg_inv_len2[e] = 1.0 / len2 if len2 > 1e-12 else 0.0
		seg_min_x[e] = minf(ax, bx)
		seg_max_x[e] = maxf(ax, bx)
		seg_min_y[e] = minf(ay, by)
		seg_max_y[e] = maxf(ay, by)

	var field := PackedFloat32Array()
	field.resize(n)
	var max_inside := 0.0

	# Exact analytic Euclidean distance per cell with spatial AABB pruning and neighbor warm-start
	var last_best_s := 0
	for iz in range(gh):
		var qy := float(iz * vs)
		var row := iz * gw
		for ix in range(gw):
			var qx := float(ix * vs)
			var i := row + ix

			# Warm-start with previous cell's closest segment
			var best_s := last_best_s
			var bqax := qx - seg_ax[best_s]
			var bqay := qy - seg_ay[best_s]
			var bt := clampf((bqax * seg_abx[best_s] + bqay * seg_aby[best_s]) * seg_inv_len2[best_s], 0.0, 1.0)
			var bdx := bqax - bt * seg_abx[best_s]
			var bdy := bqay - bt * seg_aby[best_s]
			var min_d2 := bdx * bdx + bdy * bdy

			for e in range(pc):
				if e == best_s:
					continue
				var cdx := maxf(0.0, maxf(seg_min_x[e] - qx, qx - seg_max_x[e]))
				var cdy := maxf(0.0, maxf(seg_min_y[e] - qy, qy - seg_max_y[e]))
				if cdx * cdx + cdy * cdy >= min_d2:
					continue

				var qax := qx - seg_ax[e]
				var qay := qy - seg_ay[e]
				var t := clampf((qax * seg_abx[e] + qay * seg_aby[e]) * seg_inv_len2[e], 0.0, 1.0)
				var dx := qax - t * seg_abx[e]
				var dy := qay - t * seg_aby[e]
				var d2 := dx * dx + dy * dy
				if d2 < min_d2:
					min_d2 = d2
					best_s = e

			last_best_s = best_s
			var d := sqrt(min_d2)
			if inside[i] == 1:
				field[i] = d
				if d > max_inside:
					max_inside = d
			else:
				field[i] = -d

	return [field, max_inside]


## ---- Virtuals for subclasses ----

func _get_blend_mode() -> int:
	return BLEND_REPLACE


## Map type this brush paints (TYPE_HEIGHT default; Pasture3DSplat returns TYPE_CONTROL). Drives the
## reserved layer's type, update_maps, and which brush layers this tool shares with.
func _map_type() -> int:
	return PASTURE_3D_MAPTYPE_HEIGHT


## Does this brush write into the terrain? False for a node that exists only to PUBLISH GEOMETRY —
## Pasture3DSpline, whose whole job is to be authored as a curve and read by a graph.
##
## Declared as a hook rather than left to an empty `_paint_spline` override, because painting is not the
## part that has to be suppressed. An empty paint still reserves a tool layer, still joins the sibling
## repaint of every other brush on that layer, and still shows a Layer dropdown, an Add Water button and
## a blend mode that decide nothing. Those are all layer-binding consequences, and this is the one
## question they all hang off.
##
## What a `false` brush KEEPS is everything that made it worth being a brush: the gizmo, point pick /
## add / remove, tangent handles, surface snap, corner rounding, the nameplate, Brush Stats, Make
## Splines Unique and the placement tool. All of those are keyed on this class, and re-implementing them
## on a bare Node3D is the cost this hook exists to avoid.
##
## See PASTURE3D_SPLINE_GRAPH_SPEC.md §4.2 for the site list, and the counter-argument on
## Pasture3DSimPass — three of whose four objections to extending this base are answered by this hook.
func _paints() -> bool:
	return true


## Default tool-layer name for a fresh node of this type (e.g. "Mounds"). Used to build _layer_owner.
func _default_layer_name() -> String:
	return "Brush"


## Whether a fresh node of this brush starts with snap_to_surface on. Area brushes (Mound/Plow/Splat)
## want their loop glued to the ground; line brushes (Ridge/Trough) author vertical crest/bed shapes in
## 3D, so they default OFF. Applied in _init (scene-stored values still win).
func _default_snap_to_surface() -> bool:
	return true


func _padding() -> float:
	return 2.0


## The Modifier Margin actually in force: the exported metres, but only on a host that runs the stack (the
## property is hidden elsewhere and a stray stored value must not silently widen a brush that can't use it).
##
## A graph whose nodes write past the outline (a Leveler's OUTSIDE wall, `_graph_outward_reach`) raises it
## to that reach, so the authored margin is a floor rather than something the user has to match by hand.
func _effective_modifier_margin() -> float:
	if not _supports_modifiers():
		return 0.0
	return maxf(maxf(modifier_margin, 0.0), _graph_outward_reach())


## The largest `outward_reach()` of any active graph modifier: metres past the outline a graph writes at
## full strength. See Pasture3DGraphNode.outward_reach.
func _graph_outward_reach() -> float:
	var r := 0.0
	for m in modifiers:
		if m is Pasture3DNodeGraph and m.is_active() and m.graph != null:
			r = maxf(r, m.graph.outward_reach())
	return r


## The lateral reach the footprint AABB is padded by on every side: the subclass's intrinsic `_padding()`
## (which keeps the SDF a cell or two clear of the grid edge) PLUS the Modifier Margin. Every footprint /
## span / grid-extent computation goes through this, so widening the margin widens the grid the modifier
## stack evaluates over — which is the whole point (see `modifier_margin`).
##
## `crease_smoothing` joins them because a blur is not a local operator: a cell within the kernel's reach
## of the grid edge is averaged with samples that were never rasterised. See `_crease_blur_reach()`.
func _total_padding() -> float:
	return _padding() + _effective_modifier_margin() + _crease_blur_reach()


## How far INWARD from an edge an edit to that edge can change this brush's paint, in metres, on top of
## `_total_padding()`. A dirty-rect bake after a point drag pads the moved span's box by it; INF sends the
## drag down the whole-footprint path instead.
##
## ---- WHY THE PADDING ALONE WAS NOT ENOUGH ----
##
## `_total_padding()` is how far the paint reaches OUTWARD past the outline. An SDF brush also reaches
## inward: every cell reads its distance to the NEAREST edge, so a moved edge changes every cell whose
## distance to it matters. A capped ramp stops mattering at its run. A free-rising cone or a dome
## normalised on the widest interior distance never stops, so moving one vertex moves ground up to the
## ridge, far outside the span's box. The rect bake left those cells at the previous shape, in blocks whose
## edges were the layer's tile edges (demo_massive_world, 2026-09-27; gate bench/RectEditReachGate).
##
## 0 is right for a brush with no loop to measure from. Not `_stack_edit_reach()` by default: a road's
## grading step is a field step too, and the road already bounds what its edit moved with its own spill
## boxes (RectBakeAlignmentGate [A]/[E]); sending it whole-footprint threw those away.
func _edit_reach() -> float:
	return 0.0


## A LOOP brush's `_edit_reach()` (Mound, Plow) once its modifier stack has run, given `p_host`, the reach
## of the brush's own shape. A field step (smoothing, erosion) solves over the whole grid, and a relief
## modifier is framed by the whole loop, so neither is local to a moved span: INF. Noise reads world XZ at
## one cell and adds nothing.
##
## A GRAPH step is as local as its nodes say (Pasture3DTerrainGraph.edit_reach). Its input changed out to
## the reach so far, so its output changed out to that PLUS the graph's — the reaches add, where the brush's
## own and a pointwise step's only take the larger. Its composite mask is a separate change: a CUSTOM
## feather ramps over its own width from the rim, which the brush's falloff need not cover.
func _stack_edit_reach(p_host: float = 0.0) -> float:
	if not _supports_modifiers():
		return p_host
	var reach := p_host
	for m in modifiers:
		if m == null or not m.is_active():
			continue
		if m is Pasture3DNodeGraph:
			if m.graph == null:
				continue
			reach += m.graph.edit_reach()
			if m.feather_mode == Pasture3DNodeGraph.FeatherMode.CUSTOM:
				reach = maxf(reach, m.custom_falloff_width)
			continue
		if m is Pasture3DNodeRelief or m.needs_grid():
			return INF
	return reach


## Gate controls (RectEditReachGate): a point drag's box ignores `_edit_reach()` / does not wrap a closed
## loop's neighbours past its first and last point.
var rect_ignores_edit_reach: bool = false
var rect_no_closed_wrap: bool = false
## Gate control (RectEditReachGate [GO]): a point drag's box drops `_total_padding()` and keeps the reach.
var rect_ignores_padding: bool = false


## How far, in metres, the crease-smoothing kernel reaches — the sum of the three box passes' half-widths.
##
## ---- WHY THE FOOTPRINT HAS TO GROW BY THIS ----
##
## The blur runs on the rasterised grid, and the grid is only as big as the footprint. Any cell closer to
## the grid edge than the kernel's reach is averaged against samples that do not exist, and no boundary
## rule fixes that: the field outside a loop is linear only ACROSS a straight edge, so extrapolation is
## exact along the flanks and wrong near the corners, which is precisely where the grid corners are.
## Measured on a 100 m square loop with 10 m of padding, the blurred field differed from the same blur
## computed over a grid with 150 m of slack by 0.37 m at 4 m of smoothing and 9.67 m at 34 m — worst
## exactly at the stamped rectangle's corner, which is the hard edge that shows up in the viewport. It
## takes a large value to become visible because at small radii the kernel still fits inside `_padding()`.
##
## A BOX kernel weights the sample at its edge exactly as much as the one at its centre, so this is the
## full reach and not a tail that can be truncated cheaply. The grid therefore grows with the radius the
## user asked for — at 34 m over a 100 m mound that is roughly nine times the cells — which is the honest
## cost of the setting rather than a cheaper wrong answer.
##
## It is ALSO how far the smoothed footprint rim reaches past the outline (`_crease_profile_table`), which
## needs the same padding for the same reason and to the same distance: both are that one kernel's reach.
func _crease_blur_reach() -> float:
	if crease_smoothing <= 0.0 or not _has_corner_rounding():
		return 0.0
	var vs: float = terrain.vertex_spacing if terrain else 1.0
	if vs <= 0.0:
		return 0.0
	var reach := 0
	for w in _blur_box_sizes(crease_smoothing / vs, 3):
		reach += (w - 1) / 2
	return float(reach) * vs


func _spline_paintable(path: Path3D) -> bool:
	return path.curve != null and path.curve.point_count >= _min_points()


func _min_points() -> int:
	return 2


## Whether the loop wraps last-point-to-first (a closed ring). Closed-fill brushes (Mound/Plow/Splat,
## and since S6 the Plow presets Ridge/Trough, min ≥ 3 points) are always closed; the open polyline
## brush Pasture3DSpline overrides this with a runtime toggle. Drives loop-wrap in the gizmo (tangents, segment insertion) and the rasterizers.
func _is_closed() -> bool:
	return _min_points() >= 3


## Does this brush rasterise through the closed-loop signed distance field (`_signed_distance_field` and
## its native/GPU twins)? Only those brushes have an outline to fillet and a medial axis to smooth, so
## only they show `corner_radius` and `crease_smoothing`.
##
## NOT `_is_closed()`. Before S6 the standing example was a Ridge with its closed toggle on: a ring, and
## still a polyline brush with no loop field to fillet. Ridge became a Plow preset and stopped being that
## example -- Pasture3DSpline is the one now, an open line that publishes geometry and rasterises nothing.
## The two questions look alike and are not, which is why this stayed a separate hook rather than
## collapsing into `_is_closed()` the moment its only counter-example moved.
func _has_corner_rounding() -> bool:
	return false


## Hide the two context-dependent controls rather than leaving dead ones on screen:
##   - `corner_radius` / `crease_smoothing` on brushes with no loop field to shape.
##   - `Make Splines Unique` unless the shared-curve warning is actually up.
##
## The Make Unique visibility is re-evaluated by `_refresh_group_warnings`, which now also notifies the
## property list — a hint that changes without `notify_property_list_changed` is a hint the inspector
## never sees, and reading the property back cannot tell you that.
func _validate_property(property: Dictionary) -> void:
	match property.name:
		"corner_radius", "crease_smoothing":
			if not _has_corner_rounding():
				property.usage &= ~PROPERTY_USAGE_EDITOR
		"_make_unique_btn":
			if _shared_curve_spline_names().is_empty():
				property.usage &= ~PROPERTY_USAGE_EDITOR
		"spline_margin", "fit_tolerance", "auto_fit_loop", "_fit_btn":
			# Spline Fit needs both halves: a loop to grow and a modifier stack that reads a spline to
			# grow it TO. See `_supports_spline_fit`.
			if not _supports_spline_fit():
				property.usage &= ~PROPERTY_USAGE_EDITOR
		"_add_water_btn", "force_gdscript_raster", "log_bake_timing":
			# Water is authored inside a brush's loop, and the other two describe a bake. A brush that
			# paints nothing has no basin to fill and no rasteriser to A/B.
			if not _paints():
				property.usage &= ~PROPERTY_USAGE_EDITOR


## Give each of this brush's splines that shares a Curve3D a private copy (undoable, one action for all
## of them). The counterpart to the shared-curve warning: duplicating a brush copies the Path3D but not
## its curve, so both clones bake off one curve until this is pressed.
##
## Duplicates only OUR splines. The other holder of the curve keeps the original, which is what makes
## this safe to press on either side of the pair — pressing it on the duplicate leaves the original
## exactly as it was authored.
func make_splines_unique() -> void:
	var shared := _shared_curve_spline_names()
	if shared.is_empty():
		return
	var targets: Array[Path3D] = []
	for s in _get_splines():
		if String(s.name) in shared:
			targets.append(s)
	if targets.is_empty():
		return
	var ur := _editor_undo()
	if ur:
		ur.create_action("Make Brush Splines Unique")
		for s in targets:
			# `duplicate(true)` on a Curve3D deep-copies the point array; the shallow duplicate would
			# hand back a curve that still shares its points and defeat the whole button.
			ur.add_do_property(s, "curve", s.curve.duplicate(true))
			ur.add_undo_property(s, "curve", s.curve)
		ur.commit_action()
	else:
		for s in targets:
			s.curve = s.curve.duplicate(true)
	# `curve_changed` already rebinds and re-bakes each Path3D we touched (see `_on_path_curve_changed`),
	# so all that is left is telling every brush the sharing picture moved.
	_refresh_group_warnings()


## Re-resolve and re-bake every brush whose graph reads a spline of THIS brush.
##
## The counterpart to `_refresh_owner` for a brush that paints nothing. `_refresh_owner` walks inward —
## my layer, my siblings, my footprint. This walks outward: what my edit changed is an INPUT to somebody
## else's graph, and only that somebody can act on it.
##
## RESOLUTION HAPPENS HERE rather than being left to the consumer's own bake, because the consumer may be
## FROZEN. Assigning the new path is what emits `changed` through the graph and marks the modifier stale;
## a frozen modifier that is never told serves the old field forever with nothing on screen saying so.
## After this, a LIVE consumer re-solves on the refresh scheduled below and a FROZEN one raises its
## "press Bake Graph" warning — which is the correct outcome, and the one that reads as a bug when it is
## not explained. Pasture3DGraphNodeSplineSource.node_warnings says it at the node too.
##
## Matched by KEY, so this is generic: it would serve a Mound read through a Shape Source just as well.
## Only the non-painting path calls it today. A painting brush already re-bakes itself when edited, and
## making its consumers follow as well is a behaviour change that belongs to whoever wants it rather than
## a side effect of adding a spline.
## NOT gated on `Engine.is_editor_hint()`, deliberately. The editor-only half of the work is the
## re-bake, and `_schedule_refresh` already declines to queue one outside the editor; the RESOLUTION half
## is plain data and must run wherever it is called from, or a headless gate calling this measures
## nothing and reports a pass for it (gate-pass-can-mean-nothing-ran).
func _refresh_consumers() -> void:
	if not is_inside_tree():
		return
	var key := shape_key()
	for n in get_tree().get_nodes_in_group(BRUSH_GROUP):
		if n == self or not (n is Pasture3DTerrainBrush) or not is_instance_valid(n):
			continue
		var b := n as Pasture3DTerrainBrush
		if b.terrain != terrain or not _brush_reads_spline(b, key):
			continue
		for m in b.modifiers:
			var mg := m as Pasture3DNodeGraph
			if mg != null and mg.graph != null:
				Pasture3DGraphSources.resolve(mg.graph, b)
		b._schedule_refresh()
		if b.is_inside_tree():
			b.update_gizmos()
	if is_inside_tree():
		update_gizmos()


## Does `p_brush`'s modifier stack hold a graph with a Spline Source that names `p_key`?
##
## An EMPTY key also counts, but only when we are the brush's own child: an empty key resolves to the
## host's first Pasture3DSpline child (§5.1), so it names us exactly when we are that child. Treating an
## empty key as "matches everything" would re-bake every preset in the scene on every spline edit.
func _brush_reads_spline(p_brush: Pasture3DTerrainBrush, p_key: String) -> bool:
	for m in p_brush.modifiers:
		var mg := m as Pasture3DNodeGraph
		if mg == null or mg.graph == null:
			continue
		for node in mg.graph.nodes:
			if node == null or node.op() != &"spline_source":
				continue
			if node.spline_key == p_key:
				return true
			if String(node.spline_key).is_empty() and get_parent() == p_brush:
				return true
		# A PATH graph parameter reads a spline by this brush's key, with the same empty-key rule. Matched
		# per HOST, through its override: two brushes sharing one graph read two different splines.
		for id in mg.graph.param_ids():
			if not mg.graph.find_param(id).is_path():
				continue
			var k := mg.param_key(id)
			if k == p_key or (k.is_empty() and get_parent() == p_brush):
				return true
	return false


func _paint_spline(_path: Path3D) -> void:
	push_error("Pasture3DTerrainBrush._paint_spline must be overridden by a subclass.")


func _make_starter_curve() -> Curve3D:
	return Curve3D.new()


func _spline_basename() -> String:
	return "Spline"


## ---- Inspector: the "Brush Stats" readout ----
##
## A read-only category answering "how big is the thing I just drew?" in world units, so the scale of an
## edit is legible from the inspector rather than inferred from the viewport zoom.
##
## Every figure is DERIVED from the live curves — nothing is authored, so a stat can never disagree with
## the shape it describes. The inspector shows a snapshot taken on the first read after each bake
## (`_stats_shown`, dropped by `_refresh_stats_display`; see there for why the bake and not the curve's
## `changed`), and re-reads it on its own auto-refresh without rebuilding the property list.
##
## ---- WHY LENGTH AND AREA CHANGE MEANING WITH `_is_closed()` ----
##
## A closed brush (Mound/Plow/Splat) is a REGION: its length is the PERIMETER of the ring and its area is
## the ground the ring encloses. An open one (Ridge/Trough) is a CENTRELINE: it encloses nothing, and the
## shoelace of an open polyline is a number with no referent — it would quietly report the area of the
## accidental polygon formed by joining the last point back to the first. So for an open brush the area
## reported is the CORRIDOR it paints: centreline length × twice the brush's lateral reach. The two cases
## use DIFFERENT PROPERTY NAMES (Perimeter/Area vs Length/Corridor Area) rather than one field with a
## changing meaning, because a field whose label is honest only sometimes is worse than no field.
const STATS_PREFIX: String = "stats_"


## Frame the cached stats were computed on, and the cache. The inspector reads the group one property at
## a time, so an uncached `_brush_stats` ran five to seven times per refresh — tolerable while every figure
## was arithmetic over the control points, not once terrain SAMPLING joined them.
##
## Keyed on the frame rather than invalidated by hand: a hand-invalidated cache has to be told about every
## way a stat can change (a curve edit, a node move, a terrain rebake, a `corner_radius` tweak, a modifier
## added), and the one nobody remembers is the one that silently reports last week's number. A frame key
## cannot go stale — the worst it can do is recompute.
var _stats_frame: int = -1
## What the inspector shows: `_brush_stats()` as of the first read after the last bake. See `_get_stat`.
var _stats_shown: Dictionary = {}
## `_is_closed()` when the stat rows were last listed, which decides their names.
var _stats_listed_closed: bool = false
var _stats_cache: Dictionary = {}


## Every Brush Stats figure, computed fresh from the live splines. Keys: splines, points, length,
## footprint (Vector2, XZ size), area, cells, elev_min, elev_max, slope (mean |grad h|), sampled.
##
## Measures the BAKED curve, not the authored one — `_baked_world_points` applies `corner_radius`, so a
## filleted ring reports the shorter perimeter and smaller area that actually get stamped. That is the
## intent: the panel describes the footprint on the terrain, not the polygon in the gizmo.
func _brush_stats() -> Dictionary:
	var frame := Engine.get_process_frames()
	if frame == _stats_frame and not _stats_cache.is_empty():
		return _stats_cache
	var out := {
		"splines": 0, "points": 0, "length": 0.0,
		"footprint": Vector2.ZERO, "area": 0.0, "cells": 0.0,
		"elev_min": NAN, "elev_max": NAN, "slope": NAN, "sampled": 0,
	}
	var closed := _is_closed()
	# The brush's own lateral reach only. `_total_padding` would fold in `modifier_margin`, which is a bake
	# skirt (see the margin note on the stack) and not part of the shape the user drew — including it would
	# make the footprint jump the moment a modifier was added, which reads as the shape having grown.
	var reach: float = _padding()
	var mn := Vector2.INF
	var mx := -Vector2.INF
	for path in _get_splines():
		var c: Curve3D = path.curve if is_instance_valid(path) else null
		if c == null or c.point_count < _min_points():
			continue
		out["splines"] = int(out["splines"]) + 1
		out["points"] = int(out["points"]) + c.point_count
		var pts := _baked_world_points(path)
		if pts.is_empty():
			continue
		# Measured on the baked polyline in WORLD XZ, not via `Curve3D.get_baked_length()`: that length is
		# local (a scaled Path3D would misreport), it is 3D (a spline draped over a slope would read longer
		# than the ground it covers), and it cannot close the ring.
		var flat := PackedVector2Array()
		for p in pts:
			var v := Vector2(p.x, p.z)
			flat.append(v)
			mn = mn.min(v)
			mx = mx.max(v)
		var span := flat.size() if closed else flat.size() - 1
		for i in range(span):
			out["length"] = float(out["length"]) + flat[i].distance_to(flat[(i + 1) % flat.size()])
		if closed:
			out["area"] = float(out["area"]) + _polygon_area(flat)
	if int(out["splines"]) == 0:
		_stats_frame = frame
		_stats_cache = out
		return out
	if not closed:
		out["area"] = float(out["length"]) * 2.0 * reach
	mn -= Vector2(reach, reach)
	mx += Vector2(reach, reach)
	out["footprint"] = mx - mn
	var vs: float = terrain.vertex_spacing if is_instance_valid(terrain) else 0.0
	if vs > 0.0:
		var fp: Vector2 = out["footprint"]
		out["cells"] = (fp.x / vs) * (fp.y / vs)
	_sample_relief(out, mn, mx, vs)
	_stats_frame = frame
	_stats_cache = out
	return out


## Largest grid the relief sampler will lay over a footprint, per side. The sampler is a per-inspector-
## refresh cost on the editor's main thread, so it is bounded by SAMPLE COUNT and not by resolution: a
## brush covering a whole region gets the same 64x64 = 4096 height reads as a small one, just spaced
## further apart.
const STATS_RELIEF_SAMPLES: int = 64


## Fill `p_out`'s elev_min / elev_max / slope / sampled by reading the composited terrain height over the
## footprint box `p_mn`..`p_mx`.
##
## ---- WHAT THIS MEASURES, AND THE TWO PLACES IT IS DELIBERATELY APPROXIMATE ----
##
## It reads `get_height` — the FINISHED surface, this brush's own contribution included. That is the
## question the panel is for ("how big is the landform I made"), not `_base_height_below`, which would
## answer "what was here before" and report a flat 0 relief for a mound raised on a plain.
##
## 1. It samples the footprint BOX, not the loop's interior. Consistent with the Footprint field directly
##    above it, and the box is what the bake clears anyway — but a thin diagonal ridge's box is mostly
##    ground the brush never touches, so its relief is the neighbourhood's, not the ridge's.
## 2. The slope is a central difference at the SAMPLE step, which for a large footprint is far coarser
##    than `vertex_spacing`. Coarse differencing smooths, so mean slope is a floor on the real per-vertex
##    figure, never a ceiling. The step is clamped to `vertex_spacing` at the fine end so a small brush
##    reads the terrain exactly rather than inventing detail between vertices.
func _sample_relief(p_out: Dictionary, p_mn: Vector2, p_mx: Vector2, p_vs: float) -> void:
	if not is_configured():
		return
	var size := p_mx - p_mn
	if size.x <= 0.0 or size.y <= 0.0:
		return
	# One step for both axes so the central difference is isotropic and the slope needs no per-axis run.
	var step := maxf(maxf(size.x, size.y) / float(STATS_RELIEF_SAMPLES), maxf(p_vs, 0.01))
	var nx := int(size.x / step) + 1
	var nz := int(size.y / step) + 1
	if nx < 2 or nz < 2:
		return
	var h := PackedFloat32Array()
	h.resize(nx * nz)
	var lo := INF
	var hi := -INF
	var n := 0
	for iz in range(nz):
		for ix in range(nx):
			var y: float = terrain.data.get_height(
					Vector3(p_mn.x + ix * step, 0.0, p_mn.y + iz * step))
			# A footprint reaching past the authored regions reads NAN there. Those cells are excluded
			# rather than clamped to zero: a mound at the edge of the world must not report a cliff down
			# to sea level that only exists where there is no terrain.
			if not is_finite(y):
				h[iz * nx + ix] = NAN
				continue
			h[iz * nx + ix] = y
			lo = minf(lo, y)
			hi = maxf(hi, y)
			n += 1
	p_out["sampled"] = n
	if n == 0:
		return
	p_out["elev_min"] = lo
	p_out["elev_max"] = hi
	# Mean |grad h| by central difference, over interior samples whose four neighbours all read finite.
	var acc := 0.0
	var g := 0
	for iz in range(1, nz - 1):
		for ix in range(1, nx - 1):
			var c: float = h[iz * nx + ix]
			var xp: float = h[iz * nx + ix + 1]
			var xm: float = h[iz * nx + ix - 1]
			var zp: float = h[(iz + 1) * nx + ix]
			var zm: float = h[(iz - 1) * nx + ix]
			if not (is_finite(c) and is_finite(xp) and is_finite(xm) \
					and is_finite(zp) and is_finite(zm)):
				continue
			var dx := (xp - xm) / (2.0 * step)
			var dz := (zp - zm) / (2.0 * step)
			acc += sqrt(dx * dx + dz * dz)
			g += 1
	if g > 0:
		p_out["slope"] = acc / float(g)


## Unsigned area of an XZ polygon (shoelace). The sign is dropped: a ring's area does not depend on which
## way round the user happened to draw it.
func _polygon_area(p_pts: PackedVector2Array) -> float:
	var n := p_pts.size()
	if n < 3:
		return 0.0
	var acc := 0.0
	for i in range(n):
		var a := p_pts[i]
		var b := p_pts[(i + 1) % n]
		acc += a.x * b.y - b.x * a.y
	return absf(acc) * 0.5


func _fmt_distance(p_m: float) -> String:
	if p_m >= 1000.0:
		return "%.2f km" % (p_m / 1000.0)
	if p_m >= 10.0:
		return "%.1f m" % p_m
	return "%.2f m" % p_m


## Area in the unit a reader can picture at that size: km² for the regional, hectares for the mid-scale
## (where m² has already become an unreadable pile of digits), m² for the small.
func _fmt_area(p_m2: float) -> String:
	if p_m2 >= 1000000.0:
		return "%.2f km²" % (p_m2 / 1000000.0)
	if p_m2 >= 10000.0:
		return "%.2f ha" % (p_m2 / 10000.0)
	return "%.0f m²" % p_m2


## Slope as both a percentage (rise over run, how a grade is quoted) and degrees (how a viewport reads).
## Neither alone is enough: 100% sounds impassable and is only 45 degrees.
func _fmt_slope(p_grad: float) -> String:
	return "%.1f%% (%.1f°)" % [p_grad * 100.0, rad_to_deg(atan(p_grad))]


func _fmt_count(p_n: float) -> String:
	if p_n >= 1000000.0:
		return "%.2f M" % (p_n / 1000000.0)
	if p_n >= 1000.0:
		return "%.1f k" % (p_n / 1000.0)
	return "%d" % int(round(p_n))


## Value of one `stats_*` property, or null if `p_property` is not one. Split out of `_get` so the readout
## sits next to the maths it formats.
func _get_stat(p_property: StringName) -> Variant:
	if not String(p_property).begins_with(STATS_PREFIX):
		return null
	# The snapshot from the last bake, not `_brush_stats()` live: the inspector re-reads every visible
	# property on its auto-refresh interval, several times a second, and the elevation figures sample the
	# terrain. Taken on the first read after a bake, so the readout still changes on the bake's beat.
	if _stats_shown.is_empty():
		_stats_shown = _brush_stats()
	var s := _stats_shown
	if int(s["splines"]) == 0:
		return "—"
	var fp: Vector2 = s["footprint"]
	match p_property:
		&"stats_splines":
			return "%d (%d points)" % [int(s["splines"]), int(s["points"])]
		&"stats_length", &"stats_perimeter":
			return _fmt_distance(float(s["length"]))
		&"stats_footprint":
			return "%s × %s" % [_fmt_distance(fp.x), _fmt_distance(fp.y)]
		&"stats_area", &"stats_corridor_area":
			return _fmt_area(float(s["area"]))
		&"stats_elevation":
			if int(s["sampled"]) == 0:
				return "—"
			var lo: float = float(s["elev_min"])
			var hi: float = float(s["elev_max"])
			return "%s – %s  (Δ %s)" % [_fmt_distance(lo), _fmt_distance(hi), _fmt_distance(hi - lo)]
		&"stats_mean_slope":
			if not is_finite(float(s["slope"])):
				return "—"
			return _fmt_slope(float(s["slope"]))
		&"stats_cells":
			if float(s["cells"]) <= 0.0:
				return "—"
			return "%s verts @ %.2f m" % [_fmt_count(float(s["cells"])), terrain.vertex_spacing]
	return null


## Whether the Brush Stats ROWS differ from the ones last listed, which only a rebuild can show.
func _stats_rows_changed() -> bool:
	return _is_closed() != _stats_listed_closed


## Re-read the Brush Stats fields in the inspector.
##
## Driven off the BAKE rather than off each curve `changed`, for two reasons. It is a property-list rebuild,
## which is too heavy to run per mouse-move while a handle is dragged; and the figures describe what was
## painted, so refreshing them on the same beat as the paint keeps the readout and the terrain telling the
## same story instead of the numbers running ahead of the surface.
func _refresh_stats_display() -> void:
	# BEFORE the editor guard, and unconditional. The frame key alone is not enough here: `process_frame`
	# fires DURING a frame, so an edit and a re-read can land either side of the signal while
	# `Engine.get_process_frames()` still reads the same number — and the cache then serves the figures
	# from before the edit. Dropping the key outright at the one moment the numbers are known to have moved
	# costs a single recompute and removes the window. It runs outside the editor check because the cache is
	# not an editor concern; only the notify below is.
	_stats_frame = -1
	_stats_shown = {}
	if not Engine.is_editor_hint() or not is_inside_tree():
		return
	# NOT an unconditional notify_property_list_changed(). The inspector re-reads property VALUES on its
	# own auto-refresh; a rebuild is needed only when the ROWS change, which here means Length/Perimeter
	# and Corridor Area/Area swapping with `_is_closed()`. A rebuild after every bake collapsed every
	# expanded sub-resource -- a road segment, a modifier -- and took the focus from the text field being
	# typed into, since the edit itself had scheduled the bake.
	if not _stats_rows_changed():
		return
	var inspector := EditorInterface.get_inspector()
	if inspector != null and inspector.get_edited_object() == self:
		notify_property_list_changed()


# ---- Spline Fit: the loop follows the splines its graph reads --------------------------------------
#
# PASTURE3D_SPLINE_GRAPH_SPEC.md §9.4. Offered only where `_supports_modifiers() and _is_closed()` --
# a Plow and its presets -- because it is meaningless anywhere else: a brush with no loop has nothing to
# fit, and a brush with no modifier stack reads no input spline to fit it TO.
#
# ---- WHY THE LOOP HAS TO CHASE THE SPLINE AT ALL ----
#
# The loop is the extent. Everything the Plow does -- the mask, the dirty rect, the per-extent frozen
# graph cache keyed on `ox,oz,gw,gh` -- is bounded by it, and that is the performance argument for the
# whole S6 rebuild. But the thing being CARVED is a child `Pasture3DSpline`, which the user drags
# independently. Drag it past the rim and the carve is clipped, in exactly the place the rim feather
# is, so it reads as a wall rather than as a missing end.
#
# ---- GROW ONLY, AND THAT IS A DECISION ----
#
# A refit that also pulled the loop IN would fight every user who deliberately drew a loop larger than
# the spline: a Ridge with room for erosion spill, a Plow whose graph reaches past its crest. Growing is
# the case where NOT acting produces a visibly clipped carve; shrinking is the case where acting
# destroys authored intent. So growing is automatic and shrinking is `Fit to Splines`, a button.
@export_group("Spline Fit")

## Metres of loop kept clear around every input spline.
##
## The carve's flank reach plus a margin. A crest whose flank is cut off at the loop rim reads as a wall,
## and the rim is exactly where the feather is -- so the default is generous rather than tight.
@export var spline_margin: float = 30.0:
	set(v):
		spline_margin = maxf(v, 0.0)
		_schedule_refresh()

## How far the fitted loop may deviate from the exact offset outline, in metres. Bigger means FEWER
## control points.
##
## The loop is traced off a distance field as a dense ring and then simplified, and this is the
## simplification's tolerance -- which is what actually decides how far apart the points end up. Named
## for the tolerance rather than for a spacing because a straight run needs two points however long it
## is: an offset outline is mostly straight, and a spacing dial would put points along it that carry no
## shape.
##
## IT ALSO GROWS THE LOOP BY THE SAME AMOUNT, and that is not a side effect to fix. A simplification can
## only cut INWARD, so the contour is taken at `spline_margin + fit_tolerance` and cut back by at most
## `fit_tolerance` -- which is what keeps `spline_margin` a promise rather than an aspiration. Ask for a
## much coarser loop and you get a slightly bigger one; at the default it is a metre.
## The default is metres rather than centimetres because an offset outline is a shape people EDIT. At
## 1 m a 360 m ring comes back with 138 control points, one every two and a half metres, and dragging
## that is worse than redrawing it; at 4 m it is a few dozen and still well inside a 30 m margin.
@export_range(0.1, 50.0, 0.1, "or_greater", "suffix:m") var fit_tolerance: float = 4.0:
	set(v):
		fit_tolerance = maxf(v, 0.1)
		_schedule_refresh()

## Grow the loop when an input spline moves outside it. Never shrinks -- see the section header.
@export var auto_fit_loop: bool = true:
	set(v):
		auto_fit_loop = v
		_schedule_refresh()

## Rebuild the loop as the offset outline of every input spline at `spline_margin`. Undoable as one
## action, because it replaces authored geometry.
@export_tool_button("Fit to Splines") var _fit_btn = fit_loop_to_splines

## Curve edits this bake's undo action still has to record: [Curve3D, before, after]. Filled by
## `auto_fit_loop_now` and drained by `_refresh_owner`, so one Ctrl+Z puts the loop AND the terrain
## back -- a grow that undid separately from the bake it caused would leave the two disagreeing.
var _pending_fit_undo: Array = []

## Re-entry guard. Moving a control point emits the curve's `changed`, which schedules another refresh;
## without this the first grow would bake, grow, bake for as long as the deficit took to close.
var _fitting: bool = false


## True where Spline Fit means anything. Same gate `modifier_margin` uses, and already true for a Plow
## without new plumbing: `_is_closed()` defaults to `_min_points() >= 3`, and Plow's `_min_points()` is 3.
func _supports_spline_fit() -> bool:
	return _supports_modifiers() and _is_closed()


## The world-space XZ polylines this brush's graph actually reads, one per input spline.
##
## Resolved through the graph, not by looking for children: a `Spline Source` with a key points at
## somebody else's spline, and fitting the loop to a child the graph never reads would grow it for a
## spline that contributes nothing. The empty-key host fallback (5.1) is what makes the preset's own
## child the common case.
##
## The AUTHORED spline, not the reshaped one. A Meanderize downstream can push the line hundreds of
## metres off what was drawn, and a loop that grew to contain a procedurally generated wander -- every
## bake, permanently, because this never shrinks -- would run away from the user rather than follow them.
func input_spline_polylines() -> Array:
	var out: Array = []
	if not _supports_spline_fit():
		return out
	var seen := {}
	for m in modifiers:
		if m == null or not (m is Pasture3DNodeGraph):
			continue
		var g: Pasture3DTerrainGraph = (m as Pasture3DNodeGraph).graph
		if g == null:
			continue
		# Re-resolve rather than trusting whatever the last bake left on the node: the button can be
		# pressed on a brush that has never baked, and a stale `path` is the one input that would move the
		# loop somewhere the spline no longer is.
		Pasture3DGraphSources.resolve_splines(g, self)
		(m as Pasture3DNodeGraph).stamp_params(self)
		for node in g.nodes:
			if node == null or (node.op() != &"spline_source" and not (node.op() == &"param"
					and node.output_port_type() == Pasture3DGraphNode.PortType.PATH)):
				continue
			var p: Pasture3DGraphPath = node.path_output()
			if p == null or p.points.size() < 2 or seen.has(p.get_instance_id()):
				continue
			seen[p.get_instance_id()] = true
			out.append(p.points)
	return out


## Signed distance from `p_q` to closed polygon `p_poly`, POSITIVE INSIDE, in metres.
##
## The point-wise form of `_signed_distance_field`, and it has to stay that: same even-odd inside rule,
## same exact Euclidean distance to the nearest edge. Containment and masking disagreeing about where
## the rim is would show up as a loop that grows forever (a sample the fit thinks is outside and the
## mask thinks is inside is never satisfied) or not at all. `SplineBrushPresetGate` samples both at the
## same places and requires them to agree, which is the only thing that stops the two drifting.
static func polygon_signed_distance(p_poly: PackedVector2Array, p_q: Vector2) -> float:
	var pc := p_poly.size()
	if pc < 3:
		return -INF
	var best := INF
	var inside := false
	for e in range(pc):
		var a := p_poly[e]
		var b := p_poly[(e + 1) % pc]
		# The same half-open edge rule the scanline fill uses, so a query exactly level with a shared
		# vertex is counted once rather than twice or not at all.
		if (a.y <= p_q.y and b.y > p_q.y) or (b.y <= p_q.y and a.y > p_q.y):
			var t := (p_q.y - a.y) / (b.y - a.y)
			if p_q.x < a.x + t * (b.x - a.x):
				inside = not inside
		var ab := b - a
		var len2 := ab.length_squared()
		var f: float = 0.0 if len2 <= 0.0 else clampf((p_q - a).dot(ab) / len2, 0.0, 1.0)
		best = minf(best, p_q.distance_to(a + ab * f))
	return best if inside else -best


## This brush's baked loop polygon in world XZ, for `p_path`. The RIM as everything else sees it --
## filleted, decimated the same way. `edge_offset` is NOT applied: that is the mask's own shift and it
## is added to the signed distance, not to the geometry.
func loop_polygon_xz(p_path: Path3D) -> PackedVector2Array:
	var raw := PackedVector2Array()
	for p in _baked_world_points(p_path):
		raw.append(Vector2(p.x, p.z))
	var vs: float = terrain.vertex_spacing if terrain else 1.0
	return _decimate(raw, minf(vs * 0.25, 0.25))


## Every input-spline sample not inside `p_path`'s loop by at least `spline_margin`, as
## `[Vector2 sample, float deficit]`. Empty means the loop already contains everything it carves.
##
## `edge_offset` is folded in on the REQUIREMENT side rather than by moving the polygon, because that is
## how the mask reads it -- `signed_d = field + edge_offset` in the Plow's rasteriser. A loop contracted
## by a negative offset must therefore be grown further, not less.
func loop_fit_violations(p_path: Path3D) -> Array:
	var out: Array = []
	var poly := loop_polygon_xz(p_path)
	if poly.size() < 3:
		return out
	var want: float = spline_margin - _fit_edge_offset()
	for pts in input_spline_polylines():
		for q in (pts as PackedVector2Array):
			var d := polygon_signed_distance(poly, q)
			if d < want:
				out.append([q, want - d])
	return out


## This brush's mask edge offset, or 0 on a brush that has none. Read through `get()` because
## `edge_offset` lives on Pasture3DPlow and this machinery is on the base -- a Sim or a Mound that grows
## a loop later should not have to grow the property too.
func _fit_edge_offset() -> float:
	var v = get("edge_offset")
	return float(v) if v != null else 0.0


## Grow this brush's loops so every input spline sits `spline_margin` inside them. Returns true when
## geometry moved.
##
## For each violating sample, the two endpoints of the nearest AUTHORED edge are pushed outward along
## that edge's outward normal by the deficit. Authored, not baked: the baked polyline is a few hundred
## points and moving those would destroy the loop's shape and its handles. Pushing the control points
## preserves the shape the user drew, is cheap, and converges -- each pass strictly increases the loop's
## coverage and the deficit it corrects is bounded by the spline's own extent.
func auto_fit_loop_now(p_record_undo: bool = true) -> bool:
	if not _supports_spline_fit():
		return false
	var moved := false
	for path in _get_splines():
		if path == null or path.curve == null or path.curve.point_count < 3:
			continue
		var viol := loop_fit_violations(path)
		if viol.is_empty():
			continue
		var curve: Curve3D = path.curve
		var before := PackedVector3Array()
		for i in curve.point_count:
			before.append(curve.get_point_position(i))
		var world := PackedVector2Array()
		for i in curve.point_count:
			var wp: Vector3 = path.global_transform * curve.get_point_position(i)
			world.append(Vector2(wp.x, wp.z))
		var winding := _loop_winding(world)
		# Accumulated per control point and applied once. Applying each violation as it is found would
		# make the result depend on the order the samples were walked, and the loop would keep moving
		# under a spline that had stopped.
		var push := PackedVector2Array()
		push.resize(curve.point_count)
		for v in viol:
			var q: Vector2 = v[0]
			var deficit: float = v[1]
			var e := _nearest_loop_edge(world, q)
			var a := world[e]
			var b := world[(e + 1) % world.size()]
			var ab := b - a
			if ab.length_squared() <= 0.0:
				continue
			# The OUTWARD normal: the left normal of the walking direction, flipped by the winding, so a
			# loop drawn clockwise and one drawn anticlockwise both grow away from their interior. Getting
			# this backwards does not mirror the loop, it collapses it through itself.
			var nrm := Vector2(ab.y, -ab.x).normalized() * winding
			var j := (e + 1) % world.size()
			if deficit > push[e].length():
				push[e] = nrm * deficit
			if deficit > push[j].length():
				push[j] = nrm * deficit
		var any := false
		for i in curve.point_count:
			if push[i].length_squared() <= 0.0:
				continue
			any = true
			var wp: Vector3 = path.global_transform * curve.get_point_position(i)
			wp.x += push[i].x
			wp.z += push[i].y
			curve.set_point_position(i, path.to_local(wp))
		if not any:
			continue
		moved = true
		var after := PackedVector3Array()
		for i in curve.point_count:
			after.append(curve.get_point_position(i))
		if p_record_undo:
			_pending_fit_undo.append([curve, before, after])
	return moved


## +1 when `p_poly` is wound so that the left normal of each edge points OUT, -1 otherwise. From the
## signed area, which is the only definition that does not need a point already known to be inside.
static func _loop_winding(p_poly: PackedVector2Array) -> float:
	var area := 0.0
	var n := p_poly.size()
	for i in n:
		var a := p_poly[i]
		var b := p_poly[(i + 1) % n]
		area += a.cross(b)
	return 1.0 if area < 0.0 else -1.0


## Index of the loop edge nearest to `p_q` (the edge from vertex i to i+1, wrapping).
static func _nearest_loop_edge(p_poly: PackedVector2Array, p_q: Vector2) -> int:
	var best := INF
	var best_e := 0
	var n := p_poly.size()
	for i in n:
		var a := p_poly[i]
		var ab := p_poly[(i + 1) % n] - a
		var len2 := ab.length_squared()
		var t: float = 0.0 if len2 <= 0.0 else clampf((p_q - a).dot(ab) / len2, 0.0, 1.0)
		var d := p_q.distance_squared_to(a + ab * t)
		if d < best:
			best = d
			best_e = i
	return best_e


## Restore a loop's control points. The undo half of `auto_fit_loop_now` and of `fit_loop_to_splines`; a
## method rather than a property write because a Curve3D has no single settable "points" and an undo
## action needs one call.
func _restore_loop_points(p_curve: Curve3D, p_pts: PackedVector3Array) -> void:
	if p_curve == null:
		return
	while p_curve.point_count > p_pts.size():
		p_curve.remove_point(p_curve.point_count - 1)
	for i in p_pts.size():
		if i < p_curve.point_count:
			p_curve.set_point_position(i, p_pts[i])
		else:
			p_curve.add_point(p_pts[i])
	if is_inside_tree():
		update_gizmos()


## Rebuild every loop as the offset outline of the input splines at `spline_margin` (the button).
##
## ---- ONE RING, AND WHAT HAPPENS TO THE SPLINES LEFT OUT ----
##
## The offset of several far-apart splines is several rings. The loop is fitted to the ring containing
## the loop's current centroid, and a warning names how many were left outside. Bridging them would
## swallow the ground between, which is not what "fit" means; refusing outright would leave a two-spline
## brush with a button that never works.
func fit_loop_to_splines() -> void:
	if not _supports_spline_fit():
		return
	var polys := input_spline_polylines()
	if polys.is_empty():
		push_warning("[Pasture3D] %s: Fit to Splines found no input spline in this brush's graph."
				% name)
		return
	var paths := _get_splines()
	if paths.is_empty():
		return
	var ur := _editor_undo()
	if ur != null:
		ur.create_action("Fit %s to Splines" % _spline_basename())
	var left_out := 0
	var changed := false
	for path in paths:
		if path == null or path.curve == null:
			continue
		var curve: Curve3D = path.curve
		var before := PackedVector3Array()
		var centroid := Vector2.ZERO
		for i in curve.point_count:
			before.append(curve.get_point_position(i))
			var wp: Vector3 = path.global_transform * curve.get_point_position(i)
			centroid += Vector2(wp.x, wp.z)
		if curve.point_count > 0:
			centroid /= float(curve.point_count)
		var res := _offset_outline(polys, spline_margin, centroid, fit_tolerance)
		var ring: PackedVector2Array = res[0]
		left_out = maxi(left_out, int(res[1]))
		if ring.size() < 3:
			continue
		var after := PackedVector3Array()
		for w in ring:
			after.append(path.to_local(Vector3(w.x, 0.0, w.y)))
		changed = true
		if ur != null:
			ur.add_do_method(self, "_restore_loop_points", curve, after)
			ur.add_undo_method(self, "_restore_loop_points", curve, before)
		else:
			_restore_loop_points(curve, after)
	if ur != null:
		# The bake is INSIDE the action, both ways, so one Ctrl+Z puts the loop and the terrain back
		# together. A fit that undid its geometry and left the terrain carved to the old loop is the
		# failure this button would otherwise ship.
		ur.add_do_method(self, "refresh", false)
		ur.add_undo_method(self, "refresh", false)
		ur.commit_action()
	elif changed:
		refresh(false)
	if left_out > 0:
		push_warning(("[Pasture3D] %s: Fit to Splines shaped the loop around the splines nearest its "
				+ "centre; %d input spline(s) are too far away to be included without swallowing the "
				+ "ground between them.") % [name, left_out])


## The outline of every polyline in `p_polys`, offset outward by `p_margin`, as ONE ring -- the one
## containing `p_centroid` (or the largest, when the centroid is inside none). Returns
## `[PackedVector2Array ring, int splines_left_out]`.
##
## A Minkowski sum with a disc, rasterised rather than solved analytically: the exact offset of a
## self-intersecting polyline needs a full arrangement, and every degenerate case in it produces a loop
## nobody drew. A distance field is a definition that cannot fold -- the offset is exactly the
## `p_margin` isocontour -- and this ring is decimated to control points immediately afterwards, so the
## rasterisation's precision is spent on a shape that gets simplified anyway.
func _offset_outline(p_polys: Array, p_margin: float, p_centroid: Vector2, p_tolerance: float) -> Array:
	var lo := Vector2(INF, INF)
	var hi := Vector2(-INF, -INF)
	for pts in p_polys:
		for q in (pts as PackedVector2Array):
			lo = Vector2(minf(lo.x, q.x), minf(lo.y, q.y))
			hi = Vector2(maxf(hi.x, q.x), maxf(hi.y, q.y))
	if lo.x > hi.x:
		return [PackedVector2Array(), 0]
	# THE RING IS BUILT WIDE ON PURPOSE.
	#
	# The isocontour is traced off a grid and then decimated to control points, and both steps can only
	# cut INWARD -- a chord across a bulge, a cell of rasterisation. Cut inward from exactly `p_margin`
	# and the result no longer contains the spline by the margin, which is the one thing the caller asked
	# for. So the contour is taken at `p_margin + slack` and decimated with a tolerance of `slack`: the
	# worst the simplification can do is give back what the widening bought. Overshooting is free here --
	# the fit only ever grows a loop, and a loop a metre too big is what the user then drags in.
	#
	# `slack` is the user's `fit_tolerance`, floored at the rasterisation cell: simplifying finer than the
	# grid the contour came off cannot buy points back, it only keeps the ones the raster's own stair
	# steps put there.
	var probe_cell: float = clampf(p_margin / 20.0, 0.25, 8.0)
	var slack: float = maxf(p_tolerance, probe_cell)
	var grow := p_margin + slack
	var pad := grow + 2.0
	lo -= Vector2(pad, pad)
	hi += Vector2(pad, pad)
	# One cell per twentieth of the margin, capped: the ring is decimated to control points straight
	# afterwards, so resolution past "the isocontour is smooth" buys nothing and costs a grid.
	var cell: float = probe_cell
	var gw := mini(int((hi.x - lo.x) / cell) + 2, 512)
	var gh := mini(int((hi.y - lo.y) / cell) + 2, 512)
	cell = maxf(maxf((hi.x - lo.x) / float(maxi(gw - 2, 1)), (hi.y - lo.y) / float(maxi(gh - 2, 1))),
			0.01)
	# The 512 cap can coarsen the cell past what `slack` was computed against, on a very large extent. The
	# tolerance follows it rather than the other way round: a ring traced off 8 m cells cannot be honest
	# about a 1 m tolerance, and claiming one would give back containment instead of points.
	slack = maxf(slack, cell)
	# Inside the offset region, per cell, plus which spline put it there. Brute force over segments: the
	# splines are a few hundred points and the grid is capped at a quarter of a megacell, and a bucket
	# index here would be a third implementation of the one in Pasture3DGraphPath.
	var inside := PackedByteArray()
	inside.resize(gw * gh)
	var owner := PackedInt32Array()
	owner.resize(gw * gh)
	owner.fill(-1)
	var m2 := grow * grow
	for pi in p_polys.size():
		var pts: PackedVector2Array = p_polys[pi]
		for si in range(pts.size()):
			var a := pts[si]
			var b: Vector2 = pts[si + 1] if si + 1 < pts.size() else a
			var ab := b - a
			var len2 := ab.length_squared()
			var ix0 := maxi(int((minf(a.x, b.x) - grow - lo.x) / cell), 0)
			var ix1 := mini(int((maxf(a.x, b.x) + grow - lo.x) / cell) + 1, gw - 1)
			var iz0 := maxi(int((minf(a.y, b.y) - grow - lo.y) / cell), 0)
			var iz1 := mini(int((maxf(a.y, b.y) + grow - lo.y) / cell) + 1, gh - 1)
			for iz in range(iz0, iz1 + 1):
				var row := iz * gw
				for ix in range(ix0, ix1 + 1):
					if inside[row + ix] == 1:
						continue
					var q := lo + Vector2(float(ix) * cell, float(iz) * cell)
					var t: float = 0.0 if len2 <= 0.0 else clampf((q - a).dot(ab) / len2, 0.0, 1.0)
					if q.distance_squared_to(a + ab * t) <= m2:
						inside[row + ix] = 1
						owner[row + ix] = pi
	var comp := _label_components(inside, gw, gh)
	var labels: PackedInt32Array = comp[0]
	var count: int = comp[1]
	if count == 0:
		return [PackedVector2Array(), 0]
	# The component holding the loop's current centre, so a fit does not teleport the loop to whichever
	# ring happens to be first. Falls back to the largest when the centre is in none.
	var want := -1
	var cix := int((p_centroid.x - lo.x) / cell)
	var ciz := int((p_centroid.y - lo.y) / cell)
	if cix >= 0 and cix < gw and ciz >= 0 and ciz < gh:
		want = labels[ciz * gw + cix]
	if want <= 0:
		var sizes := PackedInt32Array()
		sizes.resize(count + 1)
		for k in labels.size():
			if labels[k] > 0:
				sizes[labels[k]] += 1
		var best := 0
		for l in range(1, count + 1):
			if sizes[l] > best:
				best = sizes[l]
				want = l
	var kept := {}
	for k in labels.size():
		if labels[k] == want and owner[k] >= 0:
			kept[owner[k]] = true
	return [_trace_component(labels, want, gw, gh, lo, cell, slack),
			maxi(p_polys.size() - kept.size(), 0)]


## Four-connected connected-component labelling of `p_inside`. Returns `[PackedInt32Array labels, int
## count]`, labels 1..count with 0 for "outside every offset region".
static func _label_components(p_inside: PackedByteArray, p_gw: int, p_gh: int) -> Array:
	var labels := PackedInt32Array()
	labels.resize(p_gw * p_gh)
	var next := 0
	var stack := PackedInt32Array()
	for start in labels.size():
		if p_inside[start] == 0 or labels[start] != 0:
			continue
		next += 1
		stack.clear()
		stack.append(start)
		labels[start] = next
		while not stack.is_empty():
			var k: int = stack[stack.size() - 1]
			stack.remove_at(stack.size() - 1)
			var kx: int = k % p_gw
			var kz: int = k / p_gw
			for d in [Vector2i(1, 0), Vector2i(-1, 0), Vector2i(0, 1), Vector2i(0, -1)]:
				var nx: int = kx + d.x
				var nz: int = kz + d.y
				if nx < 0 or nx >= p_gw or nz < 0 or nz >= p_gh:
					continue
				var nk: int = nz * p_gw + nx
				if p_inside[nk] == 0 or labels[nk] != 0:
					continue
				labels[nk] = next
				stack.append(nk)
	return [labels, next]


## The outer boundary of component `p_label`, as a world-space ring, decimated to control points.
##
## ---- AN ANGULAR SWEEP, NOT A BOUNDARY WALK ----
##
## The boundary cells are sorted by angle about the component's centroid and the FURTHEST one in each
## angular bucket is kept, which is the outer boundary by construction rather than by following it.
##
## Valid because of what this shape is: a MARGIN offset of a set of splines, which at any useful margin
## is star-shaped about its centre. Where it is not, the error is a chord across a concavity -- a loop
## the user can see and edit, on a brush that works. A contour walk would be exact and would bring its
## own degenerate cases (single-cell bridges, cells belonging to two turns of a spiral) to a shape that
## gets decimated to a dozen control points immediately afterwards.
func _trace_component(p_labels: PackedInt32Array, p_label: int, p_gw: int, p_gh: int,
		p_lo: Vector2, p_cell: float, p_tol: float) -> PackedVector2Array:
	var pts := PackedVector2Array()
	var cx := 0.0
	var cz := 0.0
	var n := 0
	for k in p_labels.size():
		if p_labels[k] != p_label:
			continue
		var kx: int = k % p_gw
		var kz: int = k / p_gw
		cx += float(kx)
		cz += float(kz)
		n += 1
		# A boundary cell: in the component, with at least one 4-neighbour that is not. The grid edge
		# counts as "not", so a component touching the border still closes.
		var edge: bool = kx == 0 or kx == p_gw - 1 or kz == 0 or kz == p_gh - 1
		if not edge:
			edge = (p_labels[k - 1] != p_label or p_labels[k + 1] != p_label
					or p_labels[k - p_gw] != p_label or p_labels[k + p_gw] != p_label)
		if edge:
			pts.append(Vector2(float(kx), float(kz)))
	if pts.size() < 3 or n == 0:
		return PackedVector2Array()
	var centre := Vector2(cx / float(n), cz / float(n))
	var bucketed := {}
	for p in pts:
		var key := int(atan2(p.y - centre.y, p.x - centre.x) * 32.0)
		if not bucketed.has(key) or centre.distance_squared_to(p) > centre.distance_squared_to(bucketed[key]):
			bucketed[key] = p
	var keys: Array = bucketed.keys()
	keys.sort()
	var ring := PackedVector2Array()
	for key in keys:
		var p: Vector2 = bucketed[key]
		ring.append(p_lo + Vector2(p.x * p_cell, p.y * p_cell))
	# `p_tol`, not a fraction of the margin. Decimating at `spline_margin * 0.5` cut corners by half the
	# very clearance being fitted, so the fit came back reporting violations it had just created --
	# and the simplification is exactly what `_offset_outline`'s slack was widened to pay for.
	return _decimate(ring, p_tol)


## Clamp every point of this brush's splines so the line never rises along its length.
##
## Hoisted here from Pasture3DTrough when the Trough became a Plow preset (S6). It reads nothing but
## `_get_splines()` and was never about channels: "make this line descend" is a question any spline can
## be asked, and after the rebuild the line that has to descend is a child Pasture3DSpline, which is a
## brush of its own. A Trough's Make Descend button now forwards to its bed spline's.
func make_descend() -> void:
	# Gather the clamps first so we can register a single undoable action. Walk each curve carrying the
	# running (already-clamped) previous Y, so a run of rising points all collapse to the first's level.
	var old_points: Array = [] # [curve, index, original_position]
	var new_points: Array = [] # [curve, index, clamped_position]
	for s in _get_splines():
		var c: Curve3D = s.curve
		if c == null or c.point_count == 0:
			continue
		var prev_y := c.get_point_position(0).y
		for i in range(1, c.point_count):
			var p := c.get_point_position(i)
			if p.y > prev_y:
				old_points.append([c, i, p])
				new_points.append([c, i, Vector3(p.x, prev_y, p.z)])
			else:
				prev_y = p.y
	if new_points.is_empty():
		return
	var ur := _editor_undo()
	if ur:
		ur.create_action("Make %s Descend" % _spline_basename())
		ur.add_do_method(self, "_set_curve_points_and_repaint", new_points)
		ur.add_undo_method(self, "_set_curve_points_and_repaint", old_points)
		ur.commit_action() # executes the do method now (applies the clamps + repaints)
	else:
		_set_curve_points_and_repaint(new_points)

# Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.
#
# Pasture3DColorBrush — a closed-loop area brush whose whole output is COLOUR. Inside the loop its graph runs
# over the terrain's height, and the graph's Color Sinks paint the brush's Color row. It writes no height:
# the graph's own Output (if it has one) is never read. Use it to tint the terrain by slope, altitude,
# curvature or any other mask the graph can build from the ground.
#
# ---- WHERE THE COLOUR GOES ----
#
# The brush owns a COLOR row, as a Splat owns a Control row. A keyless Color Sink writes that row itself
# (Pasture3DGraphChannelSinks.owner_of, `direct_color`), not a `#graph_color` side row. Under a Color
# Pasture3DLayerBrush the row is the Layer's main row, so every Color brush beneath it paints one row,
# later members over earlier. A Color Sink with a `layer_key` still gets its own keyed row.
#
# Other sink kinds (Control, Hole, Nav) do not run here and are named in a warning: this brush outputs
# colour only. Non-graph modifiers (Noise, Erosion, ...) are ignored too: they shape heights.
#
# ---- WHAT THE GRAPH READS ----
#
# The Input node's height is the terrain's composited height under the loop, every visible height layer
# included: the colour is a function of the finished ground, not of the rows below this one (a Color row's
# place among the height rows means nothing to the height composite). The Input's footprint is where there
# is terrain.
#
# ---- THE LOOP BOUNDS AND FEATHERS THE PAINT ----
#
# The loop's falloff (falloff_width, falloff_curve, edge_offset, strength) is multiplied into every sink's
# mask, so the colour fades out at the rim exactly as a Splat's material does. The graph decides WHERE inside
# the loop (its masks); the loop decides how far out.
#
# ---- EVALUATION ----
#
# The sinks run on every bake, Frozen or Live. They are this brush's paint, and a bake clears the row under
# the brush before repainting it, so a sink that skipped would leave a hole. A heavy solver in the graph
# therefore runs on every edit; keep those graphs on a height brush.
@tool
@icon("res://addons/pasture_3d/icons/brush_splat.svg")
class_name Pasture3DColorBrush
extends Pasture3DTerrainBrush

@export_group("Color")
## Scales every sink's coverage (0..1). 0 paints nothing; 1 paints what the graph's masks say.
@export_range(0.0, 1.0) var strength: float = 1.0:
	set(v):
		strength = clampf(v, 0.0, 1.0)
		_schedule_shape_refresh()

@export_group("Mask")
## Metres from the loop edge inward over which the colour fades in.
@export var falloff_width: float = 10.0:
	set(v):
		falloff_width = maxf(v, 0.0)
		_schedule_shape_refresh()
## Optional 0→1 falloff shape (default = smoothstep).
@export var falloff_curve: Curve:
	set(v):
		falloff_curve = v
		_schedule_shape_refresh()
## Expand (+) / contract (−) the painted area off the spline, in metres.
@export var edge_offset: float = 0.0:
	set(v):
		edge_offset = v
		_schedule_shape_refresh()

## Cells the last bake handed to the sinks, and cells they wrote. Gates read them; not stored.
var last_grid_cells: int = 0
var last_written: int = 0
## Gate controls (LayerBrushTypeGate): off, the loop does not stencil the sinks / a keyless Color Sink writes a
## `#graph_color` side row as on any other brush.
static var stencil_enabled := true
static var direct_color_enabled := true
## Sink refusals from the last bake, for the configuration warnings. Not stored.
var _last_skipped: PackedStringArray = []


func _ready() -> void:
	# Never bound = a new node, not a load: give it a starter graph so it paints something out of the box.
	var fresh := _layer_owner == ""
	super()
	if fresh and modifiers.is_empty():
		var m := Pasture3DNodeGraph.new()
		m.graph = Pasture3DColorBrush.create_starter_graph()
		var mods: Array[Pasture3DNode] = [m]
		modifiers = mods


## Input → Slope; Slope's mask → Color Sink. Paints rock grey on slopes steeper than 30°, feathered over 5°.
static func create_starter_graph() -> Pasture3DTerrainGraph:
	var g := Pasture3DTerrainGraph.create_empty()
	var input := Pasture3DGraphNodeInput.new()
	input.graph_position = Vector2(40.0, 80.0)
	var slope := Pasture3DGraphNodeSlope.new()
	slope.graph_position = Vector2(260.0, 80.0)
	var sink := Pasture3DGraphNodeColorSink.new()
	sink.color = Color(0.45, 0.43, 0.40)
	sink.graph_position = Vector2(500.0, 80.0)
	var nodes: Array[Pasture3DGraphNode] = [input, slope, sink]
	g.nodes = nodes
	# [from node, from port, to node, to port]. Slope's outputs are degrees, mask, aspect.
	g.connections = [PackedInt32Array([0, 0, 1, 0]), PackedInt32Array([1, 1, 2, 0])]
	return g


func _default_layer_name() -> String:
	return "Color"


func _map_type() -> int:
	return PASTURE_3D_MAPTYPE_COLOR


func _min_points() -> int:
	return 3


func _spline_basename() -> String:
	return "Area"


func _padding() -> float:
	return maxf(edge_offset, 0.0) + 2.0


func _edit_reach() -> float:
	return maxf(falloff_width, 0.0) + maxf(-edge_offset, 0.0)


func _has_corner_rounding() -> bool:
	return true


## The modifiers slot holds the graphs; only Graph modifiers run (see the header).
func _supports_modifiers() -> bool:
	return true


## The graphs run inline in `_paint_spline`, on the main thread, never through the deferred driver.
func _stack_defers() -> bool:
	return false


func graph_color_sinks_paint_own_row() -> bool:
	return direct_color_enabled


func _sinks_always_run() -> bool:
	return true


## A colour edit repaints the whole row this brush shares, in order. Re-running this brush's sinks alone (the
## base class's shortcut) would paint it over brushes that come after it on the row.
func _on_graph_sinks_edited(p_mod: Pasture3DNodeGraph) -> void:
	if p_mod != null and modifiers.has(p_mod):
		_schedule_refresh()


func _make_starter_curve() -> Curve3D:
	var c := Curve3D.new()
	var r := 50.0
	c.add_point(Vector3(-r, 0.0, -r))
	c.add_point(Vector3(r, 0.0, -r))
	c.add_point(Vector3(r, 0.0, r))
	c.add_point(Vector3(-r, 0.0, r))
	return c


func _polygon_xz(path: Path3D) -> PackedVector2Array:
	var raw := PackedVector2Array()
	for p in _baked_world_points(path):
		raw.append(Vector2(p.x, p.z))
	return _decimate(raw, maxf(terrain.vertex_spacing, 0.25))


func _paint_spline(path: Path3D) -> void:
	if _layer_id < 0:
		return # No layers API: a sink has no destructive equivalent (Pasture3DGraphChannelSinks.run).
	var poly := _polygon_xz(path)
	if poly.size() < 3:
		return
	var vs: float = terrain.vertex_spacing
	var b := _snapped_bounds(_spline_footprint_aabb(path), vs)
	var min_x: float = b[0]
	var min_z: float = b[2]
	var gw := int(round((b[1] - b[0]) / vs)) + 1
	var gh := int(round((b[3] - b[2]) / vs)) + 1
	if gw < 1 or gh < 1:
		return
	var stack: Pasture3DLayerStack = terrain.data.get_layer_stack()
	var heights: PackedFloat32Array = terrain.data.composite_height_below(stack.get_layer_count(), min_x, min_z, vs, gw, gh)
	var stencil := loop_stencil(poly, min_x, min_z, vs, gw, gh, heights)
	# Cell centres at min + i*vs, as every brush grid: the half-cell shift makes the sinks' cell-centre
	# mapping land on the same points (see `_apply_graph_step`).
	var rect := Rect2(min_x - 0.5 * vs, min_z - 0.5 * vs, float(gw) * vs, float(gh) * vs)
	last_grid_cells = gw * gh
	var opts := {"direct_color": direct_color_enabled, "only_color": true}
	if stencil_enabled:
		opts["stencil"] = stencil
	for m in modifiers:
		if not (m is Pasture3DNodeGraph) or m.graph == null or not m.is_active():
			continue
		Pasture3DGraphSources.resolve(m.graph, self)
		m.stamp_params(self)
		var rep: Dictionary = Pasture3DGraphChannelSinks.run(m.graph, terrain, graph_sink_owner_base(), gw, gh, rect,
				heights, {}, opts)
		last_written += int(rep.get("written", 0))
		for msg in rep.get("skipped", []):
			if not _last_skipped.has(msg):
				_last_skipped.append(msg)
				push_warning("Pasture3D Color brush '%s': %s" % [name, msg])


## 0..1 per cell: the loop's falloff × strength, 0 outside the loop, off the terrain, and outside a rect
## bake's clip box (a rect bake repaints only inside it, in sibling order; paint outside it would land over
## brushes after this one).
func loop_stencil(p_poly: PackedVector2Array, p_min_x: float, p_min_z: float, p_vs: float, p_gw: int, p_gh: int,
		p_heights: PackedFloat32Array) -> PackedFloat32Array:
	var sdf := _signed_distance_field(p_poly, p_min_x, p_min_z, p_vs, p_gw, p_gh)
	if crease_smoothing > 0.0:
		sdf = _blur_field(sdf[0], p_gw, p_gh, crease_smoothing, p_vs)
	var field: PackedFloat32Array = sdf[0]
	var denom := maxf(falloff_width, 0.001)
	var clipping := _clip_aabb.size != Vector3.ZERO
	var out := PackedFloat32Array()
	out.resize(p_gw * p_gh)
	for iz in range(p_gh):
		var z := p_min_z + iz * p_vs
		var row := iz * p_gw
		for ix in range(p_gw):
			var i := row + ix
			var d := field[i] + edge_offset
			if d <= 0.0 or not is_finite(p_heights[i]):
				out[i] = 0.0
				continue
			var x := p_min_x + ix * p_vs
			if clipping and not _clip_contains(Vector3(x, 0.0, z)):
				out[i] = 0.0
				continue
			out[i] = clampf(_ramp(falloff_curve, d / denom), 0.0, 1.0) * strength
	return out


func _paint_into(layer_id: int, blend: int) -> void:
	last_grid_cells = 0
	last_written = 0
	_last_skipped = []
	super(layer_id, blend)
	update_configuration_warnings()


func _get_configuration_warnings() -> PackedStringArray:
	var w := super()
	var graphs := 0
	var ignored := PackedStringArray()
	for m in modifiers:
		if m is Pasture3DNodeGraph:
			if m.graph != null and not Pasture3DGraphChannelSinks.sinks_of(m.graph).is_empty():
				graphs += 1
		elif m != null:
			ignored.append(m.display_name() if m.has_method("display_name") else str(m))
	if graphs == 0:
		w.append("Add a Graph modifier with a Color Sink: a Color brush paints only what its graphs' Color Sinks write.")
	if not ignored.is_empty():
		w.append("A Color brush runs only Graph modifiers; ignored: %s." % ", ".join(ignored))
	for msg in _last_skipped:
		w.append(msg)
	return w


func _brush_param_signature() -> Array:
	return [super._brush_param_signature(), strength, falloff_width, edge_offset, _curve_signature(falloff_curve)]

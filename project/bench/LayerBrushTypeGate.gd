# Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.
#
# LayerBrushTypeGate — a Pasture3DLayerBrush's Layer Type (Height / Control / Color), and the Color brush
# whose graph reads terrain height and outputs only colour.
#
#   [A] Rows follow the type: COLOR makes both rows Color, CONTROL Control. Changing the type replaces both
#       rows in place: same indices, base still directly beneath main, same name.
#       Control: `no_retype` leaves the old type behind.
#   [B] Membership follows the type: under a Color Layer a Color brush is a member and a Mound is not (it
#       keeps its own height layer and warns); under a Height Layer the reverse; under a Control Layer a Splat
#       is a member. Control: with the type check off, the Mound joins the Color Layer.
#   [C] A free Color brush paints its OWN Color row: no `#graph_color` side row, colour inside the loop,
#       nothing outside, and no height anywhere. Control: with direct colour off, the paint goes to a side row.
#   [D] The graph reads the terrain's height: an altitude mask over a Mound paints the Mound and not the flat.
#   [E] The loop feathers the paint: a cell inside the falloff band is partly covered, the centre fully.
#       Control: with the stencil off, the rim cell is fully covered.
#   [F] A Color Layer with two overlapping Color brushes: one row, both colours survive, later over earlier,
#       and no side rows.
#   [G] Retyping a painted Color Layer to Height: the Color brushes leave for free rows of their own and keep
#       their colour; the Mound beneath joins; the Layer's rows are Height and hold no colour tiles.
#   [H] A new Color brush gets the starter graph (Input → Slope → Color Sink): it paints a Mound's steep
#       flank and leaves the flat alone. Control: a loaded brush (already bound) gets no starter graph.
#
# Run: godot --headless --path project res://bench/LayerBrushTypeGate.tscn
extends Node

const MIN_CHECKS := 30
const RED := Color(1, 0, 0)
const BLUE := Color(0, 0, 1)

var _fail := 0
var _checks := 0


func _check(p_ok: bool, p_msg: String) -> void:
	_checks += 1
	if not p_ok:
		_fail += 1
	print("    %s %s" % ["ok  " if p_ok else "FAIL", p_msg])


func _ready() -> void:
	print("=== LayerBrushTypeGate ===")
	for f in [_a, _b, _c, _d, _e, _f, _g, _h]:
		await f.call()
	if _checks < MIN_CHECKS:
		print("!! GATE INCOMPLETE: %d checks" % _checks)
		_fail += 1
	print("=== LayerBrushTypeGate: %s (%d failures, %d checks) ===" % ["PASS" if _fail == 0 else "FAIL", _fail, _checks])
	get_tree().quit(0 if _fail == 0 else 1)


## ---- Fixture -------------------------------------------------------------------------------------------

func _terrain() -> Pasture3D:
	var t := Pasture3D.new()
	t.vertex_spacing = 1.0
	add_child(t)
	t.data.add_region_blank(Vector2i(0, 0), true)
	t.data.ensure_layer_stack()
	return t


func _free(p_t: Pasture3D) -> void:
	p_t.queue_free()
	await get_tree().process_frame


func _layer(p_t: Pasture3D, p_type: int) -> Pasture3DLayerBrush:
	var lb := Pasture3DLayerBrush.new()
	lb.name = "Group"
	lb.terrain = p_t
	lb.auto_refresh = false
	lb.layer_type = p_type
	p_t.add_child(lb)
	return lb


func _loop(p_x0: float, p_z0: float, p_x1: float, p_z1: float) -> Path3D:
	var path := Path3D.new()
	var c := Curve3D.new()
	for p in [Vector3(p_x0, 0, p_z0), Vector3(p_x1, 0, p_z0), Vector3(p_x1, 0, p_z1), Vector3(p_x0, 0, p_z1)]:
		c.add_point(p)
	c.closed = true
	path.curve = c
	return path


## An altitude band: 1 where the ground is in [lo, hi], with no falloff.
func _altitude(p_lo: float, p_hi: float) -> Pasture3DGraphNodeMask:
	var k := Pasture3DGraphNodeMask.new()
	k.property = Pasture3DGraphNodeMask.Property.ALTITUDE
	k.band_min = p_lo
	k.band_max = p_hi
	k.falloff_lo = 0.0
	k.falloff_hi = 0.0
	return k


## Input → altitude band → Color Sink (colour from a Const Color). No Output node: the brush outputs colour only.
func _graph(p_col: Color, p_lo: float = -1000000.0) -> Pasture3DNodeGraph:
	var g := Pasture3DTerrainGraph.create_empty()
	var c := Pasture3DGraphNodeConstColor.new()
	c.value = p_col
	var nodes: Array[Pasture3DGraphNode] = [Pasture3DGraphNodeInput.new(), _altitude(p_lo, 1000000.0), c,
			Pasture3DGraphNodeColorSink.new()]
	g.nodes = nodes
	g.connections = [[0, 0, 1, 0], [1, 0, 3, 0], [2, 0, 3, 1]]
	var mod := Pasture3DNodeGraph.new()
	mod.graph = g
	mod.evaluation = Pasture3DNode.Evaluation.FROZEN # must paint anyway: a Color brush's sinks always run
	return mod


func _color_brush(p_t: Pasture3D, p_parent: Node, p_name: String, p_box: Rect2, p_col: Color,
		p_lo: float = -1000000.0) -> Pasture3DColorBrush:
	var b := Pasture3DColorBrush.new()
	b.name = p_name
	b.terrain = p_t
	b.auto_refresh = false
	b.falloff_width = 0.0
	b.add_child(_loop(p_box.position.x, p_box.position.y, p_box.end.x, p_box.end.y))
	var ms: Array[Pasture3DNode] = [_graph(p_col, p_lo)]
	b.modifiers = ms
	p_parent.add_child(b)
	return b


func _mound(p_t: Pasture3D, p_parent: Node, p_name: String, p_box: Rect2) -> Pasture3DMound:
	var m := Pasture3DMound.new()
	m.name = p_name
	m.terrain = p_t
	m.auto_refresh = false
	m.height = 20.0
	m.add_child(_loop(p_box.position.x, p_box.position.y, p_box.end.x, p_box.end.y))
	p_parent.add_child(m)
	return m


func _splat(p_t: Pasture3D, p_parent: Node) -> Pasture3DSplat:
	var s := Pasture3DSplat.new()
	s.name = "Splat"
	s.terrain = p_t
	s.auto_refresh = false
	s.add_child(_loop(16, 16, 48, 48))
	p_parent.add_child(s)
	return s


func _bake(p_b: Pasture3DTerrainBrush) -> void:
	p_b._stamp_cache.clear()
	p_b._refresh_owner(p_b._layer_owner, false, [])
	await get_tree().process_frame


func _col(p_t: Pasture3D, p_x: float, p_z: float) -> Color:
	return p_t.data.get_color(Vector3(p_x, 0, p_z))


func _near(a: Color, b: Color) -> bool:
	return absf(a.r - b.r) < 0.02 and absf(a.g - b.g) < 0.02 and absf(a.b - b.b) < 0.02


func _row_type(p_t: Pasture3D, p_owner: String) -> int:
	var i: int = p_t.data.find_layer_by_owner(p_owner)
	return p_t.data.get_layer_stack().get_layer(i).get_map_type() if i >= 0 else -1


func _side_rows(p_t: Pasture3D, p_base: String) -> int:
	var st = p_t.data.get_layer_stack()
	var n := 0
	for i in st.get_layer_count():
		if String(st.get_layer(i).get_owner_id()).begins_with(p_base + "#graph_color"):
			n += 1
	return n


## ---- Criteria ------------------------------------------------------------------------------------------

func _a() -> void:
	print("[A] rows follow the Layer Type, and a change replaces them in place")
	var t := _terrain()
	var lb := _layer(t, Pasture3DLayerBrush.LayerType.COLOR)
	await get_tree().process_frame
	_check(_row_type(t, lb.base_owner_id()) == 2 and _row_type(t, lb.layer_owner_id()) == 2,
			"COLOR: base and main rows are Color (got %d, %d)" % [_row_type(t, lb.base_owner_id()), _row_type(t, lb.layer_owner_id())])
	var bi: int = t.data.find_layer_by_owner(lb.base_owner_id())
	var mi: int = t.data.find_layer_by_owner(lb.layer_owner_id())
	lb.layer_type = Pasture3DLayerBrush.LayerType.CONTROL
	var bi2: int = t.data.find_layer_by_owner(lb.base_owner_id())
	var mi2: int = t.data.find_layer_by_owner(lb.layer_owner_id())
	_check(_row_type(t, lb.base_owner_id()) == 1 and _row_type(t, lb.layer_owner_id()) == 1,
			"CONTROL: both rows are Control (got %d, %d)" % [_row_type(t, lb.base_owner_id()), _row_type(t, lb.layer_owner_id())])
	_check(bi2 == bi and mi2 == mi and bi2 == mi2 - 1,
			"the rows kept their indices and adjacency (base %d->%d, main %d->%d)" % [bi, bi2, mi, mi2])
	var st = t.data.get_layer_stack()
	_check(st.get_layer(mi2).get_layer_name() == "Group" and st.get_layer(mi2).is_reserved(),
			"the replaced main row is named after the node and reserved")
	var strays := 0
	for i in st.get_layer_count():
		if String(st.get_layer(i).get_owner_id()).ends_with("#retyping"):
			strays += 1
	_check(strays == 0, "no old row was left behind (%d)" % strays)
	lb.layer_type = Pasture3DLayerBrush.LayerType.HEIGHT
	_check(_row_type(t, lb.base_owner_id()) == 0 and _row_type(t, lb.layer_owner_id()) == 0, "HEIGHT: both rows are Height again")
	lb.no_retype = true
	lb.layer_type = Pasture3DLayerBrush.LayerType.COLOR
	_check(_row_type(t, lb.layer_owner_id()) == 0, "control: with no_retype the main row stays Height")
	await _free(t)


func _b() -> void:
	print("[B] membership follows the Layer Type")
	var t := _terrain()
	var lc := _layer(t, Pasture3DLayerBrush.LayerType.COLOR)
	var cb := _color_brush(t, lc, "Tint", Rect2(16, 16, 32, 32), RED)
	var md := _mound(t, lc, "Hill", Rect2(80, 16, 32, 32))
	await get_tree().process_frame
	_check(cb._hosted_by() == lc and cb._layer_owner == lc.layer_owner_id(), "a Color brush is a member of a Color Layer")
	_check(md._hosted_by() == null and md._layer_owner.begins_with(Pasture3DTerrainBrush.BRUSH_OWNER_PREFIX),
			"a Mound under a Color Layer is not a member and keeps its own layer (%s)" % md._layer_owner)
	var warn := "\n".join(md._get_configuration_warnings())
	_check(warn.contains("color layer") and warn.contains("paints height"), "and its warning says why")
	await _bake(md) # brushes make their rows on first bake
	_check(_row_type(t, md._layer_owner) == 0, "the Mound's own row is Height")
	Pasture3DTerrainBrush.layer_type_membership_enabled = false
	var joins := md._hosted_by() == lc
	Pasture3DTerrainBrush.layer_type_membership_enabled = true
	_check(joins, "control: with the type check off the Mound would join the Color Layer")
	await _free(t)

	t = _terrain()
	var lh := _layer(t, Pasture3DLayerBrush.LayerType.HEIGHT)
	cb = _color_brush(t, lh, "Tint", Rect2(16, 16, 32, 32), RED)
	md = _mound(t, lh, "Hill", Rect2(80, 16, 32, 32))
	await get_tree().process_frame
	_check(md._hosted_by() == lh and cb._hosted_by() == null, "under a Height Layer the Mound is the member, the Color brush is not")
	await _bake(cb)
	_check(_row_type(t, cb._layer_owner) == 2, "the Color brush's own row is Color")
	await _free(t)

	t = _terrain()
	var lk := _layer(t, Pasture3DLayerBrush.LayerType.CONTROL)
	var sp := _splat(t, lk)
	await get_tree().process_frame
	_check(sp._hosted_by() == lk and sp._layer_owner == lk.layer_owner_id(), "a Splat is a member of a Control Layer")
	await lk.bake_layer_run()
	var main: Pasture3DLayer = t.data.get_layer_stack().get_layer(t.data.find_layer_by_owner(lk.layer_owner_id()))
	_check(not main.get_region_locations().is_empty(), "and paints the Layer's Control row")
	await _free(t)


func _c() -> void:
	print("[C] a free Color brush paints its own Color row, colour only")
	var t := _terrain()
	var base := _col(t, 32, 32)
	var cb := _color_brush(t, t, "Tint", Rect2(16, 16, 32, 32), RED)
	await get_tree().process_frame
	await _bake(cb)
	_check(_row_type(t, cb._layer_owner) == 2, "its row is Color")
	_check(_side_rows(t, cb._layer_owner) == 0, "no #graph_color side row was made")
	_check(_near(_col(t, 32, 32), RED), "inside the loop is red (got %s)" % _col(t, 32, 32))
	_check(_near(_col(t, 80, 80), base), "outside the loop is unchanged (got %s)" % _col(t, 80, 80))
	var row: Pasture3DLayer = t.data.get_layer_stack().get_layer(t.data.find_layer_by_owner(cb._layer_owner))
	_check(not row.get_region_locations().is_empty(), "the colour lives in the brush's own row")
	_check(is_equal_approx(t.data.get_height(Vector3(32, 0, 32)), 0.0), "no height was written (h=%.3f)" % t.data.get_height(Vector3(32, 0, 32)))
	_check(cb.last_written > 0, "the sink wrote cells (%d)" % cb.last_written)
	await _free(t)

	t = _terrain()
	Pasture3DColorBrush.direct_color_enabled = false
	cb = _color_brush(t, t, "Tint", Rect2(16, 16, 32, 32), RED)
	await get_tree().process_frame
	await _bake(cb)
	var side := _side_rows(t, cb._layer_owner)
	Pasture3DColorBrush.direct_color_enabled = true
	_check(side == 1, "control: with direct colour off the paint goes to a #graph_color side row (%d)" % side)
	await _free(t)


func _d() -> void:
	print("[D] the graph reads the terrain height")
	var t := _terrain()
	var base := _col(t, 30, 32)
	var md := _mound(t, t, "Hill", Rect2(70, 16, 40, 32))
	await get_tree().process_frame
	await _bake(md)
	var h := t.data.get_height(Vector3(90, 0, 32))
	_check(h > 5.0, "the Mound raised the ground (h=%.2f)" % h)
	var cb := _color_brush(t, t, "HighTint", Rect2(10, 10, 110, 44), RED, 5.0)
	await get_tree().process_frame
	await _bake(cb)
	_check(_near(_col(t, 90, 32), RED), "the high ground (on the Mound) is red (got %s)" % _col(t, 90, 32))
	_check(_near(_col(t, 30, 32), base), "the flat ground inside the same loop is not (got %s)" % _col(t, 30, 32))
	_check(is_equal_approx(t.data.get_height(Vector3(90, 0, 32)), h), "the Color brush left the height alone")
	await _free(t)


func _rim_coverage(p_stencil: bool) -> Array:
	Pasture3DColorBrush.stencil_enabled = p_stencil
	var t := _terrain()
	var base := _col(t, 32, 32)
	var cb := _color_brush(t, t, "Tint", Rect2(16, 16, 48, 48), RED)
	cb.falloff_width = 12.0
	await get_tree().process_frame
	await _bake(cb)
	# Red's share at a cell: 1 at full coverage, 0 at none. The base's own R is subtracted out.
	var share := func(x: float) -> float:
		var c := _col(t, x, 40)
		return (c.r - base.r) / maxf(1.0 - base.r, 0.001) if absf(1.0 - base.r) > 0.001 else 1.0 - c.g
	var out := [share.call(40.0), share.call(19.0)]
	Pasture3DColorBrush.stencil_enabled = true
	await _free(t)
	return out


func _e() -> void:
	print("[E] the loop feathers the paint")
	var on := await _rim_coverage(true)
	_check(on[0] > 0.98, "the centre is fully covered (%.3f)" % on[0])
	_check(on[1] > 0.02 and on[1] < 0.9, "a cell 3 m inside a 12 m falloff is partly covered (%.3f)" % on[1])
	var off := await _rim_coverage(false)
	_check(off[1] > 0.98, "control: with the stencil off the same cell is fully covered (%.3f)" % off[1])


func _f() -> void:
	print("[F] a Color Layer's members share its row, later over earlier")
	var t := _terrain()
	var lc := _layer(t, Pasture3DLayerBrush.LayerType.COLOR)
	var a := _color_brush(t, lc, "A", Rect2(16, 16, 24, 32), RED)
	var b := _color_brush(t, lc, "B", Rect2(32, 16, 24, 32), BLUE)
	await get_tree().process_frame
	await lc.bake_layer_run()
	_check(a._layer_owner == lc.layer_owner_id() and b._layer_owner == lc.layer_owner_id(), "both brushes are members")
	_check(_side_rows(t, lc.layer_owner_id()) == 0, "no #graph_color side row")
	var main: Pasture3DLayer = t.data.get_layer_stack().get_layer(t.data.find_layer_by_owner(lc.layer_owner_id()))
	_check(main.get_map_type() == 2 and not main.get_region_locations().is_empty(), "the colour is in the Layer's main row")
	_check(_near(_col(t, 20, 32), RED), "A-only cell is red (got %s)" % _col(t, 20, 32))
	_check(_near(_col(t, 36, 32), BLUE), "overlap is B's blue, the later member (got %s)" % _col(t, 36, 32))
	_check(_near(_col(t, 52, 32), BLUE), "B-only cell is blue (got %s)" % _col(t, 52, 32))
	await _bake(a)
	_check(_near(_col(t, 20, 32), RED) and _near(_col(t, 36, 32), BLUE), "re-baking A keeps both colours in order")
	await _free(t)


func _g() -> void:
	print("[G] retyping a painted Color Layer to Height")
	var t := _terrain()
	var lc := _layer(t, Pasture3DLayerBrush.LayerType.COLOR)
	var a := _color_brush(t, lc, "A", Rect2(16, 16, 24, 32), RED)
	var md := _mound(t, lc, "Hill", Rect2(80, 16, 32, 32))
	await get_tree().process_frame
	await lc.bake_layer_run()
	_check(_near(_col(t, 20, 32), RED), "before: A painted red")
	lc.layer_type = Pasture3DLayerBrush.LayerType.HEIGHT
	await get_tree().process_frame
	_check(a._hosted_by() == null and a._layer_owner.begins_with(Pasture3DTerrainBrush.BRUSH_OWNER_PREFIX),
			"A left for a free row of its own (%s)" % a._layer_owner)
	await _bake(a)
	_check(_row_type(t, a._layer_owner) == 2, "A's new row is Color")
	_check(_near(_col(t, 20, 32), RED), "A still paints red from its own row (got %s)" % _col(t, 20, 32))
	_check(md._hosted_by() == lc and md._layer_owner == lc.layer_owner_id(), "the Mound joined the now-Height Layer")
	_check(_row_type(t, lc.layer_owner_id()) == 0 and _row_type(t, lc.base_owner_id()) == 0, "the Layer's rows are Height")
	await lc.bake_layer_run()
	_check(t.data.get_height(Vector3(96, 0, 32)) > 5.0, "and the Mound paints height through it (h=%.2f)" % t.data.get_height(Vector3(96, 0, 32)))
	await _free(t)


func _h() -> void:
	print("[H] a new Color brush starts with a slope graph")
	var t := _terrain()
	var base := _col(t, 20, 20)
	var md := _mound(t, t, "Hill", Rect2(60, 20, 40, 40))
	md.falloff_width = 4.0
	await get_tree().process_frame
	await _bake(md)
	var cb := Pasture3DColorBrush.new()
	cb.name = "Tint"
	cb.terrain = t
	cb.auto_refresh = false
	cb.falloff_width = 0.0
	cb.add_child(_loop(10, 10, 120, 80))
	t.add_child(cb)
	await get_tree().process_frame
	var ok_graph: bool = cb.modifiers.size() == 1 and cb.modifiers[0] is Pasture3DNodeGraph \
			and Pasture3DGraphChannelSinks.sinks_of(cb.modifiers[0].graph).size() == 1
	_check(ok_graph, "it was given one Graph modifier with a Color Sink")
	await _bake(cb)
	_check(cb.last_written > 0, "the starter graph painted cells (%d)" % cb.last_written)
	_check(_near(_col(t, 20, 20), base), "the flat ground is untouched (got %s)" % _col(t, 20, 20))
	var flank := false
	for x in range(56, 66):
		if not _near(_col(t, float(x), 40), base):
			flank = true
	_check(flank, "the Mound's west flank is tinted")
	var loaded := Pasture3DColorBrush.new()
	loaded.name = "Loaded"
	loaded.terrain = t
	loaded.auto_refresh = false
	loaded._layer_owner = Pasture3DTerrainBrush.BRUSH_OWNER_PREFIX + "Loaded"
	loaded.add_child(_loop(10, 10, 20, 20))
	t.add_child(loaded)
	await get_tree().process_frame
	_check(loaded.modifiers.is_empty(), "control: a brush that was already bound (a load) gets no starter graph")
	await _free(t)

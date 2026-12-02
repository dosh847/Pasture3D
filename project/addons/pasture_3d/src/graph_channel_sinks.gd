# Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.
#
# Pasture3DGraphChannelSinks — the bake-time half of the B1 terrain channel sinks.
# PASTURE3D_GRAPH_VISUALIZATION_SPEC.md §9.1. The node classes declare what a sink IS; this runs them.
#
# ---- WHY THIS IS A TAP AND NOT AN EVALUATION ----
#
# §9.1: "What reaches the bake is a tap on each sink's INPUTS." A sink is terminal, so it has no slot of
# its own in any compiled program (Pasture3DGraphNodeChannelSink's header). Its inputs do. So the whole
# mechanism is V2's: compile with the sink's source nodes as roots, ask `graph_eval_grid_taps` for those
# slots, and write what comes back. Nothing about the graph's own output changes, and the compiled
# program the host bakes with is untouched — which is what makes criterion [E] true by construction
# rather than by care.
#
# ---- THE FOUR STEPS, AND WHY STEP 2 IS THE ONE THAT MATTERS ----
#
# PASTURE3D_LAYERS_GUIDE.md §8.1: resolve/create, CLEAR OUR OWN LAYER over the affected area, write,
# recomposite. Step 2 is what makes a re-bake idempotent and is the entire reason a moved brush leaves no
# stale paint behind: without it the old footprint is simply never revisited, so it survives forever and
# looks exactly like intentional paint. `pasture3d_road_connector.gd`'s `#holes` layer is the precedent.
#
# ---- WHAT NEVER HAPPENS HERE ----
#
# No preview path reaches this file. It is called from `Pasture3DTerrainBrush._apply_graph_step`, which
# runs at bake and only at bake; the editor's thumbnail and inspector passes call
# `Pasture3DUtil.graph_eval_grid_taps` directly and never touch a layer. `write_count` is counted at the
# write, so gate [F] measures that rather than inferring it.
@tool
class_name Pasture3DGraphChannelSinks
extends RefCounted

## Cells actually authored, across every sink, since the counter was last reset. Counted AT the write —
## a criterion that counted calls to `run()` would pass on a run that resolved nothing and wrote nothing.
static var write_count: int = 0
## Times a layer's footprint was cleared (§8.1 step 2). Separately counted so a gate can tell "the clear
## ran and wrote nothing" from "the clear never ran".
static var clear_count: int = 0
## Layer ids a brush bake has ALREADY cleared over its box, or null outside a bake. Set by the brush around
## its repaint so every sink in that bake shares one cleared set instead of one per `run()`. Without it the
## members of a Pasture3DLayerBrush, whose Color Sinks all name the Layer's one colour row, each cleared
## the row over their own rect (whole tiles) and wiped the members painted before them — only the last
## member's colour survived. The bake's own pre-clear already dropped the row over every member's
## footprint, so a second clear inside the bake had nothing left to do but destroy.
static var bake_cleared: Variant = null


## Node indices of every channel sink in `p_graph`, in graph order. Empty is the common case and the
## caller's fast path: a graph with no sinks must cost a bake nothing at all.
static func sinks_of(p_graph) -> PackedInt32Array:
	var out := PackedInt32Array()
	# A refused graph (wrong format version) has no sinks: nothing of it may write to the terrain.
	if p_graph == null or not p_graph.is_compatible():
		return out
	for i in range(p_graph.nodes.size()):
		var n = p_graph.nodes[i]
		if n != null and n is Pasture3DGraphNodeChannelSink:
			out.append(i)
	return out


## Which node/port drives `p_to`:`p_port`, as {"node": int, "port": int}, or {} when unwired.
static func source_of(p_graph, p_to: int, p_port: int) -> Dictionary:
	if p_graph == null:
		return {}
	for c in p_graph.connections:
		if int(c[2]) == p_to and int(c[3]) == p_port:
			return {"node": int(c[0]), "port": int(c[1])}
	return {}


## Run every sink in `p_graph` over one bake grid.
##
## `p_terrain` is the Pasture3DTerrain (for `.data`); `p_owner_base` is the host brush's owner id, so the
## layers a sink creates belong to that brush and `bake_all_brushes()`'s per-layer-owner clearing keeps
## working unchanged (§9.1 rule 2). `p_input` is the absolute surface the graph reads, so a sink's mask
## sees the same ground the bake does.
##
## `p_opts` (all optional), used by Pasture3DColorBrush, whose whole output is its Color Sinks:
## - "direct_color": bool — a keyless Color Sink writes the host's OWN row (`p_owner_base`), not
##   `<base>#graph_color`. See `owner_of`.
## - "only_color": bool — every other sink kind is skipped, with its name in the report.
## - "stencil": PackedFloat32Array of p_gw x p_gh — multiplied into each sink's mask, so the host's outline
##   and falloff bound and feather what the graph paints. 0 outside the host's area or clip box.
##
## Returns a report: {"written": int, "sinks": int, "skipped": Array[String], "layers": PackedInt32Array}.
static func run(p_graph, p_terrain, p_owner_base: String, p_gw: int, p_gh: int, p_rect: Rect2,
		p_input: PackedFloat32Array, p_pretapped: Dictionary = {}, p_opts: Dictionary = {}) -> Dictionary:
	var report := {"written": 0, "sinks": 0, "skipped": [], "layers": PackedInt32Array()}
	var idx := sinks_of(p_graph)
	if idx.is_empty():
		return report
	if p_terrain == null or p_terrain.data == null:
		report["skipped"].append("no terrain data to write into")
		return report
	var data = p_terrain.data
	if not data.has_method("create_owned_layer_typed"):
		# Older build without the typed tool API. Refused by name rather than falling back to a
		# destructive region-map write: a sink whose whole contract is "one reserved layer, cleared and
		# re-authored" has no honest destructive equivalent (§12.16 would stop holding).
		report["skipped"].append("this build has no typed layer API; sinks need one")
		return report
	if not ClassDB.class_has_method("Pasture3DUtil", "graph_eval_grid_taps"):
		report["skipped"].append("this build has no graph_eval_grid_taps")
		return report

	# Layer ids whose footprint has already been cleared THIS run. Two sinks sharing a `layer_key` share a
	# layer, and the clear is per LAYER per bake, not per sink — see `layer_key`. Without this the second
	# sink on a shared layer would clear the first's work every bake and the layer would only ever show
	# the last write.
	#
	# The CARRY-FORWARD on a shared layer needs nothing here, which is worth stating because it looks like
	# it should. Step 3 reads the composited word beneath so the bits a sink does not author survive, and
	# step 4 recomposites at the end of `_write_one` — per SINK, not at the end of this loop. So by the
	# time the second sink on a shared layer reads `get_control`, the first sink's write is already in the
	# composite. A scratch grid of authored words was written here to solve that and removed again: its
	# red watch passed with the grid cut out, because there was nothing for it to fix.
	var cleared: Dictionary = bake_cleared if bake_cleared is Dictionary else {}
	var direct_color: bool = bool(p_opts.get("direct_color", false))
	var only_color: bool = bool(p_opts.get("only_color", false))
	var stencil: PackedFloat32Array = p_opts.get("stencil", PackedFloat32Array())
	if not stencil.is_empty() and stencil.size() != p_gw * p_gh:
		report["skipped"].append("stencil is %d cells, the grid %d; nothing written" % [stencil.size(), p_gw * p_gh])
		return report
	for ni in idx:
		var sink: Pasture3DGraphNodeChannelSink = p_graph.nodes[ni]
		if only_color and sink.sink_map_type() != Pasture3DGraphNodeChannelSink.MAPTYPE_COLOR:
			report["skipped"].append("%s: this brush outputs colour only, so this sink does not run"
					% _label_of(sink, ni))
			continue
		var warn := sink.sink_warnings()
		if not warn.is_empty():
			# The refusal IS the behaviour (§9.1, the negative-index rule). Named, never clamped.
			for w in warn:
				report["skipped"].append("%s: %s" % [_label_of(sink, ni), w])
			continue
		var resolved := _resolve_ports(p_graph, sink, ni, p_gw, p_gh, p_rect, p_input, p_pretapped)
		if resolved.has("error"):
			report["skipped"].append("%s: %s" % [_label_of(sink, ni), resolved["error"]])
			continue
		var mask: PackedFloat32Array = resolved["mask"]
		if not stencil.is_empty():
			mask = _mul_fields(mask, stencil)
		var n := _write_one(sink, ni, data, p_owner_base, p_gw, p_gh, p_rect, mask, resolved["values"],
				report, cleared, direct_color)
		report["written"] = int(report["written"]) + n
		report["sinks"] = int(report["sinks"]) + 1
	return report


## Cell-wise product. A NaN mask cell stays NaN, which the writers already treat as "off".
static func _mul_fields(p_a: PackedFloat32Array, p_b: PackedFloat32Array) -> PackedFloat32Array:
	var out := p_a.duplicate()
	for i in range(mini(out.size(), p_b.size())):
		out[i] = out[i] * p_b[i]
	return out


static func _label_of(p_sink, p_index: int) -> String:
	var nm: String = p_sink.resource_name
	return nm if nm != "" else "%s #%d" % [p_sink.op(), p_index]


## Tap every wired input port of one sink in a SINGLE multi-root pass, and return
## {"mask": PackedFloat32Array, "values": Dictionary} or {"error": String}.
##
## Value ports (base, overlay) are read from cell 0 of their source's slot rather than from the source
## node's properties. That is deliberate: it is exactly how the native evaluator reads a driven param
## port, so a wire cannot mean one thing to the sink and another to the kernel. The COLOR port is the one
## exception and the Color Sink's header says why.
static func _resolve_ports(p_graph, p_sink, p_index: int, p_gw: int, p_gh: int, p_rect: Rect2,
		p_input: PackedFloat32Array, p_pretapped: Dictionary = {}) -> Dictionary:
	var mask_port: int = p_sink.mask_port()
	var names: PackedStringArray = p_sink.input_names()
	var types: PackedInt32Array = p_sink.input_port_types()

	# EACH SINK NAMES WHAT IT CANNOT WRITE WITHOUT. This used to be the mask for every sink, on the
	# grounds that an unwired stencil is "paint nowhere" rather than "paint everywhere". That rule
	# predates the Blend nodes: mixing is what a Blend does and writing is what a sink does, so
	# requiring a stencil in order to write a flat default made the ordinary case unexpressible. See
	# Pasture3DGraphNodeChannelSink.required_ports.
	var required: PackedInt32Array = p_sink.required_ports() if p_sink.has_method("required_ports") \
			else PackedInt32Array([mask_port])
	for req in required:
		if source_of(p_graph, p_index, int(req)).is_empty():
			var nm: String = String(names[int(req)]) if int(req) < names.size() else str(req)
			return {"error": "the `%s` port is unwired, and this sink has nothing to write without it" % nm}
	var mask_required: bool = required.has(mask_port)
	var ctx := {"gw": p_gw, "gh": p_gh, "rect": p_rect, "input": p_input}
	var roots: Array = []
	var port_of_root := {} # port -> {"node","port"}
	for port in range(p_sink.input_count()):
		var src := source_of(p_graph, p_index, port)
		if src.is_empty():
			continue
		if int(types[port]) == Pasture3DGraphNode.PortType.COLOR:
			continue # Not tappable; read from the source node below.
		port_of_root[port] = src
		if not roots.has(int(src["node"])):
			roots.append(int(src["node"]))

	# Every field a per-cell colour node under this sink will ask for (a Color Blend's mask, a Color
	# Ramp's input) joins the sink's own tap pass. They used to be tapped one compile each, and a mask that
	# reads a solver re-ran the solve once per Color Blend. `_tap_field` reads them back from ctx["tapped"].
	var color_fields: Array = []
	_collect_color_fields(p_graph, p_index, color_fields, 0)
	for cf in color_fields:
		if not roots.has(int(cf["node"])):
			roots.append(int(cf["node"]))

	var values := {}
	var mask := PackedFloat32Array()

	# NO TAPPABLE ROOT IS NOT AN ERROR any more. A Color Sink whose only wire is a Const Color into its
	# COLOR port has nothing to compile: a colour travels the sideband, not the program. The old code
	# reached `compile_graph_program_multi` with an empty root list and reported a graph that does not
	# lower -- which is why "paint the footprint this colour" could not be expressed even after the mask
	# stopped being required.
	if roots.is_empty():
		var err := _resolve_colours(p_graph, p_sink, p_index, ctx, values)
		if err != "":
			return {"error": err}
		return {"mask": _whole_footprint(p_gw, p_gh, p_input), "values": values}

	var order: Array = [] # request index -> port
	var cf_keys: Array = []
	var cf_first := 0
	var result: Dictionary = {}
	# PRE-TAPPED: the worker's height solve already tapped every field this sink reads, in the same pass
	# (see `tap_requests`). Used only when it covers the WHOLE sink, so a sink is never half one solve and
	# half another.
	var pre_ok := not p_pretapped.is_empty()
	if pre_ok:
		for port in port_of_root.keys():
			var src: Dictionary = port_of_root[port]
			if not p_pretapped.has(_field_key(int(src["node"]), int(src["port"]))):
				pre_ok = false
		for cf in color_fields:
			if not p_pretapped.has(_field_key(int(cf["node"]), int(cf["port"]))):
				pre_ok = false
	if pre_ok:
		var pre_fields: Array = []
		for port in port_of_root.keys():
			var src: Dictionary = port_of_root[port]
			order.append(port)
			pre_fields.append(p_pretapped[_field_key(int(src["node"]), int(src["port"]))])
		cf_first = pre_fields.size()
		for cf in color_fields:
			var key := _field_key(int(cf["node"]), int(cf["port"]))
			cf_keys.append(key)
			pre_fields.append(p_pretapped[key])
		result = {"fields": pre_fields, "unserved": PackedInt32Array()}
		pretapped_count += 1
	else:
		var compiled: Dictionary = p_graph.compile_graph_program_multi(roots)
		if compiled.is_empty():
			return {"error": "the graph does not lower, so its slots cannot be tapped"}
		var slot_of: Dictionary = compiled["slot_of"]
		var slots := PackedInt32Array()
		var chans := PackedInt32Array()
		for port in port_of_root.keys():
			var src: Dictionary = port_of_root[port]
			if not slot_of.has(int(src["node"])):
				continue
			order.append(port)
			slots.append(Pasture3DTerrainGraph.tap_slot(compiled, int(src["node"]), int(src["port"])))
			chans.append(Pasture3DTerrainGraph.tap_channel(compiled, int(src["node"]), int(src["port"])))
		cf_first = slots.size()
		for cf in color_fields:
			if not slot_of.has(int(cf["node"])):
				continue
			cf_keys.append(_field_key(int(cf["node"]), int(cf["port"])))
			slots.append(Pasture3DTerrainGraph.tap_slot(compiled, int(cf["node"]), int(cf["port"])))
			chans.append(Pasture3DTerrainGraph.tap_channel(compiled, int(cf["node"]), int(cf["port"])))
		if order.is_empty() and cf_keys.is_empty():
			return {"error": "no wired port compiled to a slot"}
		result = Pasture3DUtil.graph_eval_grid_taps(compiled["program"], p_gw, p_gh, p_rect,
				p_input, slots, chans)
		# A FROZEN solver was served from the cache the height solve filled, or solved and must be filed.
		p_graph.adopt_native_freeze(result.get("frozen", []))
		own_eval_count += 1
	var unserved: PackedInt32Array = result.get("unserved", PackedInt32Array())
	var fields: Array = result.get("fields", [])
	var tapped := {}
	for k in range(cf_keys.size()):
		var r := cf_first + k
		if not unserved.has(r) and r < fields.size() and fields[r] is PackedFloat32Array:
			tapped[cf_keys[k]] = fields[r]
	ctx["tapped"] = tapped
	for r in range(order.size()):
		var port: int = order[r]
		if unserved.has(r) or r >= fields.size() or not (fields[r] is PackedFloat32Array):
			# §4.4: an unserved channel is NOT zeros. A mask that could not be served writes nothing; a
			# value port that could not be served falls back to the node's own property, which is the
			# declared default rather than an impostor.
			if port == mask_port and mask_required:
				return {"error": "the mask channel is not served by this graph"}
			continue
		var field: PackedFloat32Array = fields[r]
		if port == p_sink.mask_port():
			mask = field
		elif Pasture3DGraphNode.is_field_type(int(types[port])):
			values[String(names[port])] = field
		elif field.size() > 0:
			values[String(names[port])] = int(round(field[0])) \
					if int(types[port]) == Pasture3DGraphNode.PortType.INT else field[0]
	if mask.size() != p_gw * p_gh:
		# A REQUIRED mask that did not arrive is still a refusal, and so is a WIRED one that the graph
		# could not serve -- a stencil the author drew and the bake could not honour is a bug, not a
		# default. An optional mask that was never wired is the whole footprint.
		if mask_required or not source_of(p_graph, p_index, mask_port).is_empty():
			return {"error": "the mask tap returned %d cells, not %d" % [mask.size(), p_gw * p_gh]}
		mask = _whole_footprint(p_gw, p_gh, p_input)

	var cerr := _resolve_colours(p_graph, p_sink, p_index, ctx, values)
	if cerr != "":
		return {"error": cerr}
	return {"mask": mask, "values": values}


## Fill `r_values` with every COLOR port's colour, read from the wired node rather than from a slot.
## Returns "" or the error to report. See the Color Sink's header for why a colour is not tapped.
##
## Shared by both exits of `_resolve_ports`: the tapped path and the no-tappable-root path a sink takes
## when its only wire is a colour. One copy, because two would be two chances to disagree about what a
## COLOR port means.
static func _resolve_colours(p_graph, p_sink, p_index: int, p_ctx: Dictionary, r_values: Dictionary) -> String:
	var names: PackedStringArray = p_sink.input_names()
	var types: PackedInt32Array = p_sink.input_port_types()
	for port in range(p_sink.input_count()):
		if port >= types.size() or int(types[port]) != Pasture3DGraphNode.PortType.COLOR:
			continue
		var src := source_of(p_graph, p_index, port)
		if src.is_empty():
			continue
		var col = _color_of(p_graph, int(src["node"]), p_ctx)
		if col == null:
			return ("the `%s` port is wired to a node that carries no colour. A vector or field cannot "
					+ "travel a COLOR port; wire a Const Color or leave it unwired.") % String(names[port])
		r_values[String(names[port])] = col
	return ""


## The mask a sink writes with when its stencil port is unwired and optional: on everywhere the brush
## actually put ground.
##
## NOT a flat 1.0. A cell the brush loop never wrote is NaN in the input surface, and painting there
## would spill the sink outside the footprint the rest of the bake respects -- so a no-data cell is off.
## With no surface to consult (an empty p_input) there is no footprint to be outside of, and the whole
## grid is on.
static func _whole_footprint(p_gw: int, p_gh: int, p_input: PackedFloat32Array) -> PackedFloat32Array:
	var n := p_gw * p_gh
	var out := PackedFloat32Array()
	out.resize(n)
	var have_surface: bool = p_input.size() == n
	for i in range(n):
		out[i] = 1.0 if (not have_surface or is_finite(p_input[i])) else 0.0
	return out


## Count of `_tap_field` calls that missed the sink's pass and compiled their own. A bake should add
## none; GraphColorBlendGate reads it to prove the colour fields rode the sink's single evaluation.
static var fallback_taps := 0
## Sink passes served from the height solve's own taps, and passes that ran their own evaluation. Gates.
static var pretapped_count := 0
## Sink writes that went through the native grid writers (the per-cell loop is the old-build fallback).
static var native_writes := 0
## Gate control only: write through the per-cell loop even when the grid writers exist.
static var force_cell_loop := false
static var own_eval_count := 0


## Every (node, port) the channel sinks in `p_graph` tap, as {"node", "port"}: what a height solve must
## also tap for the sink pass to need no evaluation of its own. The same walk `_resolve_ports` makes.
static func tap_requests(p_graph) -> Array:
	var out: Array = []
	var seen := {}
	for ni in sinks_of(p_graph):
		var sink = p_graph.nodes[ni]
		if not sink.sink_warnings().is_empty():
			continue
		var types: PackedInt32Array = sink.input_port_types()
		var reqs: Array = []
		for port in range(sink.input_count()):
			if port < types.size() and int(types[port]) == Pasture3DGraphNode.PortType.COLOR:
				continue
			var src := source_of(p_graph, ni, port)
			if not src.is_empty():
				reqs.append(src)
		_collect_color_fields(p_graph, ni, reqs, 0)
		for r in reqs:
			var key := _field_key(int(r["node"]), int(r["port"]))
			if not seen.has(key):
				seen[key] = true
				out.append({"node": int(r["node"]), "port": int(r["port"])})
	return out

## Evaluate the field wired into `p_port` of the node at `p_to`, over the bake grid in `p_ctx`.
##
## Normally a cache read: `_resolve_ports` taps every colour field in the sink's own pass and stashes it
## in ctx["tapped"]. The compile-and-tap below is the fallback for a caller that made no such pass. It
## used to be the only route, and a mask reading a solver re-ran that solve once per Color Blend.
##
## Empty when the port is unwired, when the graph does not lower, or when the channel is unserved —
## three different failures that all mean the same thing to the caller: there is no field, fall back to
## the uniform colour rather than to a grid of zeros (section 4.4).
static func _tap_field(p_graph, p_to: int, p_port: int, p_ctx: Dictionary) -> PackedFloat32Array:
	var src := source_of(p_graph, p_to, p_port)
	if src.is_empty():
		return PackedFloat32Array()
	# Already tapped in the sink's own pass (see `_collect_color_fields`). The compile below is the
	# fallback for a caller with no such pass -- the editor preview, a gate.
	var tapped: Dictionary = p_ctx.get("tapped", {})
	var key := _field_key(int(src["node"]), int(src["port"]))
	if tapped.has(key):
		return tapped[key]
	fallback_taps += 1
	var compiled: Dictionary = p_graph.compile_graph_program_multi([int(src["node"])])
	if compiled.is_empty():
		return PackedFloat32Array()
	var slot_of: Dictionary = compiled["slot_of"]
	if not slot_of.has(int(src["node"])):
		return PackedFloat32Array()
	var res: Dictionary = Pasture3DUtil.graph_eval_grid_taps(compiled["program"],
			int(p_ctx["gw"]), int(p_ctx["gh"]), p_ctx["rect"], p_ctx.get("input", PackedFloat32Array()),
			PackedInt32Array([Pasture3DTerrainGraph.tap_slot(compiled, int(src["node"]), int(src["port"]))]), PackedInt32Array([Pasture3DTerrainGraph.tap_channel(compiled, int(src["node"]), int(src["port"]))]))
	p_graph.adopt_native_freeze(res.get("frozen", []))
	var unserved: PackedInt32Array = res.get("unserved", PackedInt32Array())
	if unserved.has(0):
		return PackedFloat32Array()
	var fields: Array = res.get("fields", [])
	if fields.is_empty() or not (fields[0] is PackedFloat32Array):
		return PackedFloat32Array()
	return fields[0]


static func _field_key(p_node: int, p_port: int) -> String:
	return "%d:%d" % [p_node, p_port]


## Every field source a per-cell colour node upstream of `p_index`'s COLOR ports will tap, as
## {"node", "port"}. Walks COLOR wires only -- the same walk `_color_of` makes -- with its depth cap.
static func _collect_color_fields(p_graph, p_index: int, r_out: Array, p_depth: int) -> void:
	if p_depth >= 16 or p_graph == null or p_index < 0 or p_index >= p_graph.nodes.size():
		return
	var node = p_graph.nodes[p_index]
	if node == null:
		return
	var types: PackedInt32Array = node.input_port_types()
	for port in range(node.input_count()):
		if port >= types.size() or int(types[port]) != Pasture3DGraphNode.PortType.COLOR:
			continue
		var src := source_of(p_graph, p_index, port)
		if src.is_empty():
			continue
		var up: int = int(src["node"])
		var un = p_graph.nodes[up] if up >= 0 and up < p_graph.nodes.size() else null
		if un != null and un.has_method("graph_color_cells") and un.has_method("color_field_port"):
			var fsrc := source_of(p_graph, up, int(un.color_field_port()))
			if not fsrc.is_empty():
				var dup := false
				for e in r_out:
					if int(e["node"]) == int(fsrc["node"]) and int(e["port"]) == int(fsrc["port"]):
						dup = true
				if not dup:
					r_out.append(fsrc)
		_collect_color_fields(p_graph, up, r_out, p_depth + 1)


## The COLOR produced by the node at `p_index`, or null if it produces none.
##
## ---- WHY THIS IS NOT `"color" in node`, AND WHY IT RECURSES ----
##
## It was `"color" in node`, and that read Const Color — the ONE producer of a COLOR port in the whole
## registry — as carrying no colour, because its export is named `value`, not `color`. Wiring the only
## legal source into a Color Sink returned the "wired to a node that carries no colour" refusal. The
## refusal itself is right (see the Color Sink's header); it was asking the wrong question.
##
## The recursion is what makes a COLOR OPERATOR possible at all. The SSA program's buffers are scalar, so
## a colour cannot flow through the evaluator; it is a COMPILE-TIME sideband, folded here by walking
## upstream. That is the whole reason a Color Mix is safe: it never lowers, never appears in
## `graph_op_ids()`, and so cannot cost the graph its native path (§10).
##
## A node whose colour is computed rather than stored implements `graph_color(p_upstream)`, where
## `p_upstream` maps its own COLOR input NAMES to the resolved Colors. An input that resolves to nothing
## is ABSENT from the dictionary rather than present as a default — the node decides what an unwired port
## means, exactly as `input_unwired_default` lets a field node decide.
static func _color_of(p_graph, p_index: int, p_ctx: Dictionary = {}, p_depth: int = 0) -> Variant:
	if p_graph == null or p_index < 0 or p_index >= p_graph.nodes.size():
		return null
	var node = p_graph.nodes[p_index]
	if node == null:
		return null
	if node.has_method("graph_color"):
		var upstream := {}
		# The depth cap is a cycle guard. The graph editor refuses to author a cycle, but a hand-edited
		# .tres can carry one and a colour fold has no visited set of its own.
		if p_depth < 16:
			var names: PackedStringArray = node.input_names()
			var types: PackedInt32Array = node.input_port_types()
			for port in range(node.input_count()):
				if port >= types.size() or int(types[port]) != Pasture3DGraphNode.PortType.COLOR:
					continue
				var src := source_of(p_graph, p_index, port)
				if src.is_empty():
					continue
				var up = _color_of(p_graph, int(src["node"]), p_ctx, p_depth + 1)
				if up != null and port < names.size():
					upstream[String(names[port])] = up
		# ---- THE PER-CELL BRANCH ----
		#
		# A node that answers `graph_color_cells` wants a FIELD, not just its upstream colours: a Color
		# Blend chooses between A and B per cell from a mask. The field is tapped from the program the
		# same way the sink's own mask is, so a wire cannot mean one thing here and another to the
		# kernel — and when it cannot be tapped (no grid context, or an unwired mask) the node's own
		# uniform `graph_color` answers instead, which is why that method is not optional.
		if node.has_method("graph_color_cells") and node.has_method("color_field_port") and not p_ctx.is_empty():
			var field := _tap_field(p_graph, p_index, int(node.color_field_port()), p_ctx)
			var cells: int = int(p_ctx.get("gw", 0)) * int(p_ctx.get("gh", 0))
			if field.size() == cells and cells > 0:
				var per_cell = node.graph_color_cells(upstream, field, cells)
				if per_cell is PackedColorArray and per_cell.size() == cells:
					return per_cell
		var g = node.graph_color(upstream)
		return g if g is Color else null
	if "color" in node and node.color is Color:
		return node.color
	if "value" in node and node.value is Color:
		return node.value
	return null


## Resolve/clear/write/recomposite one sink. Returns the number of cells authored.
## A layer this sink owned under the pre-`layer_key` owner id is RE-USED, not orphaned.
##
## The owner id used to end in the sink's node index. Existing scenes have layers keyed that way, and
## without this every one of them would be left in the dock holding stale paint while the sink quietly
## created a fresh layer beside it — the exact duplication this change is here to stop. So the legacy
## layer is re-labelled to the stable owner and carries on, with its paint intact.
##
## Only ever a rename, and only when the stable owner has no layer yet: if both exist the stable one wins
## and the legacy one is left alone rather than silently merged, because merging would mean deciding
## whose paint survives, and that is the author's call and not this function's.
static func _adopt_legacy_indexed_layer(p_data, p_owner: String, p_owner_base: String, p_sink,
		p_index: int) -> void:
	if not p_data.has_method("get_layer_stack") or p_data.find_layer_by_owner(p_owner) >= 0:
		return
	var stack = p_data.get_layer_stack()
	if stack == null:
		return
	var legacy: String = "%s%s%d" % [p_owner_base, p_sink.sink_owner_suffix(), p_index]
	var idx: int = p_data.find_layer_by_owner(legacy)
	if idx < 0:
		return
	var layer = stack.get_layer(idx)
	if layer != null:
		layer.set_owner_id(p_owner)


## The owner id of the layer `p_sink` writes for the brush whose owner base is `p_owner_base`: the base,
## the sink kind's suffix, and `:layer_key` when it has one. The ONE rule: the writer creates layers under
## it, and the Layers dock asks it which tool layers a graph still targets.
##
## `p_direct_color`: the host's own row IS a colour row (Pasture3DColorBrush, alone or as a member of a Color
## Pasture3DLayerBrush), so a keyless Color Sink writes that row itself. Its output is the brush's paint, not
## a side layer beside it. A keyed Color Sink still gets its own `#graph_color:<key>` row.
static func owner_of(p_sink, p_owner_base: String, p_direct_color: bool = false) -> String:
	var key: String = p_sink.layer_key if "layer_key" in p_sink else ""
	if p_direct_color and key == "" and p_sink.sink_map_type() == Pasture3DGraphNodeChannelSink.MAPTYPE_COLOR:
		return p_owner_base
	var owner: String = "%s%s" % [p_owner_base, p_sink.sink_owner_suffix()]
	if key != "":
		owner += ":" + key
	return owner


## Whether `p_brush`'s keyless Color Sinks write its own row (see `owner_of`).
static func brush_paints_color_directly(p_brush) -> bool:
	return p_brush != null and p_brush.has_method("graph_color_sinks_paint_own_row") \
			and p_brush.graph_color_sinks_paint_own_row()


## Every layer owner id `p_brush`'s graph modifiers write through their channel sinks. Disabled modifiers
## count: their layers are kept, not orphaned, the way a disabled brush keeps its own.
static func owners_for_brush(p_brush) -> Array[String]:
	var out: Array[String] = []
	if p_brush == null or not p_brush.has_method("graph_sink_owner_base"):
		return out
	var base: String = p_brush.graph_sink_owner_base()
	var direct := brush_paints_color_directly(p_brush)
	for m in p_brush.modifiers:
		if m is Pasture3DNodeGraph and m.graph != null:
			for o in owners_for_graph(m.graph, base, direct):
				if not out.has(o):
					out.append(o)
	return out


## The layer owner ids one graph's channel sinks write under the owner base `p_owner_base`.
static func owners_for_graph(p_graph, p_owner_base: String, p_direct_color: bool = false) -> Array[String]:
	var out: Array[String] = []
	for ni in sinks_of(p_graph):
		var o := owner_of(p_graph.nodes[ni], p_owner_base, p_direct_color)
		if not out.has(o):
			out.append(o)
	return out


## A graph colour as the Color Sink writes it: straight RGB, and coverage = mask x alpha.
##
## ---- ALPHA IS COVERAGE, PREMULTIPLIED ----
##
## The writer used to ignore a graph colour's alpha and cover every cell by the mask alone. Colour Blend
## and Color Mix carry alpha through (a lerp of RGBA, MIX takes B's alpha whole), so reading it as coverage
## turns a blend chain into an "over" composite: blending `c` in at mask m over a transparent A gives
## `(m * c.rgb, m)`, which is `c.rgb` at coverage m once divided back out. A second blend over that composes
## the way layers do. Color Input is the transparent start of such a chain; an opaque colour is unchanged.
## Mirrored by `set_colors_on_layer_grid` in C++.
static func coverage_color(p_c: Color, p_mask: float) -> Color:
	var a := clampf(p_c.a, 0.0, 1.0)
	var w := minf(p_mask, 1.0) * a
	if a <= 0.0:
		return Color(0.0, 0.0, 0.0, 0.0)
	return Color(clampf(p_c.r / a, 0.0, 1.0), clampf(p_c.g / a, 0.0, 1.0), clampf(p_c.b / a, 0.0, 1.0), w)


static func _write_one(p_sink, p_index: int, p_data, p_owner_base: String, p_gw: int, p_gh: int,
		p_rect: Rect2, p_mask: PackedFloat32Array, p_values: Dictionary, p_report: Dictionary,
		p_cleared: Dictionary, p_direct_color: bool = false) -> int:
	# STEP 1 — resolve/create. A sink has exactly TWO possible layer identities: its `layer_key`, or the
	# DEFAULT for its kind on this brush. It creates a layer only when the one it names does not exist.
	#
	# ---- WHY THE NODE INDEX CAME OUT OF THE OWNER ID ----
	#
	# It used to be `owner_base + suffix + index`, so that two Control Sinks in one graph owned two
	# layers rather than clearing each other's paint. That index is the node's position in the graph's
	# node ARRAY, and it moves: add a node above the sink, delete one, reorder — and the sink's owner id
	# changes, `create_owned_layer_typed` finds no layer for the new id, and mints another one. The old
	# layer stays in the dock holding the last paint it was given, and the stack grows one layer per
	# graph edit. That is the churn this replaces.
	#
	# Sharing is safe now for the reason a shared `layer_key` is safe: the footprint clear is once per
	# LAYER per bake (step 2), not once per sink. So two keyless Control Sinks compose into the one
	# default layer, in graph order, later over earlier — the same arrangement two sinks get by naming
	# the same key. Give one of them a `layer_key` to split them apart again.
	#
	# The suffix stays in both forms, so a Control Sink and a Color Sink that happen to share a key
	# still get their own layers — different map types could not share a tile format anyway.
	var key: String = p_sink.layer_key if "layer_key" in p_sink else ""
	var owner := owner_of(p_sink, p_owner_base, p_direct_color)
	var label: String = key if key != "" else p_sink.sink_layer_label()
	var layer_id: int = -1
	if owner == p_owner_base:
		# The host's own row: it exists (the host's bake made it) and is named after the host, so it is found,
		# never created here. A row of another type is refused rather than written: colour into a height row
		# would read as heights.
		layer_id = p_data.find_layer_by_owner(owner)
		var stack = p_data.get_layer_stack() if layer_id >= 0 else null
		if stack == null or stack.get_layer(layer_id).get_map_type() != Pasture3DGraphNodeChannelSink.MAPTYPE_COLOR:
			p_report["skipped"].append("%s: the brush's own row is missing or is not a Color row" % _label_of(p_sink, p_index))
			return 0
	else:
		_adopt_legacy_indexed_layer(p_data, owner, p_owner_base, p_sink, p_index)
		layer_id = p_data.create_owned_layer_typed(owner, label, Pasture3DGraphNodeChannelSink.BLEND_REPLACE,
				p_sink.sink_map_type())
	if layer_id < 0:
		p_report["skipped"].append("%s: no layer could be reserved" % _label_of(p_sink, p_index))
		return 0
	var layers: PackedInt32Array = p_report["layers"]
	layers.append(layer_id)
	p_report["layers"] = layers

	# STEP 2 — clear OUR footprint. Composite is deferred to step 4: compositing the cleared area now
	# would push a frame of bare ground to the GPU and then overwrite it, for two full passes.
	var area := AABB(Vector3(p_rect.position.x, -100000.0, p_rect.position.y),
			Vector3(p_rect.size.x, 200000.0, p_rect.size.y))
	# ONCE PER LAYER PER BAKE, not once per sink. On a shared `layer_key` the second sink must find the
	# first's paint still there to composite over — see `layer_key`. On the unshared default this is
	# exactly the old behaviour, because each sink is the only one that ever names its layer.
	var is_color: bool = p_sink.sink_map_type() == Pasture3DGraphNodeChannelSink.MAPTYPE_COLOR
	if not p_cleared.has(layer_id):
		p_data.clear_layer_in_area(layer_id, area, false)
		p_cleared[layer_id] = true
		clear_count += 1

	# STEP 3 — write, and ONLY where the mask is on. Outside it nothing is authored, so the cell stays
	# uncovered in this layer and the composite leaves whatever is beneath byte-identical. That is the
	# write-stencil rule, and it is why the skip is an `if`. INSIDE the mask a Color Sink writes the mask as
	# the cell's coverage weight, which the compositor lerps by, so a feathered mask feathers the colour. A
	# Control Sink cannot: a control word is texture ids, and there is nothing between two ids to blend.
	var written := _write_native(p_sink, p_data, layer_id, is_color, p_gw, p_gh, p_rect, p_mask, p_values)
	if written >= 0:
		native_writes += 1
		write_count += written
		p_data.composite_area(area, true)
		return written
	# An older build without the grid writers: the same rule, one engine call per cell.
	written = 0
	for iz in range(p_gh):
		var wz: float = p_rect.position.y + (float(iz) + 0.5) * p_rect.size.y / float(p_gh)
		var row := iz * p_gw
		for ix in range(p_gw):
			var m: float = p_mask[row + ix]
			if not (m > Pasture3DGraphNodeChannelSink.MASK_EPSILON):
				continue
			var wx: float = p_rect.position.x + (float(ix) + 0.5) * p_rect.size.x / float(p_gw)
			var pos := Vector3(wx, 0.0, wz)
			if is_color:
				# Weighted by mask x the colour's own alpha, as the native writer: see `coverage_color`.
				var cov := coverage_color(p_sink.color_at(p_values, row + ix), m)
				if not (cov.a > Pasture3DGraphNodeChannelSink.MASK_EPSILON):
					continue
				p_data.set_color_on_layer(layer_id, pos, Color(cov.r, cov.g, cov.b), cov.a, false)
			else:
				# Read the COMPOSITED word beneath, so the bits this sink does not author survive. See
				# Pasture3DGraphNodeControlSink's header: under topmost-covered-wins there is no
				# "leave alone", only "carry forward" and "destroy".
				var below: int = p_data.get_control(pos)
				if below == 0xFFFFFFFF:
					below = 0
				var word: int = p_sink.control_word(below, p_values, row + ix)
				if word < 0:
					continue # Refused at the node. Authors nothing rather than authoring texture 0.
				p_data.set_control_on_layer(layer_id, pos, word, 1.0, false)
			written += 1
	write_count += written

	# STEP 4 — recomposite once over the whole footprint, and push it.
	p_data.composite_area(area, true)
	return written


## Write one sink's grid through the native writer: one call for the whole grid rather than one engine call
## per cell from a GDScript loop. Returns the cells written, or -1 when this build has no grid writer (or the
## sink is not one the writer knows), so the caller runs the per-cell loop instead.
##
## The per-cell rules are the sinks' own, moved rather than restated: Color Sink `color_at` (a PackedColorArray
## where it has the cell, else the uniform colour) and Control Sink `control_word` (base or the base beneath,
## overlay, blend, and the carried low bits; out-of-range ids refused). GraphSinkNativeWriteGate compares the
## two routes cell for cell.
static func _write_native(p_sink, p_data, p_layer_id: int, p_is_color: bool, p_gw: int, p_gh: int,
		p_rect: Rect2, p_mask: PackedFloat32Array, p_values: Dictionary) -> int:
	if force_cell_loop:
		return -1
	var eps: float = Pasture3DGraphNodeChannelSink.MASK_EPSILON
	if p_is_color:
		if not (p_sink is Pasture3DGraphNodeColorSink) or not p_data.has_method("set_colors_on_layer_grid"):
			return -1
		var c = p_values.get("color", null)
		var colors := PackedColorArray()
		var fallback: Color = p_sink.color
		if c is PackedColorArray:
			colors = c
		elif c is Color:
			fallback = c
		return p_data.set_colors_on_layer_grid(p_layer_id, p_rect, p_gw, p_gh, p_mask, eps, colors, fallback)
	if not (p_sink is Pasture3DGraphNodeControlSink) or not p_data.has_method("set_controls_on_layer_grid"):
		return -1
	var bf = p_values.get("blend", null)
	var blend: float = p_sink.blend_amount
	var field := PackedFloat32Array()
	if bf is PackedFloat32Array:
		field = bf
	elif bf is float:
		blend = bf
	return p_data.set_controls_on_layer_grid(p_layer_id, p_rect, p_gw, p_gh, p_mask, eps, p_sink.preserve_base,
			int(p_values.get("base", p_sink.base_texture)), int(p_values.get("overlay", p_sink.overlay_texture)),
			blend, field)

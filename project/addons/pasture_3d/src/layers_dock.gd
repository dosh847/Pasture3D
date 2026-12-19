# Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.
# Layers dock for Pasture3D — the editor UI for the non-destructive height-map layer stack.
# See PASTURE3D_LAYERS_GUIDE.md §6. The list mirrors Pasture3DData's bound stack API; structural
# and visual changes recomposite the affected regions so the viewport stays live.
@tool
extends PanelContainer

const BLEND_NAMES: Array[String] = [ "Replace", "Add", "Max", "Min" ]
# Option index -> Pasture3DLayer.BlendMode. BLEND_MAX (placeholder) is intentionally omitted.
const BLEND_MODES: Array[int] = [
	Pasture3DLayer.REPLACE, Pasture3DLayer.ADD, Pasture3DLayer.MAX, Pasture3DLayer.MIN ]
# Owner_id namespace of brush tool layers (Pasture3DTerrainBrush.BRUSH_OWNER_PREFIX). Used to tell a
# tool layer apart from hand layers / road-connector layers when flagging orphaned tool layers.
const BRUSH_OWNER_PREFIX: String = "pasture3d_brush:"

## Pasture3DLayer.get_map_type() -> the badge shown on the row, and what that type actually stores.
##
## Shown because the type is otherwise INVISIBLE and is not implied by anything the user can see. Two
## layers named for the same feature can be a height layer and a control layer — the road system makes
## exactly that pair — and the dock drew them as identical rows. Nothing in the name, the blend mode or
## the opacity distinguishes a surface you paint textures into from a surface that carries elevation, so
## painting colour onto a heightmap looked like painting onto anything else right up until the terrain
## moved.
const MAP_TYPE_BADGES: Array = [
	{ "text": "Height", "color": Color(0.55, 0.78, 1.0),
		"tip": "HEIGHT layer — stores elevation. Sculpting and grading write here; painting textures does not." },
	{ "text": "Control", "color": Color(1.0, 0.78, 0.42),
		"tip": "CONTROL layer — stores which textures are painted, and how they blend. Not elevation." },
	{ "text": "Color", "color": Color(0.72, 0.95, 0.6),
		"tip": "COLOR layer — stores albedo tint and roughness. Not elevation, not texture indices." },
]

var plugin: EditorPlugin
var terrain: Pasture3D

var _list: VBoxContainer
var _add_btn: Button
var _add_menu: PopupMenu
var _dup_btn: Button
var _clear_btn: Button
var _del_btn: Button
var _up_btn: Button
var _down_btn: Button
var _warning: Label
var _warning_timer: Timer
var _rows: Array = []
var _assigned_owners: Dictionary = {} # owner_id -> true, the tool layers some brush node targets
var _layer_brush_members: Dictionary = {} # Layer brush main owner_id -> member count, for its live nodes
## The Pasture3DData we're currently subscribed to for layers_changed, so set_terrain can unsubscribe
## from the previous one. Held as a plain ref (Resource) — always checked with is_instance_valid.
var _watched_data: Pasture3DData = null


func initialize(p_plugin: EditorPlugin) -> void:
	plugin = p_plugin
	name = "Pasture3D Layers"
	# Lets a Layer brush's own Clear Layer Data button route through the dock's undoable clear.
	Engine.set_meta("pasture3d_layers_dock", self)
	# Dock first so the control is in the tree and theme icons resolve while building the toolbar.
	plugin.add_control_to_dock(EditorPlugin.DOCK_SLOT_LEFT_BR, self)

	var root := VBoxContainer.new()
	root.size_flags_vertical = Control.SIZE_EXPAND_FILL
	add_child(root)

	# Toolbar
	var bar := HBoxContainer.new()
	root.add_child(bar)
	var title := Label.new()
	title.text = "Layers"
	title.size_flags_horizontal = Control.SIZE_EXPAND_FILL
	bar.add_child(title)
	_add_btn = _make_tool_button(bar, "Add", "Add",
		"Add a new layer above the active one.
"
		+ "Pick its type: Height stores elevation, Control stores painted texture indices, Color stores "
		+ "albedo tint. The type is fixed once the layer has tiles, because it chooses the tile format.")
	_dup_btn = _make_tool_button(bar, "Duplicate", "Duplicate", "Duplicate the active layer")
	_clear_btn = _make_tool_button(bar, "Clear", "Clear",
		"Clear the active layer's baked data, keeping the layer.\n"
		+ "On a tool layer, the tools still bound to it re-bake immediately — so what this drops is the "
		+ "orphaned footprint of tools that were deleted, moved or reassigned.")
	_del_btn = _make_tool_button(bar, "Remove", "Remove", "Remove the active layer")
	_up_btn = _make_tool_button(bar, "MoveUp", "ArrowUp", "Move the active layer up (composites later)")
	_down_btn = _make_tool_button(bar, "MoveDown", "ArrowDown", "Move the active layer down")
	_add_btn.pressed.connect(_on_add)
	# The type menu. A layer's map type decides its TILE FORMAT (RGF vs RGBA8) and so cannot be changed
	# after the fact — which is why this is a choice made at creation and not a dropdown on the row.
	_add_menu = PopupMenu.new()
	for t in range(MAP_TYPE_BADGES.size()):
		_add_menu.add_item("Add %s Layer" % MAP_TYPE_BADGES[t]["text"], t)
		_add_menu.set_item_tooltip(t, MAP_TYPE_BADGES[t]["tip"])
	_add_menu.id_pressed.connect(_on_add_typed)
	bar.add_child(_add_menu)
	_dup_btn.pressed.connect(_on_duplicate)
	_clear_btn.pressed.connect(_on_clear)
	_del_btn.pressed.connect(_on_remove)
	_up_btn.pressed.connect(_on_move_up)
	_down_btn.pressed.connect(_on_move_down)

	# Warning line (flashes when a stroke hits a locked/reserved layer)
	_warning = Label.new()
	_warning.add_theme_color_override("font_color", Color("FC7F7F"))
	_warning.visible = false
	root.add_child(_warning)
	_warning_timer = Timer.new()
	_warning_timer.one_shot = true
	_warning_timer.wait_time = 2.5
	_warning_timer.timeout.connect(func(): _warning.visible = false)
	add_child(_warning_timer)

	# Scrollable layer list
	var scroll := ScrollContainer.new()
	scroll.size_flags_vertical = Control.SIZE_EXPAND_FILL
	scroll.horizontal_scroll_mode = ScrollContainer.SCROLL_MODE_DISABLED
	root.add_child(scroll)
	_list = VBoxContainer.new()
	_list.size_flags_horizontal = Control.SIZE_EXPAND_FILL
	scroll.add_child(_list)

	refresh()


func _make_tool_button(p_parent: Node, p_name: String, p_icon: String, p_tip: String) -> Button:
	var b := Button.new()
	b.name = p_name
	b.tooltip_text = p_tip
	b.flat = true
	if EditorInterface.get_edited_scene_root() != self and has_theme_icon(p_icon, "EditorIcons"):
		b.icon = get_theme_icon(p_icon, "EditorIcons")
	else:
		b.text = p_name # No icon in this editor theme — a blank flat button is unclickable-looking.
	p_parent.add_child(b)
	return b


func remove_dock() -> void:
	if Engine.has_meta("pasture3d_layers_dock") and Engine.get_meta("pasture3d_layers_dock") == self:
		Engine.remove_meta("pasture3d_layers_dock")
	if plugin:
		plugin.remove_control_from_docks(self)


func set_terrain(p_terrain: Pasture3D) -> void:
	terrain = p_terrain
	refresh()


## Subscribe to the current data's layers_changed so layers created OUTSIDE this dock show up without a
## re-selection — a brush's "Add New Layer", a brush's first bake, a road connector, the Sim. Deferred so
## the rebuild lands at idle rather than mid-bake, and re-pointed whenever the terrain (or its data) changes.
func _watch_layers_changed() -> void:
	var d := _data()
	if d == _watched_data:
		return
	# has_signal guards a plugin running against an older extension build, where the signal is absent and
	# the dock simply keeps its previous (re-selection driven) behaviour instead of erroring.
	if is_instance_valid(_watched_data) and _watched_data.has_signal("layers_changed") \
			and _watched_data.is_connected("layers_changed", refresh):
		_watched_data.disconnect("layers_changed", refresh)
	_watched_data = d
	if d and d.has_signal("layers_changed") and not d.is_connected("layers_changed", refresh):
		d.connect("layers_changed", refresh, CONNECT_DEFERRED)


func _data() -> Pasture3DData:
	if is_instance_valid(terrain) and terrain.data:
		return terrain.data
	return null


func _stack() -> Pasture3DLayerStack:
	var d := _data()
	if d and d.has_layer_stack():
		return d.get_layer_stack()
	return null


## Flash a UE-style warning. Called by the editor plugin when a stroke is blocked.
func flash_warning(p_layer_name: String, p_hidden: bool = false) -> void:
	if p_hidden:
		_warning.text = "Layer '%s' is hidden — stroke blocked. Make it visible to paint." % p_layer_name
	else:
		_warning.text = "Layer '%s' is locked or reserved — stroke blocked" % p_layer_name
	_warning.visible = true
	_warning_timer.start()


## Rebuild the whole list from the current stack.
func refresh() -> void:
	if not is_instance_valid(_list):
		return
	_watch_layers_changed()
	# Detach before freeing: queue_free leaves the node parented until the end of the frame, so two
	# refreshes in one frame (an explicit one plus the deferred layers_changed one) would otherwise
	# stack a duplicate set of rows into the list.
	for c in _list.get_children():
		_list.remove_child(c)
		c.queue_free()
	_rows.clear()

	var d := _data()
	# A freshly added node has no stack yet (the Base is only synthesized on load). Create one so the
	# panel can show and grow it. Add stays enabled whenever a terrain is selected.
	if d:
		d.ensure_layer_stack()
	_add_btn.disabled = d == null

	var stack := _stack()
	_dup_btn.disabled = stack == null
	if stack == null:
		return

	# Which tool layers a Pasture3DTerrainBrush currently targets — recomputed each refresh so the
	# orphaned-tool-layer badges stay current as tools are added/removed/reassigned.
	_assigned_owners = _assigned_brush_owners()

	_layer_brush_members = _layer_brush_member_counts()
	# List top unit first so the visual order matches compositing (top = drawn last/over). A Layer brush's
	# base and main rows are ONE unit shown as one row (PASTURE3D_LAYER_BRUSH_SPEC.md §8.4).
	var units := Pasture3DLayerBrush.stack_units(stack)
	for u in range(units.size() - 1, -1, -1):
		var i := Pasture3DLayerBrush.shown_row(stack, units[u], _layer_brush_members)
		var layer: Pasture3DLayer = stack.get_layer(i)
		if layer == null:
			continue
		var row := _build_row(i, layer)
		row.set_meta("unit_first", int(units[u][0]))
		row.set_meta("unit_last", int(units[u][1]))
		_rows.append(row)
		_list.add_child(row)

	_sync_active_state()


## main owner id -> member count, for every Layer brush on this terrain in the edited scene. An owner
## missing from it has no node: its rows are orphaned.
func _layer_brush_member_counts() -> Dictionary:
	var out := {}
	var root := EditorInterface.get_edited_scene_root()
	if root == null or not root.is_inside_tree():
		return out
	for n in root.get_tree().get_nodes_in_group(Pasture3DLayerBrush.LAYER_GROUP):
		if n is Pasture3DLayerBrush and n.terrain == terrain:
			out[n.layer_owner_id()] = n.member_count()
	return out


## Every stack row a dock action on row `p_idx` must reach: the whole pair for a Layer brush row.
func _unit_rows(p_idx: int) -> PackedInt32Array:
	var stack := _stack()
	if stack == null:
		return PackedInt32Array([p_idx])
	var rows := Pasture3DLayerBrush.unit_rows(stack, p_idx)
	return rows if not rows.is_empty() else PackedInt32Array([p_idx])


## The main row of `p_idx`'s Layer brush pair, or `p_idx` itself. Blend lives on main only: the base row's
## REPLACE is what makes it "the Layer's result" rather than an offset.
func _blend_row(p_idx: int) -> int:
	var stack := _stack()
	# Only the pair's own rows redirect: an affiliated colour row's blend is its own.
	var po := Pasture3DLayerBrush.unit_owner_of(stack.get_layer(p_idx)) if stack else ""
	if po == "":
		return p_idx
	var m: int = stack.find_layer_by_owner(po)
	return m if m >= 0 else p_idx


func _is_layer_brush_row(p_idx: int) -> bool:
	var stack := _stack()
	return stack != null and Pasture3DLayerBrush.pair_owner_of(stack.get_layer(p_idx)) != ""


## The live Layer brush node that owns row `p_idx`'s pair, or null (not a pair, or an orphaned one).
func _layer_brush_node(p_idx: int) -> Pasture3DLayerBrush:
	var stack := _stack()
	var po := Pasture3DLayerBrush.pair_owner_of(stack.get_layer(p_idx)) if stack else ""
	var root := EditorInterface.get_edited_scene_root()
	if po == "" or root == null or not root.is_inside_tree():
		return null
	for n in root.get_tree().get_nodes_in_group(Pasture3DLayerBrush.LAYER_GROUP):
		if n is Pasture3DLayerBrush and n.terrain == terrain and n.layer_owner_id() == po:
			return n
	return null


## Give `p_node` and its non-instanced descendants `p_root` as owner, so a node added from here is saved.
func _own_subtree(p_node: Node, p_root: Node) -> void:
	p_node.owner = p_root
	if p_node != p_root and p_node.scene_file_path != "":
		return
	for c in p_node.get_children():
		_own_subtree(c, p_root)


func _refuse_layer_brush_action(p_what: String) -> void:
	_warning.text = "%s is owned by its Layer brush node — %s" % [
		"This layer", p_what]
	_warning.visible = true
	_warning_timer.start()


## Repaint the active-row highlight and the toolbar's enabled state from the stack's active layer. Split
## out of refresh() so merely CHANGING the active layer doesn't have to rebuild the rows — rebuilding them
## on click is what made the name field unclickable, since it freed the field under the cursor.
func _sync_active_state() -> void:
	var stack := _stack()
	if stack == null:
		return
	var active: int = stack.get_active_layer()
	var units := Pasture3DLayerBrush.stack_units(stack)
	var au := Pasture3DLayerBrush.unit_index_of(units, active)
	for row in _rows:
		if not is_instance_valid(row):
			continue
		# An active row hidden inside a pair highlights the row that stands for it.
		if active >= int(row.get_meta("unit_first", -1)) and active <= int(row.get_meta("unit_last", -1)):
			var sb := StyleBoxFlat.new()
			sb.bg_color = Color(0.26, 0.45, 0.78, 0.5)
			sb.set_content_margin_all(3)
			row.add_theme_stylebox_override("panel", sb)
		else:
			row.remove_theme_stylebox_override("panel")
	# A Layer brush row acts through its node: Remove deletes it, Duplicate copies it, Clear rebuilds it.
	_del_btn.disabled = active == 0
	# Base is excluded for the same reason Remove is, plus a sharper one: a single-layer Base ALIASES the
	# region height images (Pasture3DData::refresh_base_alias), so dropping its tiles would detach the
	# terrain's own maps rather than clear a layer.
	_clear_btn.disabled = active == 0
	_dup_btn.disabled = _is_layer_brush_row(active) and _layer_brush_node(active) == null
	_up_btn.disabled = au <= 0 or au >= units.size() - 1
	_down_btn.disabled = au <= 1


func _build_row(p_idx: int, p_layer: Pasture3DLayer) -> Control:
	var row := PanelContainer.new()
	row.set_meta("layer_idx", p_idx)
	# Focusable and input-consuming so clicking anywhere on the row selects it and F2 then reaches it,
	# the way selecting a node and pressing F2 works elsewhere in the editor.
	row.focus_mode = Control.FOCUS_ALL
	row.mouse_filter = Control.MOUSE_FILTER_STOP
	row.gui_input.connect(func(e): _on_row_input(p_idx, row, e))

	var hb := HBoxContainer.new()
	row.add_child(hb)

	# Visibility toggle
	var vis := CheckButton.new()
	vis.button_pressed = p_layer.is_visible()
	vis.tooltip_text = "Visible"
	vis.toggled.connect(func(v): _on_visible(p_idx, v))
	hb.add_child(vis)

	# Warning badge: orphaned tool layer (no tool targets it) or, as a fallback, an empty layer.
	var status := _layer_status(p_layer)
	if status != "":
		var warn := TextureRect.new()
		warn.stretch_mode = TextureRect.STRETCH_KEEP_CENTERED
		warn.size_flags_vertical = Control.SIZE_SHRINK_CENTER
		if EditorInterface.get_edited_scene_root() != self:
			warn.texture = get_theme_icon("NodeWarning", "EditorIcons")
		if status == "orphan":
			warn.tooltip_text = "Tool layer '%s' has no tools assigned — safe to delete, or assign a tool to it." % p_layer.get_layer_name()
		else:
			warn.tooltip_text = "Layer '%s' is empty (nothing painted into it yet)." % p_layer.get_layer_name()
		hb.add_child(warn)

	# Name. Read-only until you ask to rename, so a single click can select the row instead of being eaten
	# by a text field — and so the field survives the click at all. Rename is double-click or F2, matching
	# how nodes are renamed in the Scene dock; Enter or clicking away commits.
	var name_edit := LineEdit.new()
	name_edit.text = p_layer.get_layer_name()
	name_edit.size_flags_horizontal = Control.SIZE_EXPAND_FILL
	name_edit.tooltip_text = "Layer name — double-click or F2 to rename (Base is index 0)"
	if Pasture3DLayerBrush.pair_owner_of(p_layer) != "":
		name_edit.tooltip_text = "Owned by a Pasture3DLayerBrush — rename the node to rename this layer"
	name_edit.editable = false
	name_edit.selecting_enabled = false
	name_edit.flat = true # reads as a label until it is actually being edited
	name_edit.text_submitted.connect(func(t): _commit_rename(p_idx, name_edit, t))
	name_edit.focus_exited.connect(func(): _commit_rename(p_idx, name_edit, name_edit.text))
	name_edit.gui_input.connect(func(e): _on_name_input(p_idx, name_edit, e))
	row.set_meta("name_edit", name_edit)
	hb.add_child(name_edit)

	# Map-type badge. Read-only on purpose: a layer's type is fixed when it is created, because the tiles
	# underneath it are a different image format per type — offering to change it here would offer to throw
	# the layer's contents away.
	hb.add_child(_make_type_badge(p_layer))

	# Blend mode
	var blend := OptionButton.new()
	for n in BLEND_NAMES:
		blend.add_item(n)
	var blend_layer: Pasture3DLayer = _stack().get_layer(_blend_row(p_idx))
	blend.select(BLEND_MODES.find((blend_layer if blend_layer else p_layer).get_blend_mode()))
	blend.tooltip_text = "Blend mode"
	blend.item_selected.connect(func(sel): _on_blend(p_idx, sel))
	hb.add_child(blend)

	# Opacity
	var op := HSlider.new()
	op.min_value = 0.0
	op.max_value = 1.0
	op.step = 0.01
	op.value = p_layer.get_opacity()
	op.custom_minimum_size = Vector2(70, 0)
	op.size_flags_vertical = Control.SIZE_SHRINK_CENTER
	op.tooltip_text = "Opacity"
	op.value_changed.connect(func(v): _on_opacity(p_idx, v))
	hb.add_child(op)

	# Lock toggle
	var lock := CheckButton.new()
	lock.button_pressed = p_layer.is_locked()
	lock.tooltip_text = "Locked (blocks sculpting)"
	lock.toggled.connect(func(v): _on_lock(p_idx, v))
	hb.add_child(lock)

	# Drag-reorder support lives on the row.
	row.set_drag_forwarding(
		_get_row_drag.bind(p_idx), _can_drop_row.bind(p_idx), _drop_row.bind(p_idx))
	return row


## The row's map-type badge: what this layer stores, in a word.
func _make_type_badge(p_layer: Pasture3DLayer) -> Control:
	var t: int = p_layer.get_map_type()
	var badge: Dictionary = MAP_TYPE_BADGES[t] if t >= 0 and t < MAP_TYPE_BADGES.size() else {
		"text": "Type %d" % t, "color": Color(1.0, 0.45, 0.45),
		"tip": "Unknown map type %d — this layer was written by a newer version of Pasture3D." % t }
	var label := Label.new()
	label.text = badge["text"]
	label.tooltip_text = badge["tip"]
	label.size_flags_vertical = Control.SIZE_SHRINK_CENTER
	label.horizontal_alignment = HORIZONTAL_ALIGNMENT_CENTER
	label.custom_minimum_size = Vector2(52, 0)
	label.add_theme_color_override("font_color", badge["color"])
	label.add_theme_font_size_override("font_size", 10)
	return label


## ---- Tool-layer health (orphaned / empty) ----

## owner_ids of the tool layers that some Pasture3DTerrainBrush in the edited scene currently targets.
func _assigned_brush_owners() -> Dictionary:
	var owners := {}
	var root := EditorInterface.get_edited_scene_root()
	if root:
		_collect_brush_owners(root, owners)
	return owners


func _collect_brush_owners(node: Node, owners: Dictionary) -> void:
	var brush := node as Pasture3DTerrainBrush
	if brush and brush.terrain == terrain and brush._layer_owner != "":
		owners[brush._layer_owner] = true
	# A graph sink's layer is owned by `<brush owner>#graph_color:<key>`, not by the brush owner itself, so
	# without these every sink layer read "no tools assigned" while its graph was painting it.
	if brush and brush.terrain == terrain:
		for o in Pasture3DGraphChannelSinks.owners_for_brush(brush):
			owners[o] = true
	for c in node.get_children():
		_collect_brush_owners(c, owners)


## "" = healthy, "orphan" = brush tool layer no tool targets, "empty" = non-base layer with no tiles.
## Orphan is the primary signal (requirement 4); empty is the fallback (requirement 5).
func _layer_status(p_layer: Pasture3DLayer) -> String:
	var owner := p_layer.get_owner_id()
	var po := Pasture3DLayerBrush.pair_owner_of(p_layer)
	if po != "":
		# An empty pair is normal (no members yet, no stack yet), so only a missing node is flagged.
		return "orphan" if not _layer_brush_members.has(po) else ""
	if p_layer.is_reserved() and owner.begins_with(BRUSH_OWNER_PREFIX) and not _assigned_owners.has(owner):
		return "orphan"
	if not p_layer.is_base_layer() and p_layer.get_region_locations().is_empty():
		return "empty"
	return ""


## Row interactions


## Selecting a row repaints the highlight rather than rebuilding the list. The old full refresh is what
## made the name field unclickable: it freed the LineEdit mid-click, so a caret could never land in it.
func _set_active(p_idx: int) -> void:
	var stack := _stack()
	if stack == null or stack.get_active_layer() == p_idx:
		return
	stack.set_active_layer(p_idx)
	_sync_active_state()


func _on_row_input(p_idx: int, p_row: Control, p_event: InputEvent) -> void:
	if p_event is InputEventMouseButton and p_event.pressed and p_event.button_index == MOUSE_BUTTON_LEFT:
		_set_active(p_idx)
		p_row.grab_focus() # so F2 reaches this row next
	elif p_event is InputEventKey and p_event.pressed and p_event.keycode == KEY_F2:
		var le = p_row.get_meta("name_edit", null)
		if le is LineEdit:
			_begin_rename(le)


## Clicks and keys on the name field itself. Single click selects the row (the field is read-only, so it
## has nothing to do with the caret); double-click or F2 starts the rename.
func _on_name_input(p_idx: int, p_edit: LineEdit, p_event: InputEvent) -> void:
	if p_event is InputEventMouseButton and p_event.pressed and p_event.button_index == MOUSE_BUTTON_LEFT:
		if p_event.double_click:
			_begin_rename(p_edit)
		else:
			_set_active(p_idx)
	elif p_event is InputEventKey and p_event.pressed and p_event.keycode == KEY_F2:
		_begin_rename(p_edit)
	elif p_event is InputEventKey and p_event.pressed and p_event.keycode == KEY_ESCAPE and p_edit.editable:
		_cancel_rename(p_idx, p_edit) # abandon the edit, as Escape does in the Scene dock


func _begin_rename(p_edit: LineEdit) -> void:
	if p_edit.editable:
		return
	p_edit.editable = true
	p_edit.selecting_enabled = true
	p_edit.flat = false
	p_edit.grab_focus()
	p_edit.select_all()


## Leave rename mode and apply the name. Reached from Enter (text_submitted) and from clicking away
## (focus_exited) — the editable guard makes the second one a no-op on a field that was never in rename
## mode, and makes Enter-then-blur commit once rather than twice.
func _commit_rename(p_idx: int, p_edit: LineEdit, p_text: String) -> void:
	if not p_edit.editable:
		return
	_end_rename(p_edit)
	_on_rename(p_idx, p_text)


## Escape: drop the edit and put the stored name back, so no rename (and no undo entry) is recorded.
func _cancel_rename(p_idx: int, p_edit: LineEdit) -> void:
	var stack := _stack()
	var layer: Pasture3DLayer = stack.get_layer(p_idx) if stack else null
	if layer:
		p_edit.text = layer.get_layer_name()
	_end_rename(p_edit) # clears `editable` first, so the focus_exited below hits _commit_rename's guard
	p_edit.release_focus()


func _end_rename(p_edit: LineEdit) -> void:
	p_edit.editable = false
	p_edit.selecting_enabled = false
	p_edit.flat = true
	p_edit.deselect()


## Row-control edits (visibility, lock, opacity, blend, name) are all one shape: apply live, then record
## the old→new pair as undoable. They edit ONE property of ONE layer, so unlike the toolbar's structural
## actions there is nothing to snapshot — the two values are the whole state.
##
## The live application is deliberately kept out of the undo action (see _commit_property_action).


func _on_visible(p_idx: int, p_visible: bool) -> void:
	_set_unit_property("Toggle Pasture3D Layer Visibility", _unit_rows(p_idx), "is_visible", "set_visible",
		p_visible, true)


func _on_lock(p_idx: int, p_locked: bool) -> void:
	_set_unit_property("Toggle Pasture3D Layer Lock", _unit_rows(p_idx), "is_locked", "set_locked", p_locked, false)


func _on_opacity(p_idx: int, p_value: float) -> void:
	var stack := _stack()
	var layer: Pasture3DLayer = stack.get_layer(p_idx) if stack else null
	if layer == null:
		return
	# MERGE_ENDS collapses a drag's stream of value_changed into ONE entry: it keeps the first action's
	# undo (the pre-drag opacity) and the last one's do. The action name carries the layer name so a
	# drag on a different layer starts a new entry instead of merging into the previous layer's.
	_set_unit_property("Set Pasture3D Layer Opacity — %s" % layer.get_layer_name(), _unit_rows(p_idx),
		"get_opacity", "set_opacity", p_value, true, UndoRedo.MERGE_ENDS)


## Blend goes to the MAIN row only, whichever row of a pair is shown.
func _on_blend(p_idx: int, p_selected: int) -> void:
	if p_selected < 0 or p_selected >= BLEND_MODES.size():
		return
	var lb := _layer_brush_node(p_idx) if _is_layer_brush_row(p_idx) else null
	if lb != null:
		# Through the node's property, so the Inspector shows it and the undo is the node's own.
		if int(lb.blend_mode) == BLEND_MODES[p_selected]:
			return
		var ur := EditorInterface.get_editor_undo_redo()
		ur.create_action("Set Pasture3D Layer Blend Mode", UndoRedo.MERGE_DISABLE, lb)
		ur.add_do_property(lb, "blend_mode", BLEND_MODES[p_selected])
		ur.add_undo_property(lb, "blend_mode", lb.blend_mode)
		ur.add_do_method(self, "refresh")
		ur.add_undo_method(self, "refresh")
		ur.commit_action()
		lb.notify_property_list_changed()
		_mark_unsaved()
		return
	_set_unit_property("Set Pasture3D Layer Blend Mode", PackedInt32Array([_blend_row(p_idx)]),
		"get_blend_mode", "set_blend_mode", BLEND_MODES[p_selected], true)


func _on_rename(p_idx: int, p_text: String) -> void:
	var stack := _stack()
	if not stack:
		return
	var layer: Pasture3DLayer = stack.get_layer(p_idx)
	if layer == null:
		return
	if _is_layer_brush_row(p_idx):
		_refuse_layer_brush_action("rename the node instead.")
		refresh() # put the old name back in the field
		return
	_set_unit_property("Rename Pasture3D Layer", PackedInt32Array([p_idx]), "get_layer_name", "set_layer_name",
		p_text, false)


## Apply one property to every row in `p_idxs` live, then record it as ONE undoable action. commit_action(false)
## because it is applied here — letting UndoRedo re-run the do would repeat the recomposite, and for the opacity
## slider would rebuild the very row being dragged. Undo and redo both route through _apply_layer_property so the
## two directions can't drift apart. Rows already at the value record nothing.
func _set_unit_property(p_name: String, p_idxs: PackedInt32Array, p_getter: String, p_setter: String,
		p_value: Variant, p_recomposite: bool, p_merge: int = UndoRedo.MERGE_DISABLE) -> void:
	var stack := _stack()
	if not stack:
		return
	var olds := {}
	for i in p_idxs:
		var layer: Pasture3DLayer = stack.get_layer(i)
		if layer == null or layer.call(p_getter) == p_value:
			continue
		olds[i] = layer.call(p_getter)
		layer.call(p_setter, p_value)
		if p_recomposite:
			_data().recomposite_layer(i)
		if p_setter == "set_visible" and p_value:
			_rebake_if_hidden_pending(layer)
	if olds.is_empty():
		return
	_mark_unsaved()
	var ur := EditorInterface.get_editor_undo_redo()
	if ur == null:
		return
	ur.create_action(p_name, p_merge, terrain)
	for i in olds:
		ur.add_do_method(self, "_apply_layer_property", i, p_setter, p_value, p_recomposite)
		ur.add_undo_method(self, "_apply_layer_property", i, p_setter, olds[i], p_recomposite)
	ur.commit_action(false)


## Set one property on one layer, recompositing when it changes what the layer contributes. The full
## refresh here is for the undo/redo path only, where the rows must be rebuilt to show the restored value.
func _apply_layer_property(p_idx: int, p_setter: String, p_value: Variant, p_recomposite: bool) -> void:
	var d := _data()
	var stack := _stack()
	if not d or not stack:
		return
	var layer: Pasture3DLayer = stack.get_layer(p_idx)
	if layer == null:
		return
	layer.call(p_setter, p_value)
	if p_recomposite:
		d.recomposite_layer(p_idx)
	if p_setter == "set_visible" and p_value:
		_rebake_if_hidden_pending(layer)
	refresh()
	_mark_unsaved()


## Toolbar actions
##
## Add / Duplicate / Remove share one undo mechanism: snapshot the stack's layer ARRAY (plus the active
## index) either side of the operation, and make both directions a restore of one of those snapshots. It
## suits these three because they only rearrange which layer objects the stack holds — the objects
## themselves are untouched, so the snapshot can share them by reference and stays cheap no matter how
## much is painted into them. A removed layer stays alive purely because the snapshot array still
## references it, which is what makes undoing a Remove exact rather than a reconstruction.
##
## Clear is deliberately NOT on this mechanism: it mutates a layer's tiles in place, which a shared-object
## snapshot cannot capture, so it deep-copies the tiles instead (see _on_clear).


## The + button opens the type menu rather than adding a layer, because the type is not editable later:
## `set_map_type` picks the tile format and a layer that already has tiles cannot change it. Adding a
## Height layer and then discovering it cannot become a Control layer was the previous behaviour, and it
## was silent — the dock only ever called `layer_add`, which has no type parameter at all and therefore
## could produce nothing but Height layers no matter what the user wanted.
func _on_add() -> void:
	if _data() == null:
		return
	_add_menu.position = _add_btn.get_screen_position() + Vector2(0.0, _add_btn.size.y)
	_add_menu.reset_size()
	_add_menu.popup()


## Add one hand-authored layer of `p_map_type` (a Pasture3DData.MapType, mirrored by MAP_TYPE_BADGES's
## indices).
##
## Through `layer_add_typed`, NOT `create_owned_layer_typed`. The second reserves the layer to a tool,
## which blocks sculpt strokes and hands its contents to whatever bakes into it — so a "control layer I
## made to paint on" would refuse every stroke and be cleared by the next bake. A layer made here has no
## owner and is not reserved: it is the user's, and it composites in the same stack as the tool layers,
## which is what makes layering a graph sink's output under hand-painted touch-ups work.
func _on_add_typed(p_map_type: int) -> void:
	var d := _data()
	if not d:
		return
	if not d.has_method("layer_add_typed"):
		_warning.text = ("This build has no layer_add_typed, so only Height layers can be created. "
				+ "Rebuild the GDExtension.")
		_warning.visible = true
		_warning_timer.start()
		return
	var before := _stack_snapshot()
	var stack := _stack()
	var n: int = stack.get_layer_count() if stack else 0
	var type_name: String = MAP_TYPE_BADGES[p_map_type]["text"] if p_map_type < MAP_TYPE_BADGES.size() 			else "Layer"
	# Hand-sculpt layers author absolute heights, so REPLACE is the sane default (§11). It is also the
	# only honest default for CONTROL: a packed uint32 is not blendable, so ADD/MAX/MIN on one would be
	# arithmetic on a bit field (`control-word-as-float-bits-can-be-nan`).
	var idx: int = d.layer_add_typed("%s %d" % [type_name, n], Pasture3DLayer.REPLACE, p_map_type)
	if idx >= 0:
		d.get_layer_stack().set_active_layer(idx)
	refresh()
	_mark_unsaved()
	_commit_stack_action("Add Pasture3D %s Layer" % type_name, before)


func _on_duplicate() -> void:
	var d := _data()
	var stack := _stack()
	if not d or not stack:
		return
	if _is_layer_brush_row(stack.get_active_layer()):
		_duplicate_layer_brush(stack.get_active_layer())
		return
	var before := _stack_snapshot()
	var idx: int = d.layer_duplicate(stack.get_active_layer())
	if idx >= 0:
		d.get_layer_stack().set_active_layer(idx)
	refresh()
	_mark_unsaved()
	_commit_stack_action("Duplicate Pasture3D Layer", before)


## Duplicate on a Layer brush row copies the NODE, children included, as the Scene dock would. The rows come
## with it: the copy claims a fresh uid on ready, makes its own pair and adopts its copied members.
func _duplicate_layer_brush(p_idx: int) -> void:
	var node := _layer_brush_node(p_idx)
	if node == null:
		_refuse_layer_brush_action("its Layer brush node is missing, so there is nothing to copy.")
		return
	var parent := node.get_parent()
	var root := EditorInterface.get_edited_scene_root()
	var dup := node.duplicate()
	var ur := EditorInterface.get_editor_undo_redo()
	if ur == null:
		parent.add_child(dup, true)
		parent.move_child(dup, node.get_index() + 1)
		_own_subtree(dup, root)
		return
	ur.create_action("Duplicate Layer Brush '%s'" % node.name, UndoRedo.MERGE_DISABLE, terrain)
	ur.add_do_method(parent, "add_child", dup, true)
	ur.add_do_method(parent, "move_child", dup, node.get_index() + 1)
	ur.add_do_method(self, "_own_subtree", dup, root)
	ur.add_do_reference(dup)
	ur.add_undo_method(parent, "remove_child", dup)
	ur.commit_action()
	_mark_unsaved()


## Remove on a Layer brush row deletes the NODE, undoably, as the Scene dock would. Its delete check takes the
## rows off the stack, and undo puts the same rows back (Pasture3DLayerBrush D6).
func _remove_layer_brush(p_idx: int) -> bool:
	var node := _layer_brush_node(p_idx)
	if node == null:
		return false
	var parent := node.get_parent()
	var ur := EditorInterface.get_editor_undo_redo()
	if ur == null:
		parent.remove_child(node)
		return true
	ur.create_action("Delete Layer Brush '%s'" % node.name, UndoRedo.MERGE_DISABLE, terrain)
	ur.add_do_method(parent, "remove_child", node)
	ur.add_undo_method(parent, "add_child", node, true)
	ur.add_undo_method(parent, "move_child", node, node.get_index())
	ur.add_undo_method(self, "_own_subtree", node, node.owner)
	ur.add_undo_reference(node)
	ur.commit_action()
	_mark_unsaved()
	return true


## Snapshot of the stack's structure: which layer objects it holds, in order, and which is active.
## get_layers() hands back a reference to the live array, so this duplicates it — otherwise the "before"
## snapshot would track the very mutation it is meant to reverse.
func _stack_snapshot() -> Dictionary:
	var stack := _stack()
	if stack == null:
		return {}
	return { "layers": stack.get_layers().duplicate(), "active": stack.get_active_layer() }


## Register an already-performed structural change as undoable. The operation has run by the time this is
## called, so the action is committed WITHOUT executing (commit_action(false)) — as the brush's bake undo
## does — and simply records how to get back to either side.
func _commit_stack_action(p_name: String, p_before: Dictionary) -> void:
	var ur := EditorInterface.get_editor_undo_redo()
	if ur == null or p_before.is_empty():
		return
	var after := _stack_snapshot()
	if after.is_empty():
		return
	ur.create_action(p_name, UndoRedo.MERGE_DISABLE, terrain)
	ur.add_do_method(self, "_restore_stack", after)
	ur.add_undo_method(self, "_restore_stack", p_before)
	ur.commit_action(false)


## Put the stack back into a snapshotted structure. Recomposites only the regions covered by the layers
## that differ between now and the target — those are exactly the layers being added or taken away, so a
## big terrain doesn't pay a full recomposite for a one-layer change.
func _restore_stack(p_snapshot: Dictionary) -> void:
	var d := _data()
	var stack := _stack()
	if not d or not stack or p_snapshot.is_empty():
		return
	var affected := _regions_of_differing_layers(stack.get_layers(), p_snapshot["layers"])
	stack.set_layers(p_snapshot["layers"].duplicate())
	stack.set_active_layer(int(p_snapshot["active"]))
	for loc in affected:
		d.composite_region(loc, Rect2i(), false)
	# Full push: a whole-stack swap is the same risk class as a bake undo, where a targeted per-region
	# push left distant regions visually stale.
	d.update_maps()
	refresh()
	_mark_unsaved()


## Region locations covered by the layers present in one array but not the other (either direction).
func _regions_of_differing_layers(p_a: Array, p_b: Array) -> Dictionary:
	var out := {}
	for l in p_a:
		if l != null and not p_b.has(l):
			for loc in l.get_region_locations():
				out[loc] = true
	for l in p_b:
		if l != null and not p_a.has(l):
			for loc in l.get_region_locations():
				out[loc] = true
	return out


## Clear the active layer's baked data without removing the layer, then let the tools that still target it
## repaint. On a tool layer that is the point: the layer accumulates the footprint of every tool that ever
## baked into it, and a tool that was deleted, moved or reassigned leaves its contribution behind with
## nothing left to clear it (the row's "orphan" badge). Wiping and re-baking rebuilds the layer from the
## tools that actually exist. On a hand layer it is a plain erase.
##
## Deliberately NOT Pasture3DLayer.clear(), which also resets name / blend / opacity / owner_id / reserved /
## map_type — on a tool layer that would sever the brushes' owner binding. Only the tiles go.
## Undoable because on a HAND layer the wipe is unrecoverable — a tool layer rebuilds itself from its
## brushes, but hand-painted tiles have no other source. Routed to the terrain's scene-local history like
## the reorder action. Redo re-runs _apply_clear, which is deterministic for both kinds of layer.
func _on_clear() -> void:
	var d := _data()
	var stack := _stack()
	if not d or not stack:
		return
	var idx: int = stack.get_active_layer()
	var layer: Pasture3DLayer = stack.get_layer(idx)
	if layer == null or layer.is_base_layer():
		return
	if _is_layer_brush_row(idx):
		var lb := _layer_brush_node(idx)
		if lb != null:
			clear_layer_brush(lb)
		else:
			for r in _unit_rows(idx):
				_apply_clear(r)
			refresh()
			_mark_unsaved()
		return
	var ur := EditorInterface.get_editor_undo_redo()
	if ur == null:
		_apply_clear(idx)
		return
	# Snapshot BEFORE the wipe, and deep. get_tiles hands back the live Images by reference, and this one
	# dict is replayed on EVERY undo, not just the first — so if the layer were ever left aliasing it, the
	# next bake into the layer would quietly rewrite the undo entry. _restore_tiles copies on the way in
	# for the same reason; the pair keeps the snapshot immutable for the life of the action.
	var before := _copy_tiles(layer.get_tiles())
	# The generation of every loaded region: a region unloaded or reloaded before the undo is not the one
	# this snapshot saw, and restore_layer_tiles leaves it alone.
	var generations: Dictionary = _data().get_region_generations()
	ur.create_action("Clear Pasture3D Layer '%s'" % layer.get_layer_name(), UndoRedo.MERGE_DISABLE, terrain)
	ur.add_do_method(self, "_apply_clear", idx)
	ur.add_undo_method(self, "_restore_tiles", idx, before, generations)
	ur.commit_action() # runs the do


## Clear a Layer brush: both rows emptied and every member cache dropped, with NO re-bake — a re-bake used to
## paint frozen solves and stale stamps straight back, which is why leftover height survived Clear. Undo
## restores both rows' tiles; the caches stay dropped, so the next bake is a fresh one either way.
func clear_layer_brush(p_lb: Pasture3DLayerBrush) -> void:
	var d := _data()
	var stack := _stack()
	if not d or not stack or p_lb == null:
		return
	p_lb.ensure_rows()
	var rows := PackedInt32Array()
	for i in stack.get_layer_count():
		var l := stack.get_layer(i)
		if l != null and Pasture3DLayerBrush.pair_owner_of(l) == p_lb.layer_owner_id():
			rows.append(i)
	var ur := EditorInterface.get_editor_undo_redo()
	if ur == null:
		p_lb.clear_layer_data()
		refresh()
		_mark_unsaved()
		return
	var generations: Dictionary = d.get_region_generations()
	ur.create_action("Clear Pasture3D Layer Brush '%s'" % p_lb.name, UndoRedo.MERGE_DISABLE, terrain)
	ur.add_do_method(self, "_apply_clear_layer_brush", p_lb)
	for r in rows:
		ur.add_undo_method(self, "_restore_tiles", r, _copy_tiles(stack.get_layer(r).get_tiles()), generations)
	ur.commit_action()


func _apply_clear_layer_brush(p_lb: Pasture3DLayerBrush) -> void:
	if not is_instance_valid(p_lb):
		return
	p_lb.clear_layer_data()
	refresh()
	_mark_unsaved()


## The clear itself — one entry point so redo replays exactly what the button did.
func _apply_clear(p_idx: int) -> void:
	var d := _data()
	var stack := _stack()
	if not d or not stack:
		return
	var layer: Pasture3DLayer = stack.get_layer(p_idx)
	if layer == null or layer.is_base_layer():
		return
	# Snapshot the covered regions BEFORE the wipe: recomposite has to run over what the layer USED to
	# cover, and after set_tiles({}) that list is empty (the trap Pasture3DData::layer_remove avoids too).
	var locations := layer.get_region_locations()
	layer.set_tiles({})
	for loc in locations:
		d.composite_region(loc, Rect2i(), false)
	# Full push, not the edited-regions-only one: this is a whole-layer state swap, the same risk class as
	# a bake undo, where a targeted push left distant regions visually stale.
	d.update_maps()
	_rebake_tools_on_layer(layer)
	refresh()
	_mark_unsaved()


## Undo of _apply_clear: put the tiles back and recomposite. Covers the UNION of what the layer holds now
## (a tool layer has re-baked itself since) and what the snapshot restores — recompositing only the
## restored regions would leave a region the clear EMPTIED still showing the post-clear composite.
func _restore_tiles(p_idx: int, p_tiles: Dictionary, p_generations: Dictionary) -> void:
	var d := _data()
	var stack := _stack()
	if not d or not stack:
		return
	if stack.get_layer(p_idx) == null:
		return
	# Per region over the union of both sides, skipping a region whose generation moved on. It copies on
	# the way in too, so the undo entry stays intact for a second undo after a redo.
	for loc in d.restore_layer_tiles(p_idx, p_tiles, p_generations):
		d.composite_region(loc, Rect2i(), false)
	d.update_maps()
	refresh()
	_mark_unsaved()


## Deep copy of the {region_loc -> {tile_coord -> Image}} tile structure. get_tiles/set_tiles share the
## live Images by reference, so each one is copied to keep the snapshot immutable. Mirrors
## Pasture3DTerrainBrush._copy_tiles, which does the same for bake undo.
func _copy_tiles(p_tiles: Dictionary) -> Dictionary:
	var out := {}
	for loc in p_tiles:
		var inner: Dictionary = p_tiles[loc]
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


## Ask the tools still bound to this layer to repaint it. One call is enough: Pasture3DTerrainBrush.refresh()
## goes through _refresh_owner, which repaints every tool sharing the owner_id, so calling it on the first
## one we find covers the rest (and calling it on each would just redo the same layer-wide bake N times).
## No-op for a hand layer (no owner) or a fully orphaned tool layer — which is then correctly left empty.
func _rebake_tools_on_layer(p_layer: Pasture3DLayer) -> void:
	var owner := p_layer.get_owner_id()
	if owner == "" or not owner.begins_with(BRUSH_OWNER_PREFIX):
		return
	var root := EditorInterface.get_edited_scene_root()
	if root == null:
		return
	var brush := _find_tool_on_owner(root, owner)
	if brush:
		brush.refresh()


## A brush skips its auto-refresh while its layer is hidden (Pasture3DTerrainBrush._hidden_pending). Showing
## the layer again owes it the edits made meanwhile: one layer bake covers every tool that skipped.
func _rebake_if_hidden_pending(p_layer: Pasture3DLayer) -> void:
	var owner := p_layer.get_owner_id()
	var root := EditorInterface.get_edited_scene_root()
	if owner == "" or root == null:
		return
	var pending: Array[Pasture3DTerrainBrush] = []
	_collect_hidden_pending(root, owner, pending)
	if pending.is_empty():
		return
	for b in pending:
		b._hidden_pending = false
	pending[0]._schedule_refresh()


func _collect_hidden_pending(p_node: Node, p_owner: String, p_out: Array[Pasture3DTerrainBrush]) -> void:
	var brush := p_node as Pasture3DTerrainBrush
	if brush and brush.terrain == terrain and brush._layer_owner == p_owner and brush._hidden_pending:
		p_out.append(brush)
	for c in p_node.get_children():
		_collect_hidden_pending(c, p_owner, p_out)


func _find_tool_on_owner(p_node: Node, p_owner: String) -> Pasture3DTerrainBrush:
	var brush := p_node as Pasture3DTerrainBrush
	if brush and brush.terrain == terrain and brush._layer_owner == p_owner:
		return brush
	for c in p_node.get_children():
		var found := _find_tool_on_owner(c, p_owner)
		if found:
			return found
	return null


func _on_remove() -> void:
	var d := _data()
	var stack := _stack()
	if not d or not stack:
		return
	var before := _stack_snapshot()
	if _is_layer_brush_row(stack.get_active_layer()):
		if _remove_layer_brush(stack.get_active_layer()):
			return
		# An orphaned pair has no node to delete: take both rows off, highest first so the indices hold.
		var rows := _unit_rows(stack.get_active_layer())
		for k in range(rows.size() - 1, -1, -1):
			d.layer_remove(rows[k])
		refresh()
		_mark_unsaved()
		_commit_stack_action("Remove Pasture3D Layer", before)
		return
	d.layer_remove(stack.get_active_layer())
	refresh()
	_mark_unsaved()
	_commit_stack_action("Remove Pasture3D Layer", before)


func _on_move_up() -> void:
	_move_active(1)


func _on_move_down() -> void:
	_move_active(-1)


func _move_active(p_dir: int) -> void:
	var stack := _stack()
	if not stack:
		return
	# By display unit, so a Layer brush pair steps past its neighbour whole and a row steps past a pair whole.
	_move_steps_undoable(Pasture3DLayerBrush.unit_move_steps(stack, stack.get_active_layer(), p_dir))


## Drag-and-drop reordering (forwarded from each row)


func _get_row_drag(_pos: Vector2, p_idx: int) -> Variant:
	if p_idx == 0:
		return null # Base never moves.
	var preview := Label.new()
	var stack := _stack()
	var layer: Pasture3DLayer = stack.get_layer(p_idx) if stack else null
	preview.text = layer.get_layer_name() if layer else "Layer"
	set_drag_preview(preview)
	return { "p3d_layer": p_idx }


func _can_drop_row(_pos: Vector2, p_data: Variant, p_idx: int) -> bool:
	return typeof(p_data) == TYPE_DICTIONARY and p_data.has("p3d_layer") and p_idx != 0


func _drop_row(_pos: Vector2, p_data: Variant, p_idx: int) -> void:
	var stack := _stack()
	if not stack:
		return
	var from: int = int(p_data["p3d_layer"])
	var to: int = p_idx
	if from == to or from == 0 or to == 0:
		return
	_move_steps_undoable(Pasture3DLayerBrush.unit_drop_steps(stack, from, to))


## Reorder as one undoable action so Ctrl+Z restores the previous order. A unit move is several
## `layer_move` steps; undo replays their inverses in REVERSE order (see Pasture3DLayerBrush.apply_steps).
## Routed to the terrain's scene-local history via the custom context.
func _move_steps_undoable(p_steps: Array) -> void:
	if p_steps.is_empty():
		return
	var ur := EditorInterface.get_editor_undo_redo()
	if ur == null:
		_apply_move(p_steps, false)
		return
	ur.create_action("Reorder Pasture3D Layer", UndoRedo.MERGE_DISABLE, terrain)
	ur.add_do_method(self, "_apply_move", p_steps, false)
	ur.add_undo_method(self, "_apply_move", p_steps, true)
	ur.commit_action()


## Apply a reorder and rebuild the list, keeping the same layer active. One entry point for do and undo.
func _apply_move(p_steps: Array, p_inverse: bool) -> void:
	var d := _data()
	var stack := _stack()
	if not d or not stack:
		return
	var active_layer: Pasture3DLayer = stack.get_layer(stack.get_active_layer())
	Pasture3DLayerBrush.apply_steps(d, p_steps, p_inverse)
	var idx: int = stack.get_layers().find(active_layer)
	if idx >= 0:
		stack.set_active_layer(idx)
	refresh()
	_mark_unsaved()


func _mark_unsaved() -> void:
	EditorInterface.mark_scene_as_unsaved()

# Pasture3D — Godot 4.8 Migration

**Branch:** `godot-4.8-migration`
**Date:** 2026-12-19
**Reviewed against:** [Upgrading from Godot 4.7 to Godot 4.8](https://docs.godotengine.org/en/stable/tutorials/migrating/upgrading_to_godot_4.8.html)
plus the godot-cpp changes between the old pin (`f8a4e78`) and the 4.8-stable sync (`7d69bf2`).

> **STATUS: EXECUTED.** Builds clean (0 errors, 0 warnings) for `target=editor` and
> `target=template_release` on Linux against godot-cpp `7d69bf2`. The editor build loads in the official
> `Godot_v4.8-stable_linux.x86_64` editor (headless) with no GDExtension errors, and the Demo,
> CodeGeneratedDemo and SplitScreenTest scenes run headless. Windows build and an in-editor visual
> pass still need to be done on the dev box (see §5).

---

## 0. Summary

Unlike 4.7, this one **did need source changes**. Three things broke:

1. **Godot 4.8 rejects GDExtension members that shadow a superclass member**
   ([GH-122751](https://github.com/godotengine/godot/pull/122751)). In 4.7 this half-worked by accident.
   In 4.8 the registration fails with `Object 'X' already has member 'Y'` and the method is dropped.
   Four clashes were found (one by static audit, three by loading in the 4.8 editor).
2. **`EditorInterface.get_editor_main_screen()` is deprecated** and returns an empty, hidden legacy
   container now that main screens are docks ([GH-113051](https://github.com/godotengine/godot/pull/113051)).
   The brush decal and the live-info panel both used it.
3. **godot-cpp's 4.8 sync removed old core helpers** (mirroring the engine): `Math_PI`/`Math_TAU`/
   `Math_SQRT2` macros, global `is_power_of_2`/`closest_power_of_2`, implicit `Vector2i → String`, and
   `memnew` of a RefCounted now returns `Ref<T>`. `ABS()` is deprecated.

## 1. Toolchain

| Item | From | To |
|---|---|---|
| `godot-cpp` submodule | `f8a4e78` (10.0.0-rc1, 4.7-rc3 API) | `7d69bf2` (master, 4.8-stable sync) |
| API file | `custom_api_file=engine_api/extension_api-4.7.0-stable.json` | bundled `extension_api-4-8.json` (byte-identical to the 4.8-stable dump; checked with `cmp`) |
| `SConstruct` | none | exports `api_version=4.8` by default (godot-cpp now errors without one; it used to fall back to **4.6**, so CI builds had been targeting the 4.6 API) |
| `pasture.gdextension` | `compatibility_minimum = 4.7` | `4.8` |
| `project.godot` | `config/features "4.7"` | `"4.8"` |
| `Pasture3D.csproj` | `Godot.NET.Sdk/4.7.0`, `net8.0` | `Godot.NET.Sdk/4.8.0`, `net10.0` (4.8 requires .NET 10 / VS 2026) |

## 2. Member-shadowing fixes (GH-122751)

| Class | Clash | Fix |
|---|---|---|
| `Pasture3DRegion` | `duplicate(deep)` vs `Resource.duplicate` | Renamed to `duplicate_region(deep)` (C++ and binding). The custom copy is kept because it carries the `PROPERTY_USAGE_NONE` flags undo/redo needs. Three C++ callers updated. |
| `Pasture3DMeshAsset`, `Pasture3DTextureAsset` | `set_name`/`get_name` vs `Resource.set_name/get_name` | Renamed to `set_asset_name`/`get_asset_name`, same as upstream Terrain3D. The `name` **property is unchanged**, so saved assets load as before. C++ callers found with a temporary `= delete` guard (2); GDScript callers (6) updated. |
| `Pasture3DLayer` | method `is_base()` and property `is_base` registered on the same class | Getter bound as `is_base_layer()`. Property stays `is_base`, so layers saved before 4.8 keep their base flag. `layers_dock.gd` (3 calls) updated. |

**Script API change:** any of *your own* scripts calling `region.duplicate()`, `asset.get_name()`,
`asset.set_name()` or `layer.is_base()` must use the new names. The old calls still parse but now hit
the `Resource` method (or fail for `is_base()`), so they won't error loudly.

## 3. Editor main screen (GH-113051)

`ui.gd` now finds the 3D editor by walking up from `EditorInterface.get_editor_viewport_3d(0)`:

- `update_decal()` measures the `Node3DEditor` control instead of the main screen (before, the hidden
  container made the "mouse in viewport" check fail, so the **brush decal would never show**).
- `setup_live_info_panel()` finds `Node3DEditorViewportContainer` by class instead of searching the
  main screen by name (before, it failed and the **live info readout was missing**).

Works on 4.7 too.

## 4. Checked, not affected

- `Image.compress_from_channels` (`astc_format` → `profile`): the C++ call passes 2 args; the new 3rd has a default.
- `Image.generate_mipmaps`, `RenderingDevice.texture_create_shared_from_slice`: appended optional params only.
- `Node3D._enter_world/_exit_world`, `ScriptEditor`, `DisplayServer` orientation/safe area,
  `ClassDB.can_instantiate`, `MovieWriter`, `AudioEffectInstance`, Skeleton/BlendSpace/OpenXR: not used.
- GDScript "can't inherit own inner class": no occurrences (the one `extends` between inner classes is between siblings).
- `access_resolved_depth` depth-resolve change: no CompositorEffects in the plugin.
- Built-in Alt+Enter fullscreen: coexists with the demo's F11 handler.
- New-project defaults (Balloon focus, ignore joypads when unfocused, multi-bounce AO): only for newly
  created projects, so this project is unchanged. Worth knowing for split-screen: joypad-on-unfocused stays as it was.

Also fixed while here (pre-existing, surfaced by the 4.8 load): `double_slider.gd` read
`interface/editor/display_scale`, which was renamed to `interface/editor/appearance/display_scale`.

## 5. Still to verify on the Windows dev box

- [ ] `git submodule update --init` then `python -m SCons platform=windows target=editor -j8` and
      `target=template_release` (do a clean build: delete `src/*.obj` / `scons --clean`).
- [ ] Open the project in the Godot 4.8 editor. Expect a one-time re-import (4.8 adds
      `compress/high_quality_mode` and two `mipmaps/*` keys to every texture `.import`); commit those.
- [ ] Select a Pasture3D node: brush decal follows the mouse, live info panel appears in the 3D viewport.
- [ ] Region undo/redo (add/remove region, then undo), asset dock names, layers dock base-layer lock.
- [ ] Run the five demo scenes, including `SplitScreenTest`.

Known noise, not from 4.8: three `bench/*.tscn` files start with a UTF-8 BOM and fail to parse;
`RuntimeNavigationBaker` touches a freed node if the scene quits mid-bake; `.NET` build was not tested here.

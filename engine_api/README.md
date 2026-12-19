# Engine API reference for building Pasture3D

## Godot 4.8 (current)

The plugin targets **Godot 4.8.0-stable**. The `godot-cpp` submodule is pinned to
`7d69bf2` (master, "Sync with upstream commit 6b1d992 (4.8-stable)"), whose bundled
`gdextension/extension_api-4-8.json` is byte-identical to `--dump-extension-api` from the
official `Godot_v4.8-stable` binary (checked with `cmp` during the 4.8 migration). So no
`custom_api_file` override is needed any more.

`SConstruct` passes `api_version=4.8` to godot-cpp by default. godot-cpp now *requires* an API
version (it used to fall back silently to 4.6), so this default is what keeps plain
`scons ...` invocations, including CI, building against the right API.

```sh
# Editor / debug (loads in the Godot 4.8 editor)
python -m SCons platform=windows target=editor -j8

# Export / release template
python -m SCons platform=windows target=template_release -j8
```

`scons` is not on PATH on the Windows dev box; invoke it as `python -m SCons`.

To build against a different API, pass `api_version=4.x` (one of godot-cpp's bundled files)
or `custom_api_file=<path>` (takes precedence).

## Godot 4.7 (historical)

`extension_api-4.7.0-stable.json` is the API dumped from Godot 4.7.0-stable. It was needed
because, at the 4.7 migration, godot-cpp only bundled a 4.7-rc3 API whose method hashes
differed from stable. It is kept only for reference; the 4.8 build doesn't use it.

## Regenerating a dump

```sh
"<path>/Godot_v4.8-stable_win64_console.exe" --headless \
  --dump-extension-api --dump-gdextension-interface
```

`--dump-extension-api` writes `extension_api.json` to the current directory.

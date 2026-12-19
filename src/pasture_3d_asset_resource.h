// Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.

#ifndef PASTURE3D_ASSET_RESOURCE_CLASS_H
#define PASTURE3D_ASSET_RESOURCE_CLASS_H

#include <godot_cpp/classes/resource.hpp>
#include <godot_cpp/classes/texture2d.hpp>

#include "constants.h"

class Pasture3DAssets;

// Parent class of Pasture3DMeshAsset and Pasture3DTextureAsset
class Pasture3DAssetResource : public Resource {
	friend class Pasture3DAssets;

public:
	Pasture3DAssetResource() {}
	~Pasture3DAssetResource() {}

	virtual void initialize() = 0;
	virtual void clear() = 0;
	// Named *_asset_name, not set_name/get_name: Godot 4.8 refuses to let a GDExtension class register a
	// method that shadows a superclass member (godotengine/godot#122751), and Resource has both.
	// The scripted "name" property is unchanged. Matches upstream Terrain3D.
	virtual void set_asset_name(const String &p_name) = 0;
	virtual String get_asset_name() const = 0;
	virtual void set_id(const int p_id) = 0;
	virtual int get_id() const = 0;

	virtual void set_highlighted(const bool p_highlighted) = 0;
	virtual bool is_highlighted() const = 0;
	virtual Color get_highlight_color() const = 0;
	virtual Ref<Texture2D> get_thumbnail() const = 0;

protected:
	String _name;
	int _id = 0;
	bool _highlighted = false;
	Ref<Texture2D> _thumbnail;
};

#endif // PASTURE3D_ASSET_RESOURCE_CLASS_H
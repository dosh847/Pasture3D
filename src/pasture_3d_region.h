// Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.

#ifndef PASTURE3D_REGION_CLASS_H
#define PASTURE3D_REGION_CLASS_H

#include <godot_cpp/classes/image.hpp>

#include "constants.h"
#include "pasture_3d_util.h"

class Pasture3DRegion : public Resource {
	GDCLASS(Pasture3DRegion, Resource);
	CLASS_NAME();

public: // Constants
	enum MapType {
		TYPE_HEIGHT,
		TYPE_CONTROL,
		TYPE_COLOR,
		TYPE_MAX,
	};

	static inline const Image::Format FORMAT[] = {
		Image::FORMAT_RF, // TYPE_HEIGHT
		Image::FORMAT_RF, // TYPE_CONTROL
		Image::FORMAT_RGBA8, // TYPE_COLOR
		Image::Format(TYPE_MAX), // Proper size of array instead of FORMAT_MAX
	};

	static inline const char *TYPESTR[] = {
		"TYPE_HEIGHT",
		"TYPE_CONTROL",
		"TYPE_COLOR",
		"TYPE_MAX",
	};

	static inline const Color COLOR[] = {
		COLOR_BLACK, // TYPE_HEIGHT
		COLOR_CONTROL, // TYPE_CONTROL
		COLOR_ROUGHNESS, // TYPE_COLOR
		COLOR_NAN, // TYPE_MAX, unused just in case someone indexes the array
	};

private:
	// Saved data
	real_t _version = 0.8f; // Set to first version to ensure we always upgrades this
	int _region_size = 0; // The region's world footprint in vertices, whatever its resolution
	// The type (PASTURE3D_REGION_STREAMING_AND_TYPES_SPEC.md §C). texel_ratio is a cached copy of the type's,
	// so the file describes its own maps: they are region_size / texel_ratio texels wide. "" is Standard.
	int _texel_ratio = 1;
	String _type_path;
	bool _locked = false; // Refuses hand strokes and type changes
	Vector2 _height_range = V2_ZERO;
	// Maps
	Ref<Image> _height_map;
	Ref<Image> _control_map;
	Ref<Image> _color_map;
	// Instancer
	Dictionary _instances; // Meshes{int} -> Cells{v2i} -> [ Transform3D, Color, Modified ]
	real_t _vertex_spacing = 1.f; // Spacing that instancer transforms are currently scaled by.

	// Working data not saved to disk
	bool _deleted = false; // Marked for deletion on save
	bool _edited = false; // Marked for undo/redo storage
	bool _modified = false; // Marked for saving
	Vector2i _location = V2I_MAX;

public:
	Pasture3DRegion() {}
	~Pasture3DRegion() {}

	void clear();
	void set_version(const real_t p_version);
	real_t get_version() const { return _version; }
	void set_region_size(const int p_region_size);
	int get_region_size() const { return _region_size; }
	void set_texel_ratio(const int p_ratio);
	int get_texel_ratio() const { return _texel_ratio; }
	bool is_coarse() const { return _texel_ratio > 1; }
	// Texels per side of this region's maps.
	int get_map_size() const { return _texel_ratio > 0 ? _region_size / _texel_ratio : 0; }
	void set_type_path(const String &p_path);
	String get_type_path() const { return _type_path; }
	void set_locked(const bool p_locked);
	bool is_locked() const { return _locked; }
	// THE world -> map texel conversion for this region (spec §E): the texel whose lattice point is at or
	// before the position, clamped to the map. Coarse texel i sits on fine vertex i * texel_ratio.
	Vector2i world_to_pixel(const Vector3 &p_global_position, const real_t p_vertex_spacing) const;

	// Maps
	void set_map(const MapType p_map_type, const Ref<Image> &p_image);
	Ref<Image> get_map(const MapType p_map_type) const;
	Image *get_map_ptr(const MapType p_map_type) const;
	void set_maps(const TypedArray<Image> &p_maps);
	TypedArray<Image> get_maps() const;
	void set_height_map(const Ref<Image> &p_map);
	Ref<Image> get_height_map() const { return _height_map; }
	void set_control_map(const Ref<Image> &p_map);
	Ref<Image> get_control_map() const { return _control_map; }
	void set_color_map(const Ref<Image> &p_map);
	Ref<Image> get_color_map() const { return _color_map; }
	void sanitize_maps();
	Ref<Image> sanitize_map(const MapType p_map_type, const Ref<Image> &p_map) const;
	bool validate_map_size(const Ref<Image> &p_map) const;

	void set_height_range(const Vector2 &p_range);
	Vector2 get_height_range() const { return _height_range; }
	void update_height(const real_t p_height);
	void update_heights(const Vector2 &p_low_high);
	void calc_height_range();

	// Instancer
	void set_instances(const Dictionary &p_instances);
	Dictionary get_instances() const { return _instances; }
	void set_vertex_spacing(const real_t p_vertex_spacing) { _vertex_spacing = CLAMP(p_vertex_spacing, 0.25f, 100.f); }
	real_t get_vertex_spacing() const { return _vertex_spacing; }

	// Working Data
	void set_deleted(const bool p_deleted) { _deleted = p_deleted; }
	bool is_deleted() const { return _deleted; }
	void set_edited(const bool p_edited) { _edited = p_edited; }
	bool is_edited() const { return _edited; }
	void set_modified(const bool p_modified) { _modified = p_modified; }
	bool is_modified() const { return _modified; }
	void set_location(const Vector2i &p_location);
	Vector2i get_location() const { return _location; }

	// File I/O
	Error save(const String &p_path = "", const bool p_16_bit = false);

	// Utility
	void set_data(const Dictionary &p_data);
	Dictionary get_data() const;
	Ref<Pasture3DRegion> duplicate_region(const bool p_deep = false);
	void dump(const bool verbose = false) const;

protected:
	static void _bind_methods();
};

using MapType = Pasture3DRegion::MapType;
VARIANT_ENUM_CAST(Pasture3DRegion::MapType);
constexpr Pasture3DRegion::MapType TYPE_HEIGHT = Pasture3DRegion::MapType::TYPE_HEIGHT;
constexpr Pasture3DRegion::MapType TYPE_CONTROL = Pasture3DRegion::MapType::TYPE_CONTROL;
constexpr Pasture3DRegion::MapType TYPE_COLOR = Pasture3DRegion::MapType::TYPE_COLOR;
constexpr Pasture3DRegion::MapType TYPE_MAX = Pasture3DRegion::MapType::TYPE_MAX;
constexpr inline const Image::Format *FORMAT = Pasture3DRegion::FORMAT;
constexpr inline const char **TYPESTR = Pasture3DRegion::TYPESTR;
constexpr inline const Color *COLOR = Pasture3DRegion::COLOR;

// Inline functions

inline void Pasture3DRegion::update_height(const real_t p_height) {
	if (p_height < _height_range.x) {
		_height_range.x = p_height;
		_modified = true;
	} else if (p_height > _height_range.y) {
		_height_range.y = p_height;
		_modified = true;
	}
}

inline void Pasture3DRegion::update_heights(const Vector2 &p_low_high) {
	if (p_low_high.x < _height_range.x) {
		_height_range.x = p_low_high.x;
		_modified = true;
	}
	if (p_low_high.y > _height_range.y) {
		_height_range.y = p_low_high.y;
		_modified = true;
	}
}

#endif // PASTURE3D_REGION_CLASS_H

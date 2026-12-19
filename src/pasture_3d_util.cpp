// Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.

#include <algorithm>

#include "pasture_3d_coast_profile.h"
#include "pasture_3d_path_range.h"
#include "pasture_3d_range_splines.h"
#include "pasture_3d_wave_exposure.h"
#include "pasture_3d_islet_scatter.h"
#include "pasture_3d_shore_character.h"
#include "pasture_3d_coastal_erosion.h"

#include <godot_cpp/classes/dir_access.hpp>
#include <godot_cpp/classes/engine.hpp>
#include <godot_cpp/classes/file_access.hpp>
#include <godot_cpp/classes/geometry2d.hpp>
#include <godot_cpp/classes/time.hpp>

#include "logger.h"
#include "pasture_3d_curvature.h"
#include "pasture_3d_leveler.h"
#include "pasture_3d_path_carve.h"
#include "pasture_3d_path_ops.h"
#include "pasture_3d_path_query.h"
#include "pasture_3d_road_grade.h"
#include "pasture_3d_depression_filling.h"
#include "pasture_3d_crater.h"
#include "pasture_3d_dla.h"
#include "pasture_3d_dunes.h"
#include "pasture_3d_erosion.h"
#include "pasture_3d_erosion_hydraulic.h"
#include "pasture_3d_erosion_thermal.h"
#include "pasture_3d_fractal.h"
#include "pasture_3d_furrows.h"
#include "pasture_3d_geo_primitives.h"
#include "pasture_3d_geological_primitive.h"
#include "pasture_3d_graph_gpu.h"
#include "pasture_3d_graph_ops.h"
#include "pasture_3d_hydraulic_particle.h"
#include "pasture_3d_hydraulic_saleve.h"
#include "pasture_3d_hydraulic_stream_log.h"
#include "pasture_3d_lake_flooding.h"
#include "pasture_3d_distance_metric.h"
#include "pasture_3d_math_ops.h"
#include "pasture_3d_measure.h"
#include "pasture_3d_noise_jordan.h"
#include "pasture_3d_noise_swiss.h"
#include "pasture_3d_ramp_eval.h"
#include "pasture_3d_scree.h"
#include "pasture_3d_spectral_equalizer.h"
#include "pasture_3d_strata.h"
#include "pasture_3d_stream_extraction.h"
#include "pasture_3d_thread_pool.h"
#include "pasture_3d_distance_transform.h"
#include "pasture_3d_morphology.h"
#include "pasture_3d_gavoronoise.h"
#include "pasture_3d_mudslide.h"
#include "pasture_3d_water_nodes.h"
#include "pasture_3d_mask_feather.h"
#include "pasture_3d_terrain_metrics.h"
#include "pasture_3d_warp_downslope.h"
#include "pasture_3d_displace.h"
#include "pasture_3d_recast_canyon.h"
#include "pasture_3d_transform.h"
#include "pasture_3d_util.h"
#include "pasture_3d_warp.h"

///////////////////////////
// Private Functions
///////////////////////////

/**
 * One lattice vertex of the pool grid, emitted at most once.
 *
 * `p_map` is a flat int32 array over the grid with -1 for "not emitted yet". The GDScript original
 * used a Dictionary keyed on the same flattened index, which is a Variant hash and compare per
 * corner -- four per interior cell, so hundreds of thousands per lake. This is the single change
 * that accounts for most of the speedup.
 */
static int32_t _pool_grid_vert(int32_t *p_map, PackedVector3Array &r_verts, PackedVector2Array &r_uvs,
		const int p_ix, const int p_iz, const double p_min_x, const double p_min_y,
		const double p_spacing, const int p_grid_w) {
	const int key = p_iz * p_grid_w + p_ix;
	if (p_map[key] >= 0) {
		return p_map[key];
	}
	// Narrowed to Vector3/Vector2 at the same point GDScript narrows, so the two agree exactly.
	const double x = p_min_x + (double)p_ix * p_spacing;
	const double z = p_min_y + (double)p_iz * p_spacing;
	const int32_t idx = (int32_t)r_verts.size();
	r_verts.push_back(Vector3((real_t)x, 0.f, (real_t)z));
	r_uvs.push_back(Vector2((real_t)x, (real_t)z));
	p_map[key] = idx;
	return idx;
}

/**
 * The inside mask of a closed loop over a grid, by scanline: 1 where a lattice POINT is inside.
 *
 * Shared by build_pool_mesh (which needs it to walk cells) and build_inside_mask (which hands it to
 * Pasture3DPool so containment queries can be an array lookup instead of a polygon walk). One
 * implementation, so the water a body claims to contain is exactly the water it draws.
 *
 * Not a point-in-polygon test per grid point: that is O(points x edges), tens of millions of
 * operations at lake scale. This is O(rows x edges + points).
 */
static void _pool_inside_mask(const PackedVector2Array &p_poly, const double p_min_x,
		const double p_min_y, const double p_spacing, const int p_gw, const int p_gh,
		uint8_t *r_mask) {
	const int n = p_poly.size();
	const Vector2 *poly = p_poly.ptr();
	memset(r_mask, 0, (size_t)(p_gw * p_gh));

	Vector<float> xs;
	xs.resize(n); // an edge can cross a scanline at most once, so this is the ceiling
	float *xsw = xs.ptrw();
	for (int iz = 0; iz < p_gh; iz++) {
		const double z = p_min_y + (double)iz * p_spacing;
		int count = 0;
		for (int i = 0; i < n; i++) {
			const Vector2 &a = poly[i];
			const Vector2 &b = poly[(i + 1) % n];
			// Half-open crossing test: a vertex exactly on the scanline counts once, so spans never
			// pair up wrongly at a horizontal tangent.
			if (((double)a.y <= z) != ((double)b.y <= z)) {
				xsw[count++] = (float)((double)a.x +
						(z - (double)a.y) / ((double)b.y - (double)a.y) * ((double)b.x - (double)a.x));
			}
		}
		if (count == 0) {
			continue;
		}
		std::sort(xsw, xsw + count);
		const int row = iz * p_gw;
		for (int k = 0; k + 1 < count; k += 2) {
			int i0 = (int)Math::ceil(((double)xsw[k] - p_min_x) / p_spacing);
			int i1 = (int)Math::floor(((double)xsw[k + 1] - p_min_x) / p_spacing);
			i0 = MAX(i0, 0);
			i1 = MIN(i1, p_gw - 1);
			for (int ix = i0; ix <= i1; ix++) {
				r_mask[row + ix] = 1;
			}
		}
	}
}

///////////////////////////
// Public Functions
///////////////////////////

void Pasture3DUtil::print_arr(const String &p_name, const Array &p_arr, const int p_level) {
	LOG(p_level, "Array[", p_arr.size(), "]: ", p_name);
	for (int i = 0; i < p_arr.size(); i++) {
		Variant var = p_arr[i];
		switch (var.get_type()) {
			case Variant::ARRAY: {
				print_arr(p_name + String::num_int64(i), var, p_level);
				break;
			}
			case Variant::DICTIONARY: {
				print_dict(p_name + String::num_int64(i), var, p_level);
				break;
			}
			case Variant::OBJECT: {
				Object *obj = cast_to<Object>(var);
				String str = "Object#" + String::num_uint64(obj->get_instance_id()) + ", " + ptr_to_str(obj);
				LOG(p_level, i, ": ", str);
				break;
			}
			default: {
				LOG(p_level, i, ": ", p_arr[i]);
				break;
			}
		}
	}
}

void Pasture3DUtil::print_dict(const String &p_name, const Dictionary &p_dict, const int p_level) {
	LOG(p_level, "Dictionary: ", p_name);
	Array keys = p_dict.keys();
	for (const StringName &key : keys) {
		Variant var = p_dict[key];
		switch (var.get_type()) {
			case Variant::ARRAY: {
				print_arr(String(key), var, p_level);
				break;
			}
			case Variant::DICTIONARY: {
				print_dict(String(key), var, p_level);
				break;
			}
			case Variant::OBJECT: {
				Object *obj = cast_to<Object>(var);
				String str = "Object#" + String::num_uint64(obj->get_instance_id()) + ", " + ptr_to_str(obj);
				LOG(p_level, "\"", key, "\": ", str);
				break;
			}
			default: {
				LOG(p_level, "\"", key, "\": Value: ", var);
				break;
			}
		}
	}
}

void Pasture3DUtil::dump_gentex(const GeneratedTexture &p_gen, const String &p_name) {
	LOG(MESG, "Generated ", p_name, " RID: ", p_gen.get_rid(), ", dirty: ", p_gen.is_dirty(),
			", image: ", ptr_to_str(*p_gen.get_image()));
}

void Pasture3DUtil::dump_maps(const TypedArray<Image> &p_maps, const String &p_name) {
	LOG(MESG, "Dumping ", p_name, " array. Size: ", p_maps.size());
	for (const Ref<Image> &img : p_maps) {
		LOG(MESG, "Map size: ", img->get_size(), ", format: ", img->get_format(),
				", ", ptr_to_str(*img));
	}
}

// Expects a filename in a String like: "pasture3d-01_02.res" which returns (-1, 2)
// Also accepts the legacy "terrain3d" prefix so pre-rebrand region files still parse.
Vector2i Pasture3DUtil::filename_to_location(const String &p_filename) {
	String location_string = p_filename.trim_prefix("pasture3d").trim_prefix("terrain3d").trim_suffix(".res");
	return string_to_location(location_string);
}

// Expects a string formatted as: "±##±##" which returns (##,##)
Vector2i Pasture3DUtil::string_to_location(const String &p_string) {
	String x_str = p_string.left(3).replace("_", "");
	String y_str = p_string.right(3).replace("_", "");
	if (!x_str.is_valid_int() || !y_str.is_valid_int()) {
		LOG(ERROR, "Malformed string '", p_string, "'. Result: ", x_str, ", ", y_str);
		return V2I_MAX;
	}
	return Vector2i(x_str.to_int(), y_str.to_int());
}

// Expects a v2i(-1,2) and returns pasture3d-01_02.res
String Pasture3DUtil::location_to_filename(const Vector2i &p_region_loc) {
	return "pasture3d" + location_to_string(p_region_loc) + ".res";
}

// Expects a v2i(-1,2) and returns pasture3d_layers-01_02.res (the per-region layer pixel slice)
String Pasture3DUtil::location_to_layer_filename(const Vector2i &p_region_loc) {
	return String(LAYER_FILE_PREFIX) + location_to_string(p_region_loc) + ".res";
}

// Expects a v2i(-1,2) and returns -01_02
String Pasture3DUtil::location_to_string(const Vector2i &p_region_loc) {
	const String POS_REGION_FORMAT = "_%02d";
	const String NEG_REGION_FORMAT = "%03d";
	String x_str, y_str;
	x_str = vformat((p_region_loc.x >= 0) ? POS_REGION_FORMAT : NEG_REGION_FORMAT, p_region_loc.x);
	y_str = vformat((p_region_loc.y >= 0) ? POS_REGION_FORMAT : NEG_REGION_FORMAT, p_region_loc.y);
	return x_str + y_str;
}

PackedStringArray Pasture3DUtil::get_files(const String &p_dir, const String &p_glob) {
	PackedStringArray files;
	Ref<DirAccess> da = DirAccess::open(p_dir);
	if (da.is_null()) {
		LOG(ERROR, "Cannot open directory: ", p_dir);
		return files;
	}
	PackedStringArray dir_files = da->get_files();
	for (const String &file_name : dir_files) {
		String fname = file_name.trim_suffix(".remap");
		if (!fname.matchn(p_glob)) {
			continue;
		}
		LOG(DEBUG, "Found file: ", p_dir + String("/") + fname);
		files.push_back(fname);
	}
	return files;
}

Ref<Image> Pasture3DUtil::black_to_alpha(const Ref<Image> &p_image) {
	if (p_image.is_null()) {
		return Ref<Image>();
	}
	Ref<Image> img = Image::create_empty(p_image->get_width(), p_image->get_height(), false, Image::FORMAT_RGBAF);
	for (int y = 0; y < img->get_height(); y++) {
		for (int x = 0; x < img->get_width(); x++) {
			Color pixel = p_image->get_pixel(x, y);
			pixel.a = pixel.get_luminance();
			img->set_pixel(x, y, pixel);
		}
	}
	if (p_image->has_mipmaps()) {
		img->generate_mipmaps();
	}
	return img;
}

/**
 * Returns the minimum and maximum values for a heightmap (red channel only)
 */
Vector2 Pasture3DUtil::get_min_max(const Ref<Image> &p_image) {
	if (p_image.is_null()) {
		LOG(ERROR, "Provided image is not valid. Nothing to analyze");
		return V2(INFINITY);
	} else if (p_image->is_empty()) {
		LOG(ERROR, "Provided image is empty. Nothing to analyze");
		return V2(INFINITY);
	}

	Vector2 min_max = Vector2(FLT_MAX, -FLT_MAX);

	for (int y = 0; y < p_image->get_height(); y++) {
		for (int x = 0; x < p_image->get_width(); x++) {
			Color col = p_image->get_pixel(x, y);
			if (col.r < min_max.x) {
				min_max.x = col.r;
			}
			if (col.r > min_max.y) {
				min_max.y = col.r;
			}
		}
	}

	LOG(INFO, "Calculating minimum and maximum values of the image: ", min_max);
	return min_max;
}

/**
 * Returns a Image of a float heightmap normalized to RGB8 greyscale and scaled
 * Minimum of 8x8
 */
Ref<Image> Pasture3DUtil::get_thumbnail(const Ref<Image> &p_image, const Vector2i &p_size) {
	if (p_image.is_null()) {
		LOG(ERROR, "Provided image is not valid. Nothing to process");
		return Ref<Image>();
	} else if (p_image->is_empty()) {
		LOG(ERROR, "Provided image is empty. Nothing to process");
		return Ref<Image>();
	}
	Vector2i size = Vector2i(CLAMP(p_size.x, 8, 16384), CLAMP(p_size.y, 8, 16384));

	LOG(INFO, "Drawing a thumbnail sized: ", size);
	// Create a temporary work image scaled to desired width
	Ref<Image> img;
	img.instantiate();
	img->copy_from(p_image);
	img->resize(size.x, size.y, Image::INTERPOLATE_LANCZOS);

	// Get minimum and maximum height values on the scaled image
	Vector2 minmax = get_min_max(img);
	real_t hmin = minmax.x;
	real_t hmax = minmax.y;
	// Define maximum range
	hmin = std::abs(hmin);
	hmax = std::abs(hmax) + hmin;
	// Avoid divide by zero
	hmax = (hmax == 0) ? 0.001f : hmax;

	// Create a new image w / normalized values
	Ref<Image> thumb = Image::create_empty(size.x, size.y, false, Image::FORMAT_RGB8);
	for (int y = 0; y < thumb->get_height(); y++) {
		for (int x = 0; x < thumb->get_width(); x++) {
			Color col = img->get_pixel(x, y);
			col.r = (col.r + hmin) / hmax;
			col.g = col.r;
			col.b = col.r;
			thumb->set_pixel(x, y, col);
		}
	}
	return thumb;
}

/* Get an Image filled with specified color and format
 * If p_color.a < 0, fill with checkered pattern multiplied by p_color.rgb
 *
 * Behavior changes if a compressed format is requested:
 * If the editor is running and format is DXT1/5, BPTC_RGBA, it returns a filled image.
 * Otherwise, it returns a blank image in that format.
 *
 * The reason is the Image compression library is available only in the editor. And it is
 * unreliable, offering little control over the output format, choosing automatically and
 * often wrong. We have selected a few compressed formats it gets right.
 */
Ref<Image> Pasture3DUtil::get_filled_image(const Vector2i &p_size, const Color &p_color,
		const bool p_create_mipmaps, const Image::Format p_format) {
	Image::Format format = p_format;
	if (format < 0 || format >= Image::FORMAT_MAX) {
		format = Image::FORMAT_DXT5;
	}

	Image::CompressMode compression_format = Image::COMPRESS_MAX;
	Image::UsedChannels channels = Image::USED_CHANNELS_RGBA;
	bool compress = false;
	bool fill_image = true;

	if (format >= Image::Format::FORMAT_DXT1) {
		switch (format) {
			case Image::FORMAT_DXT1:
				format = Image::FORMAT_RGB8;
				channels = Image::USED_CHANNELS_RGB;
				compression_format = Image::COMPRESS_S3TC;
				compress = true;
				break;
			case Image::FORMAT_DXT5:
				format = Image::FORMAT_RGBA8;
				channels = Image::USED_CHANNELS_RGBA;
				compression_format = Image::COMPRESS_S3TC;
				compress = true;
				break;
			case Image::FORMAT_BPTC_RGBA:
				format = Image::FORMAT_RGBA8;
				channels = Image::USED_CHANNELS_RGBA;
				compression_format = Image::COMPRESS_BPTC;
				compress = true;
				break;
			default:
				compress = false;
				fill_image = false;
				break;
		}
	}

	Ref<Image> img = Image::create_empty(p_size.x, p_size.y, p_create_mipmaps, format);

	Color color = p_color;
	if (fill_image) {
		if (color.a < 0.0f) {
			color.a = 1.0f;
			Color col_a = Color(0.8f, 0.8f, 0.8f, 1.0) * color;
			Color col_b = Color(0.5f, 0.5f, 0.5f, 1.0) * color;
			img->fill_rect(Rect2i(V2I_ZERO, p_size / 2), col_a);
			img->fill_rect(Rect2i(p_size / 2, p_size / 2), col_a);
			img->fill_rect(Rect2i(Vector2(p_size.x, 0) / 2, p_size / 2), col_b);
			img->fill_rect(Rect2i(Vector2(0, p_size.y) / 2, p_size / 2), col_b);
		} else {
			img->fill(color);
		}
		if (p_create_mipmaps) {
			img->generate_mipmaps();
		}
	}
	if (compress && IS_EDITOR) {
		img->compress_from_channels(compression_format, channels);
	}
	return img;
}

/**
 * Loads a file from disk and returns an Image
 * Parameters:
 *	p_filename - file on disk to load. EXR, R16/RAW, PNG, or a ResourceLoader format (jpg, res, tres, etc)
 *	p_cache_mode - Send this flag to the resource loader to force caching or not
 *	p_height_range - R16 format: x=Min & y=Max value ranges. Required for R16 import
 *	p_size - R16 format: Image dimensions. Default (0,0) auto detects f/ square images. Required f/ non-square R16
 */
Ref<Image> Pasture3DUtil::load_image(const String &p_file_name, const int p_cache_mode, const Vector2 &p_r16_height_range, const Vector2i &p_r16_size) {
	if (p_file_name.is_empty()) {
		LOG(ERROR, "No file specified. Nothing imported");
		return Ref<Image>();
	}
	if (!FileAccess::file_exists(p_file_name)) {
		LOG(ERROR, "File ", p_file_name, " does not exist. Nothing to import");
		return Ref<Image>();
	}

	// Load file based on extension
	Ref<Image> img;
	LOG(INFO, "Attempting to load: ", p_file_name);
	String ext = p_file_name.get_extension().to_lower();
	PackedStringArray imgloader_extensions = PackedStringArray(Array::make("bmp", "dds", "exr", "hdr", "jpg", "jpeg", "png", "tga", "svg", "webp"));

	// If R16 integer format (read/writeable by Krita)
	if (ext == "r16" || ext == "raw") {
		LOG(DEBUG, "Loading file as an r16");
		Ref<FileAccess> file = FileAccess::open(p_file_name, FileAccess::READ);
		// If p_size is zero, assume square and try to auto detect size
		Vector2i r16_size = p_r16_size;
		if (r16_size <= V2I_ZERO) {
			file->seek_end();
			int fsize = file->get_position();
			int fwidth = sqrt(fsize / 2);
			r16_size = V2I(fwidth);
			LOG(DEBUG, "Total file size is: ", fsize, " calculated width: ", fwidth, " dimensions: ", r16_size);
			file->seek(0);
		}
		img = Image::create_empty(r16_size.x, r16_size.y, false, FORMAT[TYPE_HEIGHT]);
		for (int y = 0; y < r16_size.y; y++) {
			for (int x = 0; x < r16_size.x; x++) {
				real_t h = real_t(file->get_16()) / 65535.0f;
				h = h * (p_r16_height_range.y - p_r16_height_range.x) + p_r16_height_range.x;
				img->set_pixel(x, y, Color(h, 0.f, 0.f));
			}
		}

		// If an Image extension, use Image loader
	} else if (imgloader_extensions.has(ext)) {
		LOG(DEBUG, "ImageFormatLoader loading recognized file type: ", ext);
		img = Image::load_from_file(p_file_name);

		// Else, see if Godot's resource loader will read it as an image: RES, TRES, etc
	} else {
		LOG(DEBUG, "Loading file as a resource");
		img = ResourceLoader::get_singleton()->load(p_file_name, "", static_cast<ResourceLoader::CacheMode>(p_cache_mode));
	}

	if (!img.is_valid()) {
		LOG(ERROR, "File", p_file_name, " cannot be loaded");
		return Ref<Image>();
	}
	if (img->is_empty()) {
		LOG(ERROR, "File", p_file_name, " is empty");
		return Ref<Image>();
	}
	LOG(DEBUG, "Loaded Image size: ", img->get_size(), " format: ", img->get_format());
	return img;
}

/* From source RGB and selected source for Alpha channel, create a new RGBA image.
 * If p_invert_green is true, the destination green channel will be 1.0 - input green channel.
 * If p_invert_alpha is true, the destination alpha channel will be 1.0 - input source channel.
 */
Ref<Image> Pasture3DUtil::pack_image(const Ref<Image> &p_src_rgb, const Ref<Image> &p_src_a, const Ref<Image> &p_src_ao,
		const bool p_invert_green, const bool p_invert_alpha, const bool p_normalize_alpha, const int p_alpha_channel, const int p_ao_channel) {
	if (!p_src_rgb.is_valid() || !p_src_a.is_valid()) {
		LOG(ERROR, "Provided images are not valid. Cannot pack");
		return Ref<Image>();
	}
	if (p_src_rgb->get_size() != p_src_a->get_size()) {
		LOG(ERROR, "Provided images are not the same size. Cannot pack");
		return Ref<Image>();
	}
	if (p_src_rgb->is_empty() || p_src_a->is_empty()) {
		LOG(ERROR, "Provided images are empty. Cannot pack");
		return Ref<Image>();
	}
	if (p_alpha_channel < 0 || p_alpha_channel > 3) {
		LOG(ERROR, "Source Channel of Height/Roughness invalid. Cannot Pack");
		return Ref<Image>();
	}

	bool pack_ao = p_src_ao.is_valid();
	if (pack_ao) {
		if (p_src_rgb->get_size() != p_src_ao->get_size()) {
			LOG(ERROR, "Provided AO and normal images are not the same size. Cannot pack");
			return Ref<Image>();
		}
	}

	real_t a_max = 0.0f;
	real_t a_min = 0.0f;
	real_t contrast = 1.0f;
	if (p_normalize_alpha) {
		a_min = 1.0f;
		// Calculate contrast and offset so that we can make full use of the height channel range.
		for (int y = 0; y < p_src_rgb->get_height(); y++) {
			for (int x = 0; x < p_src_rgb->get_width(); x++) {
				real_t h = p_src_a->get_pixel(x, y)[p_alpha_channel];
				a_max = MAX(h, a_max);
				a_min = MIN(h, a_min);
			}
		}
		contrast /= MAX(a_max - a_min, 1e-6f);
	}

	Ref<Image> dst = Image::create_empty(p_src_rgb->get_width(), p_src_rgb->get_height(), false, Image::FORMAT_RGBA8);
	LOG(INFO, "Creating image from source RGB + source channel images");
	for (int y = 0; y < p_src_rgb->get_height(); y++) {
		for (int x = 0; x < p_src_rgb->get_width(); x++) {
			Color col = p_src_rgb->get_pixel(x, y);
			col.a = p_src_a->get_pixel(x, y)[p_alpha_channel];
			if (p_normalize_alpha) {
				col.a = CLAMP((col.a * contrast - a_min), 0.0f, 1.0f);
			}
			if (p_invert_green) {
				col.g = 1.0f - col.g;
			}
			if (p_invert_alpha) {
				col.a = 1.0f - col.a;
			}
			if (pack_ao) {
				// Compress range to avoid low AO values completely destroying normal vector precision - recovered in shader.
				real_t ao = sqrt(p_src_ao->get_pixel(x, y)[p_ao_channel]) * 0.5 + 0.5;
				col.r = col.r * ao + (1.0f - ao) * 0.5f;
				col.g = col.g * ao + (1.0f - ao) * 0.5f;
				col.b = col.b * ao + (1.0f - ao) * 0.5f;
			}
			dst->set_pixel(x, y, col);
		}
	}
	return dst;
}

// From source RGB, create a new L image that is scaled to use full 0 - 1 range.
Ref<Image> Pasture3DUtil::luminance_to_height(const Ref<Image> &p_src_rgb) {
	if (!p_src_rgb.is_valid()) {
		LOG(ERROR, "Provided images are not valid. Cannot pack");
		return Ref<Image>();
	}
	if (p_src_rgb->is_empty()) {
		LOG(ERROR, "Provided images are empty. Cannot pack");
		return Ref<Image>();
	}
	real_t lum_contrast;
	real_t l_max = 0.0f;
	real_t l_min = 1.0f;
	// Calculate contrast and offset so that we can make the most use of the height channel range.
	for (int y = 0; y < p_src_rgb->get_height(); y++) {
		for (int x = 0; x < p_src_rgb->get_width(); x++) {
			Color col = p_src_rgb->get_pixel(x, y);
			real_t l = 0.299f * col.r + 0.587f * col.g + 0.114f * col.b;
			l_max = MAX(l, l_max);
			l_min = MIN(l, l_min);
		}
	}
	lum_contrast = 1.0f / MAX(l_max - l_min, 1e-6);
	Ref<Image> dst = Image::create_empty(p_src_rgb->get_width(), p_src_rgb->get_height(), false, Image::FORMAT_RGB8);
	for (int y = 0; y < p_src_rgb->get_height(); y++) {
		for (int x = 0; x < p_src_rgb->get_width(); x++) {
			Color col = p_src_rgb->get_pixel(x, y);
			real_t lum = 0.299f * col.r + 0.587f * col.g + 0.114f * col.b;
			lum = CLAMP((lum * lum_contrast - l_min), 0.0f, 1.0f);
			// some shaping
			col.r = 0.5f - sin(asin(1.0f - 2.0f * lum) / 3.0f);
			col.g = col.r;
			col.b = col.r;
			col.a = col.r;
			dst->set_pixel(x, y, col);
		}
	}
	return dst;
}

void Pasture3DUtil::benchmark(Pasture3D *p_terrain) {
	if (!p_terrain) {
		return;
	}
	const Pasture3DData *data = p_terrain->get_data();
	if (!data) {
		return;
	}
	uint64_t start_time;
	Vector3 vec;
	Color col;
	for (int i = 0; i < 3; i++) {
		start_time = Time::get_singleton()->get_ticks_msec();
		for (int j = 0; j < 10000000; j++) {
			col = data->get_pixel(TYPE_HEIGHT, vec);
		}
		LOG(MESG, "get_pixel() 10M: ", Time::get_singleton()->get_ticks_msec() - start_time, "ms");
	}

	vec = Vector3(0.5f, 0.f, 0.5f);
	for (int i = 0; i < 3; i++) {
		start_time = Time::get_singleton()->get_ticks_msec();
		for (int j = 0; j < 1000000; j++) {
			data->get_height(vec);
		}
		LOG(MESG, "get_height() 1M interpolated: ", Time::get_singleton()->get_ticks_msec() - start_time, "ms");
	}

	for (int i = 0; i < 2; i++) {
		start_time = Time::get_singleton()->get_ticks_msec();
		p_terrain->bake_mesh(0);
		LOG(MESG, "Bake ArrayMesh: ", Time::get_singleton()->get_ticks_msec() - start_time, "ms");
	}
}

/**
 * The water-body surface mesh. See the header for why this lives here and not on the node.
 *
 * A line-by-line port of Pasture3DPool's GDScript rebuild loop, which stays in the file as the A/B
 * oracle. It is a port and not a rewrite on purpose: the two have to be comparable on identical
 * inputs, so the scanline's half-open crossing rule, the cell walk order, the winding, and the
 * boundary clip all match the original exactly.
 *
 * WHY IT IS FASTER, since "it is C++" is not a reason on its own:
 *
 *   1. The shared-vertex map. GDScript used a Dictionary keyed on the flattened grid index, so every
 *      one of the four corners of every interior cell cost a Variant hash and a Variant compare --
 *      roughly 640k hashed lookups for a 500 m lake. Here it is a flat int32 array indexed directly,
 *      with -1 meaning "not emitted yet".
 *   2. No Variant boxing in the inner loop. Every append to a Packed*Array from GDScript crosses the
 *      Variant boundary; here the arrays are sized once and written through raw pointers.
 *
 * PRECISION, deliberately matched rather than improved: GDScript promotes float operands to double
 * and narrows only when storing into a Packed*Array or a Vector2/3. The intermediates below use
 * double at exactly the same points and narrow at exactly the same points, so the two
 * implementations agree bit-for-bit on which cells are inside. Computing this "better" in float
 * would flip boundary cells and make the A/B comparison report differences that are not bugs.
 */
Ref<ArrayMesh> Pasture3DUtil::build_pool_mesh(const PackedVector2Array &p_poly, const Vector2 &p_min,
		const real_t p_spacing, const int p_grid_w, const int p_grid_h) {
	Ref<ArrayMesh> mesh;
	const int n = p_poly.size();
	if (n < 3 || p_grid_w < 2 || p_grid_h < 2 || p_spacing <= 0.0f) {
		return mesh;
	}
	const int cells = p_grid_w * p_grid_h;
	const Vector2 *poly = p_poly.ptr();
	const double min_x = (double)p_min.x;
	const double min_y = (double)p_min.y;
	const double spacing = (double)p_spacing;

	// --- Inside mask, by scanline -------------------------------------------------
	Vector<uint8_t> mask;
	mask.resize(cells);
	uint8_t *maskw = mask.ptrw();
	_pool_inside_mask(p_poly, min_x, min_y, spacing, p_grid_w, p_grid_h, maskw);

	// --- Cell walk ------------------------------------------------------------------
	// Interior lattice points are shared between the up-to-four cells that touch them; boundary
	// triangles get their own vertices because they do not land on the lattice.
	Vector<int32_t> vert_of;
	vert_of.resize(cells);
	int32_t *vmap = vert_of.ptrw();
	for (int i = 0; i < cells; i++) {
		vmap[i] = -1;
	}

	PackedVector3Array verts;
	PackedVector2Array uvs;
	PackedInt32Array indices;

	Geometry2D *geom = Geometry2D::get_singleton();

	for (int iz = 0; iz < p_grid_h - 1; iz++) {
		for (int ix = 0; ix < p_grid_w - 1; ix++) {
			const uint8_t c00 = maskw[iz * p_grid_w + ix];
			const uint8_t c10 = maskw[iz * p_grid_w + ix + 1];
			const uint8_t c01 = maskw[(iz + 1) * p_grid_w + ix];
			const uint8_t c11 = maskw[(iz + 1) * p_grid_w + ix + 1];
			const int n_in = (int)c00 + (int)c10 + (int)c01 + (int)c11;
			if (n_in == 0) {
				continue;
			}
			if (n_in == 4) {
				const int32_t a = _pool_grid_vert(vmap, verts, uvs, ix, iz, min_x, min_y, spacing, p_grid_w);
				const int32_t b = _pool_grid_vert(vmap, verts, uvs, ix + 1, iz, min_x, min_y, spacing, p_grid_w);
				const int32_t c = _pool_grid_vert(vmap, verts, uvs, ix, iz + 1, min_x, min_y, spacing, p_grid_w);
				const int32_t d = _pool_grid_vert(vmap, verts, uvs, ix + 1, iz + 1, min_x, min_y, spacing, p_grid_w);
				// CCW seen from above (+Y up, -Z forward).
				indices.push_back(a);
				indices.push_back(c);
				indices.push_back(b);
				indices.push_back(b);
				indices.push_back(c);
				indices.push_back(d);
				continue;
			}
			// Partial cell: clip the square against the loop and fan the remainder. Only about
			// perimeter/spacing cells reach here, so the expensive path is bounded by the shore
			// length rather than by the area -- which is why this stays exact rather than snapping.
			const double x0 = min_x + (double)ix * spacing;
			const double z0 = min_y + (double)iz * spacing;
			PackedVector2Array cell;
			cell.resize(4);
			{
				Vector2 *cw = cell.ptrw();
				cw[0] = Vector2((real_t)x0, (real_t)z0);
				cw[1] = Vector2((real_t)(x0 + spacing), (real_t)z0);
				cw[2] = Vector2((real_t)(x0 + spacing), (real_t)(z0 + spacing));
				cw[3] = Vector2((real_t)x0, (real_t)(z0 + spacing));
			}
			const TypedArray<PackedVector2Array> pieces = geom->intersect_polygons(cell, p_poly);
			for (int pi = 0; pi < pieces.size(); pi++) {
				const PackedVector2Array piece = pieces[pi];
				if (piece.size() < 3) {
					continue;
				}
				const PackedInt32Array tri = geom->triangulate_polygon(piece);
				const int32_t *trir = tri.ptr();
				const Vector2 *piecer = piece.ptr();
				for (int i = 0; i + 2 < tri.size(); i += 3) {
					for (int j = 0; j < 3; j++) {
						const Vector2 &p = piecer[trir[i + j]];
						indices.push_back(verts.size());
						verts.push_back(Vector3(p.x, 0.f, p.y));
						uvs.push_back(p);
					}
				}
			}
		}
	}

	if (verts.is_empty() || indices.is_empty()) {
		return mesh;
	}

	PackedVector3Array normals;
	normals.resize(verts.size());
	{
		Vector3 *nw = normals.ptrw();
		for (int i = 0; i < normals.size(); i++) {
			nw[i] = Vector3(0.f, 1.f, 0.f);
		}
	}

	// Neutral flow (spec §10). A loop pool does not flow, but it must still SAY so: the river
	// shader decodes ARRAY_COLOR.rg as a direction remapped from [-1,1], and a mesh with no colours
	// reads white, which decodes to a diagonal at full speed. (0.5, 0.5, 0) is the zero vector.
	// The GDScript mesher writes the same thing, and Phase 3's parity criterion compares them.
	PackedColorArray colours;
	colours.resize(verts.size());
	{
		Color *cw = colours.ptrw();
		for (int i = 0; i < colours.size(); i++) {
			cw[i] = Color(0.5f, 0.5f, 0.f, 1.f);
		}
	}

	Array arrays;
	arrays.resize(Mesh::ARRAY_MAX);
	arrays[Mesh::ARRAY_VERTEX] = verts;
	arrays[Mesh::ARRAY_NORMAL] = normals;
	arrays[Mesh::ARRAY_TEX_UV] = uvs;
	arrays[Mesh::ARRAY_COLOR] = colours;
	arrays[Mesh::ARRAY_INDEX] = indices;
	mesh.instantiate();
	mesh->add_surface_from_arrays(Mesh::PRIMITIVE_TRIANGLES, arrays);
	return mesh;
}

/**
 * The same inside mask build_pool_mesh walks, handed out so containment can be O(1).
 *
 * Pasture3DPool asks a containment question per buoy per physics tick, and the honest version of
 * that -- Geometry2D.is_point_in_polygon -- is O(perimeter). A 600 m lake decimates to a few hundred
 * polygon points, so 64 buoys was tens of thousands of edge tests every tick, and it dominated the
 * buoy budget by more than the wave solve did (§11.10).
 *
 * With this, a query is a bounds check and an array lookup. The pool falls back to the exact polygon
 * test only for the cells the boundary actually crosses, which is O(shore length) worth of the grid.
 * Using the MESHER'S mask rather than a second structure also means the water a body claims to
 * contain is exactly the water it draws.
 */
PackedByteArray Pasture3DUtil::build_inside_mask(const PackedVector2Array &p_poly,
		const Vector2 &p_min, const real_t p_spacing, const int p_grid_w, const int p_grid_h) {
	PackedByteArray mask;
	if (p_poly.size() < 3 || p_grid_w < 1 || p_grid_h < 1 || p_spacing <= 0.f) {
		return mask;
	}
	mask.resize(p_grid_w * p_grid_h);
	_pool_inside_mask(p_poly, (double)p_min.x, (double)p_min.y, (double)p_spacing,
			p_grid_w, p_grid_h, mask.ptrw());
	return mask;
}

/**
 * Squared distance from a point to a segment. Doubles throughout: the caller compares these
 * against a search radius to decide whether it may stop early, and a float there can stop one
 * ring too soon on a near-tie.
 */
static inline double _dist_sq_point_seg(const double p_px, const double p_pz,
		const double p_ax, const double p_az, const double p_bx, const double p_bz) {
	const double dx = p_bx - p_ax;
	const double dz = p_bz - p_az;
	const double len2 = dx * dx + dz * dz;
	double t = 0.0;
	if (len2 > 0.0) {
		t = ((p_px - p_ax) * dx + (p_pz - p_az) * dz) / len2;
		t = CLAMP(t, 0.0, 1.0);
	}
	const double qx = p_ax + t * dx - p_px;
	const double qz = p_az + t * dz - p_pz;
	return qx * qx + qz * qz;
}

/**
 * IEEE 754 binary32 -> binary16, round-to-nearest, clamped to the largest finite half.
 *
 * Hand-rolled because godot-cpp exposes Image::FORMAT_RH but no float-to-half helper, and the shore
 * field wants a 16-bit FILTERABLE format: bilinear interpolation of the stored value is the whole
 * mechanism, so packing 16 bits across two 8-bit channels is not an option -- the hardware would
 * interpolate each byte separately and the low byte would wrap.
 */
static inline uint16_t _float_to_half(const float p_value) {
	union {
		float f;
		uint32_t u;
	} v;
	v.f = p_value;
	const uint32_t sign = (v.u >> 16) & 0x8000u;
	const int32_t exp = (int32_t)((v.u >> 23) & 0xFFu) - 127 + 15;
	uint32_t mant = v.u & 0x7FFFFFu;
	if (exp <= 0) {
		// Subnormal half, or too small to represent at all. The shore field lives in [0,1], so
		// this branch is reached routinely -- it is not an edge case here.
		if (exp < -10) {
			return (uint16_t)sign;
		}
		mant |= 0x800000u; // restore the implicit leading 1 before shifting it down
		const uint32_t shift = (uint32_t)(14 - exp);
		uint32_t half_mant = mant >> shift;
		if ((mant >> (shift - 1)) & 1u) {
			half_mant++; // round to nearest
		}
		return (uint16_t)(sign | half_mant);
	}
	if (exp >= 31) {
		return (uint16_t)(sign | 0x7BFFu); // clamp rather than emit an infinity
	}
	uint16_t out = (uint16_t)(sign | ((uint32_t)exp << 10) | (mant >> 13));
	if ((mant >> 12) & 1u) {
		out++;
	}
	return out;
}

/**
 * The shore mask's signed distance field. Negative inside the water.
 *
 * WHY THIS EXISTS. A body meshed at wave resolution does not scale: a 1.4 km lake at lake_calm's
 * automatic 1.27 m spacing wants over a million vertices and build_pool_mesh refuses it. Cutting an
 * unaware sheet with a field instead makes the drawn vertex count a property of the CLIPMAP rather
 * than of the lake, and the measured rim is as good as the meshed one -- 0.164 m from the true
 * outline against the 2 m edge_offset that buries it in the bank (bench/WaterShoreEdgeProbe.gd).
 *
 * BANDED, in two tiers, because the two halves of the field are read by different things:
 *
 *   - Within p_exact_band texels of the boundary, the real distance to the polygon. This is the
 *     band the fragment stage's alpha ramp reads, so it is the band that IS the waterline, and
 *     sub-texel accuracy here is the entire product. Measured: a bake with this band removed --
 *     pure chamfer over a binary mask -- puts the waterline 0.476 m out, which is within noise of
 *     not feathering at all, because both lose the same sub-texel information.
 *
 *   - Everywhere else, a two-pass chamfer sweep seeded from that band. Its only consumer is the
 *     vertex kill comparing against a threshold metres away from anything it decides, and a few
 *     percent of error at 10 m out changes no pixel. O(texels) with no segments in the loop.
 *
 * LINEAR ENCODING, in R16F by default. The obvious saving here is to store
 * sign(d) * sqrt(|d| / range) in a single byte, spending the precision near the shore where the
 * alpha ramp reads it instead of spreading it over a range only the vertex kill cares about. That
 * was tried and it measured nearly twice as bad as linear, in a float format as well as a byte, so
 * it is not a quantisation effect: the sampler interpolates the STORED value, and squaring
 * afterwards is not the same as interpolating the distance. Linear interpolation of a distance field
 * being a good approximation of distance is the whole reason an SDF texture works at all.
 *
 * So the precision comes from the format instead. R16F resolves better than a millimetre near the
 * shore at any usable range, at 1.8 MB for a 1.4 km lake against 17 MB of the vertices it replaces.
 * R8 halves that again and lands at 0.249 m against a 0.25 m budget, which makes it the cheap
 * option rather than the default. Both encodings stay reachable because the sqrt one is now a
 * control that must fail.
 */
PackedInt32Array Pasture3DUtil::classify_shore_tiles(const PackedVector2Array &p_poly, const Vector2 &p_origin,
		const real_t p_tile, const Vector2i &p_count, const real_t p_margin) {
	PackedInt32Array out;
	if (p_poly.size() < 3 || p_tile <= 0.f || p_count.x < 1 || p_count.y < 1) {
		return out;
	}
	const int cols = p_count.x;
	const int rows = p_count.y;
	PackedByteArray inside;
	inside.resize(cols * rows);
	// Tile centres: a tile the shore does not come near is on one side of it throughout.
	_pool_inside_mask(p_poly, (double)p_origin.x + p_tile * 0.5, (double)p_origin.y + p_tile * 0.5,
			(double)p_tile, cols, rows, inside.ptrw());
	out.resize(cols * rows);
	int32_t *o = out.ptrw();
	const uint8_t *ins = inside.ptr();
	for (int i = 0; i < cols * rows; i++) {
		o[i] = ins[i] ? -1 : 0;
	}
	// Band: every tile within p_margin of a segment. Long segments are split to pieces no longer than a
	// tile, so a diagonal shore marks a strip of tiles rather than its whole bounding box.
	const int n = p_poly.size();
	const Vector2 *poly = p_poly.ptr();
	for (int i = 0; i < n; i++) {
		const Vector2 a = poly[i];
		const Vector2 b = poly[(i + 1) % n];
		const int pieces = MAX(1, (int)Math::ceil(a.distance_to(b) / p_tile));
		for (int k = 0; k < pieces; k++) {
			const Vector2 p0 = a.lerp(b, real_t(k) / pieces);
			const Vector2 p1 = a.lerp(b, real_t(k + 1) / pieces);
			const Vector2 lo = Vector2(MIN(p0.x, p1.x), MIN(p0.y, p1.y)) - Vector2(p_margin, p_margin) - p_origin;
			const Vector2 hi = Vector2(MAX(p0.x, p1.x), MAX(p0.y, p1.y)) + Vector2(p_margin, p_margin) - p_origin;
			const int x0 = CLAMP((int)Math::floor(lo.x / p_tile), 0, cols - 1);
			const int y0 = CLAMP((int)Math::floor(lo.y / p_tile), 0, rows - 1);
			const int x1 = CLAMP((int)Math::floor(hi.x / p_tile), 0, cols - 1);
			const int y1 = CLAMP((int)Math::floor(hi.y / p_tile), 0, rows - 1);
			for (int y = y0; y <= y1; y++) {
				for (int x = x0; x <= x1; x++) {
					o[y * cols + x] = 1;
				}
			}
		}
	}
	return out;
}

Ref<Image> Pasture3DUtil::build_shore_sdf(const PackedVector2Array &p_poly, const Vector2 &p_min,
		const real_t p_texel, const int p_texels, const real_t p_range,
		const int p_exact_band, const bool p_half_float, const bool p_sqrt_encoding) {
	Ref<Image> img;
	if (p_poly.size() < 3 || p_texels < 2 || p_texel <= 0.f || p_range <= 0.f) {
		return img;
	}
	const int n = p_texels;
	const int seg_count = p_poly.size();
	const Vector2 *poly = p_poly.ptr();
	const double texel = (double)p_texel;
	// Texel CENTRES, so a sample at UV (i + 0.5) / n reads the value baked for that texel. Off by
	// half a texel here and the whole field is biased by 0.75 m at the shipping resolution.
	const double ox = (double)p_min.x + texel * 0.5;
	const double oz = (double)p_min.y + texel * 0.5;

	PackedByteArray inside;
	inside.resize(n * n);
	_pool_inside_mask(p_poly, ox, oz, texel, n, n, inside.ptrw());
	const uint8_t *ins = inside.ptr();

	Vector<float> dist;
	dist.resize(n * n);
	float *d = dist.ptrw();
	const float far = (float)(p_range * 4.0); // any value the chamfer will beat
	for (int i = 0; i < n * n; i++) {
		d[i] = far;
	}

	// --- a CSR grid index over the segments -----------------------------------
	// Without it a band texel tests every segment, and a kilometre-scale outline decimates to
	// hundreds of them. With it a texel tests a handful.
	const double cell = MAX(texel * 8.0, 8.0);
	double bx0 = (double)poly[0].x, bz0 = (double)poly[0].y;
	double bx1 = bx0, bz1 = bz0;
	for (int i = 0; i < seg_count; i++) {
		bx0 = MIN(bx0, (double)poly[i].x);
		bz0 = MIN(bz0, (double)poly[i].y);
		bx1 = MAX(bx1, (double)poly[i].x);
		bz1 = MAX(bz1, (double)poly[i].y);
	}
	const int cgx = MAX((int)Math::floor((bx1 - bx0) / cell) + 1, 1);
	const int cgz = MAX((int)Math::floor((bz1 - bz0) / cell) + 1, 1);
	Vector<int32_t> cell_start;
	cell_start.resize(cgx * cgz + 1);
	int32_t *starts = cell_start.ptrw();
	memset(starts, 0, sizeof(int32_t) * (size_t)(cgx * cgz + 1));
	// Pass 1: count. A segment lands in every cell its bounding box touches, which over-counts a
	// diagonal but never misses -- and missing is the only error that would matter.
	for (int i = 0; i < seg_count; i++) {
		const Vector2 &a = poly[i];
		const Vector2 &b = poly[(i + 1) % seg_count];
		const int x0 = CLAMP((int)Math::floor((MIN((double)a.x, (double)b.x) - bx0) / cell), 0, cgx - 1);
		const int x1 = CLAMP((int)Math::floor((MAX((double)a.x, (double)b.x) - bx0) / cell), 0, cgx - 1);
		const int z0 = CLAMP((int)Math::floor((MIN((double)a.y, (double)b.y) - bz0) / cell), 0, cgz - 1);
		const int z1 = CLAMP((int)Math::floor((MAX((double)a.y, (double)b.y) - bz0) / cell), 0, cgz - 1);
		for (int cz = z0; cz <= z1; cz++) {
			for (int cx = x0; cx <= x1; cx++) {
				starts[cz * cgx + cx + 1]++;
			}
		}
	}
	for (int i = 0; i < cgx * cgz; i++) {
		starts[i + 1] += starts[i];
	}
	Vector<int32_t> cell_items;
	cell_items.resize(starts[cgx * cgz]);
	int32_t *items = cell_items.ptrw();
	Vector<int32_t> cursor = cell_start;
	int32_t *cur = cursor.ptrw();
	for (int i = 0; i < seg_count; i++) {
		const Vector2 &a = poly[i];
		const Vector2 &b = poly[(i + 1) % seg_count];
		const int x0 = CLAMP((int)Math::floor((MIN((double)a.x, (double)b.x) - bx0) / cell), 0, cgx - 1);
		const int x1 = CLAMP((int)Math::floor((MAX((double)a.x, (double)b.x) - bx0) / cell), 0, cgx - 1);
		const int z0 = CLAMP((int)Math::floor((MIN((double)a.y, (double)b.y) - bz0) / cell), 0, cgz - 1);
		const int z1 = CLAMP((int)Math::floor((MAX((double)a.y, (double)b.y) - bz0) / cell), 0, cgz - 1);
		for (int cz = z0; cz <= z1; cz++) {
			for (int cx = x0; cx <= x1; cx++) {
				items[cur[cz * cgx + cx]++] = i;
			}
		}
	}

	// --- exact distance in the band -------------------------------------------
	const int band = MAX(p_exact_band, 0);
	for (int iz = 0; iz < n; iz++) {
		for (int ix = 0; ix < n; ix++) {
			const uint8_t here = ins[iz * n + ix];
			const bool edge = (ix + 1 < n && ins[iz * n + ix + 1] != here) ||
					(iz + 1 < n && ins[(iz + 1) * n + ix] != here);
			if (!edge) {
				continue;
			}
			const int z_lo = MAX(iz - band, 0), z_hi = MIN(iz + band, n - 1);
			const int x_lo = MAX(ix - band, 0), x_hi = MIN(ix + band, n - 1);
			for (int bz = z_lo; bz <= z_hi; bz++) {
				for (int bxi = x_lo; bxi <= x_hi; bxi++) {
					const int at = bz * n + bxi;
					if (d[at] < far) {
						continue; // already exact from a neighbouring boundary texel
					}
					const double px = ox + (double)bxi * texel;
					const double pz = oz + (double)bz * texel;
					// Ring search. A k-ring around the point's own cell contains everything
					// closer than k * cell -- the point sits inside its cell, so the nearest
					// unexamined ground is at least k cells away on every side -- so stopping at
					// that bound is exact rather than an approximation.
					const int pcx = CLAMP((int)Math::floor((px - bx0) / cell), 0, cgx - 1);
					const int pcz = CLAMP((int)Math::floor((pz - bz0) / cell), 0, cgz - 1);
					double best = 1e30;
					const int k_max = MAX(cgx, cgz);
					for (int k = 1; k <= k_max; k++) {
						for (int cz = pcz - k; cz <= pcz + k; cz++) {
							if (cz < 0 || cz >= cgz) {
								continue;
							}
							for (int cx = pcx - k; cx <= pcx + k; cx++) {
								if (cx < 0 || cx >= cgx) {
									continue;
								}
								// Only the ring this k added; the interior was covered already.
								if (k > 1 && Math::abs(cx - pcx) < k && Math::abs(cz - pcz) < k) {
									continue;
								}
								const int c = cz * cgx + cx;
								for (int s = starts[c]; s < starts[c + 1]; s++) {
									const int si = items[s];
									const Vector2 &a = poly[si];
									const Vector2 &b = poly[(si + 1) % seg_count];
									const double dd = _dist_sq_point_seg(px, pz,
											(double)a.x, (double)a.y, (double)b.x, (double)b.y);
									best = MIN(best, dd);
								}
							}
						}
						const double covered = (double)k * cell;
						if (best <= covered * covered) {
							break;
						}
					}
					d[at] = (float)Math::sqrt(best);
				}
			}
		}
	}

	// --- chamfer the rest -----------------------------------------------------
	const float d_ortho = (float)texel;
	const float d_diag = (float)(texel * Math::SQRT2);
	for (int iz = 0; iz < n; iz++) {
		for (int ix = 0; ix < n; ix++) {
			const int i = iz * n + ix;
			float v = d[i];
			if (iz > 0) {
				v = MIN(v, d[i - n] + d_ortho);
				if (ix > 0) {
					v = MIN(v, d[i - n - 1] + d_diag);
				}
				if (ix + 1 < n) {
					v = MIN(v, d[i - n + 1] + d_diag);
				}
			}
			if (ix > 0) {
				v = MIN(v, d[i - 1] + d_ortho);
			}
			d[i] = v;
		}
	}
	for (int iz = n - 1; iz >= 0; iz--) {
		for (int ix = n - 1; ix >= 0; ix--) {
			const int i = iz * n + ix;
			float v = d[i];
			if (iz + 1 < n) {
				v = MIN(v, d[i + n] + d_ortho);
				if (ix > 0) {
					v = MIN(v, d[i + n - 1] + d_diag);
				}
				if (ix + 1 < n) {
					v = MIN(v, d[i + n + 1] + d_diag);
				}
			}
			if (ix + 1 < n) {
				v = MIN(v, d[i + 1] + d_ortho);
			}
			d[i] = v;
		}
	}

	// --- encode ---------------------------------------------------------------
	// Straight into a byte buffer rather than per-texel set_pixel, which in the GDScript oracle
	// was 106 ms of a 738 ms bake on its own.
	const int stride = p_half_float ? 2 : 1;
	PackedByteArray data;
	data.resize(n * n * stride);
	uint8_t *out = data.ptrw();
	const double range = (double)p_range;
	for (int i = 0; i < n * n; i++) {
		const double sd = (double)d[i] * (ins[i] == 1 ? -1.0 : 1.0);
		double t; // in [-1, 1]
		if (p_sqrt_encoding) {
			const double mag = Math::sqrt(MIN(Math::abs(sd) / range, 1.0));
			t = sd < 0.0 ? -mag : mag;
		} else {
			t = CLAMP(sd / range, -1.0, 1.0);
		}
		const double stored = t * 0.5 + 0.5; // [0,1], which is what the shader un-maps
		if (p_half_float) {
			const uint16_t h = _float_to_half((float)stored);
			out[i * 2 + 0] = (uint8_t)(h & 0xFF);
			out[i * 2 + 1] = (uint8_t)(h >> 8);
		} else {
			out[i] = (uint8_t)CLAMP((int)Math::round(stored * 255.0), 0, 255);
		}
	}
	return Image::create_from_data(n, n, false,
			p_half_float ? Image::FORMAT_RH : Image::FORMAT_R8, data);
}

// Native terrain-graph cell-run evaluator. Build the program once, then loop the grid sampling the same
// cell-centre world point the GDScript oracle does (graph_cell_to_world == Pasture3DTerrainGraph.cell_to_world)
// and writing the output to float32 — the storage the oracle's materialised grid uses, so the two round
// identically at the boundary.
PackedFloat32Array Pasture3DUtil::graph_cell_eval_grid(const Dictionary &p_program, const int p_gw,
		const int p_gh, const Rect2 &p_rect) {
	const int n = MAX(p_gw, 0) * MAX(p_gh, 0);
	PackedFloat32Array out;
	out.resize(n);
	// A zeros grid up front doubles as the empty-program result: memset to 0 then bail if the build fails.
	float *w = out.ptrw();
	for (int i = 0; i < n; i++) {
		w[i] = 0.f;
	}
	GraphCellProgram prog;
	if (n == 0 || !graph_cell_build(p_program, prog)) {
		return out;
	}
	Pasture3DThreadPool::parallel_for_rows(p_gh, 16, [&](int z0, int z1) {
		std::vector<double> scratch(prog.count);
		for (int iz = z0; iz < z1; iz++) {
			const int row = iz * p_gw;
			for (int ix = 0; ix < p_gw; ix++) {
				double wx, wz;
				graph_cell_to_world(ix, iz, p_gw, p_gh, p_rect, wx, wz);
				w[row + ix] = (float)graph_cell_eval(prog, wx, wz, scratch);
			}
		}
	});
	return out;
}

// Native whole-graph evaluator — a thin binding over graph_eval_grid so a headless gate and the native
// rasteriser share one implementation.
Dictionary Pasture3DUtil::graph_op_ids() {
	// The single source of truth for "which op tag is which kernel". Written with the enum CONSTANTS, not
	// integers, so a rename is a compile error rather than a wrong surface. Several tags deliberately
	// share an id: every `const_*` flavour collapses to CONST, the structural passthroughs to OUTPUT, and
	// the two geometry SOURCE nodes lower to a zero CONST while contributing a geometry-table entry.
	static const struct {
		const char *tag;
		GraphCellOpType id;
	} k_ops[] = {
		{ "noise", GRAPH_OP_NOISE },
		{ "const", GRAPH_OP_CONST },
		{ "const_int", GRAPH_OP_CONST },
		{ "param", GRAPH_OP_CONST }, // a graph parameter: the host's value, substituted at compile
		{ "const_vector", GRAPH_OP_CONST },
		// No colour node is listed. A COLOR output is a sideband resolved by walking upstream
		// (graph_channel_sinks.gd _color_of) and never enters a compile, so an id here would be a tag no
		// kernel serves. GraphAllNodeSocketsGate exempts COLOR-output nodes by their port type instead.
		{ "const_bool", GRAPH_OP_CONST },
		{ "road_source", GRAPH_OP_CONST },
		{ "shape_source", GRAPH_OP_CONST },
		// S1 added Spline Source and forgot this line, so EVERY graph containing one fell to the GDScript
		// evaluator entire -- the silent whole-graph drop `_native_supported_uncached` warns about, and the
		// same one that hid DLA for as long as it did. A PATH source lowers to CONST because it produces no
		// grid at all: its path travels in the geometry table, and the slot is a placeholder.
		{ "spline_source", GRAPH_OP_CONST },
		// S4's PATH filter. CONST for the same reason the sources are: it produces no grid, its path is
		// resolved host-side by the pre-pass and travels in the geometry table, and the slot is a
		// placeholder.
		{ "path_width", GRAPH_OP_CONST },
		// The S5 reshape family (spec §7.4). All CONST, all for the same reason: they are pure PATH -> PATH
		// transforms resolved host-side by the pre-pass, so what reaches the kernel is one flat polyline and
		// the family costs the native tier nothing because it never arrives there.
		{ "path_resample", GRAPH_OP_CONST },
		{ "path_smooth", GRAPH_OP_CONST },
		{ "path_decimate", GRAPH_OP_CONST },
		{ "path_fractalize", GRAPH_OP_CONST },
		{ "range_splines", GRAPH_OP_CONST }, // PATH -> PATH, resolved by the pre-pass like the reshapes
		{ "path_meanderize", GRAPH_OP_CONST },
		// The S7a derive family (spec 7.5, 8.4). CONST like the rest of the PATH nodes -- they produce no
		// grid either. The tag is here even though they answer blocks_native() true and so never reach a
		// native compile at all: an op missing from this map takes the whole graph off the native tier
		// silently (op-ids-omission-drops-graph-to-gdscript), which would give the S7a bail a SECOND cause
		// and make PathDeriveGate [D] unable to say which one it measured. It is also what S7b needs in
		// place before the staged compile can lower the remainder of the program.
		{ "path_drape", GRAPH_OP_CONST },
		{ "path_width_field", GRAPH_OP_CONST },
		{ "path_from_flow", GRAPH_OP_CONST },
		{ "blend", GRAPH_OP_BLEND },
		{ "terrace", GRAPH_OP_TERRACE },
		{ "input", GRAPH_OP_INPUT },
		{ "smooth", GRAPH_OP_SMOOTH },
		{ "output", GRAPH_OP_OUTPUT },
		{ "reroute", GRAPH_OP_OUTPUT },
		// Subgraph boundaries (ports spec §11). A flattened graph rewires around both, so they only run as a
		// child's own unwired input (a constant holding its default) or as the root a tap of a Subgraph
		// node's port reads (a passthrough). "subgraph" itself is deliberately absent: it is flattened before
		// any compile, and a route that forgot to flatten must fail to lower rather than pass through.
		{ "subgraph_input", GRAPH_OP_CONST },
		{ "subgraph_output", GRAPH_OP_OUTPUT },
		{ "noise_jordan", GRAPH_OP_NOISE_JORDAN },
		{ "noise_swiss", GRAPH_OP_NOISE_SWISS },
		{ "geological_primitive", GRAPH_OP_GEOLOGICAL_PRIMITIVE },
		{ "furrows", GRAPH_OP_FURROWS },
		{ "dunes", GRAPH_OP_DUNES },
		{ "crater", GRAPH_OP_CRATER },
		{ "warp", GRAPH_OP_WARP },
		{ "strata", GRAPH_OP_STRATA },
		{ "const_curve", GRAPH_OP_CURVE },
		{ "curve", GRAPH_OP_CURVE },
		{ "remap", GRAPH_OP_REMAP },
		{ "invert", GRAPH_OP_REMAP }, // an unclamped inverted remap; see pasture3d_graph_node_invert.gd
		{ "mask", GRAPH_OP_MASK },
		{ "curvature", GRAPH_OP_CURVATURE },
		{ "talus_projection", GRAPH_OP_TALUS_PROJECTION },
		{ "spectral_equalizer", GRAPH_OP_SPECTRAL_EQUALIZER },
		{ "depression_filling", GRAPH_OP_DEPRESSION_FILLING },
		{ "lake_flooding", GRAPH_OP_LAKE_FLOODING },
		{ "stream_extraction", GRAPH_OP_STREAM_EXTRACTION },
		{ "erosion_hydraulic", GRAPH_OP_EROSION_HYDRAULIC },
		{ "erosion_thermal", GRAPH_OP_EROSION_THERMAL },
		{ "scree", GRAPH_OP_SCREE },
		{ "erosion", GRAPH_OP_EROSION },
		{ "hydraulic_particle", GRAPH_OP_HYDRAULIC_PARTICLE },
		{ "hydraulic_stream_log", GRAPH_OP_HYDRAULIC_STREAM_LOG },
		{ "hydraulic_saleve", GRAPH_OP_HYDRAULIC_SALEVE },
		{ "saleve_stream_power", GRAPH_OP_SALEVE_STREAM_POWER },
		{ "mountain_cone", GRAPH_OP_MOUNTAIN_CONE },
		{ "mountain_inselberg", GRAPH_OP_MOUNTAIN_INSELBERG },
		{ "mountain_range_radial", GRAPH_OP_MOUNTAIN_RANGE_RADIAL },
		{ "mountain_tibesti", GRAPH_OP_MOUNTAIN_TIBESTI },
		{ "mountain_stump", GRAPH_OP_MOUNTAIN_STUMP },
		{ "shattered_peak", GRAPH_OP_SHATTERED_PEAK },
		{ "caldera", GRAPH_OP_CALDERA },
		{ "falloff", GRAPH_OP_FALLOFF },
		{ "contrast", GRAPH_OP_CONTRAST },
		{ "transform", GRAPH_OP_TRANSFORM },
		{ "distance_transform", GRAPH_OP_DISTANCE_TRANSFORM },
		{ "expand_shrink", GRAPH_OP_EXPAND_SHRINK },
		{ "relative_elevation", GRAPH_OP_RELATIVE_ELEVATION },
		{ "smooth_fill", GRAPH_OP_SMOOTH_FILL },
		{ "recast_cliff", GRAPH_OP_RECAST_CLIFF },
		{ "warp_downslope", GRAPH_OP_WARP_DOWNSLOPE },
		{ "gavoronoise", GRAPH_OP_GAVORONOISE },
		{ "flooding_uniform_level", GRAPH_OP_FLOODING_UNIFORM_LEVEL },
		{ "water_mask", GRAPH_OP_WATER_MASK },
		{ "mudslide", GRAPH_OP_MUDSLIDE },
		{ "path_distance", GRAPH_OP_PATH_QUERY },
		{ "path_mask", GRAPH_OP_PATH_MASK },
		{ "road_grade", GRAPH_OP_ROAD_GRADE },
		{ "path_carve", GRAPH_OP_PATH_CARVE },
		{ "leveler", GRAPH_OP_LEVELER },
		{ "gradient", GRAPH_OP_GRADIENT },
		{ "value_ramp", GRAPH_OP_VALUE_RAMP },
		{ "dla", GRAPH_OP_DLA },
		{ "fractal", GRAPH_OP_FRACTAL },
		{ "float_to_mask", GRAPH_OP_FLOAT_TO_MASK },
		{ "displace", GRAPH_OP_DISPLACE },
		{ "recast_canyon", GRAPH_OP_RECAST_CANYON },
		{ "measure", GRAPH_OP_MEASURE },
		{ "ridge_sharpen", GRAPH_OP_RIDGE_SHARPEN },
		{ "coast_profile", GRAPH_OP_COAST_PROFILE },
		{ "path_range", GRAPH_OP_PATH_RANGE },
		{ "slope", GRAPH_OP_SLOPE },
		{ "mask_feather", GRAPH_OP_MASK_FEATHER },
		{ "wave_exposure", GRAPH_OP_WAVE_EXPOSURE },
		{ "coastal_erosion", GRAPH_OP_COASTAL_EROSION },
		{ "islet_scatter", GRAPH_OP_ISLET_SCATTER },
		{ "shore_character", GRAPH_OP_SHORE_CHARACTER },
	};
	Dictionary d;
	for (const auto &e : k_ops) {
		d[StringName(e.tag)] = (int)e.id;
	}
	return d;
}

PackedFloat32Array Pasture3DUtil::graph_eval_grid(const Dictionary &p_program, const int p_gw,
		const int p_gh, const Rect2 &p_rect, const PackedFloat32Array &p_input) {
	godot::GraphProgram prog;
	if (!godot::graph_build(p_program, prog)) {
		PackedFloat32Array out;
		out.resize(MAX(p_gw, 0) * MAX(p_gh, 0));
		out.fill(0.f);
		return out;
	}
	return godot::graph_eval_grid_best(prog, p_gw, p_gh, p_rect, p_input);
}

Dictionary Pasture3DUtil::graph_eval_grid_frozen(const Dictionary &p_program, const int p_gw, const int p_gh,
		const Rect2 &p_rect, const PackedFloat32Array &p_input) {
	godot::GraphProgram prog;
	if (!godot::graph_build(p_program, prog)) {
		Dictionary out;
		PackedFloat32Array field;
		field.resize(MAX(p_gw, 0) * MAX(p_gh, 0));
		field.fill(0.f);
		out["field"] = field;
		out["frozen"] = Array();
		return out;
	}
	return godot::graph_eval_grid_frozen(prog, p_gw, p_gh, p_rect, p_input);
}

// Native single-pass multi-tap — one graph evaluation that yields several nodes' intermediate buffers at
// once, keyed by SSA slot. The editor's inline node previews compile every preview-on node into one program
// and read them all from a single call, so opening more previews never adds evaluation passes. Returns an
// empty Dictionary when the program cannot be built (the caller treats that as "no previews this tick").
Dictionary Pasture3DUtil::graph_eval_grid_taps(const Dictionary &p_program, const int p_gw, const int p_gh,
		const Rect2 &p_rect, const PackedFloat32Array &p_input, const PackedInt32Array &p_tap_slots,
		const PackedInt32Array &p_tap_channels) {
	godot::GraphProgram prog;
	if (!godot::graph_build(p_program, prog)) {
		return Dictionary();
	}
	return godot::graph_eval_grid_taps(prog, p_gw, p_gh, p_rect, p_input, p_tap_slots, p_tap_channels);
}

// The shared distance metric over a grid of cell centres, for GraphDistanceMetricGate. Same cell mapping as
// every graph kernel (+0.5, dx = size / gw). The direction is derived from `p_b` HERE, through the one
// fallback definition, so the gate's a == b criterion exercises the real fallback and not a copy of it.
PackedFloat32Array Pasture3DUtil::graph_distance_metric_grid(const int p_metric, const int p_gw, const int p_gh,
		const Rect2 &p_rect, const Vector2 &p_a, const Vector2 &p_b) {
	PackedFloat32Array out;
	if (p_gw <= 0 || p_gh <= 0) {
		return out;
	}
	out.resize(p_gw * p_gh);
	double ux = 1.0;
	double uz = 0.0;
	p3d_metric_direction(p_a.x, p_a.y, p_b.x, p_b.y, ux, uz);
	const double dx = (double)p_rect.size.x / (double)p_gw;
	const double dz = (double)p_rect.size.y / (double)p_gh;
	float *w = out.ptrw();
	for (int iz = 0; iz < p_gh; iz++) {
		const double wz = (double)p_rect.position.y + ((double)iz + 0.5) * dz;
		for (int ix = 0; ix < p_gw; ix++) {
			const double wx = (double)p_rect.position.x + ((double)ix + 0.5) * dx;
			w[iz * p_gw + ix] = (float)p3d_distance_metric(p_metric, wx, wz, p_a.x, p_a.y, ux, uz);
		}
	}
	return out;
}

PackedFloat32Array Pasture3DUtil::graph_repeat_values(const int p_mode, const PackedFloat32Array &p_values) {
	PackedFloat32Array out;
	out.resize(p_values.size());
	const float *src = p_values.ptr();
	float *w = out.ptrw();
	for (int64_t i = 0; i < p_values.size(); i++) {
		w[i] = (float)p3d_repeat(p_mode, (double)src[i]);
	}
	return out;
}

// GPU whole-graph evaluator binding. A persistent instance so the local RD + shader compile ONCE across
// calls. Returns empty on unavailable/failure — the gate (and any caller) reads that as "use the CPU path".
PackedFloat32Array Pasture3DUtil::graph_eval_grid_gpu(const Dictionary &p_program, const int p_gw,
		const int p_gh, const Rect2 &p_rect, const PackedFloat32Array &p_input) {
	static Pasture3DGraphGPU s_gpu;
	PackedFloat32Array out;
	godot::GraphProgram prog;
	if (!godot::graph_build(p_program, prog)) {
		return out; // empty
	}
	if (!s_gpu.eval_grid(prog, p_gw, p_gh, p_rect, p_input, out)) {
		return PackedFloat32Array(); // empty signals unavailable/failed
	}
	return out;
}

Dictionary Pasture3DUtil::erosion_solve_grid(const PackedFloat32Array &p_z, const int p_gw,
		const int p_gh, const double p_cell_size, const Dictionary &p_params,
		const PackedFloat32Array &p_erodability) {
	Dictionary out;
	out["ok"] = false;
	const int n = p_gw * p_gh;
	if (n <= 0 || p_z.size() != n) {
		return out; // ok stays false: a shape mismatch is the caller's bug, not a silent zero-solve
	}

	// The grid shape and cell size come from the array we were handed, not from the params dict — a
	// dict that disagreed with p_z would route on the wrong topology. want_diagnostics is forced on
	// because the four published channels ARE the diagnostics (flow, lake_depth).
	godot::ErosionParams params = godot::erosion_params_from_dict(p_params);
	params.gw = p_gw;
	params.gh = p_gh;
	params.cell_size = p_cell_size;
	params.want_diagnostics = true;

	std::vector<float> z0(n);
	for (int i = 0; i < n; ++i) {
		z0[i] = p_z[i];
	}

	godot::ErosionResult res = godot::erosion_solve(z0, params, p_erodability);
	if (!res.ok || (int)res.z.size() != n) {
		return out; // ok stays false
	}

	// Channel conversions match the brush erosion modifier (pasture_3d_brush_raster brush_mod_erode) so
	// the graph node and the modifier publish the same units: flow m², ero/dep positive metres removed /
	// laid down, wet = lake depth. A cell that was NaN on input is restored as NaN in the height so the
	// graph's brush-loop boundary survives the solve (the solver treats NaN as a no-data outlet and fills
	// it with a finite value, which we do not want leaking back into the surface).
	PackedFloat32Array height, flow, ero, dep, wet;
	height.resize(n);
	flow.resize(n);
	ero.resize(n);
	dep.resize(n);
	wet.resize(n);
	for (int i = 0; i < n; ++i) {
		const float z_in = p_z[i];
		if (Math::is_nan(z_in)) {
			height[i] = z_in; // stays NaN
			flow[i] = 0.0f;
			ero[i] = 0.0f;
			dep[i] = 0.0f;
			wet[i] = 0.0f;
			continue;
		}
		const float z_out = res.z[i];
		height[i] = z_out;
		flow[i] = (i < (int)res.flow.size()) ? res.flow[i] : 0.0f;
		const float d = z_out - z_in;
		ero[i] = (d < 0.0f) ? -d : 0.0f; // positive metres removed
		dep[i] = (d > 0.0f) ? d : 0.0f; // positive metres laid down
		wet[i] = (i < (int)res.lake_depth.size()) ? res.lake_depth[i] : 0.0f;
	}

	out["ok"] = true;
	out["z"] = height;
	out["flow"] = flow;
	out["ero"] = ero;
	out["dep"] = dep;
	out["wet"] = wet;
	return out;
}

Dictionary Pasture3DUtil::erosion_hydraulic_solve_grid(const PackedFloat32Array &p_surface, const int p_gw,
		const int p_gh, const Rect2 &p_rect, const Dictionary &p_params) {
	godot::ErosionHydraulicParams params = godot::ErosionHydraulicParams::from_dict(p_params);
	godot::ErosionHydraulicResult res = godot::erosion_hydraulic_solve(p_surface, p_gw, p_gh, p_rect, params);
	return res.to_dict();
}

Dictionary Pasture3DUtil::hydraulic_particle_solve_grid(const PackedFloat32Array &p_surface, const int p_gw,
		const int p_gh, const Rect2 &p_rect, const Dictionary &p_params) {
	godot::HydraulicParticleParams params = godot::HydraulicParticleParams::from_dict(p_params);
	godot::HydraulicParticleResult res = godot::hydraulic_particle_solve(p_surface, p_gw, p_gh, p_rect, params);
	return res.to_dict();
}

Dictionary Pasture3DUtil::hydraulic_stream_log_solve_grid(const PackedFloat32Array &p_surface, const int p_gw,
		const int p_gh, const Rect2 &p_rect, const Dictionary &p_params) {
	godot::HydraulicStreamLogParams params = godot::HydraulicStreamLogParams::from_dict(p_params);
	godot::HydraulicStreamLogResult res = godot::hydraulic_stream_log_solve(p_surface, p_gw, p_gh, p_rect, params);
	return res.to_dict();
}

Dictionary Pasture3DUtil::hydraulic_saleve_solve_grid(const PackedFloat32Array &p_surface, const int p_gw,
		const int p_gh, const Rect2 &p_rect, const Dictionary &p_params) {
	godot::HydraulicSaleveParams params = godot::HydraulicSaleveParams::from_dict(p_params);
	godot::HydraulicSaleveResult res = godot::hydraulic_saleve_solve(p_surface, p_gw, p_gh, p_rect, params);
	return res.to_dict();
}

Dictionary Pasture3DUtil::saleve_stream_power_solve_grid(const PackedFloat32Array &p_surface, const int p_gw,
		const int p_gh, const Rect2 &p_rect, const Dictionary &p_params) {
	godot::SaleveStreamPowerParams params = godot::SaleveStreamPowerParams::from_dict(p_params);
	return godot::saleve_stream_power_solve(p_surface, p_gw, p_gh, p_rect, params).to_dict();
}

PackedFloat32Array Pasture3DUtil::mountain_cone_generate_grid(const int p_gw, const int p_gh, const Rect2 &p_rect, const Dictionary &p_params) {
	godot::MountainConeParams params = godot::MountainConeParams::from_dict(p_params);
	return godot::mountain_cone_solve(p_gw, p_gh, p_rect, params);
}

// GPU-accelerated production route (>= graph_gpu_threshold cells with a local RenderingDevice, else the CPU
// solver). Always returns a field. Used by the graph node / whole-graph core for the live bake.
PackedFloat32Array Pasture3DUtil::mountain_cone_generate_grid_best(const int p_gw, const int p_gh, const Rect2 &p_rect, const Dictionary &p_params) {
	godot::MountainConeParams params = godot::MountainConeParams::from_dict(p_params);
	return godot::mountain_cone_solve_best(p_gw, p_gh, p_rect, params);
}

// Direct GPU route, bypassing the cell-count threshold; empty return => no local RenderingDevice / GPU
// failure. GeoGpuParityGate uses this (vs mountain_cone_generate_grid on the CPU) to verify GPU/CPU parity
// at any grid size, and to SKIP when headless.
PackedFloat32Array Pasture3DUtil::mountain_cone_generate_grid_gpu(const int p_gw, const int p_gh, const Rect2 &p_rect, const Dictionary &p_params) {
	godot::MountainConeParams params = godot::MountainConeParams::from_dict(p_params);
	PackedFloat32Array out;
	if (!godot::mountain_cone_eval_gpu(p_gw, p_gh, p_rect, params, out)) {
		return PackedFloat32Array(); // empty signals unavailable/failed
	}
	return out;
}

PackedFloat32Array Pasture3DUtil::mountain_inselberg_generate_grid(const int p_gw, const int p_gh, const Rect2 &p_rect, const Dictionary &p_params) {
	godot::MountainInselbergParams params = godot::MountainInselbergParams::from_dict(p_params);
	return godot::mountain_inselberg_solve(p_gw, p_gh, p_rect, params);
}

PackedFloat32Array Pasture3DUtil::mountain_inselberg_generate_grid_best(const int p_gw, const int p_gh, const Rect2 &p_rect, const Dictionary &p_params) {
	godot::MountainInselbergParams params = godot::MountainInselbergParams::from_dict(p_params);
	return godot::mountain_inselberg_solve_best(p_gw, p_gh, p_rect, params);
}

PackedFloat32Array Pasture3DUtil::mountain_inselberg_generate_grid_gpu(const int p_gw, const int p_gh, const Rect2 &p_rect, const Dictionary &p_params) {
	godot::MountainInselbergParams params = godot::MountainInselbergParams::from_dict(p_params);
	PackedFloat32Array out;
	if (!godot::mountain_inselberg_eval_gpu(p_gw, p_gh, p_rect, params, out)) {
		return PackedFloat32Array();
	}
	return out;
}

Array Pasture3DUtil::mountain_range_radial_generate_grid(const int p_gw, const int p_gh, const Rect2 &p_rect, const Dictionary &p_params) {
	godot::MountainRangeRadialParams params = godot::MountainRangeRadialParams::from_dict(p_params);
	return godot::mountain_range_radial_solve(p_gw, p_gh, p_rect, params);
}

Array Pasture3DUtil::mountain_range_radial_generate_grid_best(const int p_gw, const int p_gh, const Rect2 &p_rect, const Dictionary &p_params) {
	godot::MountainRangeRadialParams params = godot::MountainRangeRadialParams::from_dict(p_params);
	return godot::mountain_range_radial_solve_best(p_gw, p_gh, p_rect, params);
}

Array Pasture3DUtil::mountain_range_radial_generate_grid_gpu(const int p_gw, const int p_gh, const Rect2 &p_rect, const Dictionary &p_params) {
	godot::MountainRangeRadialParams params = godot::MountainRangeRadialParams::from_dict(p_params);
	Array out;
	if (!godot::mountain_range_radial_eval_gpu(p_gw, p_gh, p_rect, params, out)) {
		return Array();
	}
	return out;
}

PackedFloat32Array Pasture3DUtil::mountain_tibesti_generate_grid(const int p_gw, const int p_gh, const Rect2 &p_rect, const Dictionary &p_params) {
	godot::MountainTibestiParams params = godot::MountainTibestiParams::from_dict(p_params);
	return godot::mountain_tibesti_solve(p_gw, p_gh, p_rect, params);
}

PackedFloat32Array Pasture3DUtil::mountain_tibesti_generate_grid_best(const int p_gw, const int p_gh, const Rect2 &p_rect, const Dictionary &p_params) {
	godot::MountainTibestiParams params = godot::MountainTibestiParams::from_dict(p_params);
	return godot::mountain_tibesti_solve_best(p_gw, p_gh, p_rect, params);
}

PackedFloat32Array Pasture3DUtil::mountain_tibesti_generate_grid_gpu(const int p_gw, const int p_gh, const Rect2 &p_rect, const Dictionary &p_params) {
	godot::MountainTibestiParams params = godot::MountainTibestiParams::from_dict(p_params);
	PackedFloat32Array out;
	if (!godot::mountain_tibesti_eval_gpu(p_gw, p_gh, p_rect, params, out)) {
		return PackedFloat32Array();
	}
	return out;
}

PackedFloat32Array Pasture3DUtil::mountain_stump_generate_grid(const int p_gw, const int p_gh, const Rect2 &p_rect, const Dictionary &p_params) {
	godot::MountainStumpParams params = godot::MountainStumpParams::from_dict(p_params);
	return godot::mountain_stump_solve(p_gw, p_gh, p_rect, params);
}

PackedFloat32Array Pasture3DUtil::mountain_stump_generate_grid_best(const int p_gw, const int p_gh, const Rect2 &p_rect, const Dictionary &p_params) {
	godot::MountainStumpParams params = godot::MountainStumpParams::from_dict(p_params);
	return godot::mountain_stump_solve_best(p_gw, p_gh, p_rect, params);
}

PackedFloat32Array Pasture3DUtil::mountain_stump_generate_grid_gpu(const int p_gw, const int p_gh, const Rect2 &p_rect, const Dictionary &p_params) {
	godot::MountainStumpParams params = godot::MountainStumpParams::from_dict(p_params);
	PackedFloat32Array out;
	if (!godot::mountain_stump_eval_gpu(p_gw, p_gh, p_rect, params, out)) {
		return PackedFloat32Array();
	}
	return out;
}

PackedFloat32Array Pasture3DUtil::shattered_peak_generate_grid(const int p_gw, const int p_gh, const Rect2 &p_rect, const Dictionary &p_params) {
	godot::ShatteredPeakParams params = godot::ShatteredPeakParams::from_dict(p_params);
	return godot::shattered_peak_solve(p_gw, p_gh, p_rect, params);
}

PackedFloat32Array Pasture3DUtil::shattered_peak_generate_grid_best(const int p_gw, const int p_gh, const Rect2 &p_rect, const Dictionary &p_params) {
	godot::ShatteredPeakParams params = godot::ShatteredPeakParams::from_dict(p_params);
	return godot::shattered_peak_solve_best(p_gw, p_gh, p_rect, params);
}

PackedFloat32Array Pasture3DUtil::shattered_peak_generate_grid_gpu(const int p_gw, const int p_gh, const Rect2 &p_rect, const Dictionary &p_params) {
	godot::ShatteredPeakParams params = godot::ShatteredPeakParams::from_dict(p_params);
	PackedFloat32Array out;
	if (!godot::shattered_peak_eval_gpu(p_gw, p_gh, p_rect, params, out)) {
		return PackedFloat32Array();
	}
	return out;
}

PackedFloat32Array Pasture3DUtil::caldera_generate_grid(const int p_gw, const int p_gh, const Rect2 &p_rect, const Dictionary &p_params) {
	godot::CalderaParams params = godot::CalderaParams::from_dict(p_params);
	return godot::caldera_solve(p_gw, p_gh, p_rect, params);
}

PackedFloat32Array Pasture3DUtil::caldera_generate_grid_best(const int p_gw, const int p_gh, const Rect2 &p_rect, const Dictionary &p_params) {
	godot::CalderaParams params = godot::CalderaParams::from_dict(p_params);
	return godot::caldera_solve_best(p_gw, p_gh, p_rect, params);
}

PackedFloat32Array Pasture3DUtil::caldera_generate_grid_gpu(const int p_gw, const int p_gh, const Rect2 &p_rect, const Dictionary &p_params) {
	godot::CalderaParams params = godot::CalderaParams::from_dict(p_params);
	PackedFloat32Array out;
	if (!godot::caldera_eval_gpu(p_gw, p_gh, p_rect, params, out)) {
		return PackedFloat32Array();
	}
	return out;
}

Dictionary Pasture3DUtil::erosion_hydraulic_solve_grid_gpu(const PackedFloat32Array &p_surface, const int p_gw,
		const int p_gh, const Rect2 &p_rect, const Dictionary &p_params) {
	static Pasture3DGraphGPU s_gpu;
	godot::ErosionHydraulicParams params = godot::ErosionHydraulicParams::from_dict(p_params);
	godot::ErosionHydraulicResult res;
	if (s_gpu.eval_hydraulic(p_surface, p_gw, p_gh, p_rect, params, res)) {
		return res.to_dict();
	}
	Dictionary d;
	d["ok"] = false;
	return d;
}

Dictionary Pasture3DUtil::erosion_hydraulic_solve_grid_best(const PackedFloat32Array &p_surface, const int p_gw,
		const int p_gh, const Rect2 &p_rect, const Dictionary &p_params) {
	godot::ErosionHydraulicParams params = godot::ErosionHydraulicParams::from_dict(p_params);
	godot::ErosionHydraulicResult res = godot::erosion_hydraulic_solve_best(p_surface, p_gw, p_gh, p_rect, params);
	return res.to_dict();
}

PackedFloat32Array Pasture3DUtil::depression_filling_grid(const PackedFloat32Array &p_surface, const int p_gw,
		const int p_gh, const Rect2 &p_rect, const double p_epsilon_slope, const double p_fill_depth_limit,
		const double p_amount) {
	return godot::depression_filling_solve(p_surface, p_gw, p_gh, p_rect, p_epsilon_slope, p_fill_depth_limit, p_amount);
}

Dictionary Pasture3DUtil::lake_flooding_grid(const PackedFloat32Array &p_surface, const int p_gw, const int p_gh,
		const Rect2 &p_rect, const int p_flood_mode, const double p_water_elevation,
		const double p_flood_percent, const double p_shoreline_width) {
	godot::LakeFloodingResult res = godot::lake_flooding_solve(p_surface, p_gw, p_gh, p_rect,
			(godot::LakeFloodMode)p_flood_mode, p_water_elevation, p_flood_percent, p_shoreline_width);
	return res.to_dict();
}

Dictionary Pasture3DUtil::stream_extraction_grid(const PackedFloat32Array &p_surface, const int p_gw, const int p_gh,
		const Rect2 &p_rect, const double p_min_catchment_cells, const double p_carve_depth,
		const double p_channel_width, const double p_bank_falloff) {
	godot::StreamExtractionResult res = godot::stream_extraction_solve(p_surface, p_gw, p_gh, p_rect,
			p_min_catchment_cells, p_carve_depth, p_channel_width, p_bank_falloff);
	return res.to_dict();
}

Dictionary Pasture3DUtil::dla_grow_field(const Dictionary &p_params) {
	godot::DLAParams p;
	p.seed = (int64_t)p_params.get("seed", 0);
	p.resolution = (int)p_params.get("resolution", 256);
	p.hierarchy_levels = (int)p_params.get("hierarchy_levels", 4);
	p.detail_size = (double)p_params.get("detail_size", 0.12);
	p.ridge_width = (double)p_params.get("ridge_width", 0.18);
	p.wander = (double)p_params.get("wander", 0.32);
	p.profile_power = (double)p_params.get("profile_power", 1.0);
	p.coverage = (double)p_params.get("coverage", 0.95);
	p.ridge_seeding = (bool)p_params.get("ridge_seeding", false);
	p.ridge_amount = (double)p_params.get("ridge_amount", 0.05);
	p.host_ex = (double)p_params.get("host_ex", 1.0);
	p.host_ez = (double)p_params.get("host_ez", 1.0);
	p.seed_surface = p_params.get("seed_surface", PackedFloat32Array());
	p.seed_gw = (int)p_params.get("seed_gw", 0);
	p.seed_gh = (int)p_params.get("seed_gh", 0);
	const Array frame = p_params.get("frame", Array());
	p.frame_size = (int)frame.size();
	for (int i = 0; i < std::min(p.frame_size, 9); i++) {
		p.frame[i] = (double)frame[i];
	}
	const godot::DLAResult r = godot::dla_grow(p);
	Dictionary out;
	out["field"] = r.field;
	out["n"] = r.n;
	out["dims"] = r.dims;
	out["walk_dispatches"] = r.walk_dispatches;
	return out;
}

PackedFloat64Array Pasture3DUtil::dla_rng_probe(int64_t p_seed, int p_count, double p_dev) {
	return godot::dla_rng_probe(p_seed, p_count, p_dev);
}

Dictionary Pasture3DUtil::erosion_thermal_solve_grid(const PackedFloat32Array &p_surface, const PackedFloat32Array &p_hardness,
		const int p_gw, const int p_gh, const Rect2 &p_rect, const double p_talus_angle_deg,
		const int p_iterations, const double p_settling_rate) {
	godot::ErosionThermalResult res = godot::erosion_thermal_solve(p_surface, p_hardness, p_gw, p_gh, p_rect,
			p_talus_angle_deg, p_iterations, p_settling_rate);
	return res.to_dict();
}

PackedFloat32Array Pasture3DUtil::transform_grid(const PackedFloat32Array &p_surface, const int p_gw,
		const int p_gh, const Rect2 &p_rect, const Vector2 &p_offset, const double p_rotation_deg,
		const double p_scale, const Vector2 &p_pivot, const int p_edge_mode, const double p_amount) {
	return godot::transform_solve(p_surface, p_gw, p_gh, p_rect, p_offset, p_rotation_deg, p_scale,
			p_pivot, p_edge_mode, p_amount);
}

Dictionary Pasture3DUtil::distance_transform_grid(const PackedFloat32Array &p_mask, const int p_gw,
		const int p_gh, const Rect2 &p_rect, const double p_threshold, const int p_direction,
		const int p_metric, const int p_units, const double p_max_distance) {
	double divisor = 1.0;
	PackedFloat32Array grid = godot::distance_transform_solve(p_mask, p_gw, p_gh, p_rect, p_threshold,
			p_direction, p_metric, p_units, p_max_distance, &divisor);
	Dictionary out;
	out["grid"] = grid;
	out["divisor"] = divisor;
	return out;
}

PackedFloat32Array Pasture3DUtil::ridge_sharpen_grid(const PackedFloat32Array &p_surface,
		const int p_gw, const int p_gh, const Rect2 &p_rect,
		const double p_radius_m, const double p_amount) {
	return godot::ridge_sharpen_grid(p_surface, p_gw, p_gh, p_rect, p_radius_m, p_amount);
}

PackedFloat32Array Pasture3DUtil::expand_shrink_grid(const PackedFloat32Array &p_surface,
		const PackedFloat32Array &p_mask, const int p_gw, const int p_gh, const Rect2 &p_rect,
		const int p_mode, const double p_radius_m, const int p_kernel, const int p_iterations,
		const double p_amount) {
	return godot::expand_shrink_solve(p_surface, p_mask, p_gw, p_gh, p_rect, p_mode, p_radius_m,
			p_kernel, p_iterations, p_amount);
}

PackedFloat32Array Pasture3DUtil::box_mean_grid(const PackedFloat32Array &p_surface, const int p_gw,
		const int p_gh, const Rect2 &p_rect, const double p_radius_m) {
	return godot::box_mean_solve(p_surface, p_gw, p_gh, p_rect, p_radius_m);
}

PackedFloat32Array Pasture3DUtil::relative_elevation_grid(const PackedFloat32Array &p_surface,
		const int p_gw, const int p_gh, const Rect2 &p_rect, const double p_radius_m, const int p_units) {
	return godot::relative_elevation_solve(p_surface, p_gw, p_gh, p_rect, p_radius_m, p_units);
}

Dictionary Pasture3DUtil::smooth_fill_grid(const PackedFloat32Array &p_surface,
		const PackedFloat32Array &p_mask, const int p_gw, const int p_gh, const Rect2 &p_rect,
		const int p_mode, const double p_radius_m, const double p_k, const double p_amount) {
	PackedFloat32Array deposition;
	double divisor = 1.0;
	PackedFloat32Array height = godot::smooth_fill_solve(p_surface, p_mask, p_gw, p_gh, p_rect, p_mode,
			p_radius_m, p_k, p_amount, &deposition, &divisor);
	Dictionary out;
	out["height"] = height;
	out["deposition"] = deposition;
	out["divisor"] = divisor;
	return out;
}

PackedFloat32Array Pasture3DUtil::recast_cliff_grid(const PackedFloat32Array &p_surface,
		const int p_gw, const int p_gh, const Rect2 &p_rect,
		const double p_talus_angle_deg, const double p_radius_m, const double p_amplitude,
		const double p_gain, const double p_direction_deg, const double p_direction_spread_deg,
		const double p_amount) {
	return godot::recast_cliff_solve(p_surface, p_gw, p_gh, p_rect, p_talus_angle_deg,
			p_radius_m, p_amplitude, p_gain, p_direction_deg, p_direction_spread_deg, p_amount);
}

PackedFloat32Array Pasture3DUtil::warp_downslope_grid(const PackedFloat32Array &p_surface,
		const PackedFloat32Array &p_mask, const int p_gw, const int p_gh, const Rect2 &p_rect,
		const double p_displacement_m, const double p_radius_m, const bool p_reverse,
		const double p_amount) {
	return godot::warp_downslope_solve(p_surface, p_mask, p_gw, p_gh, p_rect, p_displacement_m,
			p_radius_m, p_reverse, p_amount);
}

PackedFloat32Array Pasture3DUtil::displace_grid(const PackedFloat32Array &p_surface, const PackedFloat32Array &p_dx,
		const PackedFloat32Array &p_dy, const PackedFloat32Array &p_mask, const int p_gw, const int p_gh,
		const Rect2 &p_rect, const double p_scale, const double p_amount, const int p_direction) {
	return godot::displace_solve(p_surface, p_dx, p_dy, p_mask, p_gw, p_gh, p_rect, p_scale, p_amount, p_direction);
}

PackedFloat32Array Pasture3DUtil::recast_canyon_grid(const PackedFloat32Array &p_surface,
		const PackedFloat32Array &p_noise, const int p_gw, const int p_gh,
		const double p_cut_height, const double p_floor_height, const double p_gamma, const double p_amount) {
	return godot::recast_canyon_solve(p_surface, p_noise, p_gw, p_gh, p_cut_height, p_floor_height,
			p_gamma, p_amount);
}

PackedFloat32Array Pasture3DUtil::talus_projection_grid(const PackedFloat32Array &p_surface, const PackedFloat32Array &p_mask,
		const int p_gw, const int p_gh, const Rect2 &p_rect, const double p_talus_angle_deg,
		const int p_iterations, const double p_transfer_rate, const double p_amount) {
	return godot::talus_projection_solve(p_surface, p_mask, p_gw, p_gh, p_rect, p_talus_angle_deg,
			p_iterations, p_transfer_rate, p_amount);
}

PackedFloat32Array Pasture3DUtil::spectral_equalizer_grid(const PackedFloat32Array &p_surface, const PackedFloat32Array &p_mask,
		const int p_gw, const int p_gh, const double p_macro_gain, const double p_meso_gain,
		const double p_micro_gain, const int p_macro_passes, const int p_meso_passes, const double p_amount) {
	return godot::spectral_equalizer_solve(p_surface, p_mask, p_gw, p_gh, p_macro_gain, p_meso_gain,
			p_micro_gain, p_macro_passes, p_meso_passes, p_amount);
}

Dictionary Pasture3DUtil::path_query_grid(const PackedVector2Array &p_points,
		const PackedFloat32Array &p_widths, const int p_gw, const int p_gh, const Rect2 &p_rect,
		const double p_unreachable, const double p_max_distance, const PackedFloat32Array &p_heights,
		const PackedInt32Array &p_part_starts) {
	return godot::path_query_grid(p_points, p_widths, p_gw, p_gh, p_rect, p_unreachable, p_max_distance,
			p_heights, p_part_starts);
}

Dictionary Pasture3DUtil::path_geom_locate(const PackedVector2Array &p_points, const Vector2 &p_at,
		const PackedFloat32Array &p_widths) {
	Dictionary out;
	if (p_points.size() < 2) {
		return out;
	}
	Pasture3DPathGeom geom;
	if (!geom.build(p_points, p_widths)) {
		return out;
	}
	std::vector<int> scratch;
	Pasture3DPathHit hit = geom.nearest(p_at.x, p_at.y, scratch);
	if (hit.segment < 0) {
		return out;
	}
	out["distance"] = hit.distance;
	out["s"] = hit.s;
	out["t"] = hit.t;
	out["segment"] = hit.segment;
	out["side"] = hit.t >= 0.0 ? 1.0 : -1.0;
	return out;
}

Dictionary Pasture3DUtil::path_geom_locate_brute(const PackedVector2Array &p_points, const Vector2 &p_at,
		const PackedFloat32Array &p_widths) {
	Dictionary out;
	if (p_points.size() < 2) {
		return out;
	}
	Pasture3DPathGeom geom;
	if (!geom.build(p_points, p_widths)) {
		return out;
	}
	Pasture3DPathHit hit = geom.nearest_brute(p_at.x, p_at.y);
	if (hit.segment < 0) {
		return out;
	}
	out["distance"] = hit.distance;
	out["s"] = hit.s;
	out["t"] = hit.t;
	out["segment"] = hit.segment;
	out["side"] = hit.t >= 0.0 ? 1.0 : -1.0;
	return out;
}

Array Pasture3DUtil::road_plan_nearest(const PackedVector2Array &p_plan, const PackedFloat32Array &p_cum,
		const Vector2 &p_at) {
	Array res;
	res.resize(3);
	const int n = p_plan.size();
	if (n == 0) {
		res[0] = INFINITY;
		res[1] = 0.0;
		res[2] = 0.0;
		return res;
	}
	if (n == 1) {
		res[0] = (double)p_at.distance_to(p_plan[0]);
		res[1] = 0.0;
		res[2] = 0.0;
		return res;
	}
	if (n >= 5) {
		Pasture3DPathGeom geom;
		if (geom.build(p_plan, PackedFloat32Array())) {
			std::vector<int> scratch;
			Pasture3DPathHit hit = geom.nearest(p_at.x, p_at.y, scratch);
			if (hit.segment >= 0) {
				res[0] = hit.distance;
				res[1] = hit.s;
				res[2] = hit.t >= 0.0 ? 1.0 : -1.0;
				return res;
			}
		}
	}
	// Direct C++ segment scan for n < 5
	double best_d2 = INFINITY;
	double best_s = 0.0;
	double best_side = 0.0;
	for (int i = 0; i < n - 1; i++) {
		const Vector2 a = p_plan[i];
		const Vector2 b = p_plan[i + 1];
		const double min_x = std::min(a.x, b.x);
		const double max_x = std::max(a.x, b.x);
		const double min_y = std::min(a.y, b.y);
		const double max_y = std::max(a.y, b.y);
		const double dx = std::max(0.0, std::max(min_x - (double)p_at.x, (double)p_at.x - max_x));
		const double dy = std::max(0.0, std::max(min_y - (double)p_at.y, (double)p_at.y - max_y));
		if (dx * dx + dy * dy >= best_d2) {
			continue;
		}
		const Vector2 ab = b - a;
		const double len2 = (double)ab.length_squared();
		if (len2 <= 0.0) {
			continue;
		}
		const double t = std::clamp((double)(p_at - a).dot(ab) / len2, 0.0, 1.0);
		const Vector2 proj = a + ab * (real_t)t;
		const double d2 = (double)p_at.distance_squared_to(proj);
		if (d2 < best_d2) {
			best_d2 = d2;
			best_s = (i < p_cum.size() ? (double)p_cum[i] : 0.0) + std::sqrt(len2) * t;
			const double cross = (double)ab.x * ((double)p_at.y - (double)a.y) - (double)ab.y * ((double)p_at.x - (double)a.x);
			best_side = cross >= 0.0 ? 1.0 : -1.0;
		}
	}
	res[0] = std::sqrt(best_d2);
	res[1] = best_s;
	res[2] = best_side;
	return res;
}

Dictionary Pasture3DUtil::path_carve_grid(const PackedVector2Array &p_points,
		const PackedFloat32Array &p_widths, const PackedFloat32Array &p_heights, const bool p_closed,
		const PackedFloat32Array &p_surface, const int p_gw, const int p_gh, const Rect2 &p_rect,
		const PackedFloat32Array &p_profile, const PackedFloat32Array &p_params, const PackedInt32Array &p_part_starts) {
	return godot::path_carve_grid(p_points, p_widths, p_heights, p_closed, p_surface, p_gw, p_gh, p_rect,
			p_profile, path_carve_params_from(p_params.ptr(), p_params.size()), p_part_starts);
}

Dictionary Pasture3DUtil::leveler_grid(const PackedVector2Array &p_points,
		const PackedFloat32Array &p_widths, const bool p_closed, const PackedFloat32Array &p_height,
		const PackedFloat32Array &p_mask, const int p_gw, const int p_gh, const Rect2 &p_rect,
		const PackedFloat32Array &p_lut, const PackedFloat32Array &p_params, const PackedInt32Array &p_part_starts) {
	return godot::leveler_grid(p_points, p_widths, p_closed, p_height, p_mask, p_gw, p_gh, p_rect, p_lut,
			leveler_params_from(p_params.ptr(), p_params.size()), p_part_starts);
}

Dictionary Pasture3DUtil::coastal_erosion_grid(const PackedFloat32Array &p_height,
		const PackedFloat32Array &p_exposure, const int p_gw, const int p_gh, const Rect2 &p_rect,
		const PackedFloat32Array &p_params) {
	return godot::coastal_erosion_grid(p_height, p_exposure, p_gw, p_gh, p_rect,
			coastal_erosion_params_from(p_params.ptr(), p_params.size()));
}

Dictionary Pasture3DUtil::islet_scatter_grid(const PackedFloat32Array &p_height,
		const PackedFloat32Array &p_exposure, const int p_gw, const int p_gh, const Rect2 &p_rect,
		const PackedFloat32Array &p_params) {
	return godot::islet_scatter_grid(p_height, p_exposure, p_gw, p_gh, p_rect,
			islet_scatter_params_from(p_params.ptr(), p_params.size()));
}

Dictionary Pasture3DUtil::shore_character_grid(const PackedFloat32Array &p_height,
		const PackedFloat32Array &p_exposure, const int p_gw, const int p_gh, const Rect2 &p_rect,
		const PackedFloat32Array &p_params) {
	return godot::shore_character_grid(p_height, p_exposure, p_gw, p_gh, p_rect,
			shore_character_params_from(p_params.ptr(), p_params.size()));
}

Dictionary Pasture3DUtil::wave_exposure_grid(const PackedFloat32Array &p_height, const int p_gw, const int p_gh,
		const Rect2 &p_rect, const PackedFloat32Array &p_params) {
	return godot::wave_exposure_grid(p_height, p_gw, p_gh, p_rect,
			wave_exposure_params_from(p_params.ptr(), p_params.size()));
}

Dictionary Pasture3DUtil::coast_profile_grid(const PackedVector2Array &p_points, const PackedFloat32Array &p_cliff,
		const int p_gw, const int p_gh, const Rect2 &p_rect, const PackedFloat32Array &p_params) {
	Pasture3DPathGeom geom;
	geom.closed = p_points.size() >= 3;
	geom.build(path_close_ring(p_points, true), PackedFloat32Array());
	return godot::coast_profile_grid_geom(&geom, p_cliff, p_gw, p_gh, p_rect,
			coast_profile_params_from(p_params.ptr(), p_params.size()));
}

Dictionary Pasture3DUtil::slope_grid(const PackedFloat32Array &p_surface, const int p_gw, const int p_gh,
		const Rect2 &p_rect, const PackedFloat32Array &p_params) {
	return godot::slope_grid(p_surface, p_gw, p_gh, p_rect, p_params.ptr(), p_params.size());
}

PackedFloat32Array Pasture3DUtil::mask_feather_grid(const PackedFloat32Array &p_mask, const int p_gw,
		const int p_gh, const Rect2 &p_rect, const PackedFloat32Array &p_params) {
	return godot::mask_feather_solve(p_mask, p_gw, p_gh, p_rect,
			godot::mask_feather_params_from(p_params.ptr(), p_params.size()));
}

Dictionary Pasture3DUtil::path_range_grid(const PackedVector2Array &p_points, const PackedFloat32Array &p_heights,
		const bool p_closed, const PackedFloat32Array &p_base, const PackedFloat32Array &p_amount, const int p_gw,
		const int p_gh, const Rect2 &p_rect, const PackedFloat32Array &p_params, const PackedInt32Array &p_part_starts) {
	// Built exactly as the graph's geometry table builds an entry (path_geom_build): the ring closed by the
	// shared rule, heights verbatim and NOT ring-closed, parts marked on an open path.
	Pasture3DPathGeom geom;
	path_geom_build(geom, p_points, p_closed, PackedFloat32Array(), p_heights, p_part_starts);
	return godot::path_range_grid_geom(&geom, p_base, p_amount, p_gw, p_gh, p_rect,
			path_range_params_from(p_params.ptr(), p_params.size()));
}

Dictionary Pasture3DUtil::range_splines_solve(const PackedVector2Array &p_outline, const bool p_closed,
		const PackedFloat32Array &p_params) {
	return godot::range_splines_solve(p_outline, p_closed, range_splines_params_from(p_params.ptr(), p_params.size()));
}

PackedFloat32Array Pasture3DUtil::path_mask_grid(const PackedVector2Array &p_points,
		const PackedFloat32Array &p_widths, const bool p_closed, const int p_gw, const int p_gh,
		const Rect2 &p_rect, const double p_width_scale, const double p_feather, const bool p_invert,
		const PackedInt32Array &p_part_starts) {
	return godot::path_mask_grid(p_points, p_widths, p_closed, p_gw, p_gh, p_rect, p_width_scale,
			p_feather, p_invert, p_part_starts);
}

PackedFloat64Array Pasture3DUtil::layer_footprint_profile(const Array &p_points, const Array &p_widths,
		const PackedByteArray &p_closed, const int p_gw, const int p_gh, const double p_min_x,
		const double p_min_z, const double p_vs, const double p_margin) {
	PackedFloat64Array prof;
	if (p_gw <= 0 || p_gh <= 0) {
		return prof;
	}
	prof.resize((int64_t)p_gw * p_gh);
	prof.fill(0.0);
	double *w = prof.ptrw();
	for (int pi = 0; pi < p_points.size(); pi++) {
		const PackedVector2Array pts = p_points[pi];
		const PackedFloat32Array widths = pi < p_widths.size() ? PackedFloat32Array(p_widths[pi]) : PackedFloat32Array();
		const bool closed = pi < p_closed.size() && p_closed[pi] != 0;
		Pasture3DPathGeom geom;
		geom.closed = closed && pts.size() >= 3;
		geom.build(path_close_ring(pts, closed), widths);
		if (geom.is_empty()) {
			continue;
		}
		// Rows and columns that can be non-zero. A ring's mask is 0 past its bounds grown by the feather; a
		// corridor's reach depends on its width, so it keeps the whole grid.
		int x0 = 0, x1 = p_gw - 1, z0 = 0, z1 = p_gh - 1;
		if (geom.closed) {
			double bx0 = INFINITY, bx1 = -INFINITY, bz0 = INFINITY, bz1 = -INFINITY;
			for (int k = 0; k < pts.size(); k++) {
				bx0 = std::min(bx0, (double)pts[k].x);
				bx1 = std::max(bx1, (double)pts[k].x);
				bz0 = std::min(bz0, (double)pts[k].y);
				bz1 = std::max(bz1, (double)pts[k].y);
			}
			const double g = std::max(p_margin, 0.0) + p_vs;
			x0 = std::max(0, (int)std::floor((bx0 - g - p_min_x) / p_vs));
			x1 = std::min(p_gw - 1, (int)std::ceil((bx1 + g - p_min_x) / p_vs));
			z0 = std::max(0, (int)std::floor((bz0 - g - p_min_z) / p_vs));
			z1 = std::min(p_gh - 1, (int)std::ceil((bz1 + g - p_min_z) / p_vs));
			if (x0 > x1 || z0 > z1) {
				continue;
			}
		}
		Pasture3DThreadPool::parallel_for_rows(z1 - z0 + 1, 16, [&](int r0, int r1) {
			std::vector<int> scratch;
			scratch.reserve(32);
			for (int iz = z0 + r0; iz < z0 + r1; iz++) {
				const double wz = p_min_z + (double)iz * p_vs;
				const int64_t row = (int64_t)iz * p_gw;
				for (int ix = x0; ix <= x1; ix++) {
					const double wx = p_min_x + (double)ix * p_vs;
					// The same arithmetic as path_mask_grid_geom, rounded through float as its grid is.
					double m = 1.0;
					if (geom.closed) {
						if (!geom.inside(wx, wz)) {
							const double d = geom.nearest(wx, wz, scratch).distance;
							m = p_margin <= 0.0 ? 0.0 : std::clamp(1.0 - d / p_margin, 0.0, 1.0);
						}
					} else {
						const Pasture3DPathHit hit = geom.nearest(wx, wz, scratch);
						const double half = std::max(geom.half_width_at(hit.s), 1e-6);
						const double edge = hit.distance - half;
						if (edge > 0.0) {
							m = p_margin <= 0.0 ? 0.0 : std::clamp(1.0 - edge / p_margin, 0.0, 1.0);
						}
					}
					const double mf = (double)(float)m;
					if (mf > w[row + ix]) {
						w[row + ix] = mf;
					}
				}
			}
		});
	}
	const int64_t n = (int64_t)p_gw * p_gh;
	for (int64_t i = 0; i < n; i++) {
		const double t = w[i];
		w[i] = t * t * (3.0 - 2.0 * t);
	}
	return prof;
}

PackedFloat64Array Pasture3DUtil::layer_region_profile(const PackedVector2Array &p_regions, const double p_region_world,
		const int p_gw, const int p_gh, const double p_min_x, const double p_min_z, const double p_vs,
		const double p_margin) {
	PackedFloat64Array prof;
	if (p_gw <= 0 || p_gh <= 0) {
		return prof;
	}
	prof.resize((int64_t)p_gw * p_gh);
	double *w = prof.ptrw();
	const double rsw = p_region_world;
	Pasture3DThreadPool::parallel_for_rows(p_gh, 16, [&](int z0, int z1) {
		for (int iz = z0; iz < z1; iz++) {
			const double z = p_min_z + iz * p_vs;
			for (int ix = 0; ix < p_gw; ix++) {
				const double x = p_min_x + ix * p_vs;
				double d = INFINITY;
				for (int k = 0; k < p_regions.size(); k++) {
					const double ax = p_regions[k].x * rsw;
					const double az = p_regions[k].y * rsw;
					const double dx = std::max(std::max(ax - x, x - (ax + rsw - p_vs)), 0.0);
					const double dz = std::max(std::max(az - z, z - (az + rsw - p_vs)), 0.0);
					d = std::min(d, std::sqrt(dx * dx + dz * dz));
					if (d <= 0.0) {
						break;
					}
				}
				const double t = d <= 0.0 ? 1.0 : (p_margin <= 0.0 ? 0.0 : std::clamp(1.0 - d / p_margin, 0.0, 1.0));
				w[(int64_t)iz * p_gw + ix] = t * t * (3.0 - 2.0 * t);
			}
		}
	});
	return prof;
}

Array Pasture3DUtil::layer_base_filter(const PackedFloat32Array &p_result, const PackedFloat32Array &p_below,
		const double p_eps, const bool p_hold_every) {
	const int64_t n = p_below.size();
	PackedFloat32Array vals;
	vals.resize(n);
	float *v = vals.ptrw();
	const float *r = p_result.ptr();
	const float *b = p_below.ptr();
	const int64_t rn = p_result.size();
	int64_t held = 0;
	for (int64_t i = 0; i < n; i++) {
		const float ri = i < rn ? r[i] : NAN;
		if (std::isnan(ri) || std::isnan(b[i]) || (!p_hold_every && std::abs((double)ri - (double)b[i]) < p_eps)) {
			v[i] = NAN;
		} else {
			v[i] = ri;
			held++;
		}
	}
	Array out;
	out.append(vals);
	out.append(held);
	return out;
}

Rect2i Pasture3DUtil::grid_changed_bounds(const PackedFloat32Array &p_a, const PackedFloat32Array &p_b, const int p_gw) {
	if (p_gw <= 0 || p_a.size() != p_b.size()) {
		return Rect2i();
	}
	const int gh = (int)(p_a.size() / p_gw);
	const float *a = p_a.ptr();
	const float *b = p_b.ptr();
	int x0 = p_gw, x1 = -1, z0 = gh, z1 = -1;
	for (int iz = 0; iz < gh; iz++) {
		const int64_t row = (int64_t)iz * p_gw;
		for (int ix = 0; ix < p_gw; ix++) {
			const float va = a[row + ix];
			const float vb = b[row + ix];
			if (va == vb || (std::isnan(va) && std::isnan(vb))) {
				continue;
			}
			x0 = std::min(x0, ix);
			x1 = std::max(x1, ix);
			z0 = std::min(z0, iz);
			z1 = std::max(z1, iz);
		}
	}
	if (x1 < 0) {
		return Rect2i();
	}
	return Rect2i(x0, z0, x1 - x0 + 1, z1 - z0 + 1);
}

double Pasture3DUtil::stale_serve_worst(const PackedFloat32Array &p_zo, const PackedFloat32Array &p_z,
		const PackedFloat32Array &p_cache, const PackedFloat32Array &p_cache_z) {
	const int64_t n = p_zo.size();
	if (n == 0 || p_z.size() != n || p_cache.size() != n) {
		return INFINITY;
	}
	const bool rebase = p_cache_z.size() == n;
	const float *zo = p_zo.ptr();
	const float *z = p_z.ptr();
	const float *c = p_cache.ptr();
	const float *cz = rebase ? p_cache_z.ptr() : nullptr;
	double worst = 0.0;
	for (int64_t i = 0; i < n; i++) {
		// A NaN input cell is outside the brush: the composite skips it on both passes, whatever either holds.
		if (std::isnan(z[i])) {
			continue;
		}
		// The serve exactly as brush_mod_graph rebases it, float rounding included.
		float served = c[i];
		if (rebase && std::isfinite(cz[i]) && std::isfinite(z[i])) {
			served = (float)((double)c[i] + (double)z[i] - (double)cz[i]);
		}
		const float a = zo[i];
		if (a == served || (std::isnan(a) && std::isnan(served))) {
			continue;
		}
		const double d = std::abs((double)a - (double)served);
		if (!(d <= worst)) {
			worst = std::isfinite(d) ? d : INFINITY;
			if (std::isinf(worst)) {
				return worst;
			}
		}
	}
	return worst;
}

PackedFloat32Array Pasture3DUtil::path_drape_solve(const PackedVector2Array &p_points,
		const PackedFloat32Array &p_existing_heights, const bool p_closed,
		const PackedFloat32Array &p_grid, const int p_gw, const int p_gh, const Rect2 &p_rect,
		const double p_offset, const bool p_force_downhill, const double p_min_drop) {
	return godot::path_drape_solve(p_points, p_existing_heights, p_closed, p_grid, p_gw, p_gh, p_rect,
			p_offset, p_force_downhill, p_min_drop);
}

PackedFloat32Array Pasture3DUtil::path_width_field_solve(const PackedVector2Array &p_points,
		const PackedFloat32Array &p_existing_widths,
		const PackedFloat32Array &p_field, const int p_gw, const int p_gh, const Rect2 &p_rect,
		const double p_field_min, const double p_field_max, const double p_half_width_min,
		const double p_half_width_max, const PackedFloat32Array &p_curve_lut,
		const bool p_scale_existing, const double p_min_half_width) {
	return godot::path_width_field_solve(p_points, p_existing_widths, p_field, p_gw, p_gh, p_rect,
			p_field_min, p_field_max, p_half_width_min, p_half_width_max, p_curve_lut,
			p_scale_existing, p_min_half_width);
}

Dictionary Pasture3DUtil::path_from_flow_solve(const PackedFloat32Array &p_flow,
		const PackedFloat32Array &p_surface, const int p_gw, const int p_gh, const Rect2 &p_rect,
		const int p_seed_mode, const Vector2 &p_seed_point, const double p_seed_radius,
		const double p_min_flow, const int p_step_cells, const int p_max_points,
		const double p_half_width) {
	return godot::path_from_flow_solve(p_flow, p_surface, p_gw, p_gh, p_rect, p_seed_mode,
			p_seed_point, p_seed_radius, p_min_flow, p_step_cells, p_max_points, p_half_width);
}

Dictionary Pasture3DUtil::path_resample_solve(const PackedVector2Array &p_points,
		const PackedFloat32Array &p_widths, const PackedFloat32Array &p_heights,
		const bool p_closed, const int p_method, const double p_step, const bool p_close) {
	return godot::path_resample_solve(p_points, p_widths, p_heights, p_closed, p_method, p_step, p_close);
}

Dictionary Pasture3DUtil::path_smooth_solve(const PackedVector2Array &p_points,
		const PackedFloat32Array &p_widths, const PackedFloat32Array &p_heights,
		const bool p_closed, const int p_window, const double p_intensity,
		const double p_inertia, const bool p_pin_ends) {
	return godot::path_smooth_solve(p_points, p_widths, p_heights, p_closed, p_window, p_intensity,
			p_inertia, p_pin_ends);
}

Dictionary Pasture3DUtil::path_decimate_solve(const PackedVector2Array &p_points,
		const PackedFloat32Array &p_widths, const PackedFloat32Array &p_heights,
		const bool p_closed, const int p_target_points, const double p_min_area) {
	return godot::path_decimate_solve(p_points, p_widths, p_heights, p_closed, p_target_points, p_min_area);
}

Dictionary Pasture3DUtil::path_fractalize_solve(const PackedVector2Array &p_points,
		const PackedFloat32Array &p_widths, const PackedFloat32Array &p_heights,
		const bool p_closed, const int p_orientation, const double p_wavelength,
		const double p_lacunarity, const int p_iterations, const double p_sigma,
		const double p_persistence, const int p_seed, const bool p_pin_ends) {
	return godot::path_fractalize_solve(p_points, p_widths, p_heights, p_closed, p_orientation,
			p_wavelength, p_lacunarity, p_iterations, p_sigma, p_persistence, p_seed, p_pin_ends);
}

Dictionary Pasture3DUtil::path_meanderize_solve(const PackedVector2Array &p_points,
		const PackedFloat32Array &p_widths, const PackedFloat32Array &p_heights,
		const bool p_closed, const double p_wavelength, const double p_amplitude,
		const double p_ratio, const double p_noise_ratio, const int p_seed,
		const int p_iterations, const double p_min_segment_length,
		const int p_edge_divisions, const bool p_remove_loops, const bool p_pin_ends) {
	return godot::path_meanderize_solve(p_points, p_widths, p_heights, p_closed, p_wavelength,
			p_amplitude, p_ratio, p_noise_ratio, p_seed, p_iterations, p_min_segment_length,
			p_edge_divisions, p_remove_loops, p_pin_ends);
}

PackedFloat32Array Pasture3DUtil::path_width_solve(const PackedVector2Array &p_points,
		const PackedFloat32Array &p_existing_widths, const bool p_closed,
		const int p_mode, const double p_half_width, const PackedFloat32Array &p_along_lut,
		const double p_min_half_width) {
	return godot::path_width_solve(p_points, p_existing_widths, p_closed, p_mode, p_half_width,
			p_along_lut, p_min_half_width);
}

Dictionary Pasture3DUtil::road_grade_grid(const PackedFloat32Array &p_height, const int p_gw,
		const int p_gh, const double p_min_x, const double p_min_z, const double p_vs,
		const PackedVector2Array &p_plan, const double p_align_ds, const double p_align_s0,
		const PackedFloat32Array &p_align_z, const PackedFloat32Array &p_align_bank,
		const PackedFloat32Array &p_half_width, const PackedFloat32Array &p_shoulder,
		const PackedFloat32Array &p_verge, const PackedByteArray &p_suppress, const Dictionary &p_opts) {
	return godot::road_grade_grid(p_height, p_gw, p_gh, p_min_x, p_min_z, p_vs, p_plan, p_align_ds,
			p_align_s0, p_align_z, p_align_bank, p_half_width, p_shoulder, p_verge, p_suppress, p_opts);
}

Dictionary Pasture3DUtil::road_align_solve(const PackedFloat32Array &p_ground, const double p_ds,
		const double p_max_grade, const Dictionary &p_opts) {
	return godot::road_align_solve(p_ground, p_ds, p_max_grade, p_opts);
}

Dictionary Pasture3DUtil::road_align_solve_with_plan(const PackedVector2Array &p_plan,
		const PackedFloat32Array &p_ground, const double p_ds, const double p_max_grade,
		const double p_design_speed, const double p_max_superelevation,
		const Dictionary &p_opts) {
	return godot::road_align_solve_with_plan(p_plan, p_ground, p_ds, p_max_grade, p_design_speed,
			p_max_superelevation, p_opts);
}

PackedFloat32Array Pasture3DUtil::road_plan_curvature(const PackedVector2Array &p_plan) {
	return godot::road_plan_curvature(p_plan);
}

PackedFloat32Array Pasture3DUtil::road_plan_curvature_along(const PackedVector2Array &p_plan,
		const PackedFloat32Array &p_cum, const double p_ds, const int p_n) {
	return godot::road_plan_curvature_along(p_plan, p_cum, p_ds, p_n);
}

PackedFloat32Array Pasture3DUtil::road_superelevation(const PackedFloat32Array &p_curvature,
		const double p_design_speed, const double p_max_superelevation, const double p_ds,
		const double p_transition_length, const double p_mountain_banking_cap) {
	return godot::road_superelevation(p_curvature, p_design_speed, p_max_superelevation, p_ds, p_transition_length, p_mountain_banking_cap);
}

Vector2 Pasture3DUtil::road_plan_point_at(const PackedVector2Array &p_plan, const PackedFloat32Array &p_cum, const double p_s) {
	return godot::road_plan_point_at(p_plan.ptr(), p_cum.ptr(), p_plan.size(), p_s);
}

Vector2 Pasture3DUtil::road_plan_tangent_at(const PackedVector2Array &p_plan, const PackedFloat32Array &p_cum, const double p_s, const double p_h) {
	return godot::road_plan_tangent_at(p_plan.ptr(), p_cum.ptr(), p_plan.size(), p_s, p_h);
}

PackedVector2Array Pasture3DUtil::resample_plan(const PackedVector2Array &p_plan, const PackedFloat32Array &p_cum, const double p_ds, const int p_n_s) {
	return godot::road_resample_plan(p_plan, p_cum, p_ds, p_n_s);
}

Array Pasture3DUtil::road_mesh_build_chunk(const PackedVector2Array &p_plan, const PackedFloat32Array &p_cum,
		const double p_align_ds, const PackedFloat32Array &p_align_z, const PackedFloat32Array &p_align_bank,
		const double p_from, const double p_to, const double p_half, const double p_shoulder,
		const double p_crown, const int p_lod, const double p_lift, const double p_align_s0,
		const int p_crown_mode, const double p_max_bank,
		const int p_left_kerb, const int p_right_kerb, const double p_kerb_width,
		const double p_kerb_height, const double p_kerb_rumble_pitch, const double p_kerb_rumble_depth,
		const Dictionary &p_section) {
	return godot::road_mesh_build_chunk(p_plan, p_cum, p_align_ds, p_align_z, p_align_bank,
			p_from, p_to, p_half, p_shoulder, p_crown, p_lod, p_lift, p_align_s0, p_crown_mode, p_max_bank,
			p_left_kerb, p_right_kerb, p_kerb_width, p_kerb_height, p_kerb_rumble_pitch, p_kerb_rumble_depth,
			p_section);
}

Array Pasture3DUtil::road_mesh_build_apron(const Vector2 &p_center, const double p_radius,
		const PackedVector2Array &p_plan, const PackedFloat32Array &p_cum,
		const double p_align_ds, const PackedFloat32Array &p_align_z, const PackedFloat32Array &p_align_bank,
		const double p_crown, const int p_segments, const double p_lift, const double p_align_s0) {
	return godot::road_mesh_build_apron(p_center, p_radius, p_plan, p_cum, p_align_ds, p_align_z,
			p_align_bank, p_crown, p_segments, p_lift, p_align_s0);
}

Array Pasture3DUtil::road_mesh_build_terminus_apron(const PackedVector2Array &p_plan, const PackedFloat32Array &p_cum,
		const double p_align_ds, const PackedFloat32Array &p_align_z, const PackedFloat32Array &p_align_bank,
		const double p_s_end, const double p_half, const double p_shoulder,
		const double p_crown, const bool p_is_start, const double p_apron_length,
		const double p_apron_drop, const int p_rings_count, const double p_lift,
		const double p_align_s0, const int p_crown_mode, const double p_max_bank,
		const double p_roundness) {
	return godot::road_mesh_build_terminus_apron(p_plan, p_cum, p_align_ds, p_align_z, p_align_bank,
			p_s_end, p_half, p_shoulder, p_crown, p_is_start, p_apron_length, p_apron_drop,
			p_rings_count, p_lift, p_align_s0, p_crown_mode, p_max_bank, p_roundness);
}

PackedFloat32Array Pasture3DUtil::float_to_mask_grid(const PackedFloat32Array &p_surface, const int p_gw,
		const int p_gh, const PackedFloat32Array &p_params) {
	return godot::float_to_mask_grid(p_surface, p_gw, p_gh, p_params);
}

PackedFloat64Array Pasture3DUtil::measure_field(const PackedFloat32Array &p_values,
		const PackedFloat32Array &p_selection, const int p_mode, const double p_low_pct, const double p_high_pct) {
	const float *sel = p_selection.size() == p_values.size() ? p_selection.ptr() : nullptr;
	const MeasureResult r = godot::measure_field(p_values.ptr(), sel, (int)p_values.size(), p_mode, p_low_pct,
			p_high_pct);
	PackedFloat64Array out;
	out.push_back(r.a);
	out.push_back(r.b);
	out.push_back((double)r.count);
	return out;
}

PackedFloat32Array Pasture3DUtil::curvature_grid(const PackedFloat32Array &p_surface, const int p_gw, const int p_gh,
		const int p_mode, const int p_radius, const double p_contrast) {
	return godot::curvature_solve(p_surface, p_gw, p_gh, (godot::CurvatureMode)p_mode, p_radius, p_contrast);
}

PackedFloat32Array Pasture3DUtil::warp_grid(const PackedFloat32Array &p_surface, const int p_gw, const int p_gh,
		const Rect2 &p_rect, const int p_warp_type, const double p_frequency, const double p_strength,
		const int p_octaves, const double p_amplitude, const double p_roughness, const int p_seed) {
	return godot::warp_solve_grid(p_surface, p_gw, p_gh, p_rect, (godot::WarpNoiseType)p_warp_type,
			p_frequency, p_strength, p_octaves, p_amplitude, p_roughness, p_seed);
}

PackedFloat32Array Pasture3DUtil::noise_jordan_grid(const int p_gw, const int p_gh, const Rect2 &p_rect,
		const double p_amplitude, const double p_frequency, const int p_octaves,
		const double p_gain, const double p_lacunarity, const double p_warp_strength,
		const double p_damp_strength, const int p_seed) {
	return godot::noise_jordan_grid(p_gw, p_gh, p_rect, p_amplitude, p_frequency, p_octaves,
			p_gain, p_lacunarity, p_warp_strength, p_damp_strength, p_seed);
}

Dictionary Pasture3DUtil::flooding_uniform_level_grid(const PackedFloat32Array &p_surface, const int p_gw,
		const int p_gh, const double p_level, const bool p_clamp_terrain) {
	PackedFloat32Array depth;
	PackedFloat32Array mask;
	PackedFloat32Array height = godot::flooding_uniform_level_solve(p_surface, p_gw, p_gh, p_level,
			p_clamp_terrain, &depth, &mask);
	Dictionary d;
	d["height"] = height;
	d["depth"] = depth;
	d["mask"] = mask;
	return d;
}

Dictionary Pasture3DUtil::water_mask_grid(const PackedFloat32Array &p_depth, const int p_gw,
		const int p_gh, const Rect2 &p_rect, const double p_depth_threshold,
		const double p_shore_width_m, const int p_shore_falloff) {
	PackedFloat32Array shore;
	PackedFloat32Array water = godot::water_mask_solve(p_depth, p_gw, p_gh, p_rect, p_depth_threshold,
			p_shore_width_m, p_shore_falloff, &shore);
	Dictionary d;
	d["water"] = water;
	d["shore"] = shore;
	return d;
}

Dictionary Pasture3DUtil::mudslide_grid(const PackedFloat32Array &p_surface,
		const PackedFloat32Array &p_mask, const int p_gw, const int p_gh, const Rect2 &p_rect,
		const double p_talus_angle_deg, const double p_depth_m, const double p_travel_distance_m,
		const double p_depth_exponent, const double p_viscosity_power, const double p_amount) {
	PackedFloat32Array deposition;
	double divisor = 1.0;
	PackedFloat32Array height = godot::mudslide_solve(p_surface, p_mask, p_gw, p_gh, p_rect,
			p_talus_angle_deg, p_depth_m, p_travel_distance_m, p_depth_exponent, p_viscosity_power,
			p_amount, &deposition, &divisor);
	Dictionary d;
	d["height"] = height;
	d["deposition"] = deposition;
	d["divisor"] = divisor;
	return d;
}

static GavoronoiseParams gavoronoise_params_from(const Dictionary &p_d) {
	GavoronoiseParams g;
	g.amplitude = (double)p_d.get("amplitude", g.amplitude);
	g.frequency = (double)p_d.get("frequency", g.frequency);
	g.octaves = (int)p_d.get("octaves", g.octaves);
	g.seed = (int)p_d.get("seed", g.seed);
	g.angle_deg = (double)p_d.get("angle_deg", g.angle_deg);
	g.angle_spread = (double)p_d.get("angle_spread", g.angle_spread);
	g.slope_strength = (double)p_d.get("slope_strength", g.slope_strength);
	g.branch_strength = (double)p_d.get("branch_strength", g.branch_strength);
	g.z_cut_min = (double)p_d.get("z_cut_min", g.z_cut_min);
	g.z_cut_max = (double)p_d.get("z_cut_max", g.z_cut_max);
	g.erosion_strength = (double)p_d.get("erosion_strength", g.erosion_strength);
	g.erosion_frequency = (double)p_d.get("erosion_frequency", g.erosion_frequency);
	g.height_min = (double)p_d.get("height_min", g.height_min);
	g.height_max = (double)p_d.get("height_max", g.height_max);
	g.variation = (double)p_d.get("variation", g.variation);
	return g;
}

PackedFloat32Array Pasture3DUtil::gavoronoise_grid(const int p_gw, const int p_gh, const Rect2 &p_rect,
		const Dictionary &p_params) {
	return godot::gavoronoise_grid(p_gw, p_gh, p_rect, gavoronoise_params_from(p_params));
}

PackedFloat32Array Pasture3DUtil::gavoronoise_base_grid(const int p_gw, const int p_gh, const Rect2 &p_rect,
		const Dictionary &p_params, const PackedFloat32Array &p_base, const double p_base_smoothing_m) {
	return godot::gavoronoise_base_grid(p_gw, p_gh, p_rect, gavoronoise_params_from(p_params), p_base,
			p_base_smoothing_m);
}

PackedFloat32Array Pasture3DUtil::noise_swiss_grid(const int p_gw, const int p_gh, const Rect2 &p_rect,
		const double p_amplitude, const double p_frequency, const int p_octaves,
		const double p_gain, const double p_lacunarity, const double p_ridge_offset,
		const double p_erosion_accent, const int p_seed) {
	return godot::noise_swiss_grid(p_gw, p_gh, p_rect, p_amplitude, p_frequency, p_octaves,
			p_gain, p_lacunarity, p_ridge_offset, p_erosion_accent, p_seed);
}

PackedFloat32Array Pasture3DUtil::geological_primitive_grid(const int p_gw, const int p_gh, const Rect2 &p_rect,
		const int p_primitive_type, const int p_mapping, const double p_height, const double p_radius,
		const double p_eccentricity, const double p_steepness, const double p_azimuth_degrees,
		const Vector2 &p_center_offset) {
	return godot::geological_primitive_grid(p_gw, p_gh, p_rect, p_primitive_type, p_mapping,
			p_height, p_radius, p_eccentricity, p_steepness, p_azimuth_degrees, p_center_offset);
}

PackedFloat32Array Pasture3DUtil::furrows_grid(const int p_gw, const int p_gh, const Rect2 &p_rect,
		const double p_amplitude, const double p_spacing, const double p_direction_deg,
		const int p_profile, const double p_wobble_amount, const double p_wobble_size, const int p_seed) {
	return godot::furrows_grid(p_gw, p_gh, p_rect, p_amplitude, p_spacing, p_direction_deg,
			p_profile, p_wobble_amount, p_wobble_size, p_seed);
}

PackedFloat32Array Pasture3DUtil::dunes_grid(const int p_gw, const int p_gh, const Rect2 &p_rect,
		const double p_amplitude, const double p_wavelength, const double p_direction_deg,
		const double p_asymmetry, const double p_crest_sharpness, const double p_wander_amount,
		const double p_wander_size, const int p_seed) {
	return godot::dunes_grid(p_gw, p_gh, p_rect, p_amplitude, p_wavelength, p_direction_deg,
			p_asymmetry, p_crest_sharpness, p_wander_amount, p_wander_size, p_seed);
}

PackedFloat32Array Pasture3DUtil::fractal_grid(const int p_gw, const int p_gh, const Rect2 &p_rect,
		const int p_style, const double p_amplitude, const double p_feature_size, const int p_octaves,
		const double p_lacunarity, const double p_gain, const double p_sharpness, const int p_seed,
		const double p_warp_amount, const double p_warp_size, const int p_warp_octaves) {
	return godot::fractal_grid(p_gw, p_gh, p_rect, p_style, p_amplitude, p_feature_size, p_octaves,
			p_lacunarity, p_gain, p_sharpness, p_seed, p_warp_amount, p_warp_size, p_warp_octaves);
}

PackedFloat32Array Pasture3DUtil::crater_grid(const int p_gw, const int p_gh, const Rect2 &p_rect,
		const double p_amplitude, const double p_floor_depth, const double p_rim_height,
		const double p_rim_width, const double p_ejecta_falloff, const double p_floor_flatness,
		const int p_terrace_steps) {
	return godot::crater_grid(p_gw, p_gh, p_rect, p_amplitude, p_floor_depth, p_rim_height,
			p_rim_width, p_ejecta_falloff, p_floor_flatness, p_terrace_steps);
}

Array Pasture3DUtil::scree_solve_grid(const PackedFloat32Array &p_surface, const int p_gw, const int p_gh,
		const Rect2 &p_rect, const double p_amplitude, const double p_grain_size,
		const double p_downslope_streak, const double p_toe_deposition, const double p_min_slope_deg,
		const double p_slope_falloff_deg, const int p_seed) {
	return godot::scree_solve_grid(p_surface, p_gw, p_gh, p_rect, p_amplitude, p_grain_size,
			p_downslope_streak, p_toe_deposition, p_min_slope_deg, p_slope_falloff_deg, p_seed);
}

PackedFloat32Array Pasture3DUtil::strata_grid(const PackedFloat32Array &p_surface, const int p_gw, const int p_gh,
		const Rect2 &p_rect, const double p_band_height, const double p_hardness,
		const double p_amount, const double p_dip, const double p_dip_direction_deg,
		const double p_break_amount, const double p_break_size, const int p_seed,
		const PackedFloat32Array &p_profile_lut, const int p_profile_mode, const double p_hardness_variation,
		const int p_octaves, const double p_lacunarity, const double p_mask_low, const double p_mask_high,
		const double p_outcrop_strength, const double p_outcrop_size) {
	return godot::strata_grid(p_surface, p_gw, p_gh, p_rect, p_band_height, p_hardness,
			p_amount, p_dip, p_dip_direction_deg, p_break_amount, p_break_size, p_seed, p_profile_lut,
			p_profile_mode, p_hardness_variation, p_octaves, p_lacunarity,
			p_mask_low, p_mask_high, p_outcrop_strength, p_outcrop_size);
}

PackedFloat32Array Pasture3DUtil::curve_grid(const PackedFloat32Array &p_surface, const PackedFloat32Array &p_lut,
		const double p_in_min, const double p_in_max, const double p_out_min, const double p_out_max, const double p_amount) {
	return godot::curve_grid(p_surface, p_lut, p_in_min, p_in_max, p_out_min, p_out_max, p_amount);
}

PackedFloat32Array Pasture3DUtil::remap_grid(const PackedFloat32Array &p_surface,
		const double p_in_min, const double p_in_max, const double p_out_min, const double p_out_max,
		const bool p_clamp_output, const double p_soft_knee, const bool p_invert) {
	return godot::remap_grid(p_surface, p_in_min, p_in_max, p_out_min, p_out_max, p_clamp_output, p_soft_knee, p_invert);
}

PackedFloat32Array Pasture3DUtil::mask_grid(const PackedFloat32Array &p_surface, const int p_gw, const int p_gh,
		const Rect2 &p_rect, const int p_property, const double p_band_min, const double p_band_max,
		const double p_falloff_lo, const double p_falloff_hi, const bool p_invert, const double p_strength) {
	return godot::mask_grid(p_surface, p_gw, p_gh, p_rect, p_property, p_band_min, p_band_max,
			p_falloff_lo, p_falloff_hi, p_invert, p_strength);
}

// The four causes of a black thumbnail (spec 4.3) are not distinguishable by looking at the pixels, so
// each one gets a look of its own. NO_DATA is a checkerboard with a slash; MASK_ALPHA sits on the same
// checkerboard, so "mask reading zero" and "no field at all" stop being the same image.
static inline void checker_px(const int p_ix, const int p_iz, uint8_t *p_dst) {
	const bool light = (((p_ix >> 3) + (p_iz >> 3)) & 1) != 0;
	const uint8_t v = light ? 58 : 38;
	p_dst[0] = v;
	p_dst[1] = v;
	p_dst[2] = (uint8_t)(v + 6);
	p_dst[3] = 255;
}

// Perceptually sequential, dark -> teal -> warm. Flow, distance, wetness: quantities where only
// magnitude means anything and zero is simply the low end.
static inline void ramp_seq(const float p_t, uint8_t *p_dst) {
	const float t = std::clamp(p_t, 0.0f, 1.0f);
	p_dst[0] = (uint8_t)std::clamp((0.05f + t * t * 0.95f) * 255.0f, 0.0f, 255.0f);
	p_dst[1] = (uint8_t)std::clamp((0.02f + t * 0.93f) * 255.0f, 0.0f, 255.0f);
	p_dst[2] = (uint8_t)std::clamp((0.18f + t * 0.62f) * 255.0f, 0.0f, 255.0f);
	p_dst[3] = 255;
}

// Two-hued about a NEUTRAL MIDPOINT: warm for negative, cool for positive, pale at exactly zero. The
// midpoint is the whole point - a signed field on a sequential ramp reads as "more of something" where
// it should read as "the other direction", which is why SIGNED is its own port type.
static inline void ramp_div(const float p_t, uint8_t *p_dst) {
	const float t = std::clamp(p_t, 0.0f, 1.0f);
	const float d = (t - 0.5f) * 2.0f; // -1 .. +1
	const float m = std::fabs(d);
	const float lo = 0.92f - m * 0.30f; // the neutral end, never pure white
	if (d < 0.0f) {
		p_dst[0] = (uint8_t)std::clamp((lo + m * 0.08f) * 255.0f, 0.0f, 255.0f);
		p_dst[1] = (uint8_t)std::clamp((lo - m * 0.42f) * 255.0f, 0.0f, 255.0f);
		p_dst[2] = (uint8_t)std::clamp((lo - m * 0.72f) * 255.0f, 0.0f, 255.0f);
	} else {
		p_dst[0] = (uint8_t)std::clamp((lo - m * 0.66f) * 255.0f, 0.0f, 255.0f);
		p_dst[1] = (uint8_t)std::clamp((lo - m * 0.34f) * 255.0f, 0.0f, 255.0f);
		p_dst[2] = (uint8_t)std::clamp((lo + m * 0.08f) * 255.0f, 0.0f, 255.0f);
	}
	p_dst[3] = 255;
}

// Nearest colour, never interpolated. An index halfway between 3 and 4 is not a colour, it is a bug, so
// the value is ROUNDED to an integer before it selects - not scaled into a gradient.
static inline void index_palette(const float p_value, uint8_t *p_dst) {
	static const uint8_t PAL[16][3] = {
		{ 92, 92, 100 }, { 214, 92, 76 }, { 92, 168, 214 }, { 118, 196, 108 },
		{ 226, 176, 68 }, { 168, 112, 200 }, { 74, 190, 182 }, { 224, 132, 176 },
		{ 148, 148, 60 }, { 96, 120, 208 }, { 200, 120, 60 }, { 120, 200, 160 },
		{ 176, 84, 120 }, { 84, 148, 120 }, { 208, 208, 208 }, { 56, 56, 64 },
	};
	int idx = (int)std::lround((double)p_value);
	if (idx < 0) {
		idx = 0;
	}
	const uint8_t *c = PAL[idx & 15];
	p_dst[0] = c[0];
	p_dst[1] = c[1];
	p_dst[2] = c[2];
	p_dst[3] = 255;
}

// Reserved out-of-range colour, spec 5.2 rule 4. Under a LOCK a value outside the range must not render
// as the endpoint - that trades one silent lie for another - so it renders as itself.
static inline void clamped_px(uint8_t *p_dst) {
	p_dst[0] = 255;
	p_dst[1] = 0;
	p_dst[2] = 220;
	p_dst[3] = 255;
}

PackedByteArray Pasture3DUtil::preview_image_grid(const PackedFloat32Array &p_surface, const int p_gw,
		const int p_gh, const int p_repr, const double p_range_min, const double p_range_max,
		const bool p_mark_clamped) {
	const int n = p_gw * p_gh;
	PackedByteArray out;
	out.resize(n * 4);
	if (p_gw <= 0 || p_gh <= 0) {
		return out;
	}
	uint8_t *dst = out.ptrw();

	// NO_DATA needs no field at all - it is the report that a tap was asked for and not served, so it
	// must render even when the caller has nothing to hand it.
	if (p_repr == PREVIEW_NO_DATA) {
		for (int iz = 0; iz < p_gh; iz++) {
			for (int ix = 0; ix < p_gw; ix++) {
				uint8_t *px = dst + (iz * p_gw + ix) * 4;
				checker_px(ix, iz, px);
				// A diagonal slash, so NO_DATA and an all-zero MASK_ALPHA on the same checkerboard are
				// told apart at a glance rather than by staring at two dim squares.
				if (std::abs(ix - iz) < 2) {
					px[0] = 190;
					px[1] = 90;
					px[2] = 90;
				}
			}
		}
		return out;
	}

	if (p_surface.size() < n) {
		return out;
	}
	const float *src = p_surface.ptr();

	// AUTO means "measure this grid"; an explicit range means the caller has decided, and the caller is
	// where the type rule and the lock live.
	float min_h = (float)p_range_min;
	float max_h = (float)p_range_max;
	const bool measured = !(p_range_max > p_range_min);
	if (measured) {
		min_h = 1e30f;
		max_h = -1e30f;
		for (int i = 0; i < n; i++) {
			const float v = src[i];
			if (!std::isnan(v)) {
				if (v < min_h) min_h = v;
				if (v > max_h) max_h = v;
			}
		}
		if (min_h > max_h) {
			min_h = 0.0f;
			max_h = 1.0f;
		}
	}
	const float h_range = std::max(max_h - min_h, 0.001f);

	// INDEX_PALETTE never normalises - it reads the raw value as an index.
	if (p_repr == PREVIEW_INDEX_PALETTE) {
		for (int i = 0; i < n; i++) {
			const float v = src[i];
			if (std::isnan(v)) {
				checker_px(i % p_gw, i / p_gw, dst + i * 4);
			} else {
				index_palette(v, dst + i * 4);
			}
		}
		return out;
	}

	const bool lit = (p_repr == PREVIEW_HILLSHADE);
	const float lx = -0.57735f;
	const float lz = -0.57735f;
	const float ly = 0.57735f;

	for (int iz = 0; iz < p_gh; iz++) {
		const int zm = std::max(iz - 1, 0) * p_gw;
		const int zp = std::min(iz + 1, p_gh - 1) * p_gw;
		const int row = iz * p_gw;
		for (int ix = 0; ix < p_gw; ix++) {
			const int i = row + ix;
			uint8_t *px = dst + i * 4;
			const float val = src[i];
			if (std::isnan(val)) {
				checker_px(ix, iz, px);
				continue;
			}
			// Rule 4: outside a DECLARED range, say so. Only under an explicit range - an auto range
			// cannot be exceeded by the data it was measured from.
			if (p_mark_clamped && !measured && (val < min_h || val > max_h)) {
				clamped_px(px);
				continue;
			}
			const float norm_h = std::clamp((val - min_h) / h_range, 0.0f, 1.0f);

			float shade = 1.0f;
			if (lit) {
				const int xm = std::max(ix - 1, 0);
				const int xp = std::min(ix + 1, p_gw - 1);
				float vx_p = src[row + xp];
				float vx_m = src[row + xm];
				float vz_p = src[zp + ix];
				float vz_m = src[zm + ix];
				if (std::isnan(vx_p)) vx_p = val;
				if (std::isnan(vx_m)) vx_m = val;
				if (std::isnan(vz_p)) vz_p = val;
				if (std::isnan(vz_m)) vz_m = val;
				const float dx = (vx_p - vx_m) * 0.5f;
				const float dz = (vz_p - vz_m) * 0.5f;
				shade = std::clamp(0.5f + 0.5f * (-dx * lx - dz * lz + ly), 0.1f, 1.0f);
			}

			switch (p_repr) {
				case PREVIEW_MASK_ALPHA: {
					// Tint at alpha = value, composited over the checkerboard HERE rather than left to
					// the caller: a thumbnail is an opaque RGBA8 blit, so an alpha the caller ignores
					// would render a zero mask and a missing mask as the same black square (spec 4.3).
					checker_px(ix, iz, px);
					const float a = std::clamp(norm_h, 0.0f, 1.0f);
					const float tr = 0.98f, tg = 0.66f, tb = 0.13f;
					px[0] = (uint8_t)std::clamp((px[0] / 255.0f * (1.0f - a) + tr * a) * 255.0f, 0.0f, 255.0f);
					px[1] = (uint8_t)std::clamp((px[1] / 255.0f * (1.0f - a) + tg * a) * 255.0f, 0.0f, 255.0f);
					px[2] = (uint8_t)std::clamp((px[2] / 255.0f * (1.0f - a) + tb * a) * 255.0f, 0.0f, 255.0f);
					px[3] = 255;
				} break;
				case PREVIEW_RAMP_SEQ:
					ramp_seq(norm_h, px);
					break;
				case PREVIEW_RAMP_DIV:
					ramp_div(norm_h, px);
					break;
				case PREVIEW_RAW_GRAY: {
					// Absolute 0..1, no lighting and no rescale: the escape hatch for "show me the actual
					// numbers as brightness", so it deliberately ignores the measured range.
					const uint8_t g = (uint8_t)std::clamp(val * 255.0f, 0.0f, 255.0f);
					px[0] = g;
					px[1] = g;
					px[2] = g;
					px[3] = 255;
				} break;
				default: {
					const float lum = norm_h * shade;
					px[0] = (uint8_t)std::clamp((lum * 0.85f + 0.10f) * 255.0f, 0.0f, 255.0f);
					px[1] = (uint8_t)std::clamp((lum * 0.90f + 0.08f) * 255.0f, 0.0f, 255.0f);
					px[2] = (uint8_t)std::clamp((lum * 0.80f + 0.05f) * 255.0f, 0.0f, 255.0f);
					px[3] = 255;
				} break;
			}
		}
	}
	return out;
}

// ---- PATH_GEOM ---------------------------------------------------------------------------------------
//
// The one representation that does not read a grid. A PATH travels as a sideband precisely because
// rasterising it into a wire would fix its resolution at the wire instead of at the consumer, and its
// grid slot is therefore zeros -- which is why PathDrape's thumbnail was black. Drawing the geometry is
// the only honest answer, and it costs zero taps.

// One line into the RGBA8 buffer, Bresenham, clipped. No anti-aliasing: at 128 px a crisp line reads
// better than a soft one, and the vertices below are what carry the detail anyway.
static void path_line_px(uint8_t *p_dst, const int p_gw, const int p_gh, int x0, int y0, int x1, int y1,
		const uint8_t p_r, const uint8_t p_g, const uint8_t p_b) {
	const int dx = std::abs(x1 - x0);
	const int dy = -std::abs(y1 - y0);
	const int sx = x0 < x1 ? 1 : -1;
	const int sy = y0 < y1 ? 1 : -1;
	int err = dx + dy;
	// A degenerate path can put both ends outside; cap the walk so a bad input cannot spin.
	const int guard = (p_gw + p_gh) * 4;
	for (int step = 0; step < guard; step++) {
		if (x0 >= 0 && x0 < p_gw && y0 >= 0 && y0 < p_gh) {
			uint8_t *px = p_dst + (y0 * p_gw + x0) * 4;
			px[0] = p_r;
			px[1] = p_g;
			px[2] = p_b;
			px[3] = 255;
		}
		if (x0 == x1 && y0 == y1) {
			break;
		}
		const int e2 = 2 * err;
		if (e2 >= dy) {
			err += dy;
			x0 += sx;
		}
		if (e2 <= dx) {
			err += dx;
			y0 += sy;
		}
	}
}

PackedByteArray Pasture3DUtil::preview_image_path(const PackedVector2Array &p_points,
		const PackedFloat32Array &p_half_widths, const int p_gw, const int p_gh) {
	const int n = p_gw * p_gh;
	PackedByteArray out;
	if (p_gw <= 0 || p_gh <= 0) {
		return out;
	}
	out.resize(n * 4);
	uint8_t *dst = out.ptrw();
	for (int iz = 0; iz < p_gh; iz++) {
		for (int ix = 0; ix < p_gw; ix++) {
			checker_px(ix, iz, dst + (iz * p_gw + ix) * 4);
		}
	}
	const int pc = p_points.size();
	// Fewer than two vertices is not a path. It is also a NORMAL state -- an unwired or not-yet-baked
	// Road Source -- so it returns the empty checkerboard rather than the NO_DATA slash, which would
	// claim a tap had failed.
	if (pc < 2) {
		return out;
	}
	const Vector2 *pts = p_points.ptr();
	const int hw_count = p_half_widths.size();
	const float *hws = hw_count > 0 ? p_half_widths.ptr() : nullptr;

	// Fitted to the path's OWN bounds, envelope included, not to the brush rect: a 40 m path inside a
	// 2 km footprint would otherwise be three pixels of nothing.
	float min_x = 1e30f, max_x = -1e30f, min_z = 1e30f, max_z = -1e30f;
	for (int i = 0; i < pc; i++) {
		const float hw = hws ? hws[std::min(i, hw_count - 1)] : 1.0f;
		const float pad = std::max(hw, 0.0f);
		min_x = std::min(min_x, (float)pts[i].x - pad);
		max_x = std::max(max_x, (float)pts[i].x + pad);
		min_z = std::min(min_z, (float)pts[i].y - pad);
		max_z = std::max(max_z, (float)pts[i].y + pad);
	}
	// One scale for both axes, so the drawing is not stretched -- a resampled path's even spacing is a
	// thing the author is looking FOR, and anisotropic scaling would hide it.
	const float span = std::max(std::max(max_x - min_x, max_z - min_z), 0.001f);
	const float margin = 6.0f;
	const float scale = (std::min(p_gw, p_gh) - 2.0f * margin) / span;
	const float cx = 0.5f * (min_x + max_x);
	const float cz = 0.5f * (min_z + max_z);

	// World XZ to pixel. Z grows downward in the image, which matches how the brush footprint is drawn
	// everywhere else in the editor.
	auto to_px = [&](const float wx, const float wz, int &ox, int &oy) {
		ox = (int)std::lround(p_gw * 0.5f + (wx - cx) * scale);
		oy = (int)std::lround(p_gh * 0.5f + (wz - cz) * scale);
	};

	// ---- the width envelope, first so the centreline draws over it ----
	// Offset each vertex along the segment normal. Per-vertex rather than a true mitred offset: at 128 px
	// the difference is invisible, and a mitre that folds on a tight corner would draw a false spike.
	for (int pass = 0; pass < 2; pass++) {
		const float side = pass == 0 ? 1.0f : -1.0f;
		int prev_x = 0, prev_y = 0;
		for (int i = 0; i < pc; i++) {
			const int a = std::max(i - 1, 0);
			const int b = std::min(i + 1, pc - 1);
			float tx = (float)(pts[b].x - pts[a].x);
			float tz = (float)(pts[b].y - pts[a].y);
			const float tl = std::sqrt(tx * tx + tz * tz);
			if (tl > 1e-6f) {
				tx /= tl;
				tz /= tl;
			} else {
				tx = 1.0f;
				tz = 0.0f;
			}
			const float hw = hws ? hws[std::min(i, hw_count - 1)] : 1.0f;
			const float ox = (float)pts[i].x + (-tz) * hw * side;
			const float oz = (float)pts[i].y + (tx) * hw * side;
			int px_x, px_y;
			to_px(ox, oz, px_x, px_y);
			if (i > 0) {
				path_line_px(dst, p_gw, p_gh, prev_x, prev_y, px_x, px_y, 90, 120, 165);
			}
			prev_x = px_x;
			prev_y = px_y;
		}
	}

	// ---- the centreline ----
	int prev_x = 0, prev_y = 0;
	for (int i = 0; i < pc; i++) {
		int px_x, px_y;
		to_px((float)pts[i].x, (float)pts[i].y, px_x, px_y);
		if (i > 0) {
			path_line_px(dst, p_gw, p_gh, prev_x, prev_y, px_x, px_y, 235, 235, 240);
		}
		prev_x = px_x;
		prev_y = px_y;
	}

	// ---- the vertices, last so they sit on top ----
	// A 3x3 dot. The vertex COUNT and spacing are what a Path Resample is judged by, so they have to
	// survive the drawing rather than be implied by it.
	for (int i = 0; i < pc; i++) {
		int px_x, px_y;
		to_px((float)pts[i].x, (float)pts[i].y, px_x, px_y);
		for (int dy = -1; dy <= 1; dy++) {
			for (int dx = -1; dx <= 1; dx++) {
				const int x = px_x + dx;
				const int y = px_y + dy;
				if (x < 0 || x >= p_gw || y < 0 || y >= p_gh) {
					continue;
				}
				uint8_t *px = dst + (y * p_gw + x) * 4;
				px[0] = 250;
				px[1] = 180;
				px[2] = 60;
				px[3] = 255;
			}
		}
	}
	return out;
}

// Back-compat wrapper. Every existing caller asked one of two questions and this keeps asking them.
PackedByteArray Pasture3DUtil::hillshade_image_grid(const PackedFloat32Array &p_surface, const int p_gw,
		const int p_gh, const bool p_is_mask) {
	return preview_image_grid(p_surface, p_gw, p_gh,
			p_is_mask ? PREVIEW_MASK_ALPHA : PREVIEW_HILLSHADE, 0.0, 0.0, false);
}

PackedFloat32Array Pasture3DUtil::resample_grid(const PackedFloat32Array &p_src, const int p_src_w,
		const int p_src_h, const int p_dst_w, const int p_dst_h) {
	int n_dst = p_dst_w * p_dst_h;
	PackedFloat32Array out;
	out.resize(n_dst);
	if (p_src.is_empty() || p_src_w <= 0 || p_src_h <= 0 || p_dst_w <= 0 || p_dst_h <= 0) {
		return out;
	}

	const float *src = p_src.ptr();
	float *dst = out.ptrw();

	for (int iz = 0; iz < p_dst_h; iz++) {
		float src_z = (float(iz) / float(std::max(p_dst_h - 1, 1))) * float(p_src_h - 1);
		int z0 = (int)std::floor(src_z);
		int z1 = std::min(z0 + 1, p_src_h - 1);
		float tz = src_z - float(z0);
		int row = iz * p_dst_w;

		for (int ix = 0; ix < p_dst_w; ix++) {
			float src_x = (float(ix) / float(std::max(p_dst_w - 1, 1))) * float(p_src_w - 1);
			int x0 = (int)std::floor(src_x);
			int x1 = std::min(x0 + 1, p_src_w - 1);
			float tx = src_x - float(x0);

			float v00 = src[z0 * p_src_w + x0];
			float v10 = src[z0 * p_src_w + x1];
			float v01 = src[z1 * p_src_w + x0];
			float v11 = src[z1 * p_src_w + x1];

			if (std::isnan(v00)) v00 = 0.0f;
			if (std::isnan(v10)) v10 = 0.0f;
			if (std::isnan(v01)) v01 = 0.0f;
			if (std::isnan(v11)) v11 = 0.0f;

			float v0 = v00 + (v10 - v00) * tx;
			float v1 = v01 + (v11 - v01) * tx;
			dst[row + ix] = v0 + (v1 - v0) * tz;
		}
	}
	return out;
}

PackedFloat32Array Pasture3DUtil::sample_brush_input(const int p_w, const int p_h, const Rect2 &p_rect) {
	int n = p_w * p_h;
	PackedFloat32Array out;
	out.resize(n);
	if (p_w <= 0 || p_h <= 0) {
		return out;
	}

	float *dst = out.ptrw();
	float radius = std::min(p_rect.size.x, p_rect.size.y) * 0.40f;
	float cx = p_rect.position.x + p_rect.size.x * 0.5f;
	float cz = p_rect.position.y + p_rect.size.y * 0.5f;
	const float pi = 3.14159265358979323846f;

	for (int iz = 0; iz < p_h; iz++) {
		int row = iz * p_w;
		float wz = p_rect.position.y + (float(iz) + 0.5f) / float(p_h) * p_rect.size.y;
		for (int ix = 0; ix < p_w; ix++) {
			float wx = p_rect.position.x + (float(ix) + 0.5f) / float(p_w) * p_rect.size.x;
			float dx = wx - cx;
			float dz = wz - cz;
			float dist = std::sqrt(dx * dx + dz * dz);
			float t = std::clamp(dist / radius, 0.0f, 1.0f);
			float h = (t < 1.0f) ? (0.5f * (1.0f + std::cos(t * pi)) * 25.0f) : 0.0f;
			dst[row + ix] = h;
		}
	}
	return out;
}

///////////////////////////
// Protected Functions
///////////////////////////

int Pasture3DUtil::gd_graph_gpu_threshold() {
	return graph_gpu_threshold();
}

PackedColorArray Pasture3DUtil::color_ramp_cells(const PackedFloat32Array &p_field, const PackedFloat32Array &p_stops,
		const int p_n, const int p_mode, const int p_space, const double p_in_min, const double p_in_max,
		const int p_repeat) {
	PackedColorArray out;
	const int n = std::max(0, std::min(p_n, (int)p_field.size()));
	out.resize(n);
	if (n == 0) {
		return out;
	}
	const int stops = (int)p_stops.size() / 5;
	const float *sp = stops > 0 ? p_stops.ptr() : nullptr;
	const float *src = p_field.ptr();
	const double span = p_in_max - p_in_min;
	Color *dst = out.ptrw();
	Pasture3DThreadPool::parallel_for_elements(n, 1024, [&](int i0, int i1) {
		for (int i = i0; i < i1; i++) {
			const float x = src[i];
			double t = 0.0;
			if (std::isfinite(x)) {
				t = std::abs(span) > 1.0e-9 ? ((double)x - p_in_min) / span : 0.0;
				t = p3d_repeat(p_repeat, t);
			}
			if (stops <= 0) {
				const float g = (float)t;
				dst[i] = Color(g, g, g, 1.0f);
				continue;
			}
			const P3DRampColor c = p3d_ramp_sample(sp, stops, p_mode, p_space, (float)t);
			dst[i] = Color(c.r, c.g, c.b, c.a);
		}
	});
	return out;
}

PackedColorArray Pasture3DUtil::color_blend_cells(const Variant &p_a, const Variant &p_b,
		const PackedFloat32Array &p_mask, const int p_n, const int p_mode, const double p_strength,
		const Color &p_fallback_a, const Color &p_fallback_b) {
	PackedColorArray out;
	const int n = std::max(0, p_n);
	out.resize(n);
	if (n == 0) {
		return out;
	}
	// Uniform inputs are read once; arrays are read per cell with the fallback past their end.
	const bool a_arr = p_a.get_type() == Variant::PACKED_COLOR_ARRAY;
	const bool b_arr = p_b.get_type() == Variant::PACKED_COLOR_ARRAY;
	const PackedColorArray aa = a_arr ? (PackedColorArray)p_a : PackedColorArray();
	const PackedColorArray ba = b_arr ? (PackedColorArray)p_b : PackedColorArray();
	const Color au = p_a.get_type() == Variant::COLOR ? (Color)p_a : p_fallback_a;
	const Color bu = p_b.get_type() == Variant::COLOR ? (Color)p_b : p_fallback_b;
	const int an = (int)aa.size();
	const int bn = (int)ba.size();
	const Color *ap = an > 0 ? aa.ptr() : nullptr;
	const Color *bp = bn > 0 ? ba.ptr() : nullptr;
	const int mn = (int)p_mask.size();
	const float *mp = mn > 0 ? p_mask.ptr() : nullptr;
	const float strength = (float)std::clamp(p_strength, 0.0, 1.0);
	Color *dst = out.ptrw();
	auto c01 = [](float x) { return std::clamp(x, 0.0f, 1.0f); };
	auto screen = [](float x, float y) { return 1.0f - (1.0f - x) * (1.0f - y); };
	auto overlay = [](float x, float y) {
		return x < 0.5f ? 2.0f * x * y : 1.0f - 2.0f * (1.0f - x) * (1.0f - y);
	};
	Pasture3DThreadPool::parallel_for_elements(n, 1024, [&](int i0, int i1) {
		for (int i = i0; i < i1; i++) {
			const Color ca = a_arr ? (i < an ? ap[i] : p_fallback_a) : au;
			const Color cb = b_arr ? (i < bn ? bp[i] : p_fallback_b) : bu;
			float m = 0.0f;
			if (i < mn && std::isfinite(mp[i])) {
				m = c01(mp[i]) * strength;
			}
			Color f;
			switch (p_mode) {
				case 1: // ADD
					f = Color(c01(ca.r + cb.r), c01(ca.g + cb.g), c01(ca.b + cb.b), ca.a);
					break;
				case 2: // SUB
					f = Color(c01(ca.r - cb.r), c01(ca.g - cb.g), c01(ca.b - cb.b), ca.a);
					break;
				case 3: // MUL
					f = Color(c01(ca.r * cb.r), c01(ca.g * cb.g), c01(ca.b * cb.b), ca.a);
					break;
				case 4: // SCREEN
					f = Color(c01(screen(ca.r, cb.r)), c01(screen(ca.g, cb.g)), c01(screen(ca.b, cb.b)), ca.a);
					break;
				case 5: // OVERLAY
					f = Color(c01(overlay(ca.r, cb.r)), c01(overlay(ca.g, cb.g)), c01(overlay(ca.b, cb.b)), ca.a);
					break;
				default: // MIX is B outright, alpha included.
					f = cb;
					break;
			}
			dst[i] = ca.lerp(f, m);
		}
	});
	return out;
}

void Pasture3DUtil::gd_set_max_threads(const int p_count) {
	Pasture3DThreadPool::s_max_threads.store(MAX(p_count, 0), std::memory_order_relaxed);
}

int Pasture3DUtil::gd_get_max_threads() {
	return Pasture3DThreadPool::s_max_threads.load(std::memory_order_relaxed);
}

int64_t Pasture3DUtil::gd_parallel_dispatch_count() {
	return Pasture3DThreadPool::s_dispatches.load(std::memory_order_relaxed);
}

void Pasture3DUtil::_bind_methods() {
	// Control map converters
	ClassDB::bind_static_method("Pasture3DUtil", D_METHOD("graph_gpu_threshold"), &gd_graph_gpu_threshold);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("color_ramp_cells", "field", "stops", "n", "mode", "space", "in_min", "in_max", "repeat"),
			&Pasture3DUtil::color_ramp_cells);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("color_blend_cells", "a", "b", "mask", "n", "mode", "strength", "fallback_a", "fallback_b"),
			&Pasture3DUtil::color_blend_cells);
	ClassDB::bind_static_method("Pasture3DUtil", D_METHOD("set_max_threads", "count"), &gd_set_max_threads);
	ClassDB::bind_static_method("Pasture3DUtil", D_METHOD("get_max_threads"), &gd_get_max_threads);
	ClassDB::bind_static_method("Pasture3DUtil", D_METHOD("parallel_dispatch_count"), &gd_parallel_dispatch_count);
	ClassDB::bind_static_method("Pasture3DUtil", D_METHOD("as_float", "value"), &as_float);
	ClassDB::bind_static_method("Pasture3DUtil", D_METHOD("as_uint", "value"), &as_uint);
	ClassDB::bind_static_method("Pasture3DUtil", D_METHOD("get_base", "pixel"), &gd_get_base);
	ClassDB::bind_static_method("Pasture3DUtil", D_METHOD("enc_base", "base"), &gd_enc_base);
	ClassDB::bind_static_method("Pasture3DUtil", D_METHOD("get_overlay", "pixel"), &gd_get_overlay);
	ClassDB::bind_static_method("Pasture3DUtil", D_METHOD("enc_overlay", "overlay"), &gd_enc_overlay);
	ClassDB::bind_static_method("Pasture3DUtil", D_METHOD("get_blend", "pixel"), &gd_get_blend);
	ClassDB::bind_static_method("Pasture3DUtil", D_METHOD("enc_blend", "blend"), &gd_enc_blend);
	ClassDB::bind_static_method("Pasture3DUtil", D_METHOD("get_uv_rotation", "pixel"), &gd_get_uv_rotation);
	ClassDB::bind_static_method("Pasture3DUtil", D_METHOD("enc_uv_rotation", "rotation"), &gd_enc_uv_rotation);
	ClassDB::bind_static_method("Pasture3DUtil", D_METHOD("get_uv_scale", "pixel"), &gd_get_uv_scale);
	ClassDB::bind_static_method("Pasture3DUtil", D_METHOD("enc_uv_scale", "scale"), &gd_enc_uv_scale);
	ClassDB::bind_static_method("Pasture3DUtil", D_METHOD("is_hole", "pixel"), &gd_is_hole);
	ClassDB::bind_static_method("Pasture3DUtil", D_METHOD("enc_hole", "pixel"), &enc_hole);
	ClassDB::bind_static_method("Pasture3DUtil", D_METHOD("is_nav", "pixel"), &gd_is_nav);
	ClassDB::bind_static_method("Pasture3DUtil", D_METHOD("enc_nav", "pixel"), &enc_nav);
	ClassDB::bind_static_method("Pasture3DUtil", D_METHOD("is_auto", "pixel"), &gd_is_auto);
	ClassDB::bind_static_method("Pasture3DUtil", D_METHOD("enc_auto", "pixel"), &enc_auto);

	// String functions
	ClassDB::bind_static_method("Pasture3DUtil", D_METHOD("filename_to_location", "filename"), &Pasture3DUtil::filename_to_location);
	ClassDB::bind_static_method("Pasture3DUtil", D_METHOD("location_to_filename", "region_location"), &Pasture3DUtil::location_to_filename);
	ClassDB::bind_static_method("Pasture3DUtil", D_METHOD("location_to_layer_filename", "region_location"), &Pasture3DUtil::location_to_layer_filename);

	// Image handling
	// Water bodies
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("build_pool_mesh", "polygon", "min", "spacing", "grid_w", "grid_h"),
			&Pasture3DUtil::build_pool_mesh);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("build_inside_mask", "polygon", "min", "spacing", "grid_w", "grid_h"),
			&Pasture3DUtil::build_inside_mask);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("build_shore_sdf", "polygon", "min", "texel", "texels", "range",
					"exact_band", "half_float", "sqrt_encoding"),
			&Pasture3DUtil::build_shore_sdf, DEFVAL(2), DEFVAL(true), DEFVAL(false));
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("classify_shore_tiles", "polygon", "origin", "tile", "count", "margin"),
			&Pasture3DUtil::classify_shore_tiles);

	// Image handling
	ClassDB::bind_static_method("Pasture3DUtil", D_METHOD("black_to_alpha", "image"), &Pasture3DUtil::black_to_alpha);
	ClassDB::bind_static_method("Pasture3DUtil", D_METHOD("get_min_max", "image"), &Pasture3DUtil::get_min_max);
	ClassDB::bind_static_method("Pasture3DUtil", D_METHOD("get_thumbnail", "image", "size"), &Pasture3DUtil::get_thumbnail, DEFVAL(V2I(256)));
	ClassDB::bind_static_method("Pasture3DUtil", D_METHOD("get_filled_image", "size", "color", "create_mipmaps", "format"), &Pasture3DUtil::get_filled_image);
	ClassDB::bind_static_method("Pasture3DUtil", D_METHOD("load_image", "file_name", "cache_mode", "r16_height_range", "r16_size"), &Pasture3DUtil::load_image, DEFVAL(ResourceLoader::CACHE_MODE_IGNORE), DEFVAL(Vector2(0.f, 255.f)), DEFVAL(V2I_ZERO));
	ClassDB::bind_static_method("Pasture3DUtil", D_METHOD("pack_image", "src_rgb", "src_a", "src_ao", "invert_green", "invert_alpha", "normalize_alpha", "alpha_channel", "ao_channel"), &Pasture3DUtil::pack_image, DEFVAL(false), DEFVAL(false), DEFVAL(false), DEFVAL(0), DEFVAL(0));
	ClassDB::bind_static_method("Pasture3DUtil", D_METHOD("luminance_to_height", "src_rgb"), &Pasture3DUtil::luminance_to_height);

	// Terrain graph — the native cell-run evaluator, for the parity gate.
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("graph_cell_eval_grid", "program", "gw", "gh", "rect"),
			&Pasture3DUtil::graph_cell_eval_grid);
	// Terrain graph — the op vocabulary (op tag -> GraphCellOpType id), so GDScript stops hand-typing it.
	ClassDB::bind_static_method("Pasture3DUtil", D_METHOD("graph_op_ids"), &Pasture3DUtil::graph_op_ids);
	// Terrain graph — the native whole-graph evaluator (grid-pass interleave).
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("graph_eval_grid", "program", "gw", "gh", "rect", "input"),
			&Pasture3DUtil::graph_eval_grid);
	// Terrain graph — the whole-graph evaluator with the native freeze reports ({field, frozen}).
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("graph_eval_grid_frozen", "program", "gw", "gh", "rect", "input"),
			&Pasture3DUtil::graph_eval_grid_frozen);
	// Terrain graph — single-pass multi-tap; one eval, several node buffers keyed by slot (inline previews).
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("graph_eval_grid_taps", "program", "gw", "gh", "rect", "input", "tap_slots",
					"tap_channels"),
			&Pasture3DUtil::graph_eval_grid_taps, DEFVAL(PackedInt32Array()));
	// Terrain graph — the GPU whole-graph evaluator (RenderingDevice); empty return => unavailable/failed.
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("graph_eval_grid_gpu", "program", "gw", "gh", "rect", "input"),
			&Pasture3DUtil::graph_eval_grid_gpu);
	// Terrain graph — the shared distance metric and repeat modes, for GraphDistanceMetricGate only.
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("graph_distance_metric_grid", "metric", "gw", "gh", "rect", "a", "b"),
			&Pasture3DUtil::graph_distance_metric_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("graph_repeat_values", "mode", "values"),
			&Pasture3DUtil::graph_repeat_values);
	// Terrain graph — the Erosion SOLVER node's stream-power solve (native erosion_solve); returns
	// { ok, z, flow, ero, dep, wet } or { ok:false }.
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("erosion_solve_grid", "z", "gw", "gh", "cell_size", "params", "erodability"),
			&Pasture3DUtil::erosion_solve_grid);
	// Terrain graph — Hydraulic Erosion solver (C++ native, GPU, and best 3-tier router).
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("erosion_hydraulic_solve_grid", "surface", "gw", "gh", "rect", "params"),
			&Pasture3DUtil::erosion_hydraulic_solve_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("hydraulic_particle_solve_grid", "surface", "gw", "gh", "rect", "params"),
			&Pasture3DUtil::hydraulic_particle_solve_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("hydraulic_stream_log_solve_grid", "surface", "gw", "gh", "rect", "params"),
			&Pasture3DUtil::hydraulic_stream_log_solve_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("hydraulic_saleve_solve_grid", "surface", "gw", "gh", "rect", "params"),
			&Pasture3DUtil::hydraulic_saleve_solve_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("saleve_stream_power_solve_grid", "surface", "gw", "gh", "rect", "params"),
			&Pasture3DUtil::saleve_stream_power_solve_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("mountain_cone_generate_grid", "gw", "gh", "rect", "params"),
			&Pasture3DUtil::mountain_cone_generate_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("mountain_cone_generate_grid_best", "gw", "gh", "rect", "params"),
			&Pasture3DUtil::mountain_cone_generate_grid_best);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("mountain_cone_generate_grid_gpu", "gw", "gh", "rect", "params"),
			&Pasture3DUtil::mountain_cone_generate_grid_gpu);

	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("mountain_inselberg_generate_grid", "gw", "gh", "rect", "params"),
			&Pasture3DUtil::mountain_inselberg_generate_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("mountain_inselberg_generate_grid_best", "gw", "gh", "rect", "params"),
			&Pasture3DUtil::mountain_inselberg_generate_grid_best);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("mountain_inselberg_generate_grid_gpu", "gw", "gh", "rect", "params"),
			&Pasture3DUtil::mountain_inselberg_generate_grid_gpu);

	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("mountain_range_radial_generate_grid", "gw", "gh", "rect", "params"),
			&Pasture3DUtil::mountain_range_radial_generate_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("mountain_range_radial_generate_grid_best", "gw", "gh", "rect", "params"),
			&Pasture3DUtil::mountain_range_radial_generate_grid_best);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("mountain_range_radial_generate_grid_gpu", "gw", "gh", "rect", "params"),
			&Pasture3DUtil::mountain_range_radial_generate_grid_gpu);

	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("mountain_tibesti_generate_grid", "gw", "gh", "rect", "params"),
			&Pasture3DUtil::mountain_tibesti_generate_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("mountain_tibesti_generate_grid_best", "gw", "gh", "rect", "params"),
			&Pasture3DUtil::mountain_tibesti_generate_grid_best);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("mountain_tibesti_generate_grid_gpu", "gw", "gh", "rect", "params"),
			&Pasture3DUtil::mountain_tibesti_generate_grid_gpu);

	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("mountain_stump_generate_grid", "gw", "gh", "rect", "params"),
			&Pasture3DUtil::mountain_stump_generate_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("mountain_stump_generate_grid_best", "gw", "gh", "rect", "params"),
			&Pasture3DUtil::mountain_stump_generate_grid_best);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("mountain_stump_generate_grid_gpu", "gw", "gh", "rect", "params"),
			&Pasture3DUtil::mountain_stump_generate_grid_gpu);

	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("shattered_peak_generate_grid", "gw", "gh", "rect", "params"),
			&Pasture3DUtil::shattered_peak_generate_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("shattered_peak_generate_grid_best", "gw", "gh", "rect", "params"),
			&Pasture3DUtil::shattered_peak_generate_grid_best);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("shattered_peak_generate_grid_gpu", "gw", "gh", "rect", "params"),
			&Pasture3DUtil::shattered_peak_generate_grid_gpu);

	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("caldera_generate_grid", "gw", "gh", "rect", "params"),
			&Pasture3DUtil::caldera_generate_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("caldera_generate_grid_best", "gw", "gh", "rect", "params"),
			&Pasture3DUtil::caldera_generate_grid_best);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("caldera_generate_grid_gpu", "gw", "gh", "rect", "params"),
			&Pasture3DUtil::caldera_generate_grid_gpu);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("erosion_hydraulic_solve_grid_gpu", "surface", "gw", "gh", "rect", "params"),
			&Pasture3DUtil::erosion_hydraulic_solve_grid_gpu);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("erosion_hydraulic_solve_grid_best", "surface", "gw", "gh", "rect", "params"),
			&Pasture3DUtil::erosion_hydraulic_solve_grid_best);
	// Terrain graph — Hydrology solvers (Depression Filling, Lake Flooding, Stream Extraction).
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("depression_filling_grid", "surface", "gw", "gh", "rect", "epsilon_slope", "fill_depth_limit", "amount"),
			&Pasture3DUtil::depression_filling_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("lake_flooding_grid", "surface", "gw", "gh", "rect", "flood_mode", "water_elevation", "flood_percent", "shoreline_width"),
			&Pasture3DUtil::lake_flooding_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("stream_extraction_grid", "surface", "gw", "gh", "rect", "min_catchment_cells", "carve_depth", "channel_width", "bank_falloff"),
			&Pasture3DUtil::stream_extraction_grid);
	// Terrain graph — Geomorphology & Structural Shaping (Thermal Erosion, Talus Projection, Spectral Equalizer, Curvature, Warp).
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("dla_grow_field", "params"),
			&Pasture3DUtil::dla_grow_field);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("dla_rng_probe", "seed", "count", "dev"),
			&Pasture3DUtil::dla_rng_probe);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("erosion_thermal_solve_grid", "surface", "hardness", "gw", "gh", "rect", "talus_angle_deg", "iterations", "settling_rate"),
			&Pasture3DUtil::erosion_thermal_solve_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("transform_grid", "surface", "gw", "gh", "rect", "offset", "rotation_deg", "scale", "pivot", "edge_mode", "amount"),
			&Pasture3DUtil::transform_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("distance_transform_grid", "mask", "gw", "gh", "rect", "threshold", "direction", "metric", "units", "max_distance"),
			&Pasture3DUtil::distance_transform_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("expand_shrink_grid", "surface", "mask", "gw", "gh", "rect", "mode", "radius_m", "kernel", "iterations", "amount"),
			&Pasture3DUtil::expand_shrink_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("ridge_sharpen_grid", "surface", "gw", "gh", "rect", "radius_m", "amount"),
			&Pasture3DUtil::ridge_sharpen_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("box_mean_grid", "surface", "gw", "gh", "rect", "radius_m"),
			&Pasture3DUtil::box_mean_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("relative_elevation_grid", "surface", "gw", "gh", "rect", "radius_m", "units"),
			&Pasture3DUtil::relative_elevation_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("smooth_fill_grid", "surface", "mask", "gw", "gh", "rect", "mode", "radius_m", "k", "amount"),
			&Pasture3DUtil::smooth_fill_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("warp_downslope_grid", "surface", "mask", "gw", "gh", "rect", "displacement_m", "radius_m", "reverse", "amount"),
			&Pasture3DUtil::warp_downslope_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("displace_grid", "surface", "dx", "dy", "mask", "gw", "gh", "rect", "scale", "amount", "direction"),
			&Pasture3DUtil::displace_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("recast_canyon_grid", "surface", "noise", "gw", "gh", "cut_height", "floor_height", "gamma", "amount"),
			&Pasture3DUtil::recast_canyon_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("recast_cliff_grid", "surface", "gw", "gh", "rect", "talus_angle_deg", "radius_m", "amplitude", "gain", "direction_deg", "direction_spread_deg", "amount"),
			&Pasture3DUtil::recast_cliff_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("talus_projection_grid", "surface", "mask", "gw", "gh", "rect", "talus_angle_deg", "iterations", "transfer_rate", "amount"),
			&Pasture3DUtil::talus_projection_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("spectral_equalizer_grid", "surface", "mask", "gw", "gh", "macro_gain", "meso_gain", "micro_gain", "macro_passes", "meso_passes", "amount"),
			&Pasture3DUtil::spectral_equalizer_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("path_query_grid", "points", "widths", "gw", "gh", "rect", "unreachable",
					"max_distance", "heights", "part_starts"),
			&Pasture3DUtil::path_query_grid, DEFVAL(PackedFloat32Array()), DEFVAL(PackedInt32Array()));
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("path_geom_locate", "points", "at", "widths"),
			&Pasture3DUtil::path_geom_locate, DEFVAL(PackedFloat32Array()));
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("path_geom_locate_brute", "points", "at", "widths"),
			&Pasture3DUtil::path_geom_locate_brute, DEFVAL(PackedFloat32Array()));
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("road_plan_nearest", "plan", "cum", "at"),
			&Pasture3DUtil::road_plan_nearest);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("path_carve_grid", "points", "widths", "heights", "closed", "surface", "gw", "gh",
					"rect", "profile", "params", "part_starts"),
			&Pasture3DUtil::path_carve_grid, DEFVAL(PackedInt32Array()));
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("leveler_grid", "points", "widths", "closed", "height", "mask", "gw", "gh", "rect",
					"lut", "params", "part_starts"),
			&Pasture3DUtil::leveler_grid, DEFVAL(PackedInt32Array()));
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("coastal_erosion_grid", "height", "exposure", "gw", "gh", "rect", "params"),
			&Pasture3DUtil::coastal_erosion_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("islet_scatter_grid", "height", "exposure", "gw", "gh", "rect", "params"),
			&Pasture3DUtil::islet_scatter_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("shore_character_grid", "height", "exposure", "gw", "gh", "rect", "params"),
			&Pasture3DUtil::shore_character_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("wave_exposure_grid", "height", "gw", "gh", "rect", "params"),
			&Pasture3DUtil::wave_exposure_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("coast_profile_grid", "points", "cliff", "gw", "gh", "rect", "params"),
			&Pasture3DUtil::coast_profile_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("slope_grid", "surface", "gw", "gh", "rect", "params"), &Pasture3DUtil::slope_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("mask_feather_grid", "mask", "gw", "gh", "rect", "params"), &Pasture3DUtil::mask_feather_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("path_range_grid", "points", "heights", "closed", "base", "amount", "gw", "gh", "rect", "params",
					"part_starts"),
			&Pasture3DUtil::path_range_grid, DEFVAL(PackedInt32Array()));
	ClassDB::bind_static_method("Pasture3DUtil", D_METHOD("range_splines_solve", "outline", "closed", "params"),
			&Pasture3DUtil::range_splines_solve);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("path_mask_grid", "points", "widths", "closed", "gw", "gh", "rect", "width_scale",
					"feather", "invert", "part_starts"),
			&Pasture3DUtil::path_mask_grid, DEFVAL(PackedInt32Array()));
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("layer_footprint_profile", "points", "widths", "closed", "gw", "gh", "min_x", "min_z", "vs",
					"margin"),
			&Pasture3DUtil::layer_footprint_profile);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("layer_region_profile", "regions", "region_world", "gw", "gh", "min_x", "min_z", "vs",
					"margin"),
			&Pasture3DUtil::layer_region_profile);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("layer_base_filter", "result", "below", "eps", "hold_every"),
			&Pasture3DUtil::layer_base_filter);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("grid_changed_bounds", "a", "b", "gw"), &Pasture3DUtil::grid_changed_bounds);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("stale_serve_worst", "zo", "z", "cache", "cache_z"), &Pasture3DUtil::stale_serve_worst);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("path_drape_solve", "points", "existing_heights", "closed", "grid", "gw", "gh",
					"rect", "offset", "force_downhill", "min_drop"),
			&Pasture3DUtil::path_drape_solve);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("path_width_field_solve", "points", "existing_widths", "field", "gw", "gh",
					"rect", "field_min", "field_max", "half_width_min", "half_width_max",
					"curve_lut", "scale_existing", "min_half_width"),
			&Pasture3DUtil::path_width_field_solve, DEFVAL(PackedFloat32Array()), DEFVAL(false), DEFVAL(0.5));
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("path_from_flow_solve", "flow", "surface", "gw", "gh", "rect", "seed_mode",
					"seed_point", "seed_radius", "min_flow", "step_cells", "max_points",
					"half_width"),
			&Pasture3DUtil::path_from_flow_solve);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("path_resample_solve", "points", "widths", "heights", "closed", "method",
					"step", "close"),
			&Pasture3DUtil::path_resample_solve, DEFVAL(false));
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("path_smooth_solve", "points", "widths", "heights", "closed", "window",
					"intensity", "inertia", "pin_ends"),
			&Pasture3DUtil::path_smooth_solve, DEFVAL(true));
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("path_decimate_solve", "points", "widths", "heights", "closed", "target_points",
					"min_area"),
			&Pasture3DUtil::path_decimate_solve, DEFVAL(0.0));
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("path_fractalize_solve", "points", "widths", "heights", "closed", "orientation",
					"wavelength", "lacunarity", "iterations", "sigma", "persistence", "seed",
					"pin_ends"),
			&Pasture3DUtil::path_fractalize_solve, DEFVAL(true));
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("path_meanderize_solve", "points", "widths", "heights", "closed", "wavelength",
					"amplitude", "ratio", "noise_ratio", "seed", "iterations", "min_segment_length",
					"edge_divisions", "remove_loops", "pin_ends"),
			&Pasture3DUtil::path_meanderize_solve, DEFVAL(true));
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("path_width_solve", "points", "existing_widths", "closed", "mode", "half_width",
					"along_lut", "min_half_width"),
			&Pasture3DUtil::path_width_solve, DEFVAL(PackedFloat32Array()), DEFVAL(0.1));
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("road_grade_grid", "height", "gw", "gh", "min_x", "min_z", "vs", "plan", "align_ds",
					"align_s0", "align_z", "align_bank", "half_width", "shoulder", "verge", "suppress",
					"opts"),
			&Pasture3DUtil::road_grade_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("road_align_solve", "ground", "ds", "max_grade", "opts"),
			&Pasture3DUtil::road_align_solve, DEFVAL(Dictionary()));
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("road_align_solve_with_plan", "plan", "ground", "ds", "max_grade", "design_speed", "max_superelevation", "opts"),
			&Pasture3DUtil::road_align_solve_with_plan, DEFVAL(Dictionary()));
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("road_plan_curvature", "plan"),
			&Pasture3DUtil::road_plan_curvature);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("road_plan_curvature_along", "plan", "cum", "ds", "n"),
			&Pasture3DUtil::road_plan_curvature_along);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("road_superelevation", "curvature", "design_speed", "max_superelevation", "ds", "transition_length", "mountain_banking_cap"),
			&Pasture3DUtil::road_superelevation, DEFVAL(25.0), DEFVAL(-1.0));
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("road_plan_point_at", "plan", "cum", "s"),
			&Pasture3DUtil::road_plan_point_at);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("road_plan_tangent_at", "plan", "cum", "s", "h"),
			&Pasture3DUtil::road_plan_tangent_at, DEFVAL(0.5));
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("resample_plan", "plan", "cum", "ds", "n_s"),
			&Pasture3DUtil::resample_plan);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("road_mesh_build_chunk", "plan", "cum", "align_ds", "align_z", "align_bank", "from", "to", "half", "shoulder", "crown", "lod", "lift", "align_s0", "crown_mode", "max_bank", "left_kerb", "right_kerb", "kerb_width", "kerb_height", "kerb_rumble_pitch", "kerb_rumble_depth", "section"),
			&Pasture3DUtil::road_mesh_build_chunk, DEFVAL(0), DEFVAL(0.02), DEFVAL(0.0), DEFVAL(0), DEFVAL(0.0), DEFVAL(0), DEFVAL(0), DEFVAL(0.8), DEFVAL(0.08), DEFVAL(0.4), DEFVAL(0.02), DEFVAL(Dictionary()));
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("road_mesh_build_apron", "center", "radius", "plan", "cum", "align_ds", "align_z", "align_bank", "crown", "segments", "lift", "align_s0"),
			&Pasture3DUtil::road_mesh_build_apron, DEFVAL(24), DEFVAL(0.02), DEFVAL(0.0));
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("road_mesh_build_terminus_apron", "plan", "cum", "align_ds", "align_z", "align_bank", "s_end", "half", "shoulder", "crown", "is_start", "apron_length", "apron_drop", "rings_count", "lift", "align_s0", "crown_mode", "max_bank", "roundness"),
			&Pasture3DUtil::road_mesh_build_terminus_apron, DEFVAL(false), DEFVAL(2.5), DEFVAL(0.08), DEFVAL(4), DEFVAL(0.0), DEFVAL(0.0), DEFVAL(0), DEFVAL(0.0), DEFVAL(0.5));
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("float_to_mask_grid", "surface", "gw", "gh", "params"),
			&Pasture3DUtil::float_to_mask_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("measure_field", "values", "selection", "mode", "low_pct", "high_pct"),
			&Pasture3DUtil::measure_field);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("curvature_grid", "surface", "gw", "gh", "mode", "radius", "contrast"),
			&Pasture3DUtil::curvature_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("warp_grid", "surface", "gw", "gh", "rect", "warp_type", "frequency", "strength", "octaves", "amplitude", "roughness", "seed"),
			&Pasture3DUtil::warp_grid);
	// Terrain graph — Procedural Generators & Solvers.
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("flooding_uniform_level_grid", "surface", "gw", "gh", "level", "clamp_terrain"),
			&Pasture3DUtil::flooding_uniform_level_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("water_mask_grid", "depth", "gw", "gh", "rect", "depth_threshold", "shore_width_m", "shore_falloff"),
			&Pasture3DUtil::water_mask_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("mudslide_grid", "surface", "mask", "gw", "gh", "rect", "talus_angle_deg", "depth_m", "travel_distance_m", "depth_exponent", "viscosity_power", "amount"),
			&Pasture3DUtil::mudslide_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("gavoronoise_grid", "gw", "gh", "rect", "params"),
			&Pasture3DUtil::gavoronoise_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("gavoronoise_base_grid", "gw", "gh", "rect", "params", "base", "base_smoothing_m"),
			&Pasture3DUtil::gavoronoise_base_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("noise_jordan_grid", "gw", "gh", "rect", "amplitude", "frequency", "octaves", "gain", "lacunarity", "warp_strength", "damp_strength", "seed"),
			&Pasture3DUtil::noise_jordan_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("noise_swiss_grid", "gw", "gh", "rect", "amplitude", "frequency", "octaves", "gain", "lacunarity", "ridge_offset", "erosion_accent", "seed"),
			&Pasture3DUtil::noise_swiss_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("geological_primitive_grid", "gw", "gh", "rect", "primitive_type", "mapping", "height", "radius", "eccentricity", "steepness", "azimuth_degrees", "center_offset"),
			&Pasture3DUtil::geological_primitive_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("furrows_grid", "gw", "gh", "rect", "amplitude", "spacing", "direction_deg", "profile", "wobble_amount", "wobble_size", "seed"),
			&Pasture3DUtil::furrows_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("dunes_grid", "gw", "gh", "rect", "amplitude", "wavelength", "direction_deg", "asymmetry", "crest_sharpness", "wander_amount", "wander_size", "seed"),
			&Pasture3DUtil::dunes_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("fractal_grid", "gw", "gh", "rect", "style", "amplitude", "feature_size", "octaves", "lacunarity", "gain", "sharpness", "seed", "warp_amount", "warp_size", "warp_octaves"),
			&Pasture3DUtil::fractal_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("crater_grid", "gw", "gh", "rect", "amplitude", "floor_depth", "rim_height", "rim_width", "ejecta_falloff", "floor_flatness", "terrace_steps"),
			&Pasture3DUtil::crater_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("scree_solve_grid", "surface", "gw", "gh", "rect", "amplitude", "grain_size", "downslope_streak", "toe_deposition", "min_slope_deg", "slope_falloff_deg", "seed"),
			&Pasture3DUtil::scree_solve_grid);
	// Terrain graph — Modifiers & Math Operations.
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("strata_grid", "surface", "gw", "gh", "rect", "band_height", "hardness", "amount", "dip", "dip_direction_deg", "break_amount", "break_size", "seed", "profile_lut", "profile_mode", "hardness_variation", "octaves", "lacunarity",
					"mask_low", "mask_high", "outcrop_strength", "outcrop_size"),
			&Pasture3DUtil::strata_grid, DEFVAL(PackedFloat32Array()), DEFVAL(0), DEFVAL(0.0), DEFVAL(1), DEFVAL(2.0),
			DEFVAL(0.0), DEFVAL(0.0), DEFVAL(0.0), DEFVAL(180.0));
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("curve_grid", "surface", "lut", "in_min", "in_max", "out_min", "out_max", "amount"),
			&Pasture3DUtil::curve_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("remap_grid", "surface", "in_min", "in_max", "out_min", "out_max", "clamp_output", "soft_knee", "invert"),
			&Pasture3DUtil::remap_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("mask_grid", "surface", "gw", "gh", "rect", "property", "band_min", "band_max", "falloff_lo", "falloff_hi", "invert", "strength"),
			&Pasture3DUtil::mask_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("hillshade_image_grid", "surface", "gw", "gh", "is_mask"),
			&Pasture3DUtil::hillshade_image_grid);
	// Terrain graph - the thumbnail renderer (spec 5.3). The range is passed in because it belongs to the
	// port TYPE and to the lock, not to the data; see preview_image_grid's header.
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("preview_image_path", "points", "half_widths", "gw", "gh"),
			&Pasture3DUtil::preview_image_path);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("preview_image_grid", "surface", "gw", "gh", "repr", "range_min", "range_max",
					"mark_clamped"),
			&Pasture3DUtil::preview_image_grid);
	BIND_ENUM_CONSTANT(PREVIEW_HILLSHADE);
	BIND_ENUM_CONSTANT(PREVIEW_RAMP_SEQ);
	BIND_ENUM_CONSTANT(PREVIEW_RAMP_DIV);
	BIND_ENUM_CONSTANT(PREVIEW_MASK_ALPHA);
	BIND_ENUM_CONSTANT(PREVIEW_INDEX_PALETTE);
	BIND_ENUM_CONSTANT(PREVIEW_NO_DATA);
	BIND_ENUM_CONSTANT(PREVIEW_RAW_GRAY);
	BIND_ENUM_CONSTANT(PREVIEW_PATH_GEOM);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("resample_grid", "src", "src_w", "src_h", "dst_w", "dst_h"),
			&Pasture3DUtil::resample_grid);
	ClassDB::bind_static_method("Pasture3DUtil",
			D_METHOD("sample_brush_input", "w", "h", "rect"),
			&Pasture3DUtil::sample_brush_input);
}

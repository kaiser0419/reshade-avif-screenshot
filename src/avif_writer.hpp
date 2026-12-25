// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace avif_writer
{
	/// Memory layouts a swap chain back buffer can arrive in (tightly packed rows).
	enum class pixel_format { rgba8, bgra8, rgb10a2, bgr10a2, rgba16f };

	enum class color_space
	{
		srgb,  // BT.709 primaries, sRGB transfer function
		scrgb, // BT.709 primaries, linear, 1.0 = 80 nits
		pq,    // BT.2020 primaries, SMPTE ST 2084
		hlg,   // BT.2020 primaries, ARIB STD-B67
	};

	struct frame
	{
		uint32_t width = 0;
		uint32_t height = 0;
		pixel_format format = pixel_format::rgba8;
		color_space space = color_space::srgb;
		std::vector<uint8_t> pixels;

		bool is_hdr() const { return space != color_space::srgb; }
	};

	struct settings
	{
		int quality = 90;       // 0-100, ignored if lossless
		int speed = 7;          // 0 (slowest) - 10 (fastest)
		int hdr_bit_depth = 10; // 10 or 12
		bool chroma_420 = false; // 4:2:0 instead of 4:4:4, ignored if lossless
		bool lossless = false;  // Lossless compression. Exact for 8-bit input, and for 10-bit input if the bit depth is 12.
		int threads = 0;        // 0 = half of the logical processors
	};

	struct result
	{
		std::vector<uint8_t> data; // Encoded file, empty on failure
		std::string error;
		uint16_t max_cll = 0;  // cd/m2, PQ output only
		uint16_t max_fall = 0; // cd/m2, PQ output only
	};

	size_t bytes_per_pixel(pixel_format format);

	result encode(const frame &frame, const settings &settings);
}

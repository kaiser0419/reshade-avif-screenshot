// SPDX-License-Identifier: MIT
#include "avif_writer.hpp"

#include <avif/avif.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <memory>
#include <thread>

using namespace avif_writer;

namespace
{
	constexpr size_t histogram_size = 4096;
	using histogram = std::array<uint64_t, histogram_size>;

	// SMPTE ST 2084 constants (ITU-R BT.2100-3 table 4)
	constexpr float pq_m1 = 0.1593017578125f;
	constexpr float pq_m2 = 78.84375f;
	constexpr float pq_c1 = 0.8359375f;
	constexpr float pq_c2 = 18.8515625f;
	constexpr float pq_c3 = 18.6875f;

	// Input and output are normalized so that 1.0 = 10000 cd/m2
	float linear_to_pq(float value)
	{
		// The negated comparison also catches NaN
		if (!(value > 0.0f))
			return 0.0f;
		const float p = std::pow(std::min(value, 1.0f), pq_m1);
		return std::pow((pq_c1 + pq_c2 * p) / (1.0f + pq_c3 * p), pq_m2);
	}
	float pq_to_linear(float value)
	{
		const float p = std::pow(value, 1.0f / pq_m2);
		return std::pow(std::max(p - pq_c1, 0.0f) / (pq_c2 - pq_c3 * p), 1.0f / pq_m1);
	}

	float half_to_float(uint16_t half)
	{
		const int exponent = (half >> 10) & 0x1F;
		const int mantissa = half & 0x3FF;
		float value;
		if (exponent == 0)
			value = std::ldexp(static_cast<float>(mantissa), -24);
		else if (exponent != 31)
			value = std::ldexp(static_cast<float>(mantissa | 0x400), exponent - 25);
		else // Treat infinity as the largest finite value and NaN as black
			value = mantissa == 0 ? 65504.0f : 0.0f;
		return (half & 0x8000) ? -value : value;
	}
	const float *half_to_float_table()
	{
		static const std::vector<float> table = []() {
			std::vector<float> values(65536);
			for (size_t i = 0; i < values.size(); ++i)
				values[i] = half_to_float(static_cast<uint16_t>(i));
			return values;
		}();
		return table.data();
	}

	/// Unpacks one row to non-linear R'G'B' in the 0-1 range, in the primaries and transfer function of the output file.
	void read_row(const frame &frame, uint32_t y, float *rgb)
	{
		const uint8_t *const row = frame.pixels.data() + static_cast<size_t>(y) * frame.width * bytes_per_pixel(frame.format);

		switch (frame.format)
		{
		case pixel_format::rgba8:
		case pixel_format::bgra8:
		{
			const int r = frame.format == pixel_format::bgra8 ? 2 : 0;
			for (size_t x = 0; x < frame.width; ++x)
			{
				rgb[x * 3 + 0] = row[x * 4 + r] / 255.0f;
				rgb[x * 3 + 1] = row[x * 4 + 1] / 255.0f;
				rgb[x * 3 + 2] = row[x * 4 + 2 - r] / 255.0f;
			}
			break;
		}
		case pixel_format::rgb10a2:
		case pixel_format::bgr10a2:
		{
			const int r = frame.format == pixel_format::bgr10a2 ? 20 : 0;
			for (size_t x = 0; x < frame.width; ++x)
			{
				uint32_t value;
				std::memcpy(&value, row + x * 4, sizeof(value));
				rgb[x * 3 + 0] = ((value >> r) & 0x3FF) / 1023.0f;
				rgb[x * 3 + 1] = ((value >> 10) & 0x3FF) / 1023.0f;
				rgb[x * 3 + 2] = ((value >> (20 - r)) & 0x3FF) / 1023.0f;
			}
			break;
		}
		case pixel_format::rgba16f:
		{
			const float *const table = half_to_float_table();
			for (size_t x = 0; x < frame.width; ++x)
			{
				uint16_t value[3];
				std::memcpy(value, row + x * 8, sizeof(value));
				const float r = table[value[0]], g = table[value[1]], b = table[value[2]];
				if (frame.space != color_space::scrgb)
				{
					// Already encoded with the output transfer function, just stored as floating point
					rgb[x * 3 + 0] = std::min(std::max(r, 0.0f), 1.0f);
					rgb[x * 3 + 1] = std::min(std::max(g, 0.0f), 1.0f);
					rgb[x * 3 + 2] = std::min(std::max(b, 0.0f), 1.0f);
					continue;
				}
				// BT.709 to BT.2020 primaries (ITU-R BT.2087), then 80 cd/m2 per unit to PQ
				constexpr float scale = 80.0f / 10000.0f;
				rgb[x * 3 + 0] = linear_to_pq((0.6274039f * r + 0.3292830f * g + 0.0433131f * b) * scale);
				rgb[x * 3 + 1] = linear_to_pq((0.0690973f * r + 0.9195404f * g + 0.0113623f * b) * scale);
				rgb[x * 3 + 2] = linear_to_pq((0.0163914f * r + 0.0880133f * g + 0.8955953f * b) * scale);
			}
			break;
		}
		}
	}

	void store(avifImage *image, int plane, uint32_t x, uint32_t y, float value, float max_value)
	{
		const auto code = static_cast<uint16_t>(std::min(std::max(value, 0.0f), max_value) + 0.5f);
		uint8_t *const row = image->yuvPlanes[plane] + static_cast<size_t>(y) * image->yuvRowBytes[plane];
		if (image->depth > 8)
			reinterpret_cast<uint16_t *>(row)[x] = code;
		else
			row[x] = static_cast<uint8_t>(code);
	}

	/// Converts the rows in [y_begin, y_end) to full range planes. 'y_begin' has to be even.
	void convert_rows(const frame &frame, avifImage *image, uint32_t y_begin, uint32_t y_end, histogram *light_levels)
	{
		const uint32_t width = frame.width;
		const float max_value = static_cast<float>((1 << image->depth) - 1);
		const float chroma_offset = static_cast<float>(1 << (image->depth - 1));
		const bool subsample = image->yuvFormat == AVIF_PIXEL_FORMAT_YUV420;
		const float kr = image->matrixCoefficients == AVIF_MATRIX_COEFFICIENTS_BT709 ? 0.2126f : 0.2627f;
		const float kb = image->matrixCoefficients == AVIF_MATRIX_COEFFICIENTS_BT709 ? 0.0722f : 0.0593f;
		const float kg = 1.0f - kr - kb;

		const uint32_t rows = subsample ? 2 : 1;
		std::vector<float> rgb(static_cast<size_t>(width) * 3);
		std::vector<float> cb(static_cast<size_t>(width) * rows), cr(static_cast<size_t>(width) * rows);

		for (uint32_t y = y_begin; y < y_end; ++y)
		{
			read_row(frame, y, rgb.data());

			if (light_levels != nullptr)
				for (size_t x = 0; x < width; ++x)
					(*light_levels)[static_cast<size_t>(std::max({ rgb[x * 3], rgb[x * 3 + 1], rgb[x * 3 + 2] }) * (histogram_size - 1) + 0.5f)]++;

			float *const row_cb = cb.data() + (y % rows) * width;
			float *const row_cr = cr.data() + (y % rows) * width;
			for (uint32_t x = 0; x < width; ++x)
			{
				const float r = rgb[x * 3 + 0], g = rgb[x * 3 + 1], b = rgb[x * 3 + 2];
				const float luma = kr * r + kg * g + kb * b;
				store(image, AVIF_CHAN_Y, x, y, luma * max_value, max_value);
				row_cb[x] = (b - luma) / (2.0f * (1.0f - kb));
				row_cr[x] = (r - luma) / (2.0f * (1.0f - kr));
			}

			if (!subsample)
			{
				for (uint32_t x = 0; x < width; ++x)
				{
					store(image, AVIF_CHAN_U, x, y, row_cb[x] * max_value + chroma_offset, max_value);
					store(image, AVIF_CHAN_V, x, y, row_cr[x] * max_value + chroma_offset, max_value);
				}
			}
			else if (y % 2 == 1 || y + 1 == frame.height)
			{
				// Average 2x2 blocks, repeating the last row and column if the dimensions are odd
				const size_t other = y % 2 == 1 ? width : 0;
				for (uint32_t x = 0; x < width; x += 2)
				{
					const size_t x1 = std::min(x + 1, width - 1);
					const float average_cb = (cb[x] + cb[x1] + cb[other + x] + cb[other + x1]) * 0.25f;
					const float average_cr = (cr[x] + cr[x1] + cr[other + x] + cr[other + x1]) * 0.25f;
					store(image, AVIF_CHAN_U, x / 2, y / 2, average_cb * max_value + chroma_offset, max_value);
					store(image, AVIF_CHAN_V, x / 2, y / 2, average_cr * max_value + chroma_offset, max_value);
				}
			}
		}
	}

	void compute_light_levels(const histogram &levels, uint64_t pixel_count, result &result)
	{
		// Use the 99.99th percentile rather than the absolute maximum. A few stray pixels at 10000 cd/m2 would otherwise
		// make viewers that tone map based on MaxCLL (e.g. Chromium) darken the entire image.
		const uint64_t outliers = pixel_count / 10000;
		uint64_t count = 0;
		double sum = 0.0;
		float max_level = 0.0f;
		for (size_t i = histogram_size; i-- > 0;)
		{
			if (levels[i] == 0)
				continue;
			const float level = pq_to_linear(static_cast<float>(i) / (histogram_size - 1)) * 10000.0f;
			if (count <= outliers)
				max_level = level;
			count += levels[i];
			sum += static_cast<double>(level) * static_cast<double>(levels[i]);
		}
		result.max_cll = static_cast<uint16_t>(max_level + 0.5f);
		result.max_fall = std::min(result.max_cll, static_cast<uint16_t>(sum / static_cast<double>(pixel_count) + 0.5));
	}
}

size_t avif_writer::bytes_per_pixel(pixel_format format)
{
	return format == pixel_format::rgba16f ? 8 : 4;
}

result avif_writer::encode(const frame &frame, const settings &settings)
{
	result result;

	const uint64_t pixel_count = static_cast<uint64_t>(frame.width) * frame.height;
	if (pixel_count == 0 || frame.pixels.size() < pixel_count * bytes_per_pixel(frame.format))
	{
		result.error = "invalid image dimensions";
		return result;
	}

	const bool ten_bit_source = frame.format == pixel_format::rgb10a2 || frame.format == pixel_format::bgr10a2;
	const uint32_t high_depth = settings.hdr_bit_depth >= 12 ? 12 : 10;
	uint32_t depth;
	if (frame.is_hdr())
		depth = high_depth;
	else if (ten_bit_source || frame.format == pixel_format::rgba16f)
		depth = settings.lossless ? high_depth : 10;
	else // Two additional bits make the conversion to YCbCr reversible without any rounding errors
		depth = settings.lossless ? 10 : 8;

	const avifPixelFormat yuv_format = settings.chroma_420 && !settings.lossless ? AVIF_PIXEL_FORMAT_YUV420 : AVIF_PIXEL_FORMAT_YUV444;

	const std::unique_ptr<avifImage, decltype(&avifImageDestroy)> image(avifImageCreate(frame.width, frame.height, depth, yuv_format), &avifImageDestroy);
	const std::unique_ptr<avifEncoder, decltype(&avifEncoderDestroy)> encoder(avifEncoderCreate(), &avifEncoderDestroy);
	if (image == nullptr || encoder == nullptr || avifImageAllocatePlanes(image.get(), AVIF_PLANES_YUV) != AVIF_RESULT_OK)
	{
		result.error = "out of memory";
		return result;
	}

	image->yuvRange = AVIF_RANGE_FULL;
	switch (frame.space)
	{
	case color_space::srgb:
		image->colorPrimaries = AVIF_COLOR_PRIMARIES_BT709;
		image->transferCharacteristics = AVIF_TRANSFER_CHARACTERISTICS_SRGB;
		image->matrixCoefficients = AVIF_MATRIX_COEFFICIENTS_BT709;
		break;
	case color_space::scrgb: // Converted to PQ below
	case color_space::pq:
		image->colorPrimaries = AVIF_COLOR_PRIMARIES_BT2020;
		image->transferCharacteristics = AVIF_TRANSFER_CHARACTERISTICS_PQ;
		image->matrixCoefficients = AVIF_MATRIX_COEFFICIENTS_BT2020_NCL;
		break;
	case color_space::hlg:
		image->colorPrimaries = AVIF_COLOR_PRIMARIES_BT2020;
		image->transferCharacteristics = AVIF_TRANSFER_CHARACTERISTICS_HLG;
		image->matrixCoefficients = AVIF_MATRIX_COEFFICIENTS_BT2020_NCL;
		break;
	}
	// Do not use the identity matrix (which stores RGB directly) for lossless images, since those show up completely red in Windows thumbnails

	const int threads = settings.threads > 0 ? settings.threads : std::max(1, static_cast<int>(std::thread::hardware_concurrency()) / 2);

	// Convert in horizontal bands
	{
		const bool measure_light = image->transferCharacteristics == AVIF_TRANSFER_CHARACTERISTICS_PQ;
		const uint32_t bands = std::min(static_cast<uint32_t>(threads), std::max(1u, frame.height / 2));
		std::vector<histogram> light_levels(bands, histogram {});
		std::vector<std::thread> workers;
		for (uint32_t i = 0; i < bands; ++i)
		{
			const auto band_start = [&](uint32_t band) { return band == bands ? frame.height : static_cast<uint32_t>(static_cast<uint64_t>(frame.height) * band / bands) & ~1u; };
			const uint32_t begin = band_start(i), end = band_start(i + 1);
			workers.emplace_back([&, i, begin, end]() { convert_rows(frame, image.get(), begin, end, measure_light ? &light_levels[i] : nullptr); });
		}
		for (std::thread &worker : workers)
			worker.join();

		if (measure_light)
		{
			for (uint32_t i = 1; i < bands; ++i)
				for (size_t k = 0; k < histogram_size; ++k)
					light_levels[0][k] += light_levels[i][k];
			compute_light_levels(light_levels[0], pixel_count, result);
			image->clli.maxCLL = result.max_cll;
			image->clli.maxPALL = result.max_fall;
		}
	}

	encoder->maxThreads = threads;
	encoder->speed = std::min(std::max(settings.speed, 0), 10);
	encoder->quality = settings.lossless ? AVIF_QUALITY_LOSSLESS : std::min(std::max(settings.quality, 0), 100);
	encoder->autoTiling = AVIF_TRUE;

	avifRWData output = AVIF_DATA_EMPTY;
	const avifResult status = avifEncoderWrite(encoder.get(), image.get(), &output);
	if (status == AVIF_RESULT_OK)
	{
		result.data.assign(output.data, output.data + output.size);
	}
	else
	{
		result.error = avifResultToString(status);
		if (encoder->diag.error[0] != '\0')
			result.error += std::string(" (") + encoder->diag.error + ')';
	}
	avifRWDataFree(&output);
	return result;
}

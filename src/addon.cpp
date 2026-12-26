// SPDX-License-Identifier: MIT
//
// ReShade add-on that saves screenshots as AVIF, including HDR (BT.2020 PQ or HLG) ones.

#define ImTextureID ImU64
#include <imgui.h>
#include <reshade.hpp>

#include "avif_writer.hpp"

#include <ShlObj.h>
#include <shellapi.h>
#include <Shlwapi.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace api = reshade::api;

namespace
{
	constexpr const char *config_section = "AVIF_SCREENSHOT";

	// Encoding takes longer than capturing, so limit how much memory screenshots in flight can take up
	constexpr size_t max_pending_jobs = 6;

	enum color_override : int { override_auto, override_srgb, override_pq, override_hlg };
	enum clipboard_mode : int { clipboard_off, clipboard_latest, clipboard_collect };
	enum hotkey_modifier : int { modifier_ctrl = 0x100, modifier_shift = 0x200, modifier_alt = 0x400 };

	struct config
	{
		bool follow_reshade = true;   // Create an AVIF whenever ReShade saves a screenshot
		bool delete_original = false; // Delete the file ReShade saved after the AVIF was written
		bool hdr_only = false;
		int hotkey = 0;               // Virtual key code combined with 'hotkey_modifier' flags, or zero to disable
		int color_space = override_auto;
		int clipboard = clipboard_off;
		avif_writer::settings encoder;
	};

	struct job
	{
		avif_writer::frame frame;
		avif_writer::settings settings;
		std::wstring path;
		std::wstring delete_after; // Empty to keep
		int clipboard = clipboard_off;
	};

	// Only accessed on the thread presenting
	config s_config;
	bool s_waiting_for_hotkey = false;
	api::effect_runtime *s_hotkey_capture = nullptr; // Runtime to capture the next frame of

	std::mutex s_swapchains_mutex;
	std::vector<api::swapchain *> s_swapchains;

	std::mutex s_jobs_mutex;
	std::condition_variable s_jobs_changed;
	std::deque<job> s_jobs;
	bool s_encoding = false;
	bool s_stop = false;
	std::string s_status;
	bool s_status_is_error = false;
	std::thread s_worker;
}

static std::wstring to_wide(const std::string &utf8)
{
	std::wstring result(MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0), L'\0');
	MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), &result[0], static_cast<int>(result.size()));
	return result;
}
static std::string to_utf8(const std::wstring &wide)
{
	std::string result(WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr), '\0');
	WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), &result[0], static_cast<int>(result.size()), nullptr, nullptr);
	return result;
}

static void set_status(bool error, const std::string &message)
{
	reshade::log::message(error ? reshade::log::level::error : reshade::log::level::info, message.c_str());

	const std::lock_guard<std::mutex> lock(s_jobs_mutex);
	s_status = message;
	s_status_is_error = error;
}

static void load_config()
{
	const auto get = [](const char *key, auto &value) { reshade::get_config_value(nullptr, config_section, key, value); };
	get("FollowReShade", s_config.follow_reshade);
	get("DeleteOriginal", s_config.delete_original);
	get("HDROnly", s_config.hdr_only);
	get("Hotkey", s_config.hotkey);
	get("ColorSpace", s_config.color_space);
	get("Clipboard", s_config.clipboard);
	get("Quality", s_config.encoder.quality);
	get("Speed", s_config.encoder.speed);
	get("HDRBitDepth", s_config.encoder.hdr_bit_depth);
	get("Chroma420", s_config.encoder.chroma_420);
	get("Lossless", s_config.encoder.lossless);
	get("Threads", s_config.encoder.threads);
}
static void save_config()
{
	const auto set = [](const char *key, const auto &value) { reshade::set_config_value(nullptr, config_section, key, value); };
	set("FollowReShade", s_config.follow_reshade);
	set("DeleteOriginal", s_config.delete_original);
	set("HDROnly", s_config.hdr_only);
	set("Hotkey", s_config.hotkey);
	set("ColorSpace", s_config.color_space);
	set("Clipboard", s_config.clipboard);
	set("Quality", s_config.encoder.quality);
	set("Speed", s_config.encoder.speed);
	set("HDRBitDepth", s_config.encoder.hdr_bit_depth);
	set("Chroma420", s_config.encoder.chroma_420);
	set("Lossless", s_config.encoder.lossless);
	set("Threads", s_config.encoder.threads);
}

static std::string get_config_string(api::effect_runtime *runtime, const char *section, const char *key)
{
	char value[1024] = ""; size_t size = sizeof(value);
	if (!reshade::get_config_value(runtime, section, key, value, &size))
		return std::string();
	return value;
}

/// Gets the absolute path to the directory ReShade is configured to save screenshots to.
static std::wstring get_screenshot_directory(api::effect_runtime *runtime)
{
	std::wstring path = to_wide(get_config_string(runtime, "SCREENSHOT", "SavePath"));
	if (PathIsRelativeW(path.c_str()))
	{
		char base_path[1024] = ""; size_t size = sizeof(base_path);
		reshade::get_reshade_base_path(base_path, &size);
		path = to_wide(base_path) + L'\\' + path;
	}

	// Resolve any "." and ".." elements
	WCHAR full_path[4096];
	const DWORD length = GetFullPathNameW(path.c_str(), ARRAYSIZE(full_path), full_path, nullptr);
	if (length != 0 && length < ARRAYSIZE(full_path))
		path = full_path;
	if (path.back() != L'\\')
		path += L'\\';
	return path;
}

#pragma region Encoding

static bool write_file(const std::wstring &path, const std::vector<uint8_t> &data)
{
	// Write to a temporary file first, so that there never is a truncated AVIF file (e.g. when the game exits or the drive is full)
	const std::wstring temp_path = path + L".tmp";

	FILE *const file = _wfopen(temp_path.c_str(), L"wb");
	if (file == nullptr)
		return false;
	bool success = std::fwrite(data.data(), 1, data.size(), file) == data.size();
	success = std::fclose(file) == 0 && success;
	success = success && MoveFileExW(temp_path.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
	if (!success)
		DeleteFileW(temp_path.c_str());
	return success;
}

static std::vector<std::wstring> get_clipboard_files()
{
	std::vector<std::wstring> files;
	if (const HDROP drop = static_cast<HDROP>(GetClipboardData(CF_HDROP)))
	{
		const UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
		for (UINT i = 0; i < count; ++i)
		{
			std::wstring file(DragQueryFileW(drop, i, nullptr, 0) + 1, L'\0'); // Includes space for the null-terminator
			file.resize(DragQueryFileW(drop, i, &file[0], static_cast<UINT>(file.size())));
			files.push_back(std::move(file));
		}
	}
	return files;
}
static bool set_clipboard_files(const std::vector<std::wstring> &files)
{
	std::wstring list;
	for (const std::wstring &file : files)
		(list += file) += L'\0';
	list += L'\0';

	const HGLOBAL handle = GlobalAlloc(GHND, sizeof(DROPFILES) + list.size() * sizeof(WCHAR));
	if (handle == nullptr)
		return false;
	const auto drop = static_cast<DROPFILES *>(GlobalLock(handle));
	if (drop != nullptr)
	{
		drop->pFiles = sizeof(DROPFILES);
		drop->fWide = TRUE;
		std::memcpy(drop + 1, list.data(), list.size() * sizeof(WCHAR));
		GlobalUnlock(handle);

		// The clipboard takes over ownership of the memory on success
		if (EmptyClipboard() && SetClipboardData(CF_HDROP, handle) != nullptr)
			return true;
	}
	GlobalFree(handle);
	return false;
}

/// Puts the file on the clipboard and returns the number of files on there now, or zero on failure.
static size_t copy_to_clipboard(const std::wstring &path, bool collect)
{
	static std::vector<std::wstring> collected; // Only accessed on the worker thread

	// Another application may be using the clipboard at the moment, so try a few times
	bool opened = false;
	for (int i = 0; i < 20 && !(opened = OpenClipboard(nullptr) != FALSE); ++i)
		Sleep(25);
	if (!opened)
		return 0;

	// The clipboard can only hold a single item, but that can be a list of files, so extend it if it is still the one from the last screenshot
	if (!collect || get_clipboard_files() != collected)
		collected.clear();
	collected.erase(std::remove_if(collected.begin(), collected.end(),
		[&path](const std::wstring &file) { return file == path || !PathFileExistsW(file.c_str()); }), collected.end());
	collected.push_back(path);

	const bool success = set_clipboard_files(collected);
	CloseClipboard();
	return success ? collected.size() : 0;
}

static void process_job(const job &job)
{
	const auto start = std::chrono::steady_clock::now();
	const avif_writer::result result = avif_writer::encode(job.frame, job.settings);
	const std::string path = to_utf8(job.path);

	if (result.data.empty())
	{
		set_status(true, "Failed to encode '" + path + "': " + result.error + '!');
		return;
	}

	SHCreateDirectoryExW(nullptr, job.path.substr(0, job.path.find_last_of(L"\\/")).c_str(), nullptr);
	if (!write_file(job.path, result.data))
	{
		set_status(true, "Failed to write '" + path + "'!");
		return;
	}

	if (!job.delete_after.empty() && !DeleteFileW(job.delete_after.c_str()))
		reshade::log::message(reshade::log::level::warning, ("Failed to delete '" + to_utf8(job.delete_after) + "'.").c_str());

	const size_t clipboard_count = job.clipboard != clipboard_off ? copy_to_clipboard(job.path, job.clipboard == clipboard_collect) : 0;
	if (job.clipboard != clipboard_off && clipboard_count == 0)
		reshade::log::message(reshade::log::level::warning, "Failed to copy AVIF screenshot to the clipboard.");

	char details[160];
	const auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
	int length = std::snprintf(details, sizeof(details), " (%s, %.1f MB, %.1f s", job.frame.is_hdr() ? "HDR" : "SDR", result.data.size() / 1000000.0, duration.count() / 1000.0);
	if (result.max_cll != 0)
		length += std::snprintf(details + length, sizeof(details) - length, ", peak %u nits", static_cast<unsigned int>(result.max_cll));
	if (clipboard_count == 1)
		length += std::snprintf(details + length, sizeof(details) - length, ", copied to clipboard");
	else if (clipboard_count > 1)
		length += std::snprintf(details + length, sizeof(details) - length, ", %u screenshots on clipboard", static_cast<unsigned int>(clipboard_count));
	std::snprintf(details + length, sizeof(details) - length, ")");
	set_status(false, "Saved '" + path + '\'' + details);
}

static void worker_main()
{
	// The game should not suffer from this
	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

	std::unique_lock<std::mutex> lock(s_jobs_mutex);
	while (true)
	{
		s_jobs_changed.wait(lock, []() { return s_stop || !s_jobs.empty(); });
		if (s_jobs.empty())
			return; // Only stop after all pending screenshots were saved

		{
			const job current = std::move(s_jobs.front());
			s_jobs.pop_front();
			s_encoding = true;
			lock.unlock();

			try
			{
				process_job(current);
			}
			catch (const std::exception &e)
			{
				set_status(true, std::string("Failed to save AVIF screenshot: ") + e.what());
			}
		}

		lock.lock();
		s_encoding = false;
	}
}

static void enqueue_job(job &&job)
{
	{
		const std::lock_guard<std::mutex> lock(s_jobs_mutex);
		if (s_stop)
			return;
		if (s_jobs.size() < max_pending_jobs)
		{
			s_jobs.push_back(std::move(job));
			if (!s_worker.joinable())
				s_worker = std::thread(worker_main);
			s_jobs_changed.notify_one();
			return;
		}
	}
	set_status(true, "Skipped AVIF screenshot, because too many are still being encoded!");
}

#pragma endregion

#pragma region Capture

/// Reads back the current back buffer without the help of 'capture_screenshot'. It has to be in the 'present' state.
static bool read_back_buffer(api::effect_runtime *runtime, const api::resource_desc &desc, api::format format, std::vector<uint8_t> &pixels)
{
	api::device *const device = runtime->get_device();
	api::command_queue *const queue = runtime->get_command_queue();
	api::command_list *const cmd_list = queue->get_immediate_command_list();
	const api::resource back_buffer = runtime->get_current_back_buffer();

	api::resource readback = {};
	if (!device->create_resource(
			api::resource_desc(desc.texture.width, desc.texture.height, 1, 1, format, 1, api::memory_heap::gpu_to_cpu, api::resource_usage::copy_dest),
			nullptr, api::resource_usage::copy_dest, &readback))
		return false;

	cmd_list->barrier(back_buffer, api::resource_usage::present, api::resource_usage::copy_source);
	cmd_list->copy_texture_region(back_buffer, 0, nullptr, readback, 0, nullptr);
	cmd_list->barrier(back_buffer, api::resource_usage::copy_source, api::resource_usage::present);

	api::fence fence = {};
	const bool have_fence = device->create_fence(0, api::fence_flags::none, &fence);
	if (!have_fence || !queue->signal(fence, 1) || !device->wait(fence, 1))
		queue->wait_idle();
	if (have_fence)
		device->destroy_fence(fence);

	api::subresource_data mapped = {};
	const bool success = device->map_texture_region(readback, 0, nullptr, api::map_access::read_only, &mapped);
	if (success)
	{
		const size_t row_size = pixels.size() / desc.texture.height;
		for (size_t y = 0; y < desc.texture.height; ++y)
			std::memcpy(pixels.data() + y * row_size, static_cast<const uint8_t *>(mapped.data) + y * mapped.row_pitch, row_size);
		device->unmap_texture_region(readback, 0);
	}

	device->destroy_resource(readback);
	return success;
}

static api::color_space get_color_space(api::effect_runtime *runtime)
{
	// The effect runtime does not expose the color space, so have to look up the swap chain it belongs to
	const std::lock_guard<std::mutex> lock(s_swapchains_mutex);
	for (api::swapchain *const swapchain : s_swapchains)
		if (swapchain->get_native() == runtime->get_native())
			return swapchain->get_color_space();
	return api::color_space::unknown;
}

static bool capture(api::effect_runtime *runtime, avif_writer::frame &frame)
{
	api::device *const device = runtime->get_device();
	const api::resource_desc desc = device->get_resource_desc(runtime->get_current_back_buffer());
	const api::format format = api::format_to_default_typed(desc.texture.format, 0);

	switch (format)
	{
	case api::format::r8g8b8a8_unorm:
	case api::format::r8g8b8x8_unorm:
		frame.format = avif_writer::pixel_format::rgba8;
		break;
	case api::format::b8g8r8a8_unorm:
	case api::format::b8g8r8x8_unorm:
		frame.format = avif_writer::pixel_format::bgra8;
		break;
	case api::format::r10g10b10a2_unorm:
		frame.format = avif_writer::pixel_format::rgb10a2;
		break;
	case api::format::b10g10r10a2_unorm:
		frame.format = avif_writer::pixel_format::bgr10a2;
		break;
	case api::format::r16g16b16a16_float:
		frame.format = avif_writer::pixel_format::rgba16f;
		break;
	default:
		set_status(true, "AVIF screenshots are not supported for back buffer format " + std::to_string(static_cast<uint32_t>(desc.texture.format)) + '!');
		return false;
	}

	const bool is_float = frame.format == avif_writer::pixel_format::rgba16f;
	switch (s_config.color_space)
	{
	default:
		switch (get_color_space(runtime))
		{
		case api::color_space::hdr10_st2084:
			frame.space = avif_writer::color_space::pq;
			break;
		case api::color_space::hdr10_hlg:
			frame.space = avif_writer::color_space::hlg;
			break;
		default:
			// Floating point swap chains are always linear, regardless of whether a color space was set explicitly
			frame.space = is_float ? avif_writer::color_space::scrgb : avif_writer::color_space::srgb;
			break;
		}
		break;
	case override_srgb:
		frame.space = avif_writer::color_space::srgb;
		break;
	case override_pq:
		frame.space = avif_writer::color_space::pq;
		break;
	case override_hlg:
		frame.space = avif_writer::color_space::hlg;
		break;
	}

	if (s_config.hdr_only && !frame.is_hdr())
		return false;

	runtime->get_screenshot_width_and_height(&frame.width, &frame.height);
	frame.pixels.resize(static_cast<size_t>(frame.width) * frame.height * avif_writer::bytes_per_pixel(frame.format));

	// ReShade refuses to capture back buffers with a sRGB format, so need to read those back manually
	// This does not work with OpenGL (where the image is upside down) or multisampling, but neither is common in combination with a sRGB format
	const bool srgb_format = api::format_to_default_typed(desc.texture.format) != format;
	const bool success = !srgb_format || device->get_api() == api::device_api::opengl || desc.texture.samples > 1 ?
		runtime->capture_screenshot(frame.pixels.data()) :
		read_back_buffer(runtime, desc, format, frame.pixels);
	if (!success)
		set_status(true, "Failed to capture the back buffer for an AVIF screenshot!");
	return success;
}

static void capture_to_new_file(api::effect_runtime *runtime)
{
	job job;
	if (!capture(runtime, job.frame))
		return;

	WCHAR exe_path[4096] = L"";
	GetModuleFileNameW(nullptr, exe_path, ARRAYSIZE(exe_path));
	PathRemoveExtensionW(exe_path);

	SYSTEMTIME time;
	GetLocalTime(&time);
	WCHAR suffix[64];
	swprintf_s(suffix, L" %04u-%02u-%02u %02u-%02u-%02u-%03u.avif", time.wYear, time.wMonth, time.wDay, time.wHour, time.wMinute, time.wSecond, time.wMilliseconds);

	job.path = get_screenshot_directory(runtime) + PathFindFileNameW(exe_path) + suffix;
	job.settings = s_config.encoder;
	job.clipboard = s_config.clipboard;
	enqueue_job(std::move(job));
}

#pragma endregion

#pragma region Events

static void on_init_swapchain(api::swapchain *swapchain, bool)
{
	const std::lock_guard<std::mutex> lock(s_swapchains_mutex);
	if (std::find(s_swapchains.begin(), s_swapchains.end(), swapchain) == s_swapchains.end())
		s_swapchains.push_back(swapchain);
}
static void on_destroy_swapchain(api::swapchain *swapchain, bool)
{
	const std::lock_guard<std::mutex> lock(s_swapchains_mutex);
	s_swapchains.erase(std::remove(s_swapchains.begin(), s_swapchains.end(), swapchain), s_swapchains.end());
}
static void on_destroy_effect_runtime(api::effect_runtime *runtime)
{
	if (s_hotkey_capture == runtime)
		s_hotkey_capture = nullptr;
}

/// Called right after ReShade saved a screenshot, at which point the back buffer still contains the same image.
static void on_screenshot(api::effect_runtime *runtime, const char *path)
{
	job job;
	if (!capture(runtime, job.frame))
		return;

	const std::wstring original_path = to_wide(path);
	job.path = original_path.substr(0, PathFindExtensionW(original_path.c_str()) - original_path.c_str()) + L".avif";
	job.settings = s_config.encoder;
	job.clipboard = s_config.clipboard;
	if (s_config.delete_original)
		job.delete_after = original_path;
	enqueue_job(std::move(job));
}

/// Preferred place to capture for the hotkey, since the overlay was not drawn yet.
static void on_finish_effects(api::effect_runtime *runtime, api::command_list *cmd_list, api::resource_view rtv, api::resource_view)
{
	if (s_hotkey_capture != runtime || rtv == 0)
		return;

	// Effects may also be rendered elsewhere in the frame by other add-ons, in which case the image is not finished yet
	const api::resource back_buffer = runtime->get_current_back_buffer();
	if (cmd_list != runtime->get_command_queue()->get_immediate_command_list() || runtime->get_device()->get_resource_from_view(rtv) != back_buffer)
		return;

	s_hotkey_capture = nullptr;

	cmd_list->barrier(back_buffer, api::resource_usage::render_target, api::resource_usage::present);
	capture_to_new_file(runtime);
	cmd_list->barrier(back_buffer, api::resource_usage::present, api::resource_usage::render_target);
}

static bool is_hotkey_pressed(const api::effect_runtime *runtime)
{
	return (s_config.hotkey & 0xFF) != 0 && runtime->is_key_pressed(s_config.hotkey & 0xFF) &&
		runtime->is_key_down(VK_CONTROL) == ((s_config.hotkey & modifier_ctrl) != 0) &&
		runtime->is_key_down(VK_SHIFT) == ((s_config.hotkey & modifier_shift) != 0) &&
		runtime->is_key_down(VK_MENU) == ((s_config.hotkey & modifier_alt) != 0);
}

static void on_present(api::effect_runtime *runtime)
{
	// No effects were rendered to the back buffer this frame, so capture it here instead
	if (s_hotkey_capture == runtime)
	{
		s_hotkey_capture = nullptr;
		capture_to_new_file(runtime);
	}

	if (!s_waiting_for_hotkey && is_hotkey_pressed(runtime))
		s_hotkey_capture = runtime;
}

static void update_screenshot_event(bool enable)
{
	// ReShade writes its own screenshots on the presenting thread while there is a listener for this event, so only register it when necessary
	static bool registered = false;
	if (enable == registered)
		return;
	registered = enable;
	if (enable)
		reshade::register_event<reshade::addon_event::reshade_screenshot>(on_screenshot);
	else
		reshade::unregister_event<reshade::addon_event::reshade_screenshot>(on_screenshot);
}

#pragma endregion

#pragma region Settings

static std::string get_hotkey_name(int hotkey)
{
	if ((hotkey & 0xFF) == 0)
		return "None";

	std::string name;
	if (hotkey & modifier_ctrl)
		name += "Ctrl + ";
	if (hotkey & modifier_shift)
		name += "Shift + ";
	if (hotkey & modifier_alt)
		name += "Alt + ";

	const UINT key = hotkey & 0xFF;
	LONG scan_code = static_cast<LONG>(MapVirtualKeyW(key, MAPVK_VK_TO_VSC)) << 16;
	if ((key >= VK_PRIOR && key <= VK_DOWN) || key == VK_SNAPSHOT || key == VK_INSERT || key == VK_DELETE || key == VK_DIVIDE || key == VK_NUMLOCK)
		scan_code |= 1 << 24; // Extended key

	WCHAR key_name[64]; char key_name_utf8[128];
	if (GetKeyNameTextW(scan_code, key_name, ARRAYSIZE(key_name)) != 0 &&
		WideCharToMultiByte(CP_UTF8, 0, key_name, -1, key_name_utf8, sizeof(key_name_utf8), nullptr, nullptr) != 0)
		return name + key_name_utf8;
	return name + "Key " + std::to_string(key);
}

static bool draw_hotkey_setting(api::effect_runtime *runtime)
{
	bool modified = false;

	const std::string label = (s_waiting_for_hotkey ? std::string("Press a key ... (Esc to cancel)") : get_hotkey_name(s_config.hotkey)) + "###hotkey";
	if (ImGui::Button(label.c_str(), ImVec2(ImGui::CalcItemWidth(), 0)))
	{
		s_waiting_for_hotkey = !s_waiting_for_hotkey;
	}
	else if (s_waiting_for_hotkey)
	{
		// Wait for something that is neither a mouse button (up to VK_XBUTTON2) nor a modifier
		const uint32_t key = runtime->last_key_pressed();
		if (key == VK_ESCAPE)
		{
			s_waiting_for_hotkey = false;
		}
		else if (key > VK_XBUTTON2 && key < 0xFF && key != VK_CONTROL && key != VK_SHIFT && key != VK_MENU && !(key >= VK_LSHIFT && key <= VK_RMENU) && key != VK_LWIN && key != VK_RWIN)
		{
			s_config.hotkey = static_cast<int>(key) |
				(runtime->is_key_down(VK_CONTROL) ? modifier_ctrl : 0) |
				(runtime->is_key_down(VK_SHIFT) ? modifier_shift : 0) |
				(runtime->is_key_down(VK_MENU) ? modifier_alt : 0);
			s_waiting_for_hotkey = false;
			modified = true;
		}
	}
	ImGui::SameLine(0, ImGui::GetStyle().ItemInnerSpacing.x);
	ImGui::TextUnformatted("AVIF only hotkey");
	ImGui::SetItemTooltip(
		"Saves just an AVIF, without ReShade writing its own file first.\n"
		"This avoids the hitch that causes. Use a different key than the ReShade screenshot key.");

	if (s_config.hotkey != 0)
	{
		ImGui::SameLine();
		if (ImGui::SmallButton("Clear"))
		{
			s_config.hotkey = 0;
			modified = true;
		}
	}

	return modified;
}

static void draw_settings(api::effect_runtime *runtime)
{
	avif_writer::settings &encoder = s_config.encoder;
	bool modified = false;

	ImGui::SeparatorText("When to save");

	modified |= ImGui::Checkbox("Save an AVIF with every ReShade screenshot", &s_config.follow_reshade);
	ImGui::SetItemTooltip("Uses the screenshot key, path and name set up in the ReShade settings.");
	ImGui::BeginDisabled(!s_config.follow_reshade);
	modified |= ImGui::Checkbox("Delete the original file afterwards", &s_config.delete_original);
	ImGui::SetItemTooltip("Deletes the PNG, JPEG XL, ... file ReShade saved, but only after the AVIF was written successfully.");
	ImGui::EndDisabled();
	modified |= ImGui::Checkbox("Only when the game outputs HDR", &s_config.hdr_only);
	modified |= draw_hotkey_setting(runtime);
	modified |= ImGui::Combo("Copy to clipboard", &s_config.clipboard, "Off\0" "Latest screenshot\0" "Collect screenshots\0");
	ImGui::SetItemTooltip(
		"Copies the AVIF file, which can then be pasted into folders, chats, ...\n"
		"\"Latest screenshot\" replaces the previous one.\n"
		"\"Collect screenshots\" adds to the previous ones, to paste them all at once. Copy anything else to start over.");

	ImGui::SeparatorText("Encoding");

	modified |= ImGui::Checkbox("Lossless", &encoder.lossless);
	ImGui::SetItemTooltip(
		"Results in much larger files. SDR is always exact.\n"
		"HDR10 can be off by one step out of 1023 with 10 bit and is exact with 12 bit.\n"
		"Floating point (scRGB) images are always rounded to the bit depth below.");
	ImGui::BeginDisabled(encoder.lossless);
	modified |= ImGui::SliderInt("Quality", &encoder.quality, 1, 100, "%d", ImGuiSliderFlags_AlwaysClamp);
	int chroma = encoder.chroma_420 ? 1 : 0;
	if (ImGui::Combo("Chroma", &chroma, "4:4:4 (sharpest)\0" "4:2:0 (most compatible)\0"))
	{
		encoder.chroma_420 = chroma == 1;
		modified = true;
	}
	ImGui::EndDisabled();
	int bit_depth = encoder.hdr_bit_depth == 12 ? 1 : 0;
	if (ImGui::Combo("HDR bit depth", &bit_depth, "10 bit (most compatible)\0" "12 bit\0"))
	{
		encoder.hdr_bit_depth = bit_depth == 1 ? 12 : 10;
		modified = true;
	}
	modified |= ImGui::SliderInt("Speed", &encoder.speed, 0, 10, "%d", ImGuiSliderFlags_AlwaysClamp);
	ImGui::SetItemTooltip("Lower values take much longer, but result in smaller files.");
	modified |= ImGui::Combo("Color space", &s_config.color_space, "Automatic\0" "sRGB (SDR)\0" "HDR10 (BT.2020 PQ)\0" "HLG (BT.2020 HLG)\0");
	ImGui::SetItemTooltip("Only change this if screenshots have wrong colors, because the game did not report its color space correctly.");

	ImGui::SeparatorText("Status");
	{
		const std::lock_guard<std::mutex> lock(s_jobs_mutex);
		const size_t pending = s_jobs.size() + (s_encoding ? 1 : 0);
		if (pending != 0)
			ImGui::Text("Encoding %u screenshot(s) ...", static_cast<unsigned int>(pending));
		ImGui::PushTextWrapPos(0.0f);
		if (s_status_is_error)
			ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.3f, 0.3f, 1.0f));
		ImGui::TextUnformatted(s_status.empty() ? "No screenshots saved yet." : s_status.c_str());
		if (s_status_is_error)
			ImGui::PopStyleColor();
		ImGui::PopTextWrapPos();
	}

	if (modified)
	{
		update_screenshot_event(s_config.follow_reshade);
		save_config();
	}
}

#pragma endregion

extern "C" __declspec(dllexport) const char *NAME = "AVIF Screenshot";
extern "C" __declspec(dllexport) const char *DESCRIPTION = "Saves screenshots as AVIF, with support for HDR.";

extern "C" __declspec(dllexport) bool AddonInit(HMODULE addon_module, HMODULE reshade_module)
{
	if (!reshade::register_addon(addon_module, reshade_module))
		return false;

	load_config();

	reshade::register_event<reshade::addon_event::init_swapchain>(on_init_swapchain);
	reshade::register_event<reshade::addon_event::destroy_swapchain>(on_destroy_swapchain);
	reshade::register_event<reshade::addon_event::destroy_effect_runtime>(on_destroy_effect_runtime);
	reshade::register_event<reshade::addon_event::reshade_finish_effects>(on_finish_effects);
	reshade::register_event<reshade::addon_event::reshade_present>(on_present);
	update_screenshot_event(s_config.follow_reshade);
	reshade::register_overlay(nullptr, draw_settings);
	return true;
}
extern "C" __declspec(dllexport) void AddonUninit(HMODULE addon_module, HMODULE reshade_module)
{
	// Finish pending screenshots before the code gets unloaded
	{
		const std::lock_guard<std::mutex> lock(s_jobs_mutex);
		s_stop = true;
		s_jobs_changed.notify_one();
	}
	if (s_worker.joinable())
		s_worker.join();

	reshade::unregister_addon(addon_module, reshade_module);
}

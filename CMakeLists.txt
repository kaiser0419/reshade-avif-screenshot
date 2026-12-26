cmake_minimum_required(VERSION 3.22)
project(reshade-avif-screenshot VERSION 1.1.0 LANGUAGES C CXX)

if(CMAKE_SIZEOF_VOID_P EQUAL 4)
	set(ADDON_SUFFIX ".addon32")
else()
	set(ADDON_SUFFIX ".addon64")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# Link the C++ runtime statically, so that the add-on is a single file without dependencies
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
set(CMAKE_POLICY_DEFAULT_CMP0091 NEW)

include(FetchContent)

# Encoder (statically linked, without a decoder)
# This takes precedence over the declaration in libavif, which clones the entire repository instead
FetchContent_Declare(libaom
	URL https://storage.googleapis.com/aom-releases/libaom-3.14.1.tar.gz
	URL_HASH SHA256=44bf90dbd23e734d50e70a8c41c285193922938bd0d3bc2ee56764d181d55ef5
	EXCLUDE_FROM_ALL)
set(BUILD_SHARED_LIBS OFF)
set(AVIF_CODEC_AOM LOCAL CACHE STRING "" FORCE)
set(AVIF_CODEC_AOM_DECODE OFF CACHE BOOL "" FORCE)
set(AVIF_LIBYUV OFF CACHE STRING "" FORCE)
set(AVIF_LIBSHARPYUV OFF CACHE STRING "" FORCE)
FetchContent_Declare(libavif
	GIT_REPOSITORY https://github.com/AOMediaCodec/libavif
	GIT_TAG v1.4.2
	GIT_SHALLOW ON)
FetchContent_MakeAvailable(libavif)

add_library(avif_writer STATIC src/avif_writer.cpp src/avif_writer.hpp)
target_include_directories(avif_writer PUBLIC src)
target_link_libraries(avif_writer PRIVATE avif)

if(WIN32)
	# Building against the headers of an older version keeps the add-on compatible with that and all later ones
	FetchContent_Declare(reshade
		GIT_REPOSITORY https://github.com/crosire/reshade
		GIT_TAG v6.7.0
		GIT_SHALLOW ON
		GIT_SUBMODULES ""
		SOURCE_SUBDIR include) # Has no CMakeLists.txt, so only downloads
	# Has to be the exact version 'reshade_overlay.hpp' asks for
	FetchContent_Declare(imgui
		GIT_REPOSITORY https://github.com/ocornut/imgui
		GIT_TAG v1.92.5-docking
		GIT_SHALLOW ON)
	FetchContent_MakeAvailable(reshade imgui)

	add_library(avif_screenshot MODULE src/addon.cpp src/addon.rc)
	target_include_directories(avif_screenshot PRIVATE "${reshade_SOURCE_DIR}/include" "${imgui_SOURCE_DIR}")
	target_compile_definitions(avif_screenshot PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
	target_link_libraries(avif_screenshot PRIVATE avif_writer shell32 shlwapi user32)
	set_target_properties(avif_screenshot PROPERTIES PREFIX "" SUFFIX "${ADDON_SUFFIX}")
endif()

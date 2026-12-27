set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)

include(FetchContent)

# The Bluetooth DualSense transports speaker audio as fixed-size Opus packets.
set(kyty_build_testing_saved "${BUILD_TESTING}")
set(BUILD_TESTING OFF)
set(OPUS_BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
set(OPUS_INSTALL_CMAKE_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
FetchContent_Declare(opus
	GIT_REPOSITORY https://github.com/xiph/opus.git
	GIT_TAG ddbe48383984d56acd9e1ab6a090c54ca6b735a6
	GIT_SHALLOW FALSE)
FetchContent_MakeAvailable(opus)
set(BUILD_TESTING "${kyty_build_testing_saved}")
install(FILES "${opus_SOURCE_DIR}/COPYING" DESTINATION "licenses/opus")

# Headsets are driven through OpenXR. Only the static loader is built; the runtime that serves it
# (for example SteamVR, Monado or Virtual Desktop) comes from the user's system.
set(DYNAMIC_LOADER OFF CACHE BOOL "" FORCE)
set(BUILD_WITH_SYSTEM_JSONCPP OFF CACHE BOOL "" FORCE)
FetchContent_Declare(openxr
	GIT_REPOSITORY https://github.com/KhronosGroup/OpenXR-SDK.git
	GIT_TAG f2448a8797c85814aa892efc1ab8707900fbcc78 # release-1.1.63
	GIT_SHALLOW FALSE)
FetchContent_MakeAvailable(openxr)
# The loader uses exceptions internally.
target_compile_options(openxr_loader PRIVATE -fexceptions)
install(FILES "${openxr_SOURCE_DIR}/LICENSE" DESTINATION "licenses/openxr")

# Noto Sans v2.015 (SIL Open Font License 1.1) is libFont's fallback font.
set(KYTY_NOTO_SANS_REPOSITORY "https://raw.githubusercontent.com/notofonts/notofonts.github.io")
set(KYTY_NOTO_SANS_COMMIT 42af67ccd12bc0e31ed85384bf73e39248265374)
set(KYTY_NOTO_SANS_BASE_URL "${KYTY_NOTO_SANS_REPOSITORY}/${KYTY_NOTO_SANS_COMMIT}/fonts")
set(KYTY_NOTO_SANS_DIR "${FETCHCONTENT_BASE_DIR}/noto-sans")
function(kyty_fetch_noto_sans path sha256)
	get_filename_component(name "${path}" NAME)
	file(DOWNLOAD "${KYTY_NOTO_SANS_BASE_URL}/${path}" "${KYTY_NOTO_SANS_DIR}/${name}"
		EXPECTED_HASH SHA256=${sha256})
endfunction()
kyty_fetch_noto_sans(LICENSE f2095b08bed08b23a6fe26112fcd679a2bee3f002eef077eb05d215ed1051bd8)
kyty_fetch_noto_sans(NotoSans/hinted/ttf/NotoSans-Regular.ttf
	478c558ea716033cd60c03438f628dfa75694dcf6b5f6d505a2f05fd2b4f3823)
kyty_fetch_noto_sans(NotoSans/hinted/ttf/NotoSans-Bold.ttf
	1df075a380fc7cb898acf64c1f7b3b4dd780de3caa860178bf929de35817a913)
kyty_fetch_noto_sans(NotoSans/hinted/ttf/NotoSans-Italic.ttf
	467e3f89eeca4108bb8710a2b9e0cf2281ac56d5b0609211a83776d0505eecb5)
kyty_fetch_noto_sans(NotoSans/hinted/ttf/NotoSans-BoldItalic.ttf
	1b602a9d6353be42c91df097a4857b69fa2696f26703d7a33b54a15d87c2622c)
install(FILES "${KYTY_NOTO_SANS_DIR}/LICENSE" DESTINATION "licenses/noto-sans")
set(KYTY_NOTO_SANS_DIR "${KYTY_NOTO_SANS_DIR}" PARENT_SCOPE)

# The guest instruction patcher needs a decoder/encoder and a small
# trampoline assembler. Pin the same revisions used by shadPS4's implementation.
set(XBYAK_BUILD_TESTS OFF CACHE BOOL "" FORCE)
FetchContent_Declare(
	xbyak
	GIT_REPOSITORY https://github.com/herumi/xbyak.git
	GIT_TAG 44a72f369268f7d552650891b296693e91db86bb
	GIT_SHALLOW FALSE
)

set(ZYDIS_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(ZYDIS_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
set(ZYDIS_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(ZYDIS_BUILD_DOXYGEN OFF CACHE BOOL "" FORCE)
FetchContent_Declare(
	zydis
	GIT_REPOSITORY https://github.com/zyantific/zydis.git
	GIT_TAG 120e0e705f8e3b507dc49377ac2879979f0d545c
	GIT_SUBMODULES_RECURSE TRUE
	GIT_SHALLOW FALSE
)

FetchContent_MakeAvailable(xbyak zydis)
target_compile_definitions(xbyak INTERFACE XBYAK_NO_EXCEPTION)

# ZArchive provides random-access reads for compressed game dumps. Build only
# the reader/writer library and its zstd dependency; the command-line tool is
# not part of KytyPS5's runtime distribution.
set(ZSTD_BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
set(ZSTD_BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(ZSTD_BUILD_STATIC ON CACHE BOOL "" FORCE)
set(ZSTD_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(ZSTD_LEGACY_SUPPORT OFF CACHE BOOL "" FORCE)
set(ZSTD_MULTITHREAD_SUPPORT OFF CACHE BOOL "" FORCE)
FetchContent_Declare(
	zstd
	GIT_REPOSITORY https://github.com/facebook/zstd.git
	GIT_TAG f8745da6ff1ad1e7bab384bd1f9d742439278e99
	GIT_SHALLOW FALSE
	SOURCE_SUBDIR build/cmake
)
# KYL4 archives (the ZArchive layout with LZ4 blocks, as HelixSR writes them). LZ4 is built in from source, as zstd
# is, so neither the emulator nor kyl4conv needs a system liblz4. Plain zstd archives read as before either way.
option(KYTY_ZARCHIVE_LZ4 "Read KYL4 (LZ4) ZArchives" ON)
set(kyty_zarchive_kyl4_patch "")
if(KYTY_ZARCHIVE_LZ4)
	set(kyty_zarchive_kyl4_patch COMMAND "${GIT_EXECUTABLE}" apply --ignore-whitespace
		"${CMAKE_CURRENT_SOURCE_DIR}/patches/zarchive-kyl4.patch"
		# KYTY_ZAR_ONE_READ: a request with cut blocks at its ends is one read (it goes on top of the LZ4 patch)
		"${CMAKE_CURRENT_SOURCE_DIR}/patches/zarchive-one-read.patch")
	# Only lib/lz4.c and lib/lz4hc.c are built (kyty_lz4 below), not lz4's own CMake project or its command-line tool.
	FetchContent_Declare(
		lz4
		GIT_REPOSITORY https://github.com/lz4/lz4.git
		GIT_TAG ebb370ca83af193212df4dcbadcc5d87bc0de2f0 # v1.10.0
		GIT_SHALLOW FALSE
		SOURCE_SUBDIR kyty-library-only
	)
	FetchContent_MakeAvailable(lz4)
endif()
# The patch step runs again only when its command changes, not when a patch does: the command names what is in them, and a changed patch
# configures again.
set(kyty_zarchive_patches "")
foreach(kyty_patch zarchive-reader zarchive-kyl4 zarchive-one-read zarchive-blocks)
	set(kyty_patch "${CMAKE_CURRENT_SOURCE_DIR}/patches/${kyty_patch}.patch")
	file(SHA256 "${kyty_patch}" kyty_patch_hash)
	string(SUBSTRING "${kyty_patch_hash}" 0 12 kyty_patch_hash)
	string(APPEND kyty_zarchive_patches " ${kyty_patch_hash}")
	set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${kyty_patch}")
endforeach()
FetchContent_Declare(
	zarchive_source
	GIT_REPOSITORY https://github.com/Exzap/ZArchive.git
	GIT_TAG d2c717730092c7bf8cbb033b12fd4001b7c4d932
	GIT_SHALLOW FALSE
	# From a clean tree: the source of an earlier build has the old patches in.
	PATCH_COMMAND "${GIT_EXECUTABLE}" checkout --quiet -- .
		COMMAND "${GIT_EXECUTABLE}" apply --ignore-whitespace
		"${CMAKE_CURRENT_SOURCE_DIR}/patches/zarchive-reader.patch"
		${kyty_zarchive_kyl4_patch}
		"${CMAKE_CURRENT_SOURCE_DIR}/patches/zarchive-blocks.patch"
		COMMAND "${CMAKE_COMMAND}" -E echo "ZArchive patches:${kyty_zarchive_patches}"
	SOURCE_SUBDIR kyty-library-only
)
FetchContent_MakeAvailable(zstd zarchive_source)

# Keep the fetched libraries' install rules out of the package.
foreach(kyty_dir "${opus_SOURCE_DIR}" "${openxr_SOURCE_DIR}" "${xbyak_SOURCE_DIR}" "${zydis_SOURCE_DIR}"
		"${zstd_SOURCE_DIR}/build/cmake")
	set_property(DIRECTORY "${kyty_dir}" PROPERTY EXCLUDE_FROM_ALL TRUE)
endforeach()

if(KYTY_ZARCHIVE_LZ4)
	add_library(kyty_lz4 STATIC "${lz4_SOURCE_DIR}/lib/lz4.c" "${lz4_SOURCE_DIR}/lib/lz4hc.c")
	target_include_directories(kyty_lz4 SYSTEM PUBLIC "${lz4_SOURCE_DIR}/lib")
	target_compile_options(kyty_lz4 PRIVATE -w)
endif()

add_library(zarchive STATIC
	"${zarchive_source_SOURCE_DIR}/src/zarchivereader.cpp"
	"${zarchive_source_SOURCE_DIR}/src/zarchivewriter.cpp"
	"${zarchive_source_SOURCE_DIR}/src/sha_256.c"
)
add_library(ZArchive::zarchive ALIAS zarchive)
target_include_directories(zarchive SYSTEM PUBLIC "${zarchive_source_SOURCE_DIR}/include")
target_include_directories(zarchive PRIVATE "${zstd_SOURCE_DIR}/lib")
target_link_libraries(zarchive PRIVATE libzstd_static)
if(KYTY_ZARCHIVE_LZ4)
	target_link_libraries(zarchive PRIVATE kyty_lz4)
	target_compile_definitions(zarchive PUBLIC KYTY_ZARCHIVE_ONE_READ=1) # zarchive-one-read.patch is in
endif()
target_compile_features(zarchive PRIVATE cxx_std_20)
target_compile_options(zarchive PRIVATE -w)

# kyl4conv (tools/kyl4conv) turns a zstd .zar into KYL4 with the zstd, LZ4 and SHA-256 code the emulator itself
# has, and ships next to it; kyl4-ztest reads files from two archives through the reader and compares them;
# kyl4pack writes KYL4 from a tar stream. All three are built with the emulator.
if(KYTY_ZARCHIVE_LZ4 AND UNIX)
	find_package(Threads REQUIRED)
	add_executable(kyl4conv "${CMAKE_SOURCE_DIR}/tools/kyl4conv/kyl4conv.cpp")
	target_include_directories(kyl4conv PRIVATE "${zstd_SOURCE_DIR}/lib" "${zarchive_source_SOURCE_DIR}/src")
	target_link_libraries(kyl4conv PRIVATE zarchive libzstd_static kyty_lz4 Threads::Threads)
	target_compile_features(kyl4conv PRIVATE cxx_std_20)
	add_executable(kyl4-ztest "${CMAKE_SOURCE_DIR}/tools/kyl4conv/ztest.cpp")
	target_link_libraries(kyl4-ztest PRIVATE zarchive)
	target_compile_features(kyl4-ztest PRIVATE cxx_std_20)
	# kyl4pack writes a KYL4 archive from a tar stream in one pass (pipe in, pipe out); see tools/kyl4conv/README.md.
	add_executable(kyl4pack "${CMAKE_SOURCE_DIR}/tools/kyl4conv/kyl4pack.cpp")
	target_include_directories(kyl4pack PRIVATE "${zarchive_source_SOURCE_DIR}/src")
	target_link_libraries(kyl4pack PRIVATE zarchive kyty_lz4 Threads::Threads)
	target_compile_features(kyl4pack PRIVATE cxx_std_20)
	install(TARGETS kyl4conv kyl4pack DESTINATION .)
	cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL add_dependencies kyty_emulator kyl4conv kyl4-ztest kyl4pack)
endif()

set(SDL_SHARED OFF CACHE BOOL "" FORCE)
add_subdirectory(SDL3)

add_library(Vulkan-Headers INTERFACE)
add_library(Vulkan::Headers ALIAS Vulkan-Headers)
target_include_directories(Vulkan-Headers INTERFACE
	"${CMAKE_CURRENT_SOURCE_DIR}/Vulkan-Headers/include"
)

add_library(imgui STATIC
	imgui/imgui.cpp
	imgui/imgui_draw.cpp
	imgui/imgui_tables.cpp
	imgui/imgui_widgets.cpp
	imgui/backends/imgui_impl_vulkan.cpp
)
target_include_directories(imgui PUBLIC
	"${CMAKE_CURRENT_SOURCE_DIR}/imgui"
	"${CMAKE_CURRENT_SOURCE_DIR}/imgui/backends"
)
target_compile_definitions(imgui PRIVATE IMGUI_IMPL_VULKAN_NO_PROTOTYPES)
target_link_libraries(imgui PUBLIC Vulkan::Headers)
target_compile_options(imgui PRIVATE -w)

add_subdirectory(xxHash/build/cmake)

set(FMT_DOC OFF CACHE BOOL "" FORCE)
set(FMT_INSTALL OFF CACHE BOOL "" FORCE)
set(FMT_MODULE OFF CACHE BOOL "" FORCE)
set(FMT_TEST OFF CACHE BOOL "" FORCE)
add_subdirectory(fmt EXCLUDE_FROM_ALL)

set(JSON_BuildTests OFF CACHE BOOL "" FORCE)
set(JSON_Install OFF CACHE BOOL "" FORCE)
add_subdirectory(nlohmann_json EXCLUDE_FROM_ALL)

set(SPDLOG_BUILD_ALL OFF CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_EXAMPLE OFF CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_BENCH OFF CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_WARNINGS OFF CACHE BOOL "" FORCE)
set(SPDLOG_INSTALL OFF CACHE BOOL "" FORCE)
set(SPDLOG_FMT_EXTERNAL ON CACHE BOOL "" FORCE)
set(SPDLOG_NO_EXCEPTIONS ON CACHE BOOL "" FORCE)
add_subdirectory(spdlog EXCLUDE_FROM_ALL)

if (NOT TARGET FFmpeg::ffmpeg)
	set(ARCHITECTURE x86_64)
	add_subdirectory(ffmpeg-core)
	add_library(FFmpeg::ffmpeg ALIAS ffmpeg)
endif()

# LibAtrac9 is built from a copy with patches/libatrac9-bounds.patch: the submodule is another project's repository and
# stays as it is. The ceiling keeps git from taking the copy for a part of this repository and skipping the patch.
set(kyty_atrac9_dir "${CMAKE_CURRENT_BINARY_DIR}/libatrac9-patched")
set(kyty_atrac9_patch "${CMAKE_CURRENT_SOURCE_DIR}/patches/libatrac9-bounds.patch")
file(GLOB kyty_atrac9_files CONFIGURE_DEPENDS LibAtrac9/C/src/*.c LibAtrac9/C/src/*.h)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${kyty_atrac9_patch}" ${kyty_atrac9_files})
file(REMOVE_RECURSE "${kyty_atrac9_dir}")
file(COPY ${kyty_atrac9_files} DESTINATION "${kyty_atrac9_dir}")
execute_process(
	COMMAND "${CMAKE_COMMAND}" -E env "GIT_CEILING_DIRECTORIES=${CMAKE_CURRENT_BINARY_DIR}"
		"${GIT_EXECUTABLE}" apply --ignore-whitespace --verbose "${kyty_atrac9_patch}"
	WORKING_DIRECTORY "${kyty_atrac9_dir}"
	RESULT_VARIABLE kyty_atrac9_result
	ERROR_VARIABLE kyty_atrac9_output)
if(NOT kyty_atrac9_result EQUAL 0 OR NOT kyty_atrac9_output MATCHES "Applied patch unpack.c cleanly")
	message(FATAL_ERROR "LibAtrac9: ${kyty_atrac9_patch} was not applied: ${kyty_atrac9_output}")
endif()
file(GLOB LIBATRAC9_SOURCES "${kyty_atrac9_dir}/*.c")
add_library(LibAtrac9 STATIC ${LIBATRAC9_SOURCES})
target_include_directories(LibAtrac9 PUBLIC "${kyty_atrac9_dir}")

set(TRACY_STATIC ON CACHE BOOL "" FORCE)
set(TRACY_ENABLE ON CACHE BOOL "" FORCE)
set(TRACY_NO_CRASH_HANDLER ON CACHE BOOL "" FORCE)
set(TRACY_ON_DEMAND ON CACHE BOOL "" FORCE)
set(TRACY_DELAYED_INIT ON CACHE BOOL "" FORCE)
set(TRACY_MANUAL_LIFETIME ON CACHE BOOL "" FORCE)
add_subdirectory(tracy EXCLUDE_FROM_ALL)
if (TARGET TracyClient)
	if (CLANG)
		target_compile_options(TracyClient PRIVATE
			-Wno-error
			-Wno-braced-scalar-init
			-Wno-format
			-Wno-unused-variable
		)
	endif()
endif()

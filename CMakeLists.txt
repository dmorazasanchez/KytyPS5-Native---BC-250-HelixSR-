cmake_minimum_required(VERSION 3.19...4.3)

if(CMAKE_VERSION VERSION_GREATER_EQUAL 4.0)
	set(CMAKE_POLICY_VERSION_MINIMUM 3.10 CACHE STRING "Minimum policy version for bundled dependencies")
endif()

get_property(KYTY_GENERATOR_IS_MULTI_CONFIG GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
if(NOT KYTY_GENERATOR_IS_MULTI_CONFIG AND NOT CMAKE_BUILD_TYPE)
	set(CMAKE_BUILD_TYPE Release CACHE STRING "Choose the type of build" FORCE)
	set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS Debug Release RelWithDebInfo MinSizeRel)
endif()

project(Kyty)

find_program(SCCACHE_PROGRAM sccache)
find_program(CCACHE_PROGRAM ccache)

foreach(lang IN ITEMS C CXX)
    # An explicitly empty launcher disables caching for this language.
    if(NOT DEFINED CMAKE_${lang}_COMPILER_LAUNCHER)
        if(SCCACHE_PROGRAM)
            set(CMAKE_${lang}_COMPILER_LAUNCHER "${SCCACHE_PROGRAM}")
            message(STATUS "sccache enabled for ${lang}: ${SCCACHE_PROGRAM}")
        elseif(CCACHE_PROGRAM)
            set(CMAKE_${lang}_COMPILER_LAUNCHER "${CCACHE_PROGRAM}")
            message(STATUS "ccache enabled for ${lang}: ${CCACHE_PROGRAM}")
        endif()
    endif()
endforeach()

set(KYTY_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/src")
set(KYTY_TESTS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/tests")
set(KYTY_THIRD_PARTY_DIR "${CMAKE_CURRENT_SOURCE_DIR}/3rdparty")

if(CMAKE_SYSTEM_NAME MATCHES ".*Linux")
	set(LINUX TRUE)
endif()

if (NOT LINUX)
    message(FATAL_ERROR "only Linux builds are supported")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

include("${KYTY_SOURCE_DIR}/utils.cmake")
include(CTest)

option(KYTY_ENABLE_CLANG_TIDY "Run clang-tidy checks during builds" OFF)

set(KYTY_BUILD_ORIGIN "Source" CACHE STRING "Build provenance shown in diagnostics")
set_property(CACHE KYTY_BUILD_ORIGIN PROPERTY STRINGS Source Official Fork)
if(NOT KYTY_BUILD_ORIGIN STREQUAL "Source" AND NOT KYTY_BUILD_ORIGIN STREQUAL "Official" AND
   NOT KYTY_BUILD_ORIGIN STREQUAL "Fork")
	message(FATAL_ERROR "KYTY_BUILD_ORIGIN must be Source, Official, or Fork")
endif()

set(KYTY_RELEASE_TAG "" CACHE STRING "Release tag embedded in official builds")
set(KYTY_BUILD_REPOSITORY "" CACHE STRING "GitHub repository embedded in fork builds")
set(KYTY_OFFICIAL_BUILD OFF)
set(KYTY_FORK_BUILD OFF)
if(KYTY_BUILD_ORIGIN STREQUAL "Official")
	if(KYTY_RELEASE_TAG STREQUAL "")
		message(FATAL_ERROR "Official builds require KYTY_RELEASE_TAG")
	endif()
	set(KYTY_OFFICIAL_BUILD ON)
elseif(KYTY_BUILD_ORIGIN STREQUAL "Fork")
	if(KYTY_BUILD_REPOSITORY STREQUAL "")
		message(FATAL_ERROR "Fork builds require KYTY_BUILD_REPOSITORY")
	endif()
	set(KYTY_FORK_BUILD ON)
endif()

set(CMAKE_WINDOWS_EXPORT_ALL_SYMBOLS ON)

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
	message(FATAL_ERROR "only 64-bit builds are supported")
endif()

if(CMAKE_BUILD_TYPE MATCHES Debug)
	set(KYTY_BUILD KYTY_BUILD_DEBUG)
else()
	set(KYTY_BUILD KYTY_BUILD_RELEASE)
endif()

set(KYTY_PLATFORM KYTY_PLATFORM_LINUX)

set(CLANG FALSE)
set(GCC FALSE)

if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
	set(CLANG TRUE)
	set(KYTY_COMPILER CLANG)
	set(KYTY_LINKER LLD)
elseif(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
	set(GCC TRUE)
	set(KYTY_COMPILER GCC)
	set(KYTY_LINKER LD)
else()
	message(FATAL_ERROR "only Clang and GCC are supported; found ${CMAKE_CXX_COMPILER_ID}")
endif()

set(KYTY_PROJECT_NAME "Emulator" CACHE STRING "Project name suffix")

string(TOLOWER ${KYTY_COMPILER} KYTY_COMPILER_ID)
string(TOLOWER ${KYTY_LINKER} KYTY_LINKER_ID)

if (CLANG AND (KYTY_LINKER STREQUAL LLD))
	set(KYTY_LD_OPTIONS "-fuse-ld=lld")
endif()

project(Kyty${KYTY_PROJECT_NAME}${CMAKE_BUILD_TYPE}${KYTY_COMPILER} VERSION 0.3.0)

include_directories(
	${KYTY_THIRD_PARTY_DIR}/gtest/include
	${KYTY_THIRD_PARTY_DIR}/gtest
	${KYTY_THIRD_PARTY_DIR}/fmt/include
	${KYTY_THIRD_PARTY_DIR}/magic_enum/include/magic_enum
	${PROJECT_BINARY_DIR}
	${KYTY_SOURCE_DIR}
)

set(KYTY_VERSION "${PROJECT_VERSION}")

configure_file(
  ${KYTY_SOURCE_DIR}/cmake_config.h.in
  ${PROJECT_BINARY_DIR}/cmake_config.h
  )

find_package(Git)

add_custom_target(KytyGitVersion
	COMMAND ${CMAKE_COMMAND}
		-D INPUT_FILE=${KYTY_SOURCE_DIR}/kytyGitVersion.h.in
		-D OUTPUT_FILE=${PROJECT_BINARY_DIR}/kytyGitVersion.h
		-D GIT_EXECUTABLE=${GIT_EXECUTABLE}
		-D GIT_WORKING_DIRECTORY=${CMAKE_CURRENT_SOURCE_DIR}
		-P ${KYTY_SOURCE_DIR}/generate_version.cmake
	BYPRODUCTS ${PROJECT_BINARY_DIR}/kytyGitVersion.h
	COMMENT "Generate kytyGitVersion.h"
)

add_library(kyty_git_version INTERFACE)
add_dependencies(kyty_git_version KytyGitVersion)

# The build time for the Home menu's build line (src/buildTime.cpp, kyty_emulator only).
add_custom_target(KytyBuildTime
	COMMAND ${CMAKE_COMMAND}
		-D OUTPUT_FILE=${PROJECT_BINARY_DIR}/kytyBuildTime.h
		-P ${KYTY_SOURCE_DIR}/generate_build_time.cmake
	BYPRODUCTS ${PROJECT_BINARY_DIR}/kytyBuildTime.h
	COMMENT "Generate kytyBuildTime.h"
)

if (CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 12.0.0)
	list(APPEND KYTY_IWYU
		kyty_emulator
		common
		#launcher
	)
	list(APPEND KYTY_CLANG_TIDY
		kyty_emulator
		#common
		launcher
	)
endif()

option(KYTY_BUILD_LAUNCHER "Build Qt launcher" ON)

config_compiler_and_linker()

# PS5 PKG/FPKG direct reader (src/common/pkgArchive.cpp): headerless PFS/NAPS Kraken blocks are decoded by the MIT
# oozextract decoder, wrapped by 3rdparty/kyty_kraken/wrapper. Building it needs cargo; without cargo the
# reader is disabled and the build continues without .pkg/.fpkg support.
option(KYTY_ENABLE_PKG "Read PS5 debug/fake packages (.pkg/.fpkg) directly (requires cargo)" ON)
set(KYTY_PKG_ENABLED FALSE)
set(KYTY_KRAKEN_SOURCE_DIR "${KYTY_THIRD_PARTY_DIR}/kyty_kraken")
if(KYTY_ENABLE_PKG)
	find_program(KYTY_CARGO_EXECUTABLE NAMES cargo HINTS "$ENV{HOME}/.cargo/bin" "$ENV{CARGO_HOME}/bin")
	if(KYTY_CARGO_EXECUTABLE)
		set(KYTY_KRAKEN_TARGET_DIR "${CMAKE_CURRENT_BINARY_DIR}/kyty_kraken")
		set(KYTY_KRAKEN_LIB "${KYTY_KRAKEN_TARGET_DIR}/release/libkyty_kraken.a")
		file(GLOB_RECURSE KYTY_KRAKEN_SOURCES CONFIGURE_DEPENDS
			"${KYTY_KRAKEN_SOURCE_DIR}/oozextract/src/*.rs"
			"${KYTY_KRAKEN_SOURCE_DIR}/wrapper/src/*.rs"
		)
		add_custom_command(
			OUTPUT "${KYTY_KRAKEN_LIB}"
			COMMAND "${CMAKE_COMMAND}" -E make_directory "${KYTY_KRAKEN_TARGET_DIR}"
			COMMAND "${KYTY_CARGO_EXECUTABLE}" build --release
				--manifest-path "${KYTY_KRAKEN_SOURCE_DIR}/wrapper/Cargo.toml"
				--target-dir "${KYTY_KRAKEN_TARGET_DIR}"
			COMMAND "${CMAKE_COMMAND}" -E copy_if_different
				"${KYTY_KRAKEN_TARGET_DIR}/release/libkyty_kraken.a" "${KYTY_KRAKEN_LIB}.tmp"
			COMMAND "${CMAKE_COMMAND}" -E rename "${KYTY_KRAKEN_LIB}.tmp" "${KYTY_KRAKEN_LIB}"
			DEPENDS ${KYTY_KRAKEN_SOURCES}
			COMMENT "Building kyty_kraken (oozextract)"
			VERBATIM
		)
		add_custom_target(kyty_kraken_build DEPENDS "${KYTY_KRAKEN_LIB}")
		add_library(kyty_kraken_lib STATIC IMPORTED GLOBAL)
		set_target_properties(kyty_kraken_lib PROPERTIES IMPORTED_LOCATION "${KYTY_KRAKEN_LIB}")
		add_dependencies(kyty_kraken_lib kyty_kraken_build)
		if(LINUX)
			find_package(Threads REQUIRED)
			target_link_libraries(kyty_kraken_lib INTERFACE ${CMAKE_DL_LIBS} Threads::Threads m)
		endif()
		set(KYTY_PKG_ENABLED TRUE)
		message(STATUS "PS5 PKG reader: enabled (cargo: ${KYTY_CARGO_EXECUTABLE})")
	else()
		message(WARNING "KYTY_ENABLE_PKG is ON but cargo was not found; building without .pkg/.fpkg support")
	endif()
endif()

add_subdirectory("${KYTY_THIRD_PARTY_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/3rdparty")
add_subdirectory("${KYTY_SOURCE_DIR}/common" "${CMAKE_CURRENT_BINARY_DIR}/common")

file(GLOB kyty_emulator_src CONFIGURE_DEPENDS
	"${KYTY_SOURCE_DIR}/libs/*.cpp"
	"${KYTY_SOURCE_DIR}/libs/*.h"
	"${KYTY_SOURCE_DIR}/graphics/*.cpp"
	"${KYTY_SOURCE_DIR}/graphics/*.h"
	"${KYTY_SOURCE_DIR}/graphics/guest_gpu/*.cpp"
	"${KYTY_SOURCE_DIR}/graphics/guest_gpu/*.h"
	"${KYTY_SOURCE_DIR}/graphics/guest_gpu/command_processor/*.cpp"
	"${KYTY_SOURCE_DIR}/graphics/guest_gpu/command_processor/*.h"
	"${KYTY_SOURCE_DIR}/graphics/native_gpu/*.cpp"
	"${KYTY_SOURCE_DIR}/graphics/native_gpu/*.h"
	"${KYTY_SOURCE_DIR}/graphics/picture/*/*.cpp"
	"${KYTY_SOURCE_DIR}/graphics/picture/adapters/*/*.cpp"
	"${KYTY_SOURCE_DIR}/graphics/picture/*/*.h"
	"${KYTY_SOURCE_DIR}/graphics/picture/framegen/*/*.cpp"
	"${KYTY_SOURCE_DIR}/graphics/picture/framegen/*/*.h"
	"${KYTY_SOURCE_DIR}/graphics/picture/adapters/*/*.h"
	"${KYTY_SOURCE_DIR}/graphics/host_gpu/*.cpp"
	"${KYTY_SOURCE_DIR}/graphics/host_gpu/*.h"
	"${KYTY_SOURCE_DIR}/graphics/host_gpu/renderer/*.cpp"
	"${KYTY_SOURCE_DIR}/graphics/host_gpu/renderer/*.h"
	"${KYTY_SOURCE_DIR}/graphics/host_gpu/renderer/cache/*.cpp"
	"${KYTY_SOURCE_DIR}/graphics/host_gpu/renderer/cache/*.h"
	"${KYTY_SOURCE_DIR}/graphics/host_gpu/renderer/image/*.cpp"
	"${KYTY_SOURCE_DIR}/graphics/host_gpu/renderer/image/*.h"
	"${KYTY_SOURCE_DIR}/graphics/shader/*.cpp"
	"${KYTY_SOURCE_DIR}/graphics/shader/*.h"
	"${KYTY_SOURCE_DIR}/graphics/presentation/*.cpp"
	"${KYTY_SOURCE_DIR}/graphics/presentation/*.h"
	"${KYTY_SOURCE_DIR}/graphics/presentation/window/*.cpp"
	"${KYTY_SOURCE_DIR}/graphics/presentation/window/*.h"
	"${KYTY_SOURCE_DIR}/kernel/*.cpp"
	"${KYTY_SOURCE_DIR}/kernel/*.h"
	"${KYTY_SOURCE_DIR}/loader/*.cpp"
	"${KYTY_SOURCE_DIR}/loader/*.h"
)
# What nativeUpscaler.h offers is in graphics/picture/run/ and nativeUpscaler.cpp with the upscaler, in nativeUpscalerOff.cpp for a build without it. This list is one without
# (the tests that link the whole emulator use it as it is); kyty_emulator changes the one for the other, see KYTY_NATIVE_UPSCALER.
list(FILTER kyty_emulator_src EXCLUDE REGEX "/graphics/picture/run/[^/]*\\.cpp$")
# So it is with the frame generator that is built with the FidelityFX SDK and the native-motion one, which uses its images, but for the memory they need, which
# framegen/memoryNeed.cpp asks of each.
list(FILTER kyty_emulator_src EXCLUDE REGEX "/graphics/picture/framegen/(fsr3|native|kfd)/[^/]*\\.(cpp|h)$")
list(APPEND kyty_emulator_src "${KYTY_SOURCE_DIR}/graphics/picture/framegen/fsr3/memoryNeed.cpp" "${KYTY_SOURCE_DIR}/graphics/picture/framegen/native/memoryNeed.cpp")
list(REMOVE_ITEM kyty_emulator_src "${KYTY_SOURCE_DIR}/graphics/native_gpu/nativeUpscaler.cpp")

find_program(KYTY_GLSLANG_VALIDATOR NAMES glslangValidator glslang REQUIRED)
set(gpu_tiler_shader_dir "${KYTY_SOURCE_DIR}/graphics/host_gpu/shaders")
set(gpu_tiler_generated_dir "${PROJECT_BINARY_DIR}/gpu_tiler_shaders")
set(gpu_tiler_shader_names
	standard256
	standard4
	standard4_3d
	standard64
	standard64_3d
	prt
	prt_3d
	render_target
	depth
	color_transform
)
file(GLOB gpu_tiler_shader_includes CONFIGURE_DEPENDS "${gpu_tiler_shader_dir}/gpu_tiler_*.inc")
foreach(shader_name IN LISTS gpu_tiler_shader_names)
	set(shader_source "${gpu_tiler_shader_dir}/gpu_tiler_${shader_name}.comp")
	set(shader_spv "${gpu_tiler_generated_dir}/gpu_tiler_${shader_name}.spv")
	set(shader_header "${gpu_tiler_generated_dir}/gpu_tiler_${shader_name}_spv.h")
	string(TOUPPER "GPU_TILER_${shader_name}_SPV" shader_symbol)
	add_custom_command(
		OUTPUT "${shader_header}"
		COMMAND ${CMAKE_COMMAND} -E make_directory "${gpu_tiler_generated_dir}"
		COMMAND "${KYTY_GLSLANG_VALIDATOR}" -V --target-env vulkan1.3 -Os
		        "-I${gpu_tiler_shader_dir}" -o "${shader_spv}" "${shader_source}"
		COMMAND ${CMAKE_COMMAND} -DINPUT=${shader_spv} -DOUTPUT=${shader_header}
		        -DSYMBOL=${shader_symbol} -P "${KYTY_SOURCE_DIR}/embed_spirv.cmake"
		DEPENDS "${shader_source}" ${gpu_tiler_shader_includes}
		VERBATIM
	)
	list(APPEND gpu_tiler_shader_headers "${shader_header}")
endforeach()

list(APPEND kyty_emulator_src ${gpu_tiler_shader_headers})

set(gpu_blit_generated_dir "${PROJECT_BINARY_DIR}/gpu_blit_shaders")
function(add_gpu_blit_shader shader_name shader_file)
	set(shader_source "${gpu_tiler_shader_dir}/${shader_file}")
	set(shader_spv "${gpu_blit_generated_dir}/${shader_name}.spv")
	set(shader_header "${gpu_blit_generated_dir}/${shader_name}_spv.h")
	string(TOUPPER "${shader_name}_SPV" shader_symbol)
	add_custom_command(
		OUTPUT "${shader_header}"
		COMMAND ${CMAKE_COMMAND} -E make_directory "${gpu_blit_generated_dir}"
		COMMAND "${KYTY_GLSLANG_VALIDATOR}" -V --target-env vulkan1.3 -Os ${ARGN}
		        "-I${gpu_tiler_shader_dir}" -o "${shader_spv}" "${shader_source}"
		COMMAND ${CMAKE_COMMAND} -DINPUT=${shader_spv} -DOUTPUT=${shader_header}
		        -DSYMBOL=${shader_symbol} -P "${KYTY_SOURCE_DIR}/embed_spirv.cmake"
		DEPENDS "${shader_source}" "${gpu_tiler_shader_dir}/gpu_video_out_hdr10_to_sdr.inc"
		VERBATIM
	)
	set(gpu_blit_shader_headers ${gpu_blit_shader_headers} "${shader_header}" PARENT_SCOPE)
endfunction()
add_gpu_blit_shader(gpu_blit_fs_triangle gpu_blit_fs_triangle.vert)
add_gpu_blit_shader(gpu_video_out_overlay gpu_video_out_overlay.frag)
add_gpu_blit_shader(gpu_video_out_external gpu_video_out_external.frag)
add_gpu_blit_shader(gpu_imgui_hdr gpu_video_out_overlay.frag -DIMGUI_HDR=1)
add_gpu_blit_shader(gpu_postfx gpu_postfx.frag) # post-processing of the final frame (presentation/postFx.h)
# At SPIR-V 1.6 glslang declares a task shader's workgroup size with LocalSizeId, which needs maintenance4.
list(APPEND kyty_emulator_src ${gpu_blit_shader_headers})

list(APPEND kyty_emulator_src
	"${KYTY_SOURCE_DIR}/emulator.h"
	"${KYTY_SOURCE_DIR}/emulator.cpp"
)
list(REMOVE_DUPLICATES kyty_emulator_src)

set(kyty_emulator_link_libraries common Vulkan::Headers SDL3::SDL3-static imgui xxhash FFmpeg::ffmpeg fmt::fmt nlohmann_json::nlohmann_json LibAtrac9 kyty_git_version Zydis::Zydis xbyak::xbyak opus OpenXR::openxr_loader libzstd_static)

# Linux system libraries.
if(LINUX)
	find_package(Threads REQUIRED)
	list(APPEND kyty_emulator_link_libraries m ${CMAKE_DL_LIBS} Threads::Threads)
endif()

set(inc_headers
	${KYTY_SOURCE_DIR}
	${KYTY_THIRD_PARTY_DIR}/VulkanMemoryAllocator/include
	${KYTY_THIRD_PARTY_DIR}/fmt/include
	${KYTY_THIRD_PARTY_DIR}/xxHash
	${KYTY_THIRD_PARTY_DIR}/renderdoc
	${KYTY_THIRD_PARTY_DIR}/stb
	${KYTY_THIRD_PARTY_DIR}
)

list(APPEND check_headers
	${KYTY_SOURCE_DIR}
)

function(add_kyty_full_emulator_test target source)
	# The emulator's sources are compiled once for all of these tests (object library kyty_emulator_test_objs), not
	# once per test: 14 tests each compiled all ~270 files, about 15,500 CPU-seconds of a full test build against
	# 1,050 for the emulator itself. The tests' compile flags for those files differed only in unused include
	# directories. A test that needs its own compile definitions inside the emulator's sources passes OWN_OBJECTS and
	# compiles them itself.
	if ("OWN_OBJECTS" IN_LIST ARGN)
		add_executable(${target} EXCLUDE_FROM_ALL ${source} ${kyty_emulator_src})
	else()
		if (NOT TARGET kyty_emulator_test_objs)
			add_library(kyty_emulator_test_objs OBJECT EXCLUDE_FROM_ALL ${kyty_emulator_src})
			target_link_libraries(kyty_emulator_test_objs ${kyty_emulator_link_libraries})
			target_include_directories(kyty_emulator_test_objs PRIVATE ${inc_headers})
		endif()
		add_executable(${target} EXCLUDE_FROM_ALL ${source} $<TARGET_OBJECTS:kyty_emulator_test_objs>)
	endif()
	target_link_libraries(${target} ${kyty_emulator_link_libraries})
	target_include_directories(${target} PRIVATE ${inc_headers})
endfunction()

add_executable(build_flags_tests EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/BuildFlagsTests.cpp")

# KYTY_LONG_WAITS and the W watch's wait table: nothing when off, the same lines and entries when on.
add_executable(long_wait_tests EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/LongWaitTests.cpp")
target_include_directories(long_wait_tests PRIVATE ${inc_headers})

# The physical-memory plan: the console split, the Trinity bonus and KYTY_DIRECT_MEMORY_MB.
add_executable(memory_budget_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/MemoryBudgetTests.cpp")
target_link_libraries(memory_budget_tests kyty_test_gtest)
target_include_directories(memory_budget_tests PRIVATE ${inc_headers})

# KYTY_SYSPARAM_HOST: the console's date/time settings from the host's locale and zone.
add_executable(system_params_tests EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/SystemParamsTests.cpp")
target_link_libraries(system_params_tests kyty_test_gtest)
target_include_directories(system_params_tests PRIVATE ${inc_headers})

# Kyty's child processes start without its open files, the GPU among them (common/childLauncher.h). Real processes, no GPU.
add_executable(child_launcher_tests EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/ChildLauncherTests.cpp")
target_link_libraries(child_launcher_tests common kyty_test_gtest)
target_include_directories(child_launcher_tests PRIVATE ${inc_headers})

# KYTY_MALLOC_MMAP_THRESHOLD parsing.
add_executable(malloc_tuning_tests EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/MallocTuningTests.cpp")
target_link_libraries(malloc_tuning_tests kyty_test_gtest)
target_include_directories(malloc_tuning_tests PRIVATE ${inc_headers})

add_executable(archive_file_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/ArchiveFileTests.cpp"
)
target_link_libraries(archive_file_tests common ZArchive::zarchive)
target_include_directories(archive_file_tests PRIVATE ${inc_headers})

if(KYTY_PKG_ENABLED)
	add_executable(pkg_archive_tests EXCLUDE_FROM_ALL
		"${KYTY_TESTS_DIR}/PkgArchiveTests.cpp"
	)
	target_link_libraries(pkg_archive_tests common kyty_kraken_lib kyty_test_gtest)
	target_include_directories(pkg_archive_tests PRIVATE ${inc_headers})
endif()

add_executable(block_reader_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/BlockReaderTests.cpp"
)
target_link_libraries(block_reader_tests common)
target_include_directories(block_reader_tests PRIVATE ${inc_headers})

add_executable(apr_crew_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/AprCrewTests.cpp"
)
target_link_libraries(apr_crew_tests common)
target_include_directories(apr_crew_tests PRIVATE ${inc_headers})

add_executable(direct_read_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/DirectReadTests.cpp"
)
target_link_libraries(direct_read_tests common)
target_include_directories(direct_read_tests PRIVATE ${inc_headers})

add_executable(notice_screen_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/NoticeScreenTests.cpp"
	"${KYTY_SOURCE_DIR}/graphics/presentation/noticeScreen.cpp"
	"${KYTY_SOURCE_DIR}/graphics/presentation/qrCode.cpp"
)
target_link_libraries(notice_screen_tests SDL3::SDL3-static)
target_include_directories(notice_screen_tests PRIVATE ${inc_headers})
target_compile_definitions(notice_screen_tests PRIVATE KYTY_ASSETS="${CMAKE_CURRENT_SOURCE_DIR}/assets")

add_executable(trophy_system_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/TrophySystemTests.cpp"
)
target_link_libraries(trophy_system_tests common Vulkan::Headers)
target_include_directories(trophy_system_tests PRIVATE ${inc_headers})

add_executable(avplayer_file_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/AvPlayerFileTests.cpp"
	"${KYTY_SOURCE_DIR}/loader/timer.cpp"
)
target_link_libraries(avplayer_file_tests common FFmpeg::ffmpeg ZArchive::zarchive)
target_include_directories(avplayer_file_tests PRIVATE ${inc_headers})

# AvPlayer's video helpers (libs/avPlayerVideo.h): the direct NV12 conversion against the sws_scale path it
# replaces, and the parts that need no player.
add_executable(avplayer_nv12_tests EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/AvPlayerNv12Tests.cpp")
target_link_libraries(avplayer_nv12_tests FFmpeg::ffmpeg kyty_test_gtest)
target_include_directories(avplayer_nv12_tests PRIVATE ${inc_headers})

add_executable(vdecsw_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/VdecswTests.cpp"
	"${KYTY_SOURCE_DIR}/libs/videoDec2Decoder.cpp"
	"${KYTY_SOURCE_DIR}/loader/timer.cpp"
)
target_link_libraries(vdecsw_tests common FFmpeg::ffmpeg)
target_include_directories(vdecsw_tests PRIVATE ${inc_headers})

add_executable(videodec2_frame_size_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/VideoDec2FrameSizeTests.cpp"
	"${KYTY_SOURCE_DIR}/libs/videoDec2Decoder.cpp"
	"${KYTY_SOURCE_DIR}/loader/timer.cpp"
)
target_link_libraries(videodec2_frame_size_tests common FFmpeg::ffmpeg)
target_include_directories(videodec2_frame_size_tests PRIVATE ${inc_headers})

add_executable(bit_array_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/BitArrayTests.cpp"
)
target_include_directories(bit_array_tests PRIVATE ${inc_headers})

add_executable(rpf9_archive_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/Rpf9ArchiveTests.cpp"
	"${KYTY_SOURCE_DIR}/loader/rpf9Archive.cpp"
)
target_include_directories(rpf9_archive_tests PRIVATE ${inc_headers})

add_executable(gfx_abc_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/GfxAbcTests.cpp"
	"${KYTY_SOURCE_DIR}/loader/gfxAbc.cpp"
)
target_include_directories(gfx_abc_tests PRIVATE ${inc_headers})

add_executable(gfx_movie_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/GfxMovieTests.cpp"
	"${KYTY_SOURCE_DIR}/loader/gfxMovie.cpp"
	"${KYTY_SOURCE_DIR}/loader/gfxSvg.cpp"
	"${KYTY_SOURCE_DIR}/loader/gfxAbc.cpp"
)
target_include_directories(gfx_movie_tests PRIVATE ${inc_headers})

add_executable(pad_glyphs_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/PadGlyphsTests.cpp"
	"${KYTY_SOURCE_DIR}/loader/padGlyphs.cpp"
	"${KYTY_SOURCE_DIR}/loader/gfxMovie.cpp"
	"${KYTY_SOURCE_DIR}/loader/gfxSvg.cpp"
	"${KYTY_SOURCE_DIR}/loader/gfxAbc.cpp"
	"${KYTY_SOURCE_DIR}/loader/rpf9Archive.cpp"
)
target_include_directories(pad_glyphs_tests PRIVATE ${inc_headers})

add_executable(game_restart_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/GameRestartTests.cpp"
)
target_include_directories(game_restart_tests PRIVATE ${inc_headers})

add_executable(headset_picture_tests EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/HeadsetPictureTests.cpp")
target_link_libraries(headset_picture_tests common fmt::fmt Vulkan::Headers)
target_include_directories(headset_picture_tests PRIVATE ${inc_headers})

add_executable(overlay_code_tests EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/OverlayCodeTests.cpp")
target_include_directories(overlay_code_tests PRIVATE ${inc_headers})

add_executable(headset_overlay_tests EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/HeadsetOverlayTests.cpp")
target_link_libraries(headset_overlay_tests common fmt::fmt Vulkan::Headers Threads::Threads)
target_include_directories(headset_overlay_tests PRIVATE ${inc_headers})

add_executable(headset_link_tests EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/HeadsetLinkTests.cpp")
target_link_libraries(headset_link_tests common fmt::fmt Vulkan::Headers Threads::Threads)
target_include_directories(headset_link_tests PRIVATE ${inc_headers})

add_executable(video_out_vrr_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/VideoOutVrrTests.cpp"
	"${KYTY_SOURCE_DIR}/graphics/presentation/displayVblank.cpp"
)
target_include_directories(video_out_vrr_tests PRIVATE ${inc_headers})

add_executable(launcher_menu_tests EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/LauncherMenuTests.cpp")
target_include_directories(launcher_menu_tests PRIVATE ${inc_headers})

add_executable(external_overlay_layout_tests EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/ExternalOverlayLayoutTests.cpp")
target_include_directories(external_overlay_layout_tests PRIVATE ${inc_headers})

add_executable(common_tests EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/CommonTests.cpp")
target_link_libraries(common_tests common kyty_test_gtest)

add_executable(ime_dialog_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/ImeDialogTests.cpp"
	"${KYTY_SOURCE_DIR}/libs/imeCommon.cpp"
	"${KYTY_SOURCE_DIR}/libs/imeDialog.cpp"
)
target_include_directories(ime_dialog_tests PRIVATE ${inc_headers})

add_executable(audio_out2_port_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/AudioOut2PortTests.cpp"
	"${KYTY_SOURCE_DIR}/libs/libAudio2.cpp"
	"${KYTY_SOURCE_DIR}/loader/timer.cpp"
)
target_link_libraries(audio_out2_port_tests common fmt::fmt)
target_include_directories(audio_out2_port_tests PRIVATE ${inc_headers})

add_executable(audio_out_timing_tests EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/AudioOutTimingTests.cpp")
target_link_libraries(audio_out_timing_tests common fmt::fmt SDL3::SDL3-static)
target_include_directories(audio_out_timing_tests PRIVATE ${inc_headers})

add_executable(ngs2_sampler_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/Ngs2SamplerTests.cpp"
	"${KYTY_SOURCE_DIR}/loader/timer.cpp"
)
target_link_libraries(ngs2_sampler_tests common fmt::fmt LibAtrac9)
target_include_directories(ngs2_sampler_tests PRIVATE ${inc_headers})

add_executable(acm_conv_reverb_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/AcmConvReverbTests.cpp"
	"${KYTY_SOURCE_DIR}/libs/acm.cpp"
	"${KYTY_SOURCE_DIR}/loader/timer.cpp"
)
target_link_libraries(acm_conv_reverb_tests common fmt::fmt)
target_include_directories(acm_conv_reverb_tests PRIVATE ${inc_headers})

add_executable(audio_propagation_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/AudioPropagationTests.cpp"
	"${KYTY_SOURCE_DIR}/libs/audioPropagation.cpp"
)
target_link_libraries(audio_propagation_tests common fmt::fmt)
target_include_directories(audio_propagation_tests PRIVATE ${inc_headers})

add_executable(ajm_resample_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/AjmResampleTests.cpp"
	"${KYTY_SOURCE_DIR}/loader/timer.cpp"
)
target_link_libraries(ajm_resample_tests common fmt::fmt FFmpeg::ffmpeg LibAtrac9 opus)
target_include_directories(ajm_resample_tests PRIVATE ${inc_headers})

add_executable(ajm_decode_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/AjmDecodeTests.cpp"
	"${KYTY_SOURCE_DIR}/loader/timer.cpp"
)
target_link_libraries(ajm_decode_tests common fmt::fmt FFmpeg::ffmpeg LibAtrac9 opus)
target_include_directories(ajm_decode_tests PRIVATE ${inc_headers})

add_executable(pad_haptics_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/PadHapticsTests.cpp"
)
target_link_libraries(pad_haptics_tests common fmt::fmt SDL3::SDL3-static opus)
target_include_directories(pad_haptics_tests PRIVATE ${inc_headers})

# The Home menu's and Decky's Render resolution choice (loader/renderResolution.h, header only).
add_executable(render_resolution_tests EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/RenderResolutionTests.cpp" src/loader/renderModeTable.cpp)
target_link_libraries(render_resolution_tests nlohmann_json::nlohmann_json)
target_include_directories(render_resolution_tests PRIVATE ${inc_headers})
target_compile_definitions(render_resolution_tests PRIVATE KYTY_TITLE_PROFILES="${CMAKE_CURRENT_SOURCE_DIR}/beta/title-profiles")
# The image options (graphics/picture/control), without the emulator: one block a title, and a file of tests a module.
set(kyty_image_options_src
	"${KYTY_SOURCE_DIR}/graphics/picture/control/fallbackStore.cpp"
	"${KYTY_SOURCE_DIR}/graphics/picture/control/fallbacks.cpp"
	"${KYTY_SOURCE_DIR}/graphics/picture/control/frameRateCap.cpp"
	"${KYTY_SOURCE_DIR}/graphics/picture/control/imageOptions.cpp"
	"${KYTY_SOURCE_DIR}/graphics/picture/control/makoVariant.cpp"
	"${KYTY_SOURCE_DIR}/graphics/picture/control/menuFile.cpp"
	"${KYTY_SOURCE_DIR}/graphics/picture/control/optionCosts.cpp"
	"${KYTY_SOURCE_DIR}/graphics/picture/control/optionRoom.cpp"
	"${KYTY_SOURCE_DIR}/graphics/picture/control/optionRows.cpp"
	"${KYTY_SOURCE_DIR}/graphics/picture/control/optionValues.cpp"
	"${KYTY_SOURCE_DIR}/graphics/picture/control/planFile.cpp"
	"${KYTY_SOURCE_DIR}/graphics/picture/control/stagedRows.cpp"
	"${KYTY_SOURCE_DIR}/graphics/picture/control/statusLine.cpp"
	"${KYTY_SOURCE_DIR}/graphics/picture/titles/renderSize.cpp"
)
add_executable(image_pipeline_tests EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/ImagePipelineTests.cpp" ${kyty_image_options_src})
target_link_libraries(image_pipeline_tests nlohmann_json::nlohmann_json)
target_include_directories(image_pipeline_tests PRIVATE ${inc_headers})
target_compile_definitions(image_pipeline_tests PRIVATE KYTY_IMAGE_OPTIONS_JSON="${CMAKE_CURRENT_SOURCE_DIR}/beta/image-options.json"
	KYTY_TITLE_PROFILES="${CMAKE_CURRENT_SOURCE_DIR}/beta/title-profiles")
file(GLOB picture_control_tests_src CONFIGURE_DEPENDS "${KYTY_TESTS_DIR}/picture/control/*.cpp")
add_executable(picture_control_tests EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/picture/main.cpp" ${picture_control_tests_src} ${kyty_image_options_src})
target_include_directories(picture_control_tests PRIVATE ${inc_headers} "${KYTY_TESTS_DIR}")

add_executable(controller_settings_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/ControllerSettingsTests.cpp"
	"${KYTY_SOURCE_DIR}/libs/padVr.cpp"
)
target_link_libraries(controller_settings_tests common fmt::fmt SDL3::SDL3-static nlohmann_json::nlohmann_json)
target_include_directories(controller_settings_tests PRIVATE ${inc_headers})

# KYTY_HDR_*_NITS limits and the PQ code conversion.
add_executable(menu_user_name_tests EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/MenuUserNameTests.cpp")
target_link_libraries(menu_user_name_tests kyty_test_gtest)
target_include_directories(menu_user_name_tests PRIVATE ${inc_headers})

add_executable(menu_every_game_tests EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/MenuEveryGameTests.cpp")
target_link_libraries(menu_every_game_tests kyty_test_gtest)
target_include_directories(menu_every_game_tests PRIVATE ${inc_headers})

add_executable(menu_language_tests EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/MenuLanguageTests.cpp")
target_link_libraries(menu_language_tests kyty_test_gtest)
target_include_directories(menu_language_tests PRIVATE ${inc_headers})

add_executable(menu_vr_tests EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/MenuVrTests.cpp")
target_link_libraries(menu_vr_tests kyty_test_gtest)
target_include_directories(menu_vr_tests PRIVATE ${inc_headers})

add_executable(hdr_calibration_tests EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/HdrCalibrationTests.cpp")
target_link_libraries(hdr_calibration_tests kyty_test_gtest)
target_include_directories(hdr_calibration_tests PRIVATE ${inc_headers})

add_executable(pad_shaping_tests EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/PadShapingTests.cpp")
target_link_libraries(pad_shaping_tests kyty_test_gtest)
target_include_directories(pad_shaping_tests PRIVATE ${inc_headers})

# controller_settings_tests' file again, without KYTY_PAD_PLAYERS=all: a second controller joins.
add_executable(pad_players_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/ControllerSettingsTests.cpp"
	"${KYTY_SOURCE_DIR}/libs/padVr.cpp"
)
target_compile_definitions(pad_players_tests PRIVATE KYTY_PAD_PLAYERS_TESTS)
target_link_libraries(pad_players_tests common fmt::fmt SDL3::SDL3-static nlohmann_json::nlohmann_json)
target_include_directories(pad_players_tests PRIVATE ${inc_headers})

add_executable(host_input_tests EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/HostInputTests.cpp")
target_link_libraries(host_input_tests common fmt::fmt SDL3::SDL3-static nlohmann_json::nlohmann_json)
target_include_directories(host_input_tests PRIVATE ${inc_headers})

add_executable(save_data_memory_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/SaveDataMemoryTests.cpp"
)
target_link_libraries(save_data_memory_tests common fmt::fmt)
target_include_directories(save_data_memory_tests PRIVATE ${inc_headers})

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
	add_executable(save_data_transaction_tests EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/SaveDataTransactionTests.cpp")
	target_link_libraries(save_data_transaction_tests common fmt::fmt)
	target_include_directories(save_data_transaction_tests PRIVATE ${inc_headers})
endif()

add_executable(png_enc_tests EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/PngEncTests.cpp")
target_link_libraries(png_enc_tests common fmt::fmt)
target_include_directories(png_enc_tests PRIVATE ${inc_headers})

add_executable(jpeg_dec_tests EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/JpegDecTests.cpp")
target_link_libraries(jpeg_dec_tests common fmt::fmt)
target_include_directories(jpeg_dec_tests PRIVATE ${inc_headers})

add_executable(jpeg_enc_tests EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/JpegEncTests.cpp")
target_link_libraries(jpeg_enc_tests common fmt::fmt)
target_include_directories(jpeg_enc_tests PRIVATE ${inc_headers})

add_executable(ces_tests EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/CesTests.cpp")
target_link_libraries(ces_tests common fmt::fmt SDL3::SDL3-static)
target_include_directories(ces_tests PRIVATE ${inc_headers})

add_executable(save_data_dialog_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/SaveDataDialogTests.cpp"
	"${KYTY_SOURCE_DIR}/libs/dialog.cpp"
	"${KYTY_SOURCE_DIR}/libs/saveDataDialog.cpp"
)
target_link_libraries(save_data_dialog_tests common fmt::fmt)
target_include_directories(save_data_dialog_tests PRIVATE ${inc_headers})

add_executable(msg_dialog_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/MsgDialogTests.cpp"
	"${KYTY_SOURCE_DIR}/libs/dialog.cpp"
	"${KYTY_SOURCE_DIR}/libs/saveDataDialog.cpp"
)
target_link_libraries(msg_dialog_tests common fmt::fmt)
target_include_directories(msg_dialog_tests PRIVATE ${inc_headers})

add_executable(link_tables_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/LinkTablesTests.cpp")
target_include_directories(link_tables_tests PRIVATE ${inc_headers})

add_executable(playgo_dialog_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/PlayGoDialogTests.cpp"
	"${KYTY_SOURCE_DIR}/libs/dialog.cpp"
	"${KYTY_SOURCE_DIR}/libs/playGoDialog.cpp"
	"${KYTY_SOURCE_DIR}/libs/saveDataDialog.cpp"
)
target_link_libraries(playgo_dialog_tests common fmt::fmt)
target_include_directories(playgo_dialog_tests PRIVATE ${inc_headers})

add_executable(np_session_signaling_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/NpSessionSignalingTests.cpp"
	"${KYTY_SOURCE_DIR}/libs/npSessionSignaling.cpp"
)
target_link_libraries(np_session_signaling_tests common fmt::fmt)
target_include_directories(np_session_signaling_tests PRIVATE ${inc_headers})

add_kyty_full_emulator_test(http_uri_parse_tests
	"${KYTY_TESTS_DIR}/HttpUriParseTests.cpp")

add_kyty_full_emulator_test(libc_environment_tests
	"${KYTY_TESTS_DIR}/LibCEnvironmentTests.cpp")

add_kyty_full_emulator_test(http2_abort_request_tests
	"${KYTY_TESTS_DIR}/Http2AbortRequestTests.cpp")

add_kyty_full_emulator_test(web_client_tests
	"${KYTY_TESTS_DIR}/WebClientTests.cpp")

add_executable(rtc_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/RtcTests.cpp"
	"${KYTY_SOURCE_DIR}/libs/libRtc.cpp"
	"${KYTY_SOURCE_DIR}/loader/symbolDatabase.cpp"
	"${KYTY_SOURCE_DIR}/loader/timer.cpp")
target_link_libraries(rtc_tests common kyty_test_gtest)
target_include_directories(rtc_tests PRIVATE ${inc_headers})

add_executable(playgo_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/PlayGoTests.cpp"
	"${KYTY_SOURCE_DIR}/libs/libPlayGo.cpp"
	"${KYTY_SOURCE_DIR}/loader/symbolDatabase.cpp"
	"${KYTY_SOURCE_DIR}/loader/systemContent.cpp"
	"${KYTY_SOURCE_DIR}/loader/timer.cpp")
target_link_libraries(playgo_tests common nlohmann_json::nlohmann_json kyty_test_gtest)
target_include_directories(playgo_tests PRIVATE ${inc_headers})

add_executable(font_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/FontTests.cpp"
	"${KYTY_SOURCE_DIR}/libs/libFont.cpp"
	"${KYTY_SOURCE_DIR}/loader/symbolDatabase.cpp"
	"${KYTY_SOURCE_DIR}/loader/timer.cpp")
target_link_libraries(font_tests common SDL3::SDL3-static FFmpeg::ffmpeg kyty_test_gtest)
target_include_directories(font_tests PRIVATE ${inc_headers})
target_compile_definitions(font_tests PRIVATE KYTY_NOTO_SANS_DIR="${KYTY_NOTO_SANS_DIR}")

add_executable(vr_tracker2_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/VrTracker2Tests.cpp"
	"${KYTY_SOURCE_DIR}/libs/libVrTracker2.cpp"
	"${KYTY_SOURCE_DIR}/loader/symbolDatabase.cpp"
	"${KYTY_SOURCE_DIR}/loader/timer.cpp")
target_link_libraries(vr_tracker2_tests common kyty_test_gtest)
target_include_directories(vr_tracker2_tests PRIVATE ${inc_headers})

add_executable(event_queue_lifetime_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/EventQueueLifetimeTests.cpp"
	"${KYTY_SOURCE_DIR}/kernel/eventQueue.cpp"
	"${KYTY_SOURCE_DIR}/loader/timer.cpp"
)
target_link_libraries(event_queue_lifetime_tests common fmt::fmt)
target_include_directories(event_queue_lifetime_tests PRIVATE ${inc_headers})

# When the pass capture has a window open.
add_executable(pass_capture_clock_tests EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/PassCaptureClockTests.cpp")
target_include_directories(pass_capture_clock_tests PRIVATE ${inc_headers})

# Where a patch file's writes go, on a made-up executable.
add_executable(game_patch_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/GamePatchTests.cpp"
	"${KYTY_SOURCE_DIR}/loader/elf.cpp"
	"${KYTY_SOURCE_DIR}/loader/gamePatch.cpp"
	"${KYTY_SOURCE_DIR}/loader/timer.cpp")
target_link_libraries(game_patch_tests common fmt::fmt nlohmann_json::nlohmann_json Zydis::Zydis)
target_include_directories(game_patch_tests PRIVATE ${inc_headers})

# Which title supports VR, on made-up executables.
add_executable(vr_support_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/VrSupportTests.cpp"
	"${KYTY_SOURCE_DIR}/loader/elf.cpp"
	"${KYTY_SOURCE_DIR}/loader/vrSupport.cpp")
target_link_libraries(vr_support_tests common fmt::fmt kyty_test_gtest)
target_include_directories(vr_support_tests PRIVATE ${inc_headers})

# The smallest time step a game takes (loader/timeStep.h): the shipped entries, the search and who holds the number.
add_executable(time_step_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/TimeStepTests.cpp"
	"${KYTY_SOURCE_DIR}/loader/timeStep.cpp")
target_link_libraries(time_step_tests nlohmann_json::nlohmann_json)
target_include_directories(time_step_tests PRIVATE ${inc_headers})
target_compile_definitions(time_step_tests PRIVATE KYTY_TITLE_DEFAULTS="${CMAKE_CURRENT_SOURCE_DIR}/beta/title-defaults")

# What a game is told of its add-ons, and which titles' shipped data names some.
add_executable(add_content_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/AddContentTests.cpp"
	"${KYTY_SOURCE_DIR}/libs/libNpEntitlementAccess.cpp"
	"${KYTY_SOURCE_DIR}/loader/additionalContent.cpp"
	"${KYTY_SOURCE_DIR}/loader/symbolDatabase.cpp"
	"${KYTY_SOURCE_DIR}/loader/timer.cpp")
target_link_libraries(add_content_tests common fmt::fmt)
target_include_directories(add_content_tests PRIVATE ${inc_headers})
target_compile_definitions(add_content_tests PRIVATE KYTY_TITLE_DEFAULTS="${CMAKE_CURRENT_SOURCE_DIR}/beta/title-defaults")

add_kyty_full_emulator_test(kernel_file_system_tests
	"${KYTY_TESTS_DIR}/KernelFileSystemTests.cpp")
target_link_libraries(kernel_file_system_tests ZArchive::zarchive)

add_kyty_full_emulator_test(event_flag_tests
	"${KYTY_TESTS_DIR}/EventFlagTests.cpp")

add_kyty_full_emulator_test(semaphore_tests
	"${KYTY_TESTS_DIR}/SemaphoreTests.cpp")

# libkernel's answers where a console's were measured. Each case is a child process.
add_kyty_full_emulator_test(kernel_console_rules_tests "${KYTY_TESTS_DIR}/KernelConsoleRulesTests.cpp")
# Guest waits without a timeout: what ends them, what a signal and a cancel do. Each case is a child process.
add_kyty_full_emulator_test(endless_wait_tests "${KYTY_TESTS_DIR}/EndlessWaitTests.cpp")
# Guest threads canceled in a wait. Each case is a child process.
add_kyty_full_emulator_test(cancel_wait_tests "${KYTY_TESTS_DIR}/CancelWaitTests.cpp")
# What KYTY_WAIT_NO_TIMER saves, and what a clock read and a label's wake cost: run by hand.
add_kyty_full_emulator_test(kernel_savings_bench "${KYTY_TESTS_DIR}/KernelSavingsBench.cpp")
# The cost of the kernel objects' calls: run by hand.
add_kyty_full_emulator_test(kernel_sync_bench "${KYTY_TESTS_DIR}/KernelSyncBench.cpp")

add_kyty_full_emulator_test(kernel_module_info_tests "${KYTY_TESTS_DIR}/KernelModuleInfoTests.cpp")
target_link_libraries(kernel_module_info_tests kyty_test_gtest)

add_executable(sync_on_address_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/SyncOnAddressTests.cpp"
	"${KYTY_SOURCE_DIR}/kernel/syncOnAddress.cpp"
)
target_link_libraries(sync_on_address_tests common)
target_include_directories(sync_on_address_tests PRIVATE ${inc_headers})
# The same with a wait that looks at the value before it is in the queue, or before it is in the count of all waits: each passes
# when it sees wakes lost. Run by hand.
foreach(kyty_break order count)
	set(kyty_broken "${CMAKE_CURRENT_BINARY_DIR}/syncOnAddressBroken_${kyty_break}.cpp")
	add_custom_command(OUTPUT "${kyty_broken}"
		COMMAND "${CMAKE_COMMAND}" "-DBREAK=${kyty_break}" "-DIN=${KYTY_SOURCE_DIR}/kernel/syncOnAddress.cpp"
			"-DOUT=${kyty_broken}" -P "${KYTY_TESTS_DIR}/BreakWakeOrder.cmake"
		DEPENDS "${KYTY_SOURCE_DIR}/kernel/syncOnAddress.cpp" "${KYTY_TESTS_DIR}/BreakWakeOrder.cmake")
	add_executable(sync_on_address_broken_${kyty_break} EXCLUDE_FROM_ALL
		"${KYTY_TESTS_DIR}/SyncOnAddressTests.cpp"
		"${kyty_broken}")
	target_compile_definitions(sync_on_address_broken_${kyty_break} PRIVATE KYTY_TEST_BROKEN_WAKE_ORDER)
	target_link_libraries(sync_on_address_broken_${kyty_break} common)
	target_include_directories(sync_on_address_broken_${kyty_break} PRIVATE ${inc_headers})
endforeach()

# The guest dispatch signal block that pthread.cpp holds with a thread's native_mutex (POSIX hosts only).
add_executable(guest_signal_dispatch_block_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/GuestSignalDispatchBlockTests.cpp")
target_link_libraries(guest_signal_dispatch_block_tests common)
target_include_directories(guest_signal_dispatch_block_tests PRIVATE ${inc_headers})

# The scheduler, the stream buffer, the detiler, the command processor's waits and flips, on a harness of their own (any Vulkan device will do).
add_kyty_full_emulator_test(host_gpu_tests "${KYTY_TESTS_DIR}/HostGpuTests.cpp")
# superkeka 77c6e3d54: the words of the KYTY_AGC_WORDS=1 builders (libs/agcWords.cpp).
add_kyty_full_emulator_test(agc_hle_words_tests "${KYTY_TESTS_DIR}/AgcHleWordsTests.cpp")
# libs/agc.cpp's builders against words a PS5 wrote, and the queue numbers of the submit calls.
add_kyty_full_emulator_test(agc_builders_tests "${KYTY_TESTS_DIR}/AgcBuildersTests.cpp")
add_kyty_full_emulator_test(native_qssr_bench "${KYTY_TESTS_DIR}/NativeQssrBench.cpp")

add_kyty_full_emulator_test(virtual_memory_allocation_tests "${KYTY_TESTS_DIR}/VirtualMemoryAllocationTests.cpp" OWN_OBJECTS)
add_library(kyty_test_gtest STATIC EXCLUDE_FROM_ALL
	"${KYTY_THIRD_PARTY_DIR}/fmt/test/gtest/gmock-gtest-all.cc")
target_include_directories(kyty_test_gtest PUBLIC "${KYTY_THIRD_PARTY_DIR}/fmt/test/gtest")
target_sources(virtual_memory_allocation_tests PRIVATE "${KYTY_TESTS_DIR}/TrinityTests.cpp")
target_link_libraries(virtual_memory_allocation_tests kyty_test_gtest)

add_kyty_full_emulator_test(net_resolver_tests "${KYTY_TESTS_DIR}/NetResolverTests.cpp")
target_link_libraries(net_resolver_tests kyty_test_gtest)

add_kyty_full_emulator_test(user_service_tests "${KYTY_TESTS_DIR}/UserServiceTests.cpp")
target_link_libraries(user_service_tests kyty_test_gtest)

# Our libraries' answers beside a real console's; forks a child per group of calls.
add_kyty_full_emulator_test(console_answer_tests "${KYTY_TESTS_DIR}/ConsoleAnswerTests.cpp")
target_link_libraries(console_answer_tests kyty_test_gtest)
target_compile_definitions(console_answer_tests PRIVATE KYTY_CONSOLE_ANSWERS="${KYTY_TESTS_DIR}/data/console-answers")

# Small answers of the system libraries, called as a title calls them.
add_kyty_full_emulator_test(library_answers_tests "${KYTY_TESTS_DIR}/LibraryAnswersTests.cpp")
target_link_libraries(library_answers_tests kyty_test_gtest)

add_executable(psml_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/PsmlTests.cpp"
	"${KYTY_SOURCE_DIR}/libs/libPsml.cpp"
	"${KYTY_SOURCE_DIR}/loader/symbolDatabase.cpp"
	"${KYTY_SOURCE_DIR}/loader/timer.cpp")
target_link_libraries(psml_tests common kyty_test_gtest)
target_include_directories(psml_tests PRIVATE ${inc_headers})
target_compile_definitions(virtual_memory_allocation_tests PRIVATE
	KYTY_VIRTUAL_MEMORY_ALLOCATION_TESTS=1)

# These tests use exceptions.
foreach(kyty_exception_test virtual_memory_allocation_tests)
	target_compile_options(${kyty_exception_test} PRIVATE -fexceptions)
endforeach()

if(BUILD_TESTING)
	add_test(NAME emulator_user_name_cli
	         COMMAND $<TARGET_FILE:kyty_emulator> --help --user-name 1234567890123456)
	add_test(NAME emulator_user_name_too_long
	         COMMAND $<TARGET_FILE:kyty_emulator> --help --user-name 12345678901234567)
	set_tests_properties(emulator_user_name_too_long PROPERTIES WILL_FAIL TRUE)
	add_test(NAME emulator_present_mode_cli
	         COMMAND $<TARGET_FILE:kyty_emulator> --help --present-mode Immediate)
	add_test(NAME emulator_present_mode_invalid
	         COMMAND $<TARGET_FILE:kyty_emulator> --help --present-mode Invalid)
	set_tests_properties(emulator_present_mode_invalid PROPERTIES WILL_FAIL TRUE)
	add_test(NAME ime_dialog COMMAND $<TARGET_FILE:ime_dialog_tests>)
	add_test(NAME memory_budget COMMAND $<TARGET_FILE:memory_budget_tests>)
	add_test(NAME malloc_tuning COMMAND $<TARGET_FILE:malloc_tuning_tests>)
	add_test(NAME child_launcher COMMAND $<TARGET_FILE:child_launcher_tests>)
	add_test(NAME system_params COMMAND $<TARGET_FILE:system_params_tests>)
	add_test(NAME avplayer_nv12 COMMAND $<TARGET_FILE:avplayer_nv12_tests>)
	add_test(NAME build_flags COMMAND $<TARGET_FILE:build_flags_tests>)
	add_test(NAME long_wait COMMAND $<TARGET_FILE:long_wait_tests>)
	add_test(NAME archive_file COMMAND $<TARGET_FILE:archive_file_tests>)
	# ZArchiveReader's own way (KYTY_ZAR_DIRECT=0), and the new one with a buffer in between.
	add_test(NAME archive_file_page_cache COMMAND $<TARGET_FILE:archive_file_tests>)
	set_tests_properties(archive_file_page_cache PROPERTIES ENVIRONMENT "KYTY_ZAR_DIRECT=0")
	add_test(NAME archive_file_buffered COMMAND $<TARGET_FILE:archive_file_tests>)
	set_tests_properties(archive_file_buffered PROPERTIES ENVIRONMENT "KYTY_ZAR_IN_PLACE=0")
	if(TARGET pkg_archive_tests)
		add_test(NAME pkg_archive COMMAND $<TARGET_FILE:pkg_archive_tests>)
	endif()
	add_test(NAME direct_read COMMAND $<TARGET_FILE:direct_read_tests>)
	add_test(NAME notice_screen COMMAND $<TARGET_FILE:notice_screen_tests>)
	add_test(NAME block_reader COMMAND $<TARGET_FILE:block_reader_tests>)
	add_test(NAME apr_crew COMMAND $<TARGET_FILE:apr_crew_tests>)
	add_test(NAME trophy_system COMMAND $<TARGET_FILE:trophy_system_tests>)
	add_test(NAME avplayer_file COMMAND $<TARGET_FILE:avplayer_file_tests>)
	add_test(NAME vdecsw COMMAND $<TARGET_FILE:vdecsw_tests>)
	add_test(NAME bit_array COMMAND $<TARGET_FILE:bit_array_tests>)
	add_test(NAME rpf9_archive COMMAND $<TARGET_FILE:rpf9_archive_tests>)
	add_test(NAME gfx_abc COMMAND $<TARGET_FILE:gfx_abc_tests>)
	add_test(NAME gfx_movie COMMAND $<TARGET_FILE:gfx_movie_tests>)
	add_test(NAME pad_glyphs COMMAND $<TARGET_FILE:pad_glyphs_tests>)
	add_test(NAME game_restart COMMAND $<TARGET_FILE:game_restart_tests>)
	add_test(NAME headset_picture COMMAND $<TARGET_FILE:headset_picture_tests>)
	add_test(NAME overlay_code COMMAND $<TARGET_FILE:overlay_code_tests>)
	add_test(NAME headset_overlay COMMAND $<TARGET_FILE:headset_overlay_tests>)
	add_test(NAME headset_link COMMAND $<TARGET_FILE:headset_link_tests>)
	add_test(NAME video_out_vrr COMMAND $<TARGET_FILE:video_out_vrr_tests>)
	add_test(NAME launcher_menu COMMAND $<TARGET_FILE:launcher_menu_tests>)
	add_test(NAME external_overlay_layout COMMAND $<TARGET_FILE:external_overlay_layout_tests>)
	add_test(NAME common COMMAND $<TARGET_FILE:common_tests>)
	add_test(NAME event_queue_lifetime COMMAND $<TARGET_FILE:event_queue_lifetime_tests>)
	add_test(NAME event_queue_lifetime_wake_all COMMAND $<TARGET_FILE:event_queue_lifetime_tests>)
	set_tests_properties(event_queue_lifetime_wake_all PROPERTIES ENVIRONMENT "KYTY_EQUEUE_WAKE_ALL=1")
	if(TARGET game_patch_tests)
		add_test(NAME game_patch COMMAND $<TARGET_FILE:game_patch_tests>)
	endif()
	add_test(NAME pass_capture_clock COMMAND $<TARGET_FILE:pass_capture_clock_tests>)
	add_test(NAME add_content COMMAND $<TARGET_FILE:add_content_tests>)
	add_test(NAME time_step COMMAND $<TARGET_FILE:time_step_tests>)
	add_test(NAME kernel_file_system COMMAND $<TARGET_FILE:kernel_file_system_tests>)
	set_tests_properties(kernel_file_system PROPERTIES ENVIRONMENT "KYTY_AMPR_CROSS_WAKE=1;KYTY_APR_POLL_US=5000")
	add_test(NAME kernel_file_system_mutex_fast COMMAND $<TARGET_FILE:kernel_file_system_tests>)
	set_tests_properties(kernel_file_system_mutex_fast PROPERTIES ENVIRONMENT "KYTY_GUEST_MUTEX_FAST=1")
	add_test(NAME event_flag COMMAND $<TARGET_FILE:event_flag_tests>)
	if(TARGET kernel_console_rules_tests)
		add_test(NAME kernel_console_rules COMMAND $<TARGET_FILE:kernel_console_rules_tests>)
		add_test(NAME endless_wait COMMAND $<TARGET_FILE:endless_wait_tests>)
		add_test(NAME cancel_wait COMMAND $<TARGET_FILE:cancel_wait_tests>)
	endif()
	add_test(NAME sync_on_address COMMAND $<TARGET_FILE:sync_on_address_tests>)
	if(TARGET guest_signal_dispatch_block_tests)
		add_test(NAME guest_signal_dispatch_block COMMAND $<TARGET_FILE:guest_signal_dispatch_block_tests>)
	endif()
	add_test(NAME audio_out2_port COMMAND $<TARGET_FILE:audio_out2_port_tests>)
	foreach(mode 1 neuralx)
		add_test(NAME audio_out2_port_spatial_${mode} COMMAND $<TARGET_FILE:audio_out2_port_tests>)
		set_tests_properties(audio_out2_port_spatial_${mode} PROPERTIES ENVIRONMENT "KYTY_AUDIO_SPATIAL=${mode}")
	endforeach()
	add_test(NAME audio_out_timing COMMAND $<TARGET_FILE:audio_out_timing_tests>)
	add_test(NAME ngs2_sampler COMMAND $<TARGET_FILE:ngs2_sampler_tests>)
	add_test(NAME ajm_resample COMMAND $<TARGET_FILE:ajm_resample_tests>)
	add_test(NAME ajm_decode COMMAND $<TARGET_FILE:ajm_decode_tests>)
	# With the table of decoded sounds; 2 decodes as well, and compares.
	foreach(kyty_sound_memory 1 2)
		add_test(NAME ajm_decode_sound_memory_${kyty_sound_memory} COMMAND $<TARGET_FILE:ajm_decode_tests>)
		set_tests_properties(ajm_decode_sound_memory_${kyty_sound_memory} PROPERTIES ENVIRONMENT "KYTY_SOUND_MEMORY=${kyty_sound_memory}")
	endforeach()
	add_test(NAME pad_haptics COMMAND $<TARGET_FILE:pad_haptics_tests>)
	add_test(NAME controller_settings COMMAND $<TARGET_FILE:controller_settings_tests>)
	add_test(NAME render_resolution COMMAND $<TARGET_FILE:render_resolution_tests>)
	add_test(NAME image_pipeline COMMAND $<TARGET_FILE:image_pipeline_tests>)
	add_test(NAME picture_control COMMAND $<TARGET_FILE:picture_control_tests>)
	add_test(NAME pad_players COMMAND $<TARGET_FILE:pad_players_tests>)
	add_test(NAME pad_shaping COMMAND $<TARGET_FILE:pad_shaping_tests>)
	add_test(NAME menu_user_name COMMAND $<TARGET_FILE:menu_user_name_tests>)
	add_test(NAME menu_language COMMAND $<TARGET_FILE:menu_language_tests>)
	add_test(NAME menu_vr COMMAND $<TARGET_FILE:menu_vr_tests>)
	add_test(NAME vr_support COMMAND $<TARGET_FILE:vr_support_tests>)
	add_test(NAME menu_every_game COMMAND $<TARGET_FILE:menu_every_game_tests>)
	add_test(NAME hdr_calibration COMMAND $<TARGET_FILE:hdr_calibration_tests>)
	add_test(NAME host_input COMMAND $<TARGET_FILE:host_input_tests>)
	add_test(NAME save_data_memory COMMAND $<TARGET_FILE:save_data_memory_tests>)
	if(TARGET save_data_transaction_tests)
		add_test(NAME save_data_transactions COMMAND $<TARGET_FILE:save_data_transaction_tests>)
	endif()
	add_test(NAME png_enc COMMAND $<TARGET_FILE:png_enc_tests>)
	add_test(NAME jpeg_dec COMMAND $<TARGET_FILE:jpeg_dec_tests>)
	add_test(NAME jpeg_enc COMMAND $<TARGET_FILE:jpeg_enc_tests>)
	add_test(NAME ces COMMAND $<TARGET_FILE:ces_tests>)
	add_test(NAME save_data_dialog COMMAND $<TARGET_FILE:save_data_dialog_tests>)
	add_test(NAME msg_dialog COMMAND $<TARGET_FILE:msg_dialog_tests>)
	add_test(NAME link_tables COMMAND $<TARGET_FILE:link_tables_tests>)
	add_test(NAME playgo_dialog COMMAND $<TARGET_FILE:playgo_dialog_tests>)
	add_test(NAME np_session_signaling COMMAND $<TARGET_FILE:np_session_signaling_tests>)
	add_test(NAME http_uri_parse COMMAND $<TARGET_FILE:http_uri_parse_tests>)
	add_test(NAME libc_environment COMMAND $<TARGET_FILE:libc_environment_tests>)
	add_test(NAME http2_abort_request COMMAND $<TARGET_FILE:http2_abort_request_tests>)
	if (TARGET web_client_tests)
		add_test(NAME web_client COMMAND $<TARGET_FILE:web_client_tests>)
	endif()
	add_test(NAME rtc COMMAND $<TARGET_FILE:rtc_tests>)
	add_test(NAME playgo COMMAND $<TARGET_FILE:playgo_tests>)
	add_test(NAME user_service COMMAND $<TARGET_FILE:user_service_tests>)
	if (TARGET console_answer_tests)
		add_test(NAME console_answers COMMAND $<TARGET_FILE:console_answer_tests>)
	endif()
	add_test(NAME library_answers COMMAND $<TARGET_FILE:library_answers_tests>)
	add_test(NAME vr_tracker2 COMMAND $<TARGET_FILE:vr_tracker2_tests>)
	add_test(NAME virtual_memory_allocation
		COMMAND $<TARGET_FILE:virtual_memory_allocation_tests>)
	add_test(NAME host_gpu COMMAND $<TARGET_FILE:host_gpu_tests>)
	add_test(NAME agc_builders COMMAND $<TARGET_FILE:agc_builders_tests>)
	add_test(NAME amm_apr_order
		COMMAND $<TARGET_FILE:virtual_memory_allocation_tests> --amm-apr-order-only)
	set_tests_properties(amm_apr_order PROPERTIES ENVIRONMENT "KYTY_AMPR_CROSS_WAKE=1;KYTY_APR_POLL_US=5000")
	add_test(NAME agc_hle_words COMMAND $<TARGET_FILE:agc_hle_words_tests>)
	add_test(NAME trinity_mode
		COMMAND $<TARGET_FILE:virtual_memory_allocation_tests> --trinity-only)
	add_test(NAME psml COMMAND $<TARGET_FILE:psml_tests>)
	add_test(NAME guest_red_zone_patcher
		COMMAND $<TARGET_FILE:virtual_memory_allocation_tests> --red-zone-patcher-only)

	add_custom_target(kyty_tests DEPENDS
		ime_dialog_tests
		memory_budget_tests
		malloc_tuning_tests
		child_launcher_tests
		system_params_tests
		avplayer_nv12_tests
		build_flags_tests
		long_wait_tests
		archive_file_tests
		direct_read_tests
		notice_screen_tests
		block_reader_tests
		apr_crew_tests
		trophy_system_tests
		avplayer_file_tests
		vdecsw_tests
		bit_array_tests
		rpf9_archive_tests
		gfx_abc_tests
		gfx_movie_tests
		pad_glyphs_tests
		game_restart_tests
		headset_picture_tests
		overlay_code_tests
		headset_overlay_tests
		headset_link_tests
		video_out_vrr_tests
		external_overlay_layout_tests
		launcher_menu_tests
		agc_hle_words_tests
		event_flag_tests
		common_tests
		event_queue_lifetime_tests
		pass_capture_clock_tests
		add_content_tests
		time_step_tests
		kernel_file_system_tests
		sync_on_address_tests
		virtual_memory_allocation_tests
		host_gpu_tests
		agc_builders_tests
		audio_out2_port_tests
		audio_out_timing_tests
		ngs2_sampler_tests
		ajm_resample_tests
		ajm_decode_tests
		pad_haptics_tests
		controller_settings_tests
		render_resolution_tests
		image_pipeline_tests
		picture_control_tests
		pad_players_tests
		pad_shaping_tests
		menu_user_name_tests
		menu_language_tests
		menu_vr_tests
		vr_support_tests
		menu_every_game_tests
		hdr_calibration_tests
		host_input_tests
		save_data_memory_tests
		png_enc_tests
		jpeg_dec_tests
		jpeg_enc_tests
		ces_tests
		save_data_dialog_tests
		msg_dialog_tests
		link_tables_tests
		playgo_dialog_tests
		np_session_signaling_tests
		http_uri_parse_tests
		libc_environment_tests
		http2_abort_request_tests
		rtc_tests
		playgo_tests
		psml_tests
		user_service_tests
		library_answers_tests
		vr_tracker2_tests
	)
	if(TARGET save_data_transaction_tests)
		add_dependencies(kyty_tests save_data_transaction_tests)
	endif()
	if(TARGET web_client_tests)
		add_dependencies(kyty_tests web_client_tests)
	endif()
	if(TARGET console_answer_tests)
		add_dependencies(kyty_tests console_answer_tests)
	endif()
	if(TARGET kernel_console_rules_tests)
		add_dependencies(kyty_tests kernel_console_rules_tests endless_wait_tests cancel_wait_tests)
	endif()
	if(TARGET game_patch_tests)
		add_dependencies(kyty_tests game_patch_tests)
	endif()
	if(TARGET guest_signal_dispatch_block_tests)
		add_dependencies(kyty_tests guest_signal_dispatch_block_tests)
	endif()
	if(TARGET pkg_archive_tests)
		add_dependencies(kyty_tests pkg_archive_tests)
	endif()
endif()

include("${KYTY_SOURCE_DIR}/graphics/native_gpu/nativeGpu.cmake")

# BC-250 fork: the native HLX upscaler, FSR 3.1 upscaling and FSR 3 frame generation (graphics/picture/run,
# graphics/picture/upscale/fsr31, graphics/picture/framegen/fsr3, AMD FidelityFX SDK in 3rdparty/fidelityfx). OFF: the plain emulator.
option(KYTY_NATIVE_UPSCALER "Build the BC-250 native upscaler and FSR 3 frame generation" OFF)
set(kyty_executable_src ${kyty_emulator_src})
if(KYTY_NATIVE_UPSCALER AND LINUX)
	list(REMOVE_ITEM kyty_executable_src "${KYTY_SOURCE_DIR}/graphics/native_gpu/nativeUpscalerOff.cpp")
	file(GLOB kyty_picture_run_src CONFIGURE_DEPENDS "${KYTY_SOURCE_DIR}/graphics/picture/run/*.cpp")
	list(APPEND kyty_executable_src ${kyty_picture_run_src} "${KYTY_SOURCE_DIR}/graphics/native_gpu/nativeUpscaler.cpp")
endif()

add_executable(kyty_emulator "${KYTY_SOURCE_DIR}/main.cpp" "${KYTY_SOURCE_DIR}/buildTime.cpp" "${KYTY_SOURCE_DIR}/profileCounts.cpp" ${kyty_executable_src})
add_dependencies(kyty_emulator KytyBuildTime)

if(KYTY_NATIVE_UPSCALER AND LINUX)
	add_subdirectory("${KYTY_THIRD_PARTY_DIR}/fidelityfx" "${CMAKE_CURRENT_BINARY_DIR}/3rdparty/fidelityfx")
	target_compile_definitions(kyty_emulator PRIVATE KYTY_ENABLE_EXPERIMENTAL_NATIVE_UPSCALER=1)
	target_link_libraries(kyty_emulator kyty_fidelityfx)
	set(kfd_fg_src
		"${KYTY_SOURCE_DIR}/graphics/picture/framegen/kfd/engine.cpp"
		"${KYTY_SOURCE_DIR}/graphics/picture/framegen/kfd/surfaceCache.cpp")
	target_sources(kyty_emulator PRIVATE ${kfd_fg_src})
	add_kyty_full_emulator_test(native_fg_kfd_bench "${KYTY_TESTS_DIR}/NativeFgKfdBench.cpp")
	target_sources(native_fg_kfd_bench PRIVATE ${kfd_fg_src})
	target_link_libraries(native_fg_kfd_bench kyty_fidelityfx)
	target_compile_definitions(native_fg_kfd_bench PRIVATE KYTY_FG_KFD_BENCH=1)
	add_executable(fg_kfd_record_tests EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/FgKfdRecord.cpp" ${kfd_fg_src})
	target_compile_definitions(fg_kfd_record_tests PRIVATE KYTY_FG_RECORD_TEST=1)
	target_include_directories(fg_kfd_record_tests PRIVATE ${inc_headers})
	target_link_libraries(fg_kfd_record_tests kyty_fidelityfx ${kyty_emulator_link_libraries})
	file(GLOB kyty_fsr3_generator_src CONFIGURE_DEPENDS
		"${KYTY_SOURCE_DIR}/graphics/picture/framegen/fsr3/*.cpp"
		"${KYTY_SOURCE_DIR}/graphics/picture/framegen/fsr3/*.h"
		"${KYTY_SOURCE_DIR}/graphics/picture/framegen/native/*.cpp"
		"${KYTY_SOURCE_DIR}/graphics/picture/framegen/native/*.h"
	)
	list(FILTER kyty_fsr3_generator_src EXCLUDE REGEX "/memoryNeed\\.cpp$") # (in every build: it needs no Vulkan, and framegen/memoryNeed.cpp asks it)
	file(GLOB kyty_fsr31_upscaler_src CONFIGURE_DEPENDS
		"${KYTY_SOURCE_DIR}/graphics/picture/upscale/fsr31/*.cpp"
		"${KYTY_SOURCE_DIR}/graphics/picture/upscale/fsr31/*.h"
	)
	target_sources(kyty_emulator PRIVATE ${kyty_fsr3_generator_src} ${kyty_fsr31_upscaler_src})
	# The in-process FSR 3.1 upscaler on synthetic frames: GPU time per dispatch, no game (tests/NativeFsr3Bench.cpp).
	# Runs on the BC-250 only; not part of kyty_tests.
	find_package(Threads REQUIRED)
	add_executable(native_fsr3_bench EXCLUDE_FROM_ALL
		"${KYTY_TESTS_DIR}/NativeFsr3Bench.cpp"
		"${KYTY_SOURCE_DIR}/graphics/picture/base/base.cpp"
		"${KYTY_SOURCE_DIR}/graphics/picture/control/fsr31Settings.cpp"
		${kyty_fsr31_upscaler_src})
	target_include_directories(native_fsr3_bench PRIVATE ${inc_headers})
	target_compile_definitions(native_fsr3_bench PRIVATE KYTY_ENABLE_EXPERIMENTAL_NATIVE_UPSCALER=1)
	target_link_libraries(native_fsr3_bench PRIVATE kyty_fidelityfx fmt::fmt Threads::Threads ${CMAKE_DL_LIBS})

	# The frame generators (the folders of graphics/picture/framegen) with the real FidelityFX, over a Vulkan device that only keeps books:
	# what is left behind, what memory is held, layouts and sizes, what is said to the player. No GPU. MAKO FG's program is a stand-in there,
	# started by tests/generators/standInProgram.cpp in place of common/childLauncher.cpp.
	file(GLOB picture_generator_tests_src CONFIGURE_DEPENDS
		"${KYTY_TESTS_DIR}/generators/*.cpp"
		"${KYTY_SOURCE_DIR}/graphics/picture/framegen/*/*.cpp")
	add_executable(picture_generator_tests EXCLUDE_FROM_ALL
		${picture_generator_tests_src}
		"${KYTY_TESTS_DIR}/picture/main.cpp"
		"${KYTY_SOURCE_DIR}/graphics/picture/base/base.cpp"
		"${KYTY_SOURCE_DIR}/graphics/picture/framegen/dumpNumber.cpp"
		"${KYTY_SOURCE_DIR}/graphics/picture/framegen/fidelityFxBytes.cpp")
	target_include_directories(picture_generator_tests PRIVATE ${inc_headers} "${KYTY_TESTS_DIR}")
	# No emulator memory manager or KFD device in the fake Vulkan test harness.
	target_compile_definitions(picture_generator_tests PRIVATE KYTY_ENABLE_EXPERIMENTAL_NATIVE_UPSCALER=1 KYTY_FG_RECORD_TEST=1)
	target_link_libraries(picture_generator_tests PRIVATE kyty_fidelityfx fmt::fmt Vulkan::Headers Threads::Threads ${CMAKE_DL_LIBS})
	if(BUILD_TESTING)
		add_test(NAME picture_generator COMMAND $<TARGET_FILE:picture_generator_tests>)
		add_test(NAME fg_kfd_record COMMAND $<TARGET_FILE:fg_kfd_record_tests>)
		add_dependencies(kyty_tests picture_generator_tests fg_kfd_record_tests)
	endif()
endif()
# BC-250 fork, release packages: link against the libm of an older distribution (a directory holding its libm.so,
# e.g. a symlink to SteamOS's libm.so.6) so the binary also runs on that glibc. Only libm's newest symbol versions
# (sqrtf, sinh, ... at GLIBC_2.43/2.44 on current Arch) are above what the C library itself needs.
set(KYTY_COMPAT_LIBM_DIR "" CACHE PATH "Directory with an older distribution's libm.so to link against")
if(KYTY_COMPAT_LIBM_DIR)
	target_link_options(kyty_emulator PRIVATE "-L${KYTY_COMPAT_LIBM_DIR}")
endif()

set(KYTY_TROPHY_UNLOCK_SOUND "${CMAKE_CURRENT_SOURCE_DIR}/assets/sounds/trophy-unlock.wav")
add_custom_target(kyty_trophy_sound
	COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:kyty_emulator>/assets/sounds"
	COMMAND ${CMAKE_COMMAND} -E copy_if_different "${KYTY_TROPHY_UNLOCK_SOUND}"
		"$<TARGET_FILE_DIR:kyty_emulator>/assets/sounds/trophy-unlock.wav"
	VERBATIM)
add_dependencies(kyty_emulator kyty_trophy_sound)
install(FILES "${KYTY_TROPHY_UNLOCK_SOUND}" DESTINATION assets/sounds)

add_custom_target(kyty_touch_cursors
	COMMAND ${CMAKE_COMMAND} -E copy_directory
		"${CMAKE_CURRENT_SOURCE_DIR}/assets/cursors"
		"$<TARGET_FILE_DIR:kyty_emulator>/assets/cursors"
	VERBATIM)
add_dependencies(kyty_emulator kyty_touch_cursors)
install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/assets/cursors" DESTINATION assets)

# KYTY_PAD_GLYPHS: PPSA38500's Settings controller pictures (loader/padGlyphs.h; assets/pad-glyphs/README.md)
add_custom_target(kyty_pad_glyph_pictures
	COMMAND ${CMAKE_COMMAND} -E copy_directory
		"${CMAKE_CURRENT_SOURCE_DIR}/assets/pad-glyphs"
		"$<TARGET_FILE_DIR:kyty_emulator>/assets/pad-glyphs"
	VERBATIM)
add_dependencies(kyty_emulator kyty_pad_glyph_pictures)
install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/assets/pad-glyphs" DESTINATION assets)

# The cat of the screen that says why a game ended (presentation/noticeScreen.h; assets/end-screen/README.md)
add_custom_target(kyty_end_screen_pictures
	COMMAND ${CMAKE_COMMAND} -E copy_directory
		"${CMAKE_CURRENT_SOURCE_DIR}/assets/end-screen"
		"$<TARGET_FILE_DIR:kyty_emulator>/assets/end-screen"
	VERBATIM)
add_dependencies(kyty_emulator kyty_end_screen_pictures)
install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/assets/end-screen" DESTINATION assets)

set(KYTY_NOTO_SANS_FONTS
	"${KYTY_NOTO_SANS_DIR}/NotoSans-Regular.ttf"
	"${KYTY_NOTO_SANS_DIR}/NotoSans-Bold.ttf"
	"${KYTY_NOTO_SANS_DIR}/NotoSans-Italic.ttf"
	"${KYTY_NOTO_SANS_DIR}/NotoSans-BoldItalic.ttf")
add_custom_target(kyty_noto_sans_fonts
	COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:kyty_emulator>/assets/fonts"
	COMMAND ${CMAKE_COMMAND} -E copy_if_different ${KYTY_NOTO_SANS_FONTS}
		"$<TARGET_FILE_DIR:kyty_emulator>/assets/fonts"
	VERBATIM)
add_dependencies(kyty_emulator kyty_noto_sans_fonts)
install(FILES ${KYTY_NOTO_SANS_FONTS} DESTINATION assets/fonts)

include("${KYTY_SOURCE_DIR}/profileGuided.cmake")
get_target_property(kyty_all_src kyty_emulator SOURCES)
kyty_pgo(${kyty_all_src})

target_link_libraries(kyty_emulator ${kyty_emulator_link_libraries})
if (CLANG)
	target_link_libraries(kyty_emulator pthread)
endif()
# dlopen/dlsym/dladdr for RenderDoc.
target_link_libraries(kyty_emulator ${CMAKE_DL_LIBS})
target_include_directories(kyty_emulator PRIVATE ${inc_headers})
# Release packages: the C++ runtime goes into the program, because the newest libstdc++ symbols (GLIBCXX_3.4.35 with
# GCC 16) are missing on current Bazzite, Fedora, Ubuntu and SteamOS, as libm's newest are (KYTY_PORTABLE_LIBM). libgcc_s
# stays shared: guest threads end with pthread_exit, whose unwinder glibc takes from the system's libgcc_s.
option(KYTY_STATIC_CXX_RUNTIME "Link libstdc++ into kyty_emulator" OFF)
if(KYTY_STATIC_CXX_RUNTIME AND LINUX)
	target_link_options(kyty_emulator PRIVATE -static-libstdc++)
endif()
option(KYTY_PORTABLE_LIBM "Bind selected libm calls to stable x86-64 glibc symbols" OFF)
if(KYTY_PORTABLE_LIBM AND CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
	target_sources(kyty_emulator PRIVATE beta/packaging/portable-libm.c)
	foreach(sym sqrtf acosf asinf atan2f log10f remainder cosh sinh)
		target_link_options(kyty_emulator PRIVATE "-Wl,--wrap=${sym}")
	endforeach()
endif()

# Direct scan-out flips (graphics/presentation/window/directPresent.cpp): each display buffer becomes a
# DRI3 pixmap of the X11 window and a flip is one PresentPixmap, as the PS5 display engine shows the
# buffer itself. Without xcb-dri3 and xcb-present the stub is built and every flip goes through Vulkan.
# With wayland-client and xcb-shape, a flip under gamescope goes to gamescope itself (gamescopeDirect.cpp).
# KYTY_DIRECT_PRESENT=1 in the environment still decides at run time.
if(LINUX)
	find_package(PkgConfig QUIET)
	if(PKG_CONFIG_FOUND)
		pkg_check_modules(KYTY_XCB IMPORTED_TARGET xcb xcb-dri3 xcb-present)
	endif()
	if(KYTY_XCB_FOUND)
		target_compile_definitions(kyty_emulator PRIVATE KYTY_DIRECT_PRESENT=1)
		target_link_libraries(kyty_emulator PkgConfig::KYTY_XCB)
		message(STATUS "Direct present: built with xcb, xcb-dri3 and xcb-present")
		pkg_check_modules(KYTY_WAYLAND IMPORTED_TARGET wayland-client xcb-shape)
		if(KYTY_WAYLAND_FOUND)
			file(GLOB kyty_gamescope_protocols CONFIGURE_DEPENDS "${KYTY_THIRD_PARTY_DIR}/gamescope-protocols/*.c")
			add_library(kyty_gamescope_protocols STATIC ${kyty_gamescope_protocols})
			target_include_directories(kyty_gamescope_protocols SYSTEM PUBLIC "${KYTY_THIRD_PARTY_DIR}/gamescope-protocols")
			target_link_libraries(kyty_gamescope_protocols PUBLIC PkgConfig::KYTY_WAYLAND)
			target_compile_definitions(kyty_emulator PRIVATE KYTY_GAMESCOPE_DIRECT=1)
			target_link_libraries(kyty_emulator kyty_gamescope_protocols)
			message(STATUS "Direct present: gamescope's own protocol too")
		endif()

		# What gamescope says on its root window: the real vrr.cpp with xcb's headers, and in place of its library an X server of the test's own.
		add_executable(video_out_gamescope_tests EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/VideoOutGamescopeTests.cpp")
		target_include_directories(video_out_gamescope_tests PRIVATE ${inc_headers} $<TARGET_PROPERTY:PkgConfig::KYTY_XCB,INTERFACE_INCLUDE_DIRECTORIES>)
		target_link_libraries(video_out_gamescope_tests PRIVATE Threads::Threads)
		if(BUILD_TESTING)
			add_test(NAME video_out_gamescope COMMAND $<TARGET_FILE:video_out_gamescope_tests>)
			add_dependencies(kyty_tests video_out_gamescope_tests)
		endif()
	else()
		message(STATUS "Direct present: xcb-dri3 or xcb-present not found, flips go through Vulkan only")
	endif()
endif()

clang_tidy_check(kyty_emulator "" "${check_headers}" "${inc_headers}")

include_what_you_use(kyty_emulator "${inc_headers}")

set(KYTY_EMULATOR_MAP_NAME "kyty_emulator_${KYTY_COMPILER_ID}_${KYTY_LINKER_ID}.map")

set(KYTY_EMULATOR_MAP_LINK_PATH "${CMAKE_CURRENT_BINARY_DIR}/${KYTY_EMULATOR_MAP_NAME}")

if(LINUX)
	set_target_properties(kyty_emulator PROPERTIES LINK_FLAGS "${KYTY_LD_OPTIONS}")
	# LINK_FLAGS is a space-delimited string: a -Map path containing spaces would
	# be split into bogus arguments, so pass it as a discrete link option instead.
	target_link_options(kyty_emulator PRIVATE "-Wl,-Map=${KYTY_EMULATOR_MAP_LINK_PATH}")
endif()

# KYTY_KEEP_SYMBOLS=ON keeps the symbol table of Release builds, for profiling with perf.
option(KYTY_KEEP_SYMBOLS "Do not strip Release builds" OFF)
if(LINUX AND NOT KYTY_KEEP_SYMBOLS)
    target_link_options(kyty_emulator PRIVATE
        $<$<CONFIG:Release>:-Wl,--strip-all>
    )
endif()

install(TARGETS kyty_emulator DESTINATION .)
# KytyLink's codec, which this build does not make (docs/VR.md): taken along when it lies beside the emulator, as one file whatever the
# name is a link to. The licence goes with every build, for the header is compiled in.
install(CODE "
	file(REAL_PATH \"$<TARGET_FILE_DIR:kyty_emulator>/libpyrowave-shared.so.1\" codec)
	if(EXISTS \"\${codec}\")
		file(INSTALL \"\${codec}\" DESTINATION \"\${CMAKE_INSTALL_PREFIX}\" RENAME libpyrowave-shared.so.1)
	endif()")
install(FILES "${KYTY_THIRD_PARTY_DIR}/pyrowave/LICENSE" DESTINATION licenses/pyrowave)
if(KYTY_BUILD_LAUNCHER)
	add_subdirectory("${KYTY_SOURCE_DIR}/launcher" "${CMAKE_CURRENT_BINARY_DIR}/launcher")

	if(LINUX)
		target_link_options(launcher PRIVATE $<$<CONFIG:Release>:-Wl,--strip-all>)
		target_link_options(kyty_updater PRIVATE $<$<CONFIG:Release>:-Wl,--strip-all>)
	endif()
endif()

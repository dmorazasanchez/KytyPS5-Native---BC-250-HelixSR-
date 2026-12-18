# BC-250 native GPU backend (fork-only). Included once from the top-level CMakeLists.txt so the
# fork touches upstream build files in a single line.

add_executable(native_gpu_shader_patcher_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/NativeGpuShaderPatcherTests.cpp"
	"${KYTY_SOURCE_DIR}/graphics/native_gpu/shaderPatcher.cpp"
)
target_include_directories(native_gpu_shader_patcher_tests PRIVATE ${inc_headers})

if(BUILD_TESTING)
	add_test(NAME native_gpu_shader_patcher COMMAND $<TARGET_FILE:native_gpu_shader_patcher_tests>)
	add_dependencies(kyty_tests native_gpu_shader_patcher_tests)
endif()

# Shader scanner test: synthetic gfx10 words only (no title's shader bytes), CPU only, so it runs on the dev
# machine too. shaderScanNative.cpp (shader.cpp's registry, xxHash) is the emulator's and is not part of it.
add_executable(native_gpu_shader_scan_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/NativeGpuShaderScanTests.cpp"
	"${KYTY_SOURCE_DIR}/graphics/native_gpu/shaderScan.cpp"
	"${KYTY_SOURCE_DIR}/graphics/native_gpu/shaderPatcher.cpp"
)
target_include_directories(native_gpu_shader_scan_tests PRIVATE ${inc_headers})

if(BUILD_TESTING)
	add_test(NAME native_gpu_shader_scan COMMAND $<TARGET_FILE:native_gpu_shader_scan_tests>)
	add_dependencies(kyty_tests native_gpu_shader_scan_tests)
endif()

# Mapping metadata and synchronization regressions run entirely on the CPU.
find_package(Threads REQUIRED)
add_executable(native_gpu_mapping_index_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/NativeGpuMappingIndexTests.cpp"
)
target_include_directories(native_gpu_mapping_index_tests PRIVATE ${inc_headers})
target_link_libraries(native_gpu_mapping_index_tests PRIVATE Threads::Threads)
if(BUILD_TESTING)
	add_test(NAME native_gpu_mapping_index COMMAND $<TARGET_FILE:native_gpu_mapping_index_tests>)
	add_dependencies(kyty_tests native_gpu_mapping_index_tests)
endif()

if(LINUX)
	add_executable(native_gpu_mapping_sync_tests EXCLUDE_FROM_ALL
		"${KYTY_TESTS_DIR}/NativeGpuMappingSyncTests.cpp"
	)
	target_include_directories(native_gpu_mapping_sync_tests PRIVATE ${inc_headers})
	target_link_libraries(native_gpu_mapping_sync_tests PRIVATE Threads::Threads)
	target_link_options(native_gpu_mapping_sync_tests PRIVATE "-Wl,--wrap=ioctl")
	if(BUILD_TESTING)
		add_executable(native_gpu_winmap_tests EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/NativeGpuWinMapTests.cpp")
		target_include_directories(native_gpu_winmap_tests PRIVATE ${inc_headers})
		target_link_libraries(native_gpu_winmap_tests PRIVATE Threads::Threads)
		target_link_options(native_gpu_winmap_tests PRIVATE "-Wl,--wrap=ioctl")
		add_test(NAME native_gpu_winmap COMMAND $<TARGET_FILE:native_gpu_winmap_tests>)
		add_dependencies(kyty_tests native_gpu_winmap_tests)
		foreach(case_name IN ITEMS AmprWake NativeStreamPolicy PssrGo)
			add_executable(${case_name}Tests EXCLUDE_FROM_ALL "${KYTY_TESTS_DIR}/${case_name}Tests.cpp")
			target_include_directories(${case_name}Tests PRIVATE ${inc_headers})
			target_compile_options(${case_name}Tests PRIVATE -UNDEBUG)
			target_link_libraries(${case_name}Tests PRIVATE Threads::Threads)
			add_test(NAME ${case_name} COMMAND $<TARGET_FILE:${case_name}Tests>)
			add_dependencies(kyty_tests ${case_name}Tests)
		endforeach()
		add_test(NAME native_gpu_mapping_sync COMMAND $<TARGET_FILE:native_gpu_mapping_sync_tests>)
		add_test(NAME native_gpu_mapping_views COMMAND $<TARGET_FILE:native_gpu_mapping_sync_tests> --views)
		add_test(NAME native_gpu_mapping_flush_mode3 COMMAND $<TARGET_FILE:native_gpu_mapping_sync_tests> --mode3)
		add_dependencies(kyty_tests native_gpu_mapping_sync_tests)
	endif()
endif()

# GEM backing is header-only; this hardware test skips cleanly off the board.
add_executable(native_gpu_gem_backing_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/NativeGpuGemBackingTests.cpp"
)
target_include_directories(native_gpu_gem_backing_tests PRIVATE ${inc_headers})

if(BUILD_TESTING)
	add_test(NAME native_gpu_gem_backing COMMAND $<TARGET_FILE:native_gpu_gem_backing_tests>)
	add_dependencies(kyty_tests native_gpu_gem_backing_tests)
endif()

# PM4 translator test: pure data transform (no hardware), so it runs everywhere including the dev
# machine.
add_executable(native_gpu_pm4_translator_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/NativeGpuPm4TranslatorTests.cpp"
	"${KYTY_SOURCE_DIR}/graphics/native_gpu/nativePm4.cpp"
	"${KYTY_TESTS_DIR}/NativeTimestampLogOff.cpp"
)
target_include_directories(native_gpu_pm4_translator_tests PRIVATE ${inc_headers})

if(BUILD_TESTING)
	add_test(NAME native_gpu_pm4_translator COMMAND $<TARGET_FILE:native_gpu_pm4_translator_tests>)
	add_dependencies(kyty_tests native_gpu_pm4_translator_tests)
endif()

# Real PM4 translator with synthetic HLX boundaries. No GPU or helper process.
if(BUILD_TESTING AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
	add_executable(native_gpu_hlx_packet_tests EXCLUDE_FROM_ALL
		"${KYTY_TESTS_DIR}/NativeGpuHlxPacketTests.cpp"
		"${KYTY_TESTS_DIR}/NativeTimestampLogOff.cpp"
		"${KYTY_SOURCE_DIR}/graphics/native_gpu/nativePm4.cpp"
	)
	target_include_directories(native_gpu_hlx_packet_tests PRIVATE ${inc_headers})
	target_compile_definitions(native_gpu_hlx_packet_tests PRIVATE KYTY_ENABLE_EXPERIMENTAL_NATIVE_UPSCALER=1)
	add_test(NAME native_gpu_hlx_packet COMMAND $<TARGET_FILE:native_gpu_hlx_packet_tests>)
	add_test(NAME native_gpu_pssr_merge_eop COMMAND $<TARGET_FILE:native_gpu_hlx_packet_tests> --merge)
	add_dependencies(kyty_tests native_gpu_hlx_packet_tests)
endif()

# The translator's cost on a synthetic flip (tests/NativeGpuPm4TranslateBench.cpp): a benchmark, built on request only.
# --compare checks KYTY_NATIVE_GPU_TRANSLATE_FAST against the switched-off translator on the same buffers.
add_executable(native_gpu_pm4_translate_bench EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/NativeGpuPm4TranslateBench.cpp"
	"${KYTY_SOURCE_DIR}/graphics/native_gpu/nativePm4.cpp"
	"${KYTY_SOURCE_DIR}/common/liveFlags.cpp"
	"${KYTY_TESTS_DIR}/NativeTimestampLogOff.cpp"
)
target_include_directories(native_gpu_pm4_translate_bench PRIVATE ${inc_headers})
target_link_libraries(native_gpu_pm4_translate_bench PRIVATE Threads::Threads)

# HLX FSR 4's running tier and skip list from HelixSR's log, for the menu's status line (upscaler/hlxSkipNote.h):
# header-only and pure.
add_executable(native_gpu_hlx_skip_note_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/NativeGpuHlxSkipNoteTests.cpp"
)
target_include_directories(native_gpu_hlx_skip_note_tests PRIVATE ${inc_headers})

if(BUILD_TESTING)
	add_test(NAME native_gpu_hlx_skip_note COMMAND $<TARGET_FILE:native_gpu_hlx_skip_note_tests>)
	add_dependencies(kyty_tests native_gpu_hlx_skip_note_tests)
endif()

# Live render-size changes under Helix (upscaler/liveResizeGuard.h): reuse across a resize, the jitter predictor's
# generations, the in-place decision, the per-size evidence counters. Header-only and pure.
add_executable(native_gpu_live_resize_guard_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/NativeGpuLiveResizeGuardTests.cpp"
)
target_include_directories(native_gpu_live_resize_guard_tests PRIVATE ${inc_headers})

if(BUILD_TESTING)
	add_test(NAME native_gpu_live_resize_guard COMMAND $<TARGET_FILE:native_gpu_live_resize_guard_tests>)
	add_dependencies(kyty_tests native_gpu_live_resize_guard_tests)
endif()

# PSSR packets on the native path (upscaler/pssrBridge.h): the linear checks, the temporal report, the probe's log
# policy. Header-only and pure.
add_executable(native_gpu_pssr_bridge_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/NativeGpuPssrBridgeTests.cpp"
)
target_include_directories(native_gpu_pssr_bridge_tests PRIVATE ${inc_headers})

if(BUILD_TESTING)
	add_test(NAME native_gpu_pssr_bridge COMMAND $<TARGET_FILE:native_gpu_pssr_bridge_tests>)
	add_dependencies(kyty_tests native_gpu_pssr_bridge_tests)
endif()

# Hang watchdog decisions (nativeWatch.h): header-only and pure, so it runs everywhere.
add_executable(native_gpu_watch_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/NativeGpuWatchTests.cpp"
)
target_include_directories(native_gpu_watch_tests PRIVATE ${inc_headers})

if(BUILD_TESTING)
	add_test(NAME native_gpu_watch COMMAND $<TARGET_FILE:native_gpu_watch_tests>)
	add_dependencies(kyty_tests native_gpu_watch_tests)
endif()

# Which buffers go ahead of a graphics buffer being translated (nativeJobsAhead.h): header-only and pure.
add_executable(native_gpu_jobs_ahead_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/NativeGpuJobsAheadTests.cpp"
)
target_include_directories(native_gpu_jobs_ahead_tests PRIVATE ${inc_headers})

if(BUILD_TESTING)
	add_test(NAME native_gpu_jobs_ahead COMMAND $<TARGET_FILE:native_gpu_jobs_ahead_tests>)
	add_dependencies(kyty_tests native_gpu_jobs_ahead_tests)
endif()

# The order between the ACB thread and Kyty's own submissions (nativeAcbNullGate.h): header-only and pure.
add_executable(native_gpu_acb_null_gate_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/NativeGpuAcbNullGateTests.cpp"
)
target_include_directories(native_gpu_acb_null_gate_tests PRIVATE ${inc_headers})

if(BUILD_TESTING)
	add_test(NAME native_gpu_acb_null_gate COMMAND $<TARGET_FILE:native_gpu_acb_null_gate_tests>)
	add_dependencies(kyty_tests native_gpu_acb_null_gate_tests)
endif()

add_executable(native_gpu_completion_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/NativeGpuCompletionTests.cpp"
)
target_include_directories(native_gpu_completion_tests PRIVATE ${inc_headers})
if(BUILD_TESTING)
	add_test(NAME native_gpu_completion COMMAND $<TARGET_FILE:native_gpu_completion_tests>)
	add_dependencies(kyty_tests native_gpu_completion_tests)
endif()

add_executable(guest_gpu_submission_lifetime_tests EXCLUDE_FROM_ALL
	"${KYTY_TESTS_DIR}/GuestGpuSubmissionLifetimeTests.cpp"
)
target_include_directories(guest_gpu_submission_lifetime_tests PRIVATE ${inc_headers})
target_link_libraries(guest_gpu_submission_lifetime_tests PRIVATE fmt::fmt)
if(BUILD_TESTING)
	add_test(NAME guest_gpu_submission_lifetime COMMAND $<TARGET_FILE:guest_gpu_submission_lifetime_tests>)
	add_dependencies(kyty_tests guest_gpu_submission_lifetime_tests)
endif()

# The root helper (tools/bc250-lodhw): the privileged registers the native backend needs (LOD
# statistics, KFD TLB flushes). Built with the emulator and shipped next to it with its service
# and installer (sudo ./install-helper.sh).
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
	add_executable(kyty-lodhw "${CMAKE_CURRENT_SOURCE_DIR}/tools/bc250-lodhw/kyty-lodhw.c")
	target_link_libraries(kyty-lodhw PRIVATE Threads::Threads)
	cmake_language(DEFER CALL add_dependencies kyty_emulator kyty-lodhw)
	install(TARGETS kyty-lodhw DESTINATION .)
	install(PROGRAMS "${CMAKE_CURRENT_SOURCE_DIR}/tools/bc250-lodhw/install-helper.sh" DESTINATION .)
	install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/tools/bc250-lodhw/kyty-lodhw.service" DESTINATION .)
	# What the Steam shortcuts (the Decky plugin adds them) start: unloads Steam, boot and exit videos.
	install(PROGRAMS "${CMAKE_CURRENT_SOURCE_DIR}/tools/kytyps5-native/kytyps5-run.sh" DESTINATION .)
	# Called by it: turns the Decky plugins off while the game runs and back on after.
	install(PROGRAMS "${CMAKE_CURRENT_SOURCE_DIR}/tools/kytyps5-native/kytyps5-decky.py" DESTINATION .)
endif()

add_executable(native_gpu_integer_patcher_tests EXCLUDE_FROM_ALL
    "${KYTY_TESTS_DIR}/NativeGpuIntegerPatcherTests.cpp"
    "${KYTY_SOURCE_DIR}/graphics/native_gpu/shaderIntegerPatcher.cpp"
    "${KYTY_SOURCE_DIR}/graphics/native_gpu/shaderPatcher.cpp"
    "${KYTY_SOURCE_DIR}/graphics/native_gpu/shaderScan.cpp")
target_include_directories(native_gpu_integer_patcher_tests PRIVATE ${inc_headers})
if(BUILD_TESTING)
    add_test(NAME native_gpu_integer_patcher COMMAND $<TARGET_FILE:native_gpu_integer_patcher_tests>)
    add_dependencies(kyty_tests native_gpu_integer_patcher_tests)
endif()

add_executable(native_gpu_atomic_patcher_tests EXCLUDE_FROM_ALL
    "${KYTY_TESTS_DIR}/NativeGpuAtomicPatcherTests.cpp"
    "${KYTY_SOURCE_DIR}/graphics/native_gpu/shaderIntegerPatcher.cpp"
    "${KYTY_SOURCE_DIR}/graphics/native_gpu/shaderPatcher.cpp"
    "${KYTY_SOURCE_DIR}/graphics/native_gpu/shaderScan.cpp")
target_include_directories(native_gpu_atomic_patcher_tests PRIVATE ${inc_headers})
if(BUILD_TESTING)
    add_test(NAME native_gpu_atomic_patcher COMMAND $<TARGET_FILE:native_gpu_atomic_patcher_tests>)
    add_dependencies(kyty_tests native_gpu_atomic_patcher_tests)
endif()

add_executable(native_gpu_float_patcher_tests EXCLUDE_FROM_ALL
    "${KYTY_TESTS_DIR}/NativeGpuFloatPatcherTests.cpp"
    "${KYTY_SOURCE_DIR}/graphics/native_gpu/shaderFloatPatcher.cpp"
    "${KYTY_SOURCE_DIR}/graphics/native_gpu/shaderIntegerPatcher.cpp"
    "${KYTY_SOURCE_DIR}/graphics/native_gpu/shaderPatcher.cpp"
    "${KYTY_SOURCE_DIR}/graphics/native_gpu/shaderScan.cpp")
target_include_directories(native_gpu_float_patcher_tests PRIVATE ${inc_headers})
if(BUILD_TESTING)
    add_test(NAME native_gpu_float_patcher COMMAND $<TARGET_FILE:native_gpu_float_patcher_tests>)
    add_dependencies(kyty_tests native_gpu_float_patcher_tests)
endif()

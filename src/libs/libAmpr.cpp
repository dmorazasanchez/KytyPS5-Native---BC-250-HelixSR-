#include "common/dipRecorder.h"
#include "common/liveFlags.h"
#include <cstdarg>
#include "common/abi.h"
#include "common/archive.h"
#include "common/aprArchiveCache.h"
#include "common/assert.h"
#include "common/directRead.h"
#include "common/file.h"
#include "common/logging/log.h"
#include "common/stringUtils.h"
#include "kernel/eventQueue.h"
#include "kernel/fileSystem.h"
#include "kernel/memory.h"
#include "loader/padGlyphs.h"
#include "libs/aprCrew.h"
#include "libs/aprPieces.h"
#include "libs/errno.h"
#include "libs/libs.h"
#include "loader/symbolDatabase.h"

#if KYTY_PLATFORM == KYTY_PLATFORM_LINUX
#include "graphics/native_gpu/gemBacking.h"
#include "common/deviceThread.h"
#include <pthread.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <optional>
#include <filesystem>
#include <functional>
#include <limits>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <atomic>
#include <cinttypes>
#include <iterator>
#include <variant>
#include <vector>

#if KYTY_PLATFORM != KYTY_PLATFORM_WINDOWS
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#endif

namespace Common {
void ArchiveIoStats(uint64_t out[4]); // archive.cpp (build H)
} // namespace Common

namespace Libs {

namespace AprShared {

struct ResultBuffer {
	int32_t  result      = 0;
	uint32_t errorOffset = 0;
};

struct HostFile {
	std::filesystem::path path;
	uint64_t              size;
	bool                  is_dlc_pak = false;
	uint32_t              block      = 0; // a file of an archive packed in blocks: their size and where in one it begins
	uint32_t              phase      = 0;
};

struct ResolvedPathInfo {
	int         result    = OK;
	uint32_t    file_id   = 0xffffffffu;
	uint64_t    file_size = 0;
	bool        is_dir    = false;
	std::filesystem::path host_path;
};

static std::mutex                                        g_mutex;
static uint32_t                                          g_next_submission_id = 1;
static std::unordered_map<uint32_t, bool>                g_submissions;
static std::deque<uint32_t>                              g_completed_submissions;
static std::condition_variable                           g_submission_cv;
// Resolved files by ID - 1; IDs are never released. A deque: the reads keep pointers to them (TryGetHostFile).
static std::deque<HostFile>                              g_files;
static std::unordered_map<std::string, ResolvedPathInfo> g_resolved_paths;

static bool IsValidGuestRange(uint64_t addr, uint64_t size, bool write = false) {
	(void)write;
	if (size == 0) {
		return true;
	}
	return addr != 0 && addr <= std::numeric_limits<uint64_t>::max() - size;
}

static bool ReadGuestBytes(uint64_t addr, void* out, uint64_t size) {
	if (out == nullptr || !IsValidGuestRange(addr, size)) {
		return false;
	}
	std::memcpy(out, reinterpret_cast<const void*>(addr), static_cast<size_t>(size));
	return true;
}

static bool WriteGuestBytes(uint64_t addr, const void* in, uint64_t size) {
	if (in == nullptr || !IsValidGuestRange(addr, size, true)) {
		return false;
	}
	std::memcpy(reinterpret_cast<void*>(addr), in, static_cast<size_t>(size));
	return true;
}

template <typename T>
static bool ReadGuest(uint64_t addr, T* value) {
	return ReadGuestBytes(addr, value, sizeof(T));
}

template <typename T>
static bool WriteGuest(uint64_t addr, const T& value) {
	return WriteGuestBytes(addr, &value, sizeof(T));
}

static int ReadGuestCString(uint64_t addr, char* out, size_t out_size) {
	if (addr == 0) {
		return LibKernel::KERNEL_ERROR_EFAULT;
	}

	const auto* src = reinterpret_cast<const char*>(addr);
	for (size_t pos = 0; pos < out_size; pos++) {
		if (addr > std::numeric_limits<uint64_t>::max() - pos) {
			return LibKernel::KERNEL_ERROR_EFAULT;
		}
		out[pos] = src[pos];
		if (out[pos] == '\0') {
			return OK;
		}
	}

	return LibKernel::KERNEL_ERROR_ENAMETOOLONG;
}

static bool TryGetHostPath(uint32_t file_id, std::filesystem::path* out) {
	std::scoped_lock lock(g_mutex);
	if (file_id == 0 || file_id > g_files.size()) {
		return false;
	}
	*out = g_files[file_id - 1].path;
	return true;
}

// (#61) The file itself, valid for good (IDs are never released): a read keeps the pointer, not a copy of the path.
static const HostFile* TryGetHostFile(uint32_t file_id) {
	std::scoped_lock lock(g_mutex);
	if (file_id == 0 || file_id > g_files.size()) {
		return nullptr;
	}
	return &g_files[file_id - 1];
}

static bool TryGetHostFileSize(uint32_t file_id, uint64_t* out) {
	std::scoped_lock lock(g_mutex);
	if (file_id == 0 || file_id > g_files.size()) {
		return false;
	}
	*out = g_files[file_id - 1].size;
	return true;
}

// Mounts can appear after a failed lookup (e.g. additional content), so forget negative results.
void InvalidateFailedResolves() {
	std::scoped_lock lock(g_mutex);
	for (auto it = g_resolved_paths.begin(); it != g_resolved_paths.end();) {
		it = it->second.result != OK ? g_resolved_paths.erase(it) : std::next(it);
	}
}

static int ResolveOnePath(const char* guest_path, uint32_t* id, uint64_t* size) {
	if (guest_path == nullptr || guest_path[0] == '\0') {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	ResolvedPathInfo  info {};
	const std::string path(guest_path);
	bool              found = false;
	{
		std::scoped_lock lock(g_mutex);
		const auto       it = g_resolved_paths.find(path);
		if (it != g_resolved_paths.end()) {
			info  = it->second;
			found = true;
		}
	}

	if (!found) {
		const auto real_path = LibKernel::FileSystem::GetRealFilename(path);
		info.host_path       = real_path;

		if (const auto host = Common::File::GetInfo(real_path); !host) {
			info.result = LibKernel::KERNEL_ERROR_ENOENT;
		} else if (host->is_file) {
			info.file_size = host->size;
		} else {
			info.is_dir    = true;
			info.file_size = 0x10000;
		}

		uint32_t       phase       = 0;
		const uint32_t block       = info.result == OK && !info.is_dir ? Common::GetArchiveBlocks(real_path, &phase) : 0;
		bool           log_missing = false;
		bool           added       = false;
		{
			std::scoped_lock lock(g_mutex);
			auto [it, inserted] = g_resolved_paths.emplace(path, info);
			if (!inserted) {
				info = it->second;
			} else if (info.result == OK) {
				const bool is_dlc_pak = info.host_path.filename() == "re_dlc_000.pak";
				g_files.push_back({info.host_path, info.is_dir ? 0 : info.file_size, is_dlc_pak, block, phase});
				info.file_id = it->second.file_id = static_cast<uint32_t>(g_files.size());
				added = !info.is_dir;
			} else if (info.result == LibKernel::KERNEL_ERROR_ENOENT) {
				log_missing = true;
			}
		}
		if (added) {
			Loader::PadGlyphs::NoteAprFile(info.file_id, Common::PathToString(info.host_path)); // (KYTY_PAD_GLYPHS: Settings picture)
		}
		if (!log_missing && info.result == OK && path.starts_with("/addcont")) {
			LOGF("\tAPR resolve: %s -> %s (%" PRIu64 " bytes)\n", guest_path,
			     Common::PathToString(info.host_path).c_str(), info.file_size);
		}
		if (log_missing) {
			LOGF("\tAPR resolve missing path: %s -> %s\n", guest_path, Common::PathToString(info.host_path).c_str());
		}
		// KYTY_LOG_OPEN=1: APR reads never go through open(), so list their first resolve too.
		if (info.result == OK) {
			LibKernel::FileSystem::LogOpen("apr", guest_path, "-> id %u, %" PRIu64 " bytes%s",
			                               info.file_id, info.file_size,
			                               info.is_dir ? " (dir)" : "");
		} else if (info.host_path.empty()) {
			LibKernel::FileSystem::LogOpen("apr", guest_path, "-> ENOENT (no mount point)");
		} else {
			LibKernel::FileSystem::LogOpen("apr", guest_path, "-> ENOENT (missing on host: %s)",
			                               Common::PathToString(info.host_path).c_str());
		}
	}

	if (info.result != OK) {
		return info.result;
	}

	if (id != nullptr) {
		if (!AprShared::IsValidGuestRange(reinterpret_cast<uint64_t>(id), sizeof(*id), true)) {
			return LibKernel::KERNEL_ERROR_EFAULT;
		}
		*id = info.file_id;
	}

	if (size != nullptr) {
		if (!AprShared::IsValidGuestRange(reinterpret_cast<uint64_t>(size), sizeof(*size), true)) {
			return LibKernel::KERNEL_ERROR_EFAULT;
		}
		*size = info.file_size;
	}

	return OK;
}

static int ResolvePathsCommon(const char* const* path_list, uint32_t count, uint32_t* ids,
                              uint64_t* sizes, uint32_t* error_index, const char* prefix, int* results) {
	if (path_list == nullptr || count == 0 || count > 1024 ||
	    (ids == nullptr && sizes == nullptr && results == nullptr)) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	if (error_index != nullptr &&
	    !AprShared::IsValidGuestRange(reinterpret_cast<uint64_t>(error_index), sizeof(*error_index),
	                                  true)) {
		return LibKernel::KERNEL_ERROR_EFAULT;
	}
	if (ids != nullptr && !AprShared::IsValidGuestRange(reinterpret_cast<uint64_t>(ids),
	                                                    count * sizeof(*ids), true)) {
		return LibKernel::KERNEL_ERROR_EFAULT;
	}
	if (sizes != nullptr && !AprShared::IsValidGuestRange(reinterpret_cast<uint64_t>(sizes),
	                                                      count * sizeof(*sizes), true)) {
		return LibKernel::KERNEL_ERROR_EFAULT;
	}
	if (results != nullptr && !AprShared::IsValidGuestRange(reinterpret_cast<uint64_t>(results),
	                                                        count * sizeof(*results), true)) {
		return LibKernel::KERNEL_ERROR_EFAULT;
	}

	if (!IsValidGuestRange(reinterpret_cast<uint64_t>(path_list), count * sizeof(*path_list))) {
		return LibKernel::KERNEL_ERROR_EFAULT;
	}

	char prefix_buf[1024] {};
	if (prefix != nullptr) {
		const int result = ReadGuestCString(reinterpret_cast<uint64_t>(prefix), prefix_buf,
		                                   sizeof(prefix_buf));
		if (result != OK) {
			return result;
		}
	}
	const auto prefix_size   = std::strlen(prefix_buf);
	uint32_t   success_count = 0;
	for (uint32_t i = 0; i < count; i++) {
		char resolved_path[1024] {};
		// Concatenate the prefix literally, including an empty prefix.
		std::memcpy(resolved_path, prefix_buf, prefix_size);
		int result = ReadGuestCString(reinterpret_cast<uint64_t>(path_list[i]),
		                             resolved_path + prefix_size, sizeof(resolved_path) - prefix_size);
		if (result == OK) {
			result = ResolveOnePath(resolved_path, ids != nullptr ? &ids[i] : nullptr,
			                        sizes != nullptr ? &sizes[i] : nullptr);
		}

		if (results != nullptr) {
			results[i] = result;
		}
		if (result == OK) {
			success_count++;
		} else {
			if (ids != nullptr) {
				ids[i] = 0xffffffffu;
			}
			if (sizes != nullptr) {
				sizes[i] = 0;
			}
			if (error_index != nullptr) {
				*error_index = static_cast<uint32_t>(i);
			}
			if (results == nullptr) {
				return result;
			}
		}
	}

	return results != nullptr ? static_cast<int>(success_count) : OK;
}

static uint32_t AllocateSubmissionId() {
	std::scoped_lock lock(g_mutex);
	auto id = g_next_submission_id++;
	if (id == 0) {
		id = g_next_submission_id++;
	}
	g_submissions.emplace(id, false);
	return id;
}

static void SetSubmissionComplete(uint32_t submission_id) {
	if (submission_id == 0) {
		return;
	}
	std::scoped_lock lock(g_mutex);
	if (const auto it = g_submissions.find(submission_id); it != g_submissions.end()) {
		it->second = true;
		// (#61) Submissions a title synchronizes through counters, never WaitCommandBuffer, are never erased:
		// the oldest completed ones go past 16384.
		g_completed_submissions.push_back(submission_id);
		constexpr size_t kMaxCompletedSubmissions = 16384;
		while (g_completed_submissions.size() > kMaxCompletedSubmissions) {
			const uint32_t old_id = g_completed_submissions.front();
			g_completed_submissions.pop_front();
			if (const auto old_it = g_submissions.find(old_id); old_it != g_submissions.end() && old_it->second) {
				g_submissions.erase(old_it);
			}
		}
	}
	g_submission_cv.notify_all();
}

static bool CompleteSubmission(uint32_t submission_id) {
	const Common::DipRecorder::Scope dip(Common::DipRecorder::Kind::ReadWait, 200, submission_id);
	std::unique_lock lock(g_mutex);
	if (!g_submissions.contains(submission_id)) {
		return false;
	}
	g_submission_cv.wait(lock, [submission_id] {
		const auto it = g_submissions.find(submission_id);
		return it == g_submissions.end() || it->second;
	});
	return g_submissions.erase(submission_id) != 0;
}

static int WriteResult(void* result, int32_t execution_result = 0, uint32_t error_offset = 0) {
	if (result == nullptr) {
		return OK;
	}
	ResultBuffer res {};
	res.result      = execution_result;
	res.errorOffset = error_offset;
	if (!WriteGuest(reinterpret_cast<uint64_t>(result), res)) {
		return LibKernel::KERNEL_ERROR_EFAULT;
	}
	return OK;
}

} // namespace AprShared

namespace LibAmpr::Ampr {
enum class Engine { Apr, Amm };
static int QueueCommandBuffer(Engine engine, uint64_t command_buffer, uint32_t bytes,
                              uint32_t priority, void* result, uint32_t* out_submission_id);
}

namespace LibKernelApr {

LIB_VERSION("libkernel", 1, "libkernel", 1, 1);

namespace Apr {

// TODO: change helper name
static int KernelSyscallResult(int result) {
	if (result >= OK) {
		return result;
	}

	// TODO: actually __error() thread local
	*Posix::GetErrorAddr() = LibKernel::KernelToPosix(result);
	return -1;
}

static int KYTY_SYSV_ABI ResolveFilepathsToIds(const char* const* path_list, uint32_t count, uint32_t* ids,
                                               uint32_t* error_index) {
	PRINT_NAME();

	return KernelSyscallResult(AprShared::ResolvePathsCommon(path_list, count, ids, nullptr,
	                                                         error_index, nullptr, nullptr));
}

static int KYTY_SYSV_ABI GetFileStat(uint32_t file_id, LibKernel::FileSystem::FileStat* st) {
	PRINT_NAME();

	if (st == nullptr) {
		return KernelSyscallResult(LibKernel::KERNEL_ERROR_EINVAL);
	}

	std::filesystem::path host_path;
	if (!AprShared::TryGetHostPath(file_id, &host_path)) {
		LOGF("\tAPR stat failed for unknown file id: 0x%08" PRIx32 "\n", file_id);
		return KernelSyscallResult(LibKernel::KERNEL_ERROR_ENOENT);
	}
	if (!AprShared::IsValidGuestRange(reinterpret_cast<uint64_t>(st), sizeof(*st), true)) {
		return KernelSyscallResult(LibKernel::KERNEL_ERROR_EFAULT);
	}

	return KernelSyscallResult(LibKernel::FileSystem::StatHostPath(host_path, st));
}

static int KYTY_SYSV_ABI GetFileSize(uint32_t file_id, uint64_t* size) {
	PRINT_NAME();

	if (size == nullptr) {
		return KernelSyscallResult(LibKernel::KERNEL_ERROR_EINVAL);
	}
	if (!AprShared::IsValidGuestRange(reinterpret_cast<uint64_t>(size), sizeof(*size), true)) {
		return KernelSyscallResult(LibKernel::KERNEL_ERROR_EFAULT);
	}

	uint64_t cached_size = 0;
	if (!AprShared::TryGetHostFileSize(file_id, &cached_size)) {
		LOGF("\tAPR size failed for unknown file id: 0x%08" PRIx32 "\n", file_id);
		return KernelSyscallResult(LibKernel::KERNEL_ERROR_ENOENT);
	}
	*size = cached_size;
	return OK;
}

static int KYTY_SYSV_ABI ResolveFilepathsToIdsAndFileSizes(const char* const* path_list, uint32_t count,
                                                           uint32_t* ids, uint64_t* sizes,
                                                           uint32_t* error_index) {
	PRINT_NAME();

	return KernelSyscallResult(
	    AprShared::ResolvePathsCommon(path_list, count, ids, sizes, error_index, nullptr, nullptr));
}

static int KYTY_SYSV_ABI ResolveFilepathsWithPrefixToIds(const char* prefix, const char* const* path_list,
                                                         uint32_t count, uint32_t* ids,
                                                         uint32_t* error_index) {
	PRINT_NAME();

	return KernelSyscallResult(AprShared::ResolvePathsCommon(path_list, count, ids, nullptr,
	                                                         error_index, prefix, nullptr));
}

static int KYTY_SYSV_ABI ResolveFilepathsWithPrefixToIdsAndFileSizes(const char* prefix,
                                                                     const char* const* path_list,
                                                                     uint32_t count, uint32_t* ids,
                                                                     uint64_t* sizes,
                                                                     uint32_t* error_index) {
	PRINT_NAME();

	return KernelSyscallResult(AprShared::ResolvePathsCommon(path_list, count, ids, sizes,
	                                                         error_index, prefix, nullptr));
}

static int KYTY_SYSV_ABI ResolveFilepathsToIdsForEach(const char* const* path_list, uint32_t count,
                                                      uint32_t* ids, int* results) {
	PRINT_NAME();

	return KernelSyscallResult(
	    AprShared::ResolvePathsCommon(path_list, count, ids, nullptr, nullptr, nullptr, results));
}

static int KYTY_SYSV_ABI ResolveFilepathsToIdsAndFileSizesForEach(const char* const* path_list,
                                                                  uint32_t count, uint32_t* ids,
                                                                  uint64_t* sizes, int* results) {
	PRINT_NAME();

	return KernelSyscallResult(
	    AprShared::ResolvePathsCommon(path_list, count, ids, sizes, nullptr, nullptr, results));
}

static int KYTY_SYSV_ABI ResolveFilepathsWithPrefixToIdsForEach(const char* prefix,
                                                                const char* const* path_list,
                                                                uint32_t count, uint32_t* ids,
                                                                int* results) {
	PRINT_NAME();

	return KernelSyscallResult(AprShared::ResolvePathsCommon(path_list, count, ids, nullptr,
	                                                         nullptr, prefix, results));
}

static int KYTY_SYSV_ABI ResolveFilepathsWithPrefixToIdsAndFileSizesForEach(
    const char* prefix, const char* const* path_list, uint32_t count, uint32_t* ids, uint64_t* sizes,
    int* results) {
	PRINT_NAME();

	return KernelSyscallResult(
	    AprShared::ResolvePathsCommon(path_list, count, ids, sizes, nullptr, prefix, results));
}

static int KYTY_SYSV_ABI SubmitCommandBufferAndGetResult(void* command_buffer, uint32_t priority,
                                                         void*     result,
                                                         uint32_t* out_submission_id) {
	PRINT_NAME();
	return KernelSyscallResult(LibAmpr::Ampr::QueueCommandBuffer(
	    LibAmpr::Ampr::Engine::Apr, reinterpret_cast<uint64_t>(command_buffer), 0, priority, result,
	    out_submission_id));
}

static int KYTY_SYSV_ABI SubmitCommandBuffer(void* command_buffer, uint32_t priority) {
	PRINT_NAME();
	return KernelSyscallResult(LibAmpr::Ampr::QueueCommandBuffer(
	    LibAmpr::Ampr::Engine::Apr, reinterpret_cast<uint64_t>(command_buffer), 0, priority,
	    nullptr, nullptr));
}

static int KYTY_SYSV_ABI SubmitCommandBufferAndGetId(void* command_buffer, uint32_t priority,
                                                     uint32_t* out_submission_id) {
	PRINT_NAME();
	if (out_submission_id == nullptr) {
		return KernelSyscallResult(LibKernel::KERNEL_ERROR_EINVAL);
	}
	return KernelSyscallResult(LibAmpr::Ampr::QueueCommandBuffer(
	    LibAmpr::Ampr::Engine::Apr, reinterpret_cast<uint64_t>(command_buffer), 0, priority,
	    nullptr, out_submission_id));
}

static int KYTY_SYSV_ABI WaitCommandBuffer(uint32_t submission_id) {
	PRINT_NAME();
	return KernelSyscallResult(
	    AprShared::CompleteSubmission(submission_id) ? OK : LibKernel::KERNEL_ERROR_ESRCH);
}

} // namespace Apr

LIB_DEFINE(InitLibKernel_1_Apr) {
	LIB_FUNC("WT-5NKy42fw", Apr::ResolveFilepathsToIds);
	LIB_FUNC("ApkYaHb8Sek", Apr::GetFileStat);
	LIB_FUNC("WvEu7yl3Ivg", Apr::GetFileSize);
	LIB_FUNC("gEpBkcwxUjw", Apr::ResolveFilepathsToIdsAndFileSizes);
	LIB_FUNC("i3HWvW35jao", Apr::ResolveFilepathsWithPrefixToIds);
	LIB_FUNC("w5fcCG+t31g", Apr::ResolveFilepathsWithPrefixToIdsAndFileSizes);
	LIB_FUNC("eYAh2vlCY-U", Apr::ResolveFilepathsToIdsForEach);
	LIB_FUNC("QzB4O+bJQyA", Apr::ResolveFilepathsToIdsAndFileSizesForEach);
	LIB_FUNC("VB-BtuIW8Xc", Apr::ResolveFilepathsWithPrefixToIdsForEach);
	LIB_FUNC("C+Khtbbx2g8", Apr::ResolveFilepathsWithPrefixToIdsAndFileSizesForEach);
	LIB_FUNC("ASoW5WE-UPo", Apr::SubmitCommandBufferAndGetResult);
	LIB_FUNC("rqwFKI4PAiM", Apr::WaitCommandBuffer);
	LIB_FUNC("eE4Szl8sil8", Apr::SubmitCommandBuffer);
	LIB_FUNC("qvMUCyyaCSI", Apr::SubmitCommandBufferAndGetId);
}

} // namespace LibKernelApr

namespace LibAmpr {

LIB_VERSION("Ampr", 1, "Ampr", 1, 1);

namespace Ampr {

constexpr uint64_t COMMAND_BUFFER_TYPE_OFFSET    = 0x00;
constexpr uint64_t COMMAND_BUFFER_OFFSET_OFFSET  = 0x04;
constexpr uint64_t COMMAND_BUFFER_NUM_OFFSET     = 0x08;
constexpr uint64_t COMMAND_BUFFER_SIZE_OFFSET    = 0x0c;
constexpr uint64_t COMMAND_BUFFER_DATA_OFFSET    = 0x10;
constexpr uint64_t COMMAND_BUFFER_SIZE           = 0x18;
constexpr uint64_t APR_COMMAND_BUFFER_MAP_OFFSET = 0x18;
constexpr uint64_t APR_COMMAND_BUFFER_SG_OFFSET  = 0x20;
constexpr uint32_t COMMAND_BUFFER_SIZE_MAX       = 64 * 1024 * 1024;
constexpr uint64_t READ_FILE_RECORD_SIZE         = 0x14;
constexpr uint64_t READ_FILE_RECORD_SIZE_EXT     = 0x18;
constexpr uint64_t READ_GATHER_RECORD_SIZE       = 0x08;
constexpr uint64_t READ_GATHER_RECORD_SIZE_EXT   = 0x0c;
constexpr uint64_t READ_SCATTER_RECORD_SIZE      = 0x0c;
constexpr uint64_t READ_GATHER_SCATTER_SIZE      = 0x10;
constexpr uint64_t READ_GATHER_SCATTER_SIZE_EXT  = 0x14;
constexpr uint64_t RESET_GATHER_SCATTER_SIZE     = 0x04;
constexpr uint64_t KERNEL_EVENT_RECORD_SIZE      = 0x14;
constexpr uint64_t APR_MAP_BEGIN_RECORD_SIZE     = 0x0c;
constexpr uint64_t APR_MAP_DIRECT_BEGIN_SIZE     = 0x10;
constexpr uint64_t APR_MAP_END_RECORD_SIZE       = 0x04;
constexpr uint64_t AMM_MAP_RECORD_SIZE           = 0x20;
constexpr uint64_t AMM_MAP_DIRECT_RECORD_SIZE    = 0x30;
constexpr uint64_t AMM_UNMAP_RECORD_SIZE         = 0x20;
constexpr uint64_t AMM_MAP_PRT_RECORD_SIZE       = 0x0c;
constexpr uint64_t AMM_ALLOCATE_PRT_RECORD_SIZE  = 0x10;
constexpr uint64_t AMM_UNMAP_TO_PRT_RECORD_SIZE  = 0x0c;
constexpr uint64_t AMM_REMAP_INTO_PRT_RECORD_SIZE = 0x10;
constexpr int      AMM_PRT_PROT_MASK             = 0x3f3;
constexpr uint64_t AMM_PAGE_SIZE                 = 0x4000;
constexpr int      AMM_MAP_FIXED                 = 0x10;
constexpr int      AMM_USAGE_DIRECT              = 0;
constexpr int      AMM_USAGE_AUTO                = 1;
constexpr int      PROT_CPU_READ                 = 0x01;
constexpr int      PROT_CPU_WRITE                = 0x02;
constexpr int      PROT_CPU_EXEC                 = 0x04;
constexpr int      PROT_GPU_READ                 = 0x10;
constexpr int      PROT_GPU_WRITE                = 0x20;
constexpr int      PROT_AMPR_READ                = 0x40;
constexpr int      PROT_AMPR_WRITE               = 0x80;
constexpr int      PROT_ACP_READ                 = 0x100;
constexpr int      PROT_ACP_WRITE                = 0x200;
constexpr uint64_t APR_MAX_READ_LENGTH           = 0x0000000100000000ull;
constexpr uint64_t APR_MAX_FILE_OFFSET           = 0x0000010000000000ull;
constexpr uint64_t APR_MAX_APP_ADDRESS           = 0x0000f00000000000ull;
constexpr uint64_t APR_HOST_READ_CHUNK_SIZE      = 4 * 1024 * 1024;
constexpr uint32_t APR_TYPE_GATHER_SCATTER_VALID = 0x00010000;
constexpr uint32_t APR_TYPE_MAP_ACTIVE           = 0x00020000;

enum class AmmCommandKind : uint32_t {
	MapAuto,
	MapDirect,
	Unmap,
	MapPrt,      // addresses without pages
	AllocatePrt, // pages for a PRT range
	UnmapToPrt,  // pages released, the addresses stay PRT
	RemapIntoPrt, // a mapped range's pages moved onto PRT addresses (old_va -> va)
};

struct CommandBufferState {
	uint64_t buffer           = 0;
	uint64_t size             = 0;
	uint64_t write_offset     = 0;
	bool     header_validated = false;
	bool     buffer_validated = false;
	struct ReadFileCommand {
		uint32_t file_id     = 0;
		uint64_t destination = 0;
		uint64_t size        = 0;
		uint64_t file_offset = 0;
	};
	struct KernelEventCommand {
		uint64_t eq   = 0;
		int32_t  id   = 0;
		uint64_t data = 0;
	};
	struct WriteAddressCommand {
		uint64_t address = 0;
		uint64_t value   = 0;
        enum class Source : uint8_t { Immediate, Counter, CounterPair } source=Source::Immediate;
	};
	struct WaitCommand {
		uint64_t source;
		uint64_t value;
		uint8_t  compare;
		bool     is_counter;
	};
	struct WriteCounterCommand {
		uint8_t  index;
		uint32_t value;
	};
	struct AmmMapCommand {
		AmmCommandKind kind        = AmmCommandKind::MapAuto;
		uint64_t       va          = 0;
		uint64_t       old_va      = 0; // RemapIntoPrt: the range the pages come from
		uint64_t       dmem_offset = 0;
		uint64_t       size        = 0;
		int32_t        type        = 0;
		int32_t        prot        = 0;
		uint8_t        gpu_mask_id = 0;
	};
	using CommandData = std::variant<ReadFileCommand, KernelEventCommand, WriteAddressCommand,
	                                 AmmMapCommand, WaitCommand, WriteCounterCommand>;
	struct Command {
		uint64_t record_offset;
		CommandData data;
	};
	std::vector<Command> commands;
	bool                 gather_scatter_valid       = false;
	uint32_t             gather_scatter_file_id     = 0;
	uint64_t             gather_scatter_destination = 0;
	uint64_t             gather_scatter_file_offset = 0;
	// Only for LogRefusedContents: when the first record since the last reset came, and what was submitted since.
	std::chrono::steady_clock::time_point started {};
	uint32_t                              submits        = 0;
	uint64_t                              submitted_past = 0;
};

struct AmmUsageStatsData {
	uint64_t size_in_bytes                                    = 0;
	uint16_t num_page_table_pool_entries                      = 0;
	uint16_t snapshot_page_table_pool_allocated_entries       = 0;
	uint16_t high_watermark_allocated_page_table_pool_entries = 0;
	uint16_t reserved1                                        = 0;
	uint32_t ring_idle_flags                                  = 0;
};
static_assert(sizeof(AmmUsageStatsData) == 0x18);

static std::mutex                                       g_command_buffer_mutex;
static std::unordered_map<uint64_t, CommandBufferState> g_command_buffers;
static std::unordered_map<uint64_t, uint64_t>           g_command_buffer_aliases;
// AMM and APR share 256 32-bit counters; only the first 128 are application-writable.
static std::array<std::atomic<uint32_t>, 256> g_counters {};
using CommandBufferIterator = std::unordered_map<uint64_t, CommandBufferState>::iterator;

static void RegisterCommandBufferAliasLocked(uint64_t command_buffer, uint64_t buffer) {
	for (auto it = g_command_buffer_aliases.begin(); it != g_command_buffer_aliases.end();) {
		if (it->second == command_buffer) {
			it = g_command_buffer_aliases.erase(it);
		} else {
			++it;
		}
	}

	if (buffer != 0 && buffer != command_buffer) {
		g_command_buffer_aliases[buffer] = command_buffer;
	}
}

static void NoteCommandBufferResetLocked(uint64_t command_buffer, const CommandBufferState& state);

static void EraseCommandBufferStateLocked(uint64_t command_buffer) {
	if (const auto it = g_command_buffers.find(command_buffer); it != g_command_buffers.end()) {
		NoteCommandBufferResetLocked(command_buffer, it->second);
		g_command_buffers.erase(it);
	}
	for (auto it = g_command_buffer_aliases.begin(); it != g_command_buffer_aliases.end();) {
		if (it->first == command_buffer || it->second == command_buffer) {
			it = g_command_buffer_aliases.erase(it);
		} else {
			++it;
		}
	}
}

static bool AddU64(uint64_t a, uint64_t b, uint64_t* out) {
	if (out == nullptr || std::numeric_limits<uint64_t>::max() - a < b) {
		return false;
	}

	*out = a + b;
	return true;
}

static bool IsValidAprFileOffset(uint64_t file_offset) {
	return file_offset < APR_MAX_FILE_OFFSET;
}

static bool IsValidAprReadSize(uint64_t size) {
	return size != 0 && size <= APR_MAX_READ_LENGTH;
}

static bool IsValidAprReadRange(uint64_t destination, uint64_t size) {
	return IsValidAprReadSize(size) && destination <= APR_MAX_APP_ADDRESS &&
	       APR_MAX_APP_ADDRESS - destination >= size;
}

static uint64_t KernelErrorU64(int error) {
	return static_cast<uint32_t>(error);
}

template <typename T>
static T ReadCommandBufferUnchecked(uint64_t addr) {
	T value {};
	std::memcpy(&value, reinterpret_cast<const void*>(addr), sizeof(value));
	return value;
}

template <typename T>
static void WriteCommandBufferUnchecked(uint64_t addr, const T& value) {
	std::memcpy(reinterpret_cast<void*>(addr), &value, sizeof(value));
}

static bool ValidateCommandBufferHeader(uint64_t            command_buffer,
                                        CommandBufferState* state = nullptr) {
	if (state != nullptr && state->header_validated) {
		return true;
	}
	if (!AprShared::IsValidGuestRange(command_buffer, COMMAND_BUFFER_SIZE, true)) {
		return false;
	}
	if (state != nullptr) {
		state->header_validated = true;
	}
	return true;
}

static bool ValidateCommandBufferBacking(CommandBufferState* state) {
	if (state == nullptr || state->buffer == 0 || state->size == 0) {
		return false;
	}
	if (state->buffer_validated) {
		return true;
	}
	if (!AprShared::IsValidGuestRange(state->buffer, state->size, true)) {
		return false;
	}
	state->buffer_validated = true;
	return true;
}

static bool LoadCommandBufferStateFromGuest(uint64_t command_buffer, CommandBufferState* state) {
	if (state == nullptr || !ValidateCommandBufferHeader(command_buffer)) {
		return false;
	}

	CommandBufferState loaded {};
	loaded.buffer =
	    ReadCommandBufferUnchecked<uint64_t>(command_buffer + COMMAND_BUFFER_DATA_OFFSET);
	loaded.size = ReadCommandBufferUnchecked<uint32_t>(command_buffer + COMMAND_BUFFER_SIZE_OFFSET);
	loaded.write_offset =
	    ReadCommandBufferUnchecked<uint32_t>(command_buffer + COMMAND_BUFFER_OFFSET_OFFSET);
	loaded.header_validated = true;
	*state                  = loaded;
	return true;
}

static bool GetOrCreateCommandBufferStateLocked(uint64_t               command_buffer,
                                                CommandBufferIterator* out) {
	if (out == nullptr) {
		return false;
	}

	auto it = g_command_buffers.find(command_buffer);
	if (it == g_command_buffers.end()) {
		CommandBufferState state {};
		if (!LoadCommandBufferStateFromGuest(command_buffer, &state)) {
			return false;
		}
		it = g_command_buffers.emplace(command_buffer, state).first;
	}

	*out = it;
	return true;
}

// (superkeka ecdcf1e4) A refused append is fatal to a title that checks it (it stops on int 0x41), so each one says why:
// what Kyty keeps for the buffer next to what the title's header holds. The first 32.
static void LogRefusedAppend(const char* why, uint64_t command_buffer, const CommandBufferState* state, uint64_t record_size) {
	static std::atomic<uint32_t> told {0};
	if (told.fetch_add(1, std::memory_order_relaxed) >= 32) {
		return;
	}
	const bool header = AprShared::IsValidGuestRange(command_buffer, COMMAND_BUFFER_SIZE, true);
	std::fprintf(stderr,
	             "ampr: append of %llu bytes to command buffer 0x%llx refused (%s): kept buffer 0x%llx size %llu offset %llu; "
	             "header buffer 0x%llx size %u offset %u count %d type 0x%x\n",
	             static_cast<unsigned long long>(record_size), static_cast<unsigned long long>(command_buffer), why,
	             static_cast<unsigned long long>(state != nullptr ? state->buffer : 0),
	             static_cast<unsigned long long>(state != nullptr ? state->size : 0),
	             static_cast<unsigned long long>(state != nullptr ? state->write_offset : 0),
	             static_cast<unsigned long long>(header ? ReadCommandBufferUnchecked<uint64_t>(command_buffer + COMMAND_BUFFER_DATA_OFFSET) : 0),
	             header ? ReadCommandBufferUnchecked<uint32_t>(command_buffer + COMMAND_BUFFER_SIZE_OFFSET) : 0u,
	             header ? ReadCommandBufferUnchecked<uint32_t>(command_buffer + COMMAND_BUFFER_OFFSET_OFFSET) : 0u,
	             header ? ReadCommandBufferUnchecked<int32_t>(command_buffer + COMMAND_BUFFER_NUM_OFFSET) : 0,
	             header ? ReadCommandBufferUnchecked<uint32_t>(command_buffer + COMMAND_BUFFER_TYPE_OFFSET) : 0u);
}

// How full the command buffers were when the title reset them, the last ones first (under g_command_buffer_mutex).
struct CommandBufferFill {
	uint64_t                              command_buffer = 0;
	uint64_t                              used           = 0;
	uint64_t                              size           = 0;
	uint32_t                              commands       = 0;
	uint32_t                              submits        = 0;
	std::chrono::steady_clock::time_point started {};
	std::chrono::steady_clock::time_point reset {};
};
static std::array<CommandBufferFill, 64> g_command_buffer_fills {};
static uint64_t                          g_command_buffer_resets = 0;

// KYTY_AMPR_FULL_LOG=1 (live, off by default): LogRefusedContents, and what is noted for it.
static bool AmprFullLogOn() {
	static const Common::Live::Int on("KYTY_AMPR_FULL_LOG", 0);
	return on.Get() != 0;
}

static void NoteCommandBufferResetLocked(uint64_t command_buffer, const CommandBufferState& state) {
	if (state.write_offset == 0 || !AmprFullLogOn()) {
		return;
	}
	g_command_buffer_fills[g_command_buffer_resets++ % g_command_buffer_fills.size()] = {
	    command_buffer, state.write_offset, state.size, static_cast<uint32_t>(state.commands.size()), state.submits, state.started,
	    std::chrono::steady_clock::now()};
}

static const char* AmmCommandName(AmmCommandKind kind) {
	switch (kind) {
		case AmmCommandKind::MapAuto: return "map";
		case AmmCommandKind::MapDirect: return "map direct";
		case AmmCommandKind::Unmap: return "unmap";
		case AmmCommandKind::MapPrt: return "map PRT";
		case AmmCommandKind::AllocatePrt: return "allocate PRT";
		case AmmCommandKind::UnmapToPrt: return "unmap to PRT";
		case AmmCommandKind::RemapIntoPrt: return "remap into PRT";
	}
	return "?";
}

static std::string DescribeCommand(const CommandBufferState::CommandData& data, bool with_values) {
	char text[200];
	if (const auto* c = std::get_if<CommandBufferState::ReadFileCommand>(&data)) {
		if (!with_values) return "read file";
		std::snprintf(text, sizeof(text), "read file 0x%x +0x%" PRIx64 " size 0x%" PRIx64 " -> 0x%" PRIx64, c->file_id, c->file_offset, c->size, c->destination);
	} else if (const auto* c = std::get_if<CommandBufferState::KernelEventCommand>(&data)) {
		if (!with_values) return "kernel event";
		std::snprintf(text, sizeof(text), "kernel event eq 0x%" PRIx64 " id %d data 0x%" PRIx64, c->eq, c->id, c->data);
	} else if (const auto* c = std::get_if<CommandBufferState::WriteAddressCommand>(&data)) {
		if (!with_values) return "write address";
		std::snprintf(text, sizeof(text), "write address 0x%" PRIx64 " = 0x%" PRIx64, c->address, c->value);
	} else if (const auto* c = std::get_if<CommandBufferState::WaitCommand>(&data)) {
		if (!with_values) return c->is_counter ? "wait counter" : "wait address";
		std::snprintf(text, sizeof(text), "wait %s 0x%" PRIx64 " value 0x%" PRIx64 " compare %u", c->is_counter ? "counter" : "address", c->source, c->value, c->compare);
	} else if (const auto* c = std::get_if<CommandBufferState::WriteCounterCommand>(&data)) {
		if (!with_values) return "write counter";
		std::snprintf(text, sizeof(text), "write counter %u = 0x%x", c->index, c->value);
	} else {
		const auto& m = std::get<CommandBufferState::AmmMapCommand>(data);
		if (!with_values) return AmmCommandName(m.kind);
		std::snprintf(text, sizeof(text), "%s 0x%" PRIx64 " size 0x%" PRIx64 " dmem 0x%" PRIx64 " old 0x%" PRIx64 " type %d prot 0x%x", AmmCommandName(m.kind), m.va,
		              m.size, m.dmem_offset, m.old_va, m.type, m.prot);
	}
	return text;
}

// #70 (KYTY_AMPR_FULL_LOG=1): what a full command buffer holds: how many records and bytes of each kind, whether the same ones come again and again, the
// first and the last ones, whether the title submitted them, and how full the buffers were at the resets before. Twice at most.
// Nothing is gathered for it but the time of a buffer's first record and one line for each reset.
static void LogRefusedContents(uint64_t command_buffer, const CommandBufferState& state) {
	static uint32_t told = 0; // (under g_command_buffer_mutex)
	if (told++ >= 2) {
		return;
	}
	struct Kind {
		uint64_t count = 0, bytes = 0;
	};
	const auto                      now = std::chrono::steady_clock::now();
	const auto                      ms  = [now](std::chrono::steady_clock::time_point t) { return std::chrono::duration<double, std::milli>(now - t).count(); };
	std::map<std::string, Kind>     kinds;
	std::map<std::string, uint64_t> same;
	uint64_t                        known = 0;
	const auto&                     c     = state.commands;
	for (size_t i = 0; i < c.size(); i++) {
		const uint64_t next = i + 1 < c.size() ? c[i + 1].record_offset : state.write_offset;
		auto&          kind = kinds[DescribeCommand(c[i].data, false)];
		kind.count++;
		kind.bytes += next - c[i].record_offset; // (with the records Kyty keeps no command for that follow it)
		known += next - c[i].record_offset;
		same[DescribeCommand(c[i].data, true)]++;
	}
	std::fprintf(stderr,
	             "ampr full: buffer 0x%llx holds %zu commands in %llu of %llu bytes, %llu bytes before the first; filled for %.1f ms; submitted %u times "
	             "since its reset, the last time up to %llu; %zu different commands\n",
	             static_cast<unsigned long long>(command_buffer), c.size(), static_cast<unsigned long long>(state.write_offset),
	             static_cast<unsigned long long>(state.size), static_cast<unsigned long long>(state.write_offset - known), ms(state.started), state.submits,
	             static_cast<unsigned long long>(state.submitted_past), same.size());
	for (const auto& [name, kind]: kinds) {
		std::fprintf(stderr, "ampr full:   %6llu x %-15s %7llu bytes\n", static_cast<unsigned long long>(kind.count), name.c_str(),
		             static_cast<unsigned long long>(kind.bytes));
	}
	std::vector<std::pair<uint64_t, std::string>> most;
	for (const auto& [text, count]: same) {
		if (count > 1) most.emplace_back(count, text);
	}
	std::sort(most.rbegin(), most.rend());
	for (size_t i = 0; i < std::min<size_t>(most.size(), 10); i++) {
		std::fprintf(stderr, "ampr full:   %llu times: %s\n", static_cast<unsigned long long>(most[i].first), most[i].second.c_str());
	}
	for (size_t i = 0; i < c.size(); i++) {
		if (i == 24 && c.size() > 64) {
			std::fprintf(stderr, "ampr full:   ...\n");
			i = c.size() - 40;
		}
		std::fprintf(stderr, "ampr full:   [%zu] at %llu: %s\n", i, static_cast<unsigned long long>(c[i].record_offset), DescribeCommand(c[i].data, true).c_str());
	}
	const uint64_t kept = std::min<uint64_t>(g_command_buffer_resets, g_command_buffer_fills.size());
	std::fprintf(stderr, "ampr full: the last %llu of %llu resets, the newest first\n", static_cast<unsigned long long>(kept),
	             static_cast<unsigned long long>(g_command_buffer_resets));
	for (uint64_t i = 1; i <= kept; i++) {
		const auto& f = g_command_buffer_fills[(g_command_buffer_resets - i) % g_command_buffer_fills.size()];
		std::fprintf(stderr, "ampr full:   0x%llx: %llu of %llu bytes, %u commands, submitted %u times, filled from -%.1f to -%.1f ms%s\n",
		             static_cast<unsigned long long>(f.command_buffer), static_cast<unsigned long long>(f.used), static_cast<unsigned long long>(f.size), f.commands,
		             f.submits, ms(f.started), ms(f.reset), f.command_buffer == command_buffer ? " (this one)" : "");
	}
}

// #70: KYTY_AMPR_CMDBUF_OVERFLOW=1 (live, off by default until it has more game tests): a record that no longer fits
// the title's command buffer is still accepted. Kyty runs the commands from state.commands, not from the guest buffer,
// so the record is kept there, the header's offset and count still advance, and only the copy into guest memory is
// skipped (it goes to a scratch buffer instead), so nothing is written past the buffer. Off: refused, as before (a
// title that checks the result stops on int 0x41). AnyPS5 grows the buffer for the same reason (AnyPS5#11727).
static bool CommandBufferOverflowOn() {
	static const Common::Live::Int overflow("KYTY_AMPR_CMDBUF_OVERFLOW", 0);
	return overflow.Get() != 0;
}

// Where a record's bytes go: the guest buffer, or (past a full buffer, see above) a scratch buffer nobody reads.
static void* CommandBufferRecordAddress(const CommandBufferState* state, bool in_guest, uint64_t record_size) {
	alignas(16) static thread_local uint8_t scratch[64];
	if (in_guest) {
		return reinterpret_cast<void*>(state->buffer + state->write_offset);
	}
	return record_size <= sizeof(scratch) ? scratch : nullptr;
}

static bool EnsureCommandBufferRecordSpace(uint64_t command_buffer, CommandBufferState* state,
                                           uint64_t record_size, bool* in_guest) {
	*in_guest       = true;
	const char* why = nullptr;
	if (state != nullptr && state->write_offset == 0 && AmprFullLogOn()) {
		state->started = std::chrono::steady_clock::now();
	}
	if (state == nullptr || record_size == 0) {
		why = "no state or empty record";
	} else if (!ValidateCommandBufferHeader(command_buffer, state)) {
		why = "header not in guest memory";
	} else if (state->buffer == 0) {
		why = "no buffer";
	} else if (record_size > state->size || state->write_offset > state->size - record_size) {
		if (CommandBufferOverflowOn() && state->write_offset + record_size <= std::numeric_limits<uint32_t>::max()) {
			static std::atomic<uint32_t> told {0};
			if (told.fetch_add(1, std::memory_order_relaxed) == 0) {
				std::fprintf(stderr,
				             "ampr: command buffer 0x%llx full (size %llu), keeping records past it outside guest memory "
				             "(KYTY_AMPR_CMDBUF_OVERFLOW); said once\n",
				             static_cast<unsigned long long>(command_buffer), static_cast<unsigned long long>(state->size));
			}
			*in_guest = false;
			return true;
		}
		why = "full";
	} else if (!ValidateCommandBufferBacking(state)) {
		why = "buffer not in guest memory";
	}
	if (why != nullptr) {
		LogRefusedAppend(why, command_buffer, state, record_size);
		if (state != nullptr && state->write_offset != 0 && AmprFullLogOn()) {
			LogRefusedContents(command_buffer, *state);
		}
		return false;
	}
	return true;
}

static bool CommitCommandBufferRecord(uint64_t command_buffer, CommandBufferState* state,
                                      uint64_t record_size) {
	if (state == nullptr) {
		return false;
	}

	state->write_offset += record_size;
	if (state->write_offset > std::numeric_limits<uint32_t>::max()) {
		return false;
	}

	WriteCommandBufferUnchecked(command_buffer + COMMAND_BUFFER_OFFSET_OFFSET,
	                            static_cast<uint32_t>(state->write_offset));
	const auto num =
	    ReadCommandBufferUnchecked<int32_t>(command_buffer + COMMAND_BUFFER_NUM_OFFSET);
	WriteCommandBufferUnchecked(command_buffer + COMMAND_BUFFER_NUM_OFFSET, num + 1);
	return true;
}

static void UpdateCommandBufferTypeFlagsUnchecked(uint64_t command_buffer, uint32_t set_bits,
                                                  uint32_t clear_bits) {
	auto type = ReadCommandBufferUnchecked<uint32_t>(command_buffer + COMMAND_BUFFER_TYPE_OFFSET);
	type |= set_bits;
	type &= ~clear_bits;
	WriteCommandBufferUnchecked(command_buffer + COMMAND_BUFFER_TYPE_OFFSET, type);
}

static uint64_t AprReadFileRecordSize(uint64_t file_offset) {
	return (file_offset >> 32u) != 0 ? READ_FILE_RECORD_SIZE_EXT : READ_FILE_RECORD_SIZE;
}

static constexpr uint64_t WaitAddressRecordSize(uint64_t value) {
    return value==0 ? 8u : value<=UINT32_MAX ? 12u : 16u;
}
static constexpr uint64_t WaitCounterRecordSize(uint8_t access,uint64_t value,uint8_t mask_op,uint64_t mask) {
    if(access==1 && value<=0xff && mask_op==0) return 4;
    if(value<=0xffff && (mask_op==0 || mask<0x10000)) return 8;
    if(value<=UINT32_MAX && (mask_op==0 || mask<=UINT32_MAX)) return mask_op?12:8;
    return mask_op?20:12;
}
static constexpr uint64_t WriteCounterRecordSize(uint8_t access,uint64_t value,uint8_t operation) {
    const unsigned bits=access==0?64:access==1?32:access<4?16:8;
    const uint64_t narrowed=bits==64?value:value&((uint64_t(1)<<bits)-1);
    if(access==1 && operation==0 && narrowed<0x1000) return 4;
    return narrowed<=UINT32_MAX?8:12;
}
static constexpr uint64_t CounterAddressRecordSize(uint8_t index) {
    return index<4?8u:12u;
}

static uint64_t WriteAddressRecordSize(uint64_t value) {
	return value <= 3 ? 8 : value < (uint64_t {1} << 34) ? 12 : 16;
}

// A counter write on completion: one dword, the value's low 12 bits in it; a second dword for the rest.
static uint64_t WriteCounterOnCompletionRecordSize(uint32_t value) {
	return value < 0x1000u ? 4 : 8;
}

// Application counters are the first 128.
static bool IsApplicationCounter(uint8_t index) {
	return index < 0x80u;
}

static uint64_t AprReadGatherRecordSize(uint64_t file_offset) {
	return file_offset > 0x3ffffu ? READ_GATHER_RECORD_SIZE_EXT : READ_GATHER_RECORD_SIZE;
}

static uint64_t AprReadGatherScatterRecordSize(uint64_t file_offset) {
	return (file_offset >> 32u) != 0 ? READ_GATHER_SCATTER_SIZE_EXT : READ_GATHER_SCATTER_SIZE;
}

static bool UpdateCommandBufferTypeFlags(uint64_t command_buffer, uint32_t set_bits,
                                         uint32_t clear_bits) {
	if (!ValidateCommandBufferHeader(command_buffer)) {
		return false;
	}
	UpdateCommandBufferTypeFlagsUnchecked(command_buffer, set_bits, clear_bits);
	return true;
}

// KYTY_AMPR_OWNER_LOOKUP=1 resolves a submitted buffer to the command buffer that owns it (its alias)
// first, and only then to a state registered at that address (upstream Kyty 91bc5e2e). Unset, a state at
// the address that still holds commands wins over the owner, as before: if the submitted buffer reuses
// the header storage of a command buffer that was never destroyed, that stale state runs instead of the
// owner's commands. Parsed once.
static bool AmprOwnerLookup() {
	static const bool on = [] {
		const char* v = std::getenv("KYTY_AMPR_OWNER_LOOKUP");
		return v != nullptr && v[0] == '1';
	}();
	return on;
}

static std::unordered_map<uint64_t, CommandBufferState>::iterator
ResolveCommandBufferStateLocked(uint64_t command_buffer) {
	if (AmprOwnerLookup()) {
		const auto alias = g_command_buffer_aliases.find(command_buffer);
		return g_command_buffers.find(alias != g_command_buffer_aliases.end() ? alias->second
		                                                                      : command_buffer);
	}

	auto it = g_command_buffers.find(command_buffer);
	if (it != g_command_buffers.end() && !it->second.commands.empty()) {
		return it;
	}

	const auto alias = g_command_buffer_aliases.find(command_buffer);
	if (alias != g_command_buffer_aliases.end()) {
		const auto alias_it = g_command_buffers.find(alias->second);
		if (alias_it != g_command_buffers.end()) {
			return alias_it;
		}
	}

	return it;
}

static bool WriteVisibleCommandBufferPointers(uint64_t command_buffer, uint64_t buffer,
                                              uint64_t size) {
	if (size > std::numeric_limits<uint32_t>::max() ||
	    !ValidateCommandBufferHeader(command_buffer)) {
		return false;
	}

	WriteCommandBufferUnchecked(command_buffer + COMMAND_BUFFER_DATA_OFFSET, buffer);
	WriteCommandBufferUnchecked(command_buffer + COMMAND_BUFFER_SIZE_OFFSET,
	                            static_cast<uint32_t>(size));
	return true;
}

static bool WriteCommandBufferPointers(uint64_t command_buffer, uint64_t buffer, uint64_t size,
                                       uint64_t write_offset = 0) {
	if (write_offset > std::numeric_limits<uint32_t>::max() ||
	    size > std::numeric_limits<uint32_t>::max() ||
	    !ValidateCommandBufferHeader(command_buffer)) {
		return false;
	}

	WriteCommandBufferUnchecked(command_buffer + COMMAND_BUFFER_DATA_OFFSET, buffer);
	WriteCommandBufferUnchecked(command_buffer + COMMAND_BUFFER_SIZE_OFFSET,
	                            static_cast<uint32_t>(size));
	WriteCommandBufferUnchecked(command_buffer + COMMAND_BUFFER_OFFSET_OFFSET,
	                            static_cast<uint32_t>(write_offset));

	std::scoped_lock lock(g_command_buffer_mutex);
	auto&            state = g_command_buffers[command_buffer];
	NoteCommandBufferResetLocked(command_buffer, state);
	state.submits          = 0;
	state.submitted_past   = 0;
	state.buffer           = buffer;
	state.size             = size;
	state.write_offset     = write_offset;
	state.header_validated = true;
	state.buffer_validated = false;
	state.commands.clear();
	state.gather_scatter_valid       = false;
	state.gather_scatter_file_id     = 0;
	state.gather_scatter_destination = 0;
	state.gather_scatter_file_offset = 0;
	RegisterCommandBufferAliasLocked(command_buffer, buffer);
	return true;
}

static bool TryGetCommandBufferState(uint64_t command_buffer, CommandBufferState* out) {
	if (out == nullptr) {
		return false;
	}

	{
		std::scoped_lock lock(g_command_buffer_mutex);
		const auto       it = ResolveCommandBufferStateLocked(command_buffer);
		if (it != g_command_buffers.end()) {
			*out = it->second;
			return true;
		}
	}

	CommandBufferState state {};
	if (!LoadCommandBufferStateFromGuest(command_buffer, &state)) {
		return false;
	}

	std::scoped_lock lock(g_command_buffer_mutex);
	g_command_buffers[command_buffer] = state;
	*out                              = state;
	return true;
}

static bool InitializeBaseCommandBuffer(uint64_t command_buffer) {
	if (!AprShared::IsValidGuestRange(command_buffer, COMMAND_BUFFER_SIZE, true)) {
		return false;
	}

	std::memset(reinterpret_cast<void*>(command_buffer), 0, COMMAND_BUFFER_SIZE);

	std::scoped_lock lock(g_command_buffer_mutex);
	EraseCommandBufferStateLocked(command_buffer);
	return true;
}

static bool WriteGuestZero64Validated(uint64_t addr) {
	if (!AprShared::IsValidGuestRange(addr, sizeof(uint64_t), true)) {
		return false;
	}
	WriteCommandBufferUnchecked(addr, uint64_t {0});
	return true;
}

static bool InitializeAprReservedState(uint64_t command_buffer, uint64_t reserved_state0,
                                       uint64_t reserved_state1) {
	if (reserved_state0 == 0) {
		reserved_state0 = command_buffer + APR_COMMAND_BUFFER_MAP_OFFSET;
	}
	if (reserved_state1 == 0) {
		reserved_state1 = command_buffer + APR_COMMAND_BUFFER_SG_OFFSET;
	}

	if (reserved_state0 == reserved_state1) {
		return WriteGuestZero64Validated(reserved_state0);
	}

	const auto word_size = static_cast<uint64_t>(sizeof(uint64_t));
	const auto span_size = word_size * 2u;
	const bool adjacent  = (reserved_state0 <= std::numeric_limits<uint64_t>::max() - word_size &&
	                        reserved_state0 + word_size == reserved_state1) ||
	                       (reserved_state1 <= std::numeric_limits<uint64_t>::max() - word_size &&
	                        reserved_state1 + word_size == reserved_state0);
	if (adjacent) {
		const auto first = std::min(reserved_state0, reserved_state1);
		if (first > std::numeric_limits<uint64_t>::max() - span_size ||
		    !AprShared::IsValidGuestRange(first, span_size, true)) {
			return false;
		}
		WriteCommandBufferUnchecked(reserved_state0, uint64_t {0});
		WriteCommandBufferUnchecked(reserved_state1, uint64_t {0});
		return true;
	}

	return WriteGuestZero64Validated(reserved_state0) && WriteGuestZero64Validated(reserved_state1);
}

static constexpr std::array<uint32_t,6> EncodeAprReadRecord(uint8_t kind,uint32_t id,
    uint64_t addr,uint64_t size,uint64_t offset,uint64_t record_size) {
    std::array<uint32_t,6> w{};
    const uint32_t n=uint32_t(record_size/4);
    const uint32_t off_lo=uint32_t(offset);
    const uint32_t off_hi=uint32_t(offset>>32u)&0xffu;
    const uint32_t addr_hi=uint32_t(addr>>32u)&0xffffu;
    const uint32_t split=(off_lo&0xfffc0000u)|addr_hi;
    switch(kind) {
    case 0x17: // ordinary read, original VA 0x3470
        w[0]=0x28u|(((n+7u)<<8u)&0x700u)|((off_lo<<12u)&0x3ffff000u);
        w[1]=uint32_t(size-1u);w[2]=id&0x7fffffffu;w[3]=uint32_t(addr);w[4]=split;w[5]=off_hi;
        break;
    case 0x18: // gather, original VA 0x35d0
        w[0]=0x29u|(((((n+3u)<<8u)+(off_lo<<12u)))&0x3ffff300u);
        w[1]=uint32_t(size-1u);w[2]=uint32_t(offset>>18u)&0x3fffffu;
        break;
    case 0x19: // scatter, original VA 0x36d0
        w[0]=0x22au|((addr_hi<<12u)&0x0ffff000u);
        w[1]=uint32_t(size-1u);w[2]=uint32_t(addr);
        break;
    case 0x1a: // gather-scatter, original VA 0x37a0
        w[0]=0x2bu|(((((n+7u)<<8u)+(off_lo<<12u)))&0x3ffff700u);
        w[1]=uint32_t(size-1u);w[2]=uint32_t(addr);w[3]=split;w[4]=off_hi;
        break;
    }
    return w;
}
static constexpr std::array<uint32_t,5> EncodeAprEvent(uint64_t eq,int32_t id,uint64_t data,bool mode) {
    return {uint32_t((eq>>16u)&0xffff0000u)|(mode?0x478u:0x408u),
        uint32_t(eq),uint32_t(id),uint32_t(data),uint32_t(data>>32u)};
}

static bool AppendReadFileRecord(uint64_t command_buffer, uint8_t opcode, uint32_t file_id,
                                 uint64_t destination, uint64_t size, uint64_t file_offset,
                                 uint64_t record_size) {
	std::scoped_lock      lock(g_command_buffer_mutex);
	CommandBufferIterator it;
	if (!GetOrCreateCommandBufferStateLocked(command_buffer, &it)) {
		return false;
	}

	auto& state = it->second;
	bool  in_guest = true;
	if (!EnsureCommandBufferRecordSpace(command_buffer, &state, record_size, &in_guest)) {
		return false;
	}

	const auto record_offset = state.write_offset;
	const auto record=EncodeAprReadRecord(opcode,file_id,destination,size,file_offset,record_size);
    if(record_size>sizeof(record) || record[0]==0) return false;
    void* record_addr=CommandBufferRecordAddress(&state,in_guest,record_size);
    if(record_addr==nullptr) return false;
    std::memcpy(record_addr,record.data(),static_cast<size_t>(record_size));
	state.commands.push_back({record_offset, CommandBufferState::ReadFileCommand {
	                                             file_id, destination, size, file_offset}});
	if (!CommitCommandBufferRecord(command_buffer, &state, record_size)) {
		return false;
	}
	state.gather_scatter_valid   = true;
	state.gather_scatter_file_id = file_id;
	if (!AddU64(destination, size, &state.gather_scatter_destination) ||
	    !AddU64(file_offset, size, &state.gather_scatter_file_offset)) {
		state.gather_scatter_valid = false;
		return false;
	}
	UpdateCommandBufferTypeFlagsUnchecked(command_buffer, APR_TYPE_GATHER_SCATTER_VALID, 0);
	return true;
}

static bool AppendKernelEventRecord(uint64_t command_buffer, uint64_t eq, int32_t id,
                                    uint64_t data, bool mode) {
    const auto record=EncodeAprEvent(eq,id,data,mode);
    static_assert(sizeof(record)==KERNEL_EVENT_RECORD_SIZE);

	std::scoped_lock      lock(g_command_buffer_mutex);
	CommandBufferIterator it;
	if (!GetOrCreateCommandBufferStateLocked(command_buffer, &it)) {
		return false;
	}

	auto& state = it->second;
	bool  in_guest = true;
	if (!EnsureCommandBufferRecordSpace(command_buffer, &state, KERNEL_EVENT_RECORD_SIZE, &in_guest)) {
		return false;
	}

	const auto record_offset = state.write_offset;
	void*      record_addr   = CommandBufferRecordAddress(&state, in_guest, KERNEL_EVENT_RECORD_SIZE);
	if (record_addr == nullptr) {
		return false;
	}
	std::memcpy(record_addr, record.data(), sizeof(record));
	state.commands.push_back(
	    {record_offset, CommandBufferState::KernelEventCommand {eq, id, data}});
	return CommitCommandBufferRecord(command_buffer, &state, KERNEL_EVENT_RECORD_SIZE);
}

static bool ValidateAmmMapArgs(uint64_t va, uint64_t size) {
	return va != 0 && size != 0 && (va & (AMM_PAGE_SIZE - 1u)) == 0 &&
	       (size & (AMM_PAGE_SIZE - 1u)) == 0 && va + size >= va;
}

static int KYTY_SYSV_ABI AmmCommandBufferConstructor(void* command_buffer) {
	PRINT_NAME();

	if (command_buffer == nullptr) {
		return OK;
	}
	// (#61) A buffer constructed where an earlier one lived starts without the earlier one's commands.
	const auto       command_buffer_addr = reinterpret_cast<uint64_t>(command_buffer);
	std::scoped_lock lock(g_command_buffer_mutex);
	EraseCommandBufferStateLocked(command_buffer_addr);
	return OK;
}

static int KYTY_SYSV_ABI AmmCommandBufferDestructor(void* command_buffer) {
	PRINT_NAME();

	if (command_buffer == nullptr) {
		return OK;
	}

	const auto       command_buffer_addr = reinterpret_cast<uint64_t>(command_buffer);
	std::scoped_lock lock(g_command_buffer_mutex);
	EraseCommandBufferStateLocked(command_buffer_addr);
	return OK;
}

static int NormalizeAmmProtection(int prot) {
	constexpr int cpu_gpu_bits =
	    PROT_CPU_READ | PROT_CPU_WRITE | PROT_CPU_EXEC | PROT_GPU_READ | PROT_GPU_WRITE;

	int normalized = prot & cpu_gpu_bits;

	if ((prot & PROT_AMPR_READ) != 0) {
		normalized |= PROT_CPU_READ;
	}
	if ((prot & PROT_AMPR_WRITE) != 0) {
		normalized |= PROT_CPU_READ | PROT_CPU_WRITE;
	}
	if ((prot & PROT_ACP_READ) != 0) {
		normalized |= PROT_CPU_READ;
	}
	if ((prot & PROT_ACP_WRITE) != 0) {
		normalized |= PROT_CPU_READ | PROT_CPU_WRITE;
	}

	return normalized;
}

static std::atomic<uint64_t> g_amm_prot_cpu {0}, g_amm_prot_nocpu {0}, g_amm_prot_bytes_nocpu {0}, g_amm_prot_unmaps {0};
// For [amm-prot]: commands by kind, and how many follow the previous one of the same kind back to back (its VA right
// after the previous one's end, same type and protection; a MapDirect also with its direct memory right after): what
// merging neighbouring maps and unmaps into one host call would save. (Measured on the one AMM worker, across
// submissions: an upper bound.)
static std::atomic<uint64_t> g_amm_kind_n[6] {}, g_amm_kind_adjacent[6] {};
static void CountAmmAdjacency(const CommandBufferState::AmmMapCommand& c) {
	static thread_local CommandBufferState::AmmMapCommand prev {};
	static thread_local bool                              have = false;
	const auto                                            k    = static_cast<size_t>(c.kind);
	if (k < 6) {
		g_amm_kind_n[k].fetch_add(1, std::memory_order_relaxed);
		if (have && prev.kind == c.kind && prev.va + prev.size == c.va && prev.type == c.type && prev.prot == c.prot &&
		    (c.kind != AmmCommandKind::MapDirect || prev.dmem_offset + prev.size == c.dmem_offset)) {
			g_amm_kind_adjacent[k].fetch_add(1, std::memory_order_relaxed);
		}
	}
	prev = c;
	have = true;
}
static int ExecuteAmmMapCommand(const CommandBufferState::AmmMapCommand& command) {
	CountAmmAdjacency(command);
	if (command.kind == AmmCommandKind::Unmap || command.kind == AmmCommandKind::UnmapToPrt) {
		g_amm_prot_unmaps.fetch_add(1, std::memory_order_relaxed);
	} else if ((command.prot & (PROT_CPU_READ | PROT_CPU_WRITE | PROT_CPU_EXEC)) != 0) {
		g_amm_prot_cpu.fetch_add(1, std::memory_order_relaxed);
	} else {
		g_amm_prot_nocpu.fetch_add(1, std::memory_order_relaxed);
		g_amm_prot_bytes_nocpu.fetch_add(command.size, std::memory_order_relaxed);
	}
	if (!ValidateAmmMapArgs(command.va, command.size)) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	switch (command.kind) {
		case AmmCommandKind::MapAuto:
			return LibKernel::Memory::MapAutomaticMemory(command.va, command.size, command.type,
			                                             NormalizeAmmProtection(command.prot));
		case AmmCommandKind::Unmap: return LibKernel::Memory::UnmapAmmMemory(command.va, command.size);
		case AmmCommandKind::MapPrt:
		case AmmCommandKind::UnmapToPrt:
			return LibKernel::Memory::ReserveAmmMemory(command.va, command.size);
		case AmmCommandKind::AllocatePrt:
			return LibKernel::Memory::CommitAmmMemory(command.va, command.size, command.type,
			                                          NormalizeAmmProtection(command.prot));
		case AmmCommandKind::RemapIntoPrt:
			return LibKernel::Memory::RemapIntoPrtMemory(command.va, command.old_va, command.size,
			                                             NormalizeAmmProtection(command.prot));
		case AmmCommandKind::MapDirect: break;
	}

	void* addr = reinterpret_cast<void*>(command.va);
	return LibKernel::Memory::KernelMapDirectMemory2(
	    &addr, command.size, command.type, NormalizeAmmProtection(command.prot), AMM_MAP_FIXED,
	    static_cast<int64_t>(command.dmem_offset), AMM_PAGE_SIZE);
}


// Field layouts independently recovered from libkernel's AMM record constructors.
// 0x2ef40: reserve/map-as-PRT; 0x2f700: allocate PA; 0x2fa80: unmap to PRT.
static constexpr std::array<uint32_t,4> EncodePrtRecord(unsigned kind,uint64_t va,uint64_t size,
                                                       uint32_t type,uint32_t prot) {
    std::array<uint32_t,4> w{};
    w[1]=uint32_t(va>>14);
    const uint32_t hi=uint32_t(va>>46)&3;
    if(kind==0) {
        w[0]=0x8221;
        w[2]=(uint32_t(size>>12)&0x1ffffffc)|hi;
    } else if(kind==1) {
        const uint32_t access=prot|((prot>>1)&0x141);
        w[0]=0x326|((type&31)<<27)|((access&0x7fff)<<12);
        w[2]=0x40000000|((uint32_t(size>>12)&0x1ffffffc)|hi);
        w[3]=0x3fb;
    } else if(kind==2) {
        w[0]=0x228;
        w[2]=(uint32_t(size>>9)&0xffffffe0)|hi;
    }
    return w;
}

static bool AppendCommandRecord(uint64_t command_buffer, CommandBufferState::CommandData command,
                                uint64_t record_size) {
	std::scoped_lock      lock(g_command_buffer_mutex);
	CommandBufferIterator it;
	if (!GetOrCreateCommandBufferStateLocked(command_buffer, &it)) {
		return false;
	}

	auto& state = it->second;
	bool  in_guest = true;
	if (!EnsureCommandBufferRecordSpace(command_buffer, &state, record_size, &in_guest)) {
		return false;
	}

	auto* record_addr = CommandBufferRecordAddress(&state, in_guest, record_size);
	if (record_addr == nullptr) {
		return false;
	}
	std::memset(record_addr, 0, static_cast<size_t>(record_size));
    if(const auto* m=std::get_if<CommandBufferState::AmmMapCommand>(&command)) {
        unsigned kind=3;
        if(m->kind==AmmCommandKind::MapPrt) kind=0;
        if(m->kind==AmmCommandKind::AllocatePrt) kind=1;
        if(m->kind==AmmCommandKind::UnmapToPrt) kind=2;
        if(kind<3) {
            if(record_size!=(kind==1?16u:12u)) return false;
            const auto w=EncodePrtRecord(kind,m->va,m->size,m->type,m->prot);
            std::memcpy(record_addr,w.data(),static_cast<size_t>(record_size));
        }
        if(m->kind==AmmCommandKind::RemapIntoPrt &&
           (record_size!=AMM_REMAP_INTO_PRT_RECORD_SIZE ||
            LibKernel::Memory::KernelWriteRemapIntoPrtCommand(static_cast<uint32_t*>(record_addr),m->va,m->old_va,
                                                              m->size,m->prot,0x3f3,nullptr)!=OK)) {
            return false;
        }
    }
	state.commands.push_back({state.write_offset, std::move(command)});
	return CommitCommandBufferRecord(command_buffer, &state, record_size);
}

static int ReadHostFileToGuest(uint32_t file_id, const std::filesystem::path& host_path, uint64_t file_offset,
                               uint64_t destination, uint64_t size, uint64_t* bytes_read);

// (superkeka ecdcf1e4) KYTY_AMM_STATS=1: every 10 s, the AMM map commands run by kind: how many, how many of 64 KiB or less,
// how much memory and the CPU time (his per-host-call split needs the host-call timers, not on this branch).
static int ExecuteAmmMapCommandStats(const CommandBufferState::AmmMapCommand& command) {
	static const bool stats = [] {
		const char* v = std::getenv("KYTY_AMM_STATS");
		return v != nullptr && v[0] == '1';
	}();
	if (!stats) {
		return ExecuteAmmMapCommand(command);
	}
	// Map commands run on any engine worker that takes them (the AMM engine's one worker, or an APR worker for a map
	// record in a buffer submitted to APR), so two threads may count at once: the counters are relaxed atomics, and one
	// caller per window wins the report by moving since_ns forward. A command counted while the report takes the
	// counters lands in this window or the next (its fields may straddle the two), never lost or counted twice.
	struct Kind {
		std::atomic<uint64_t> n {0}, bytes {0}, small {0}, ns {0};
	};
	static Kind                 kinds[8];
	static std::atomic<int64_t> since_ns {0};
	static const char* const    names[8] = {"map", "map-direct", "unmap", "map-prt", "allocate-prt", "unmap-to-prt", "?", "?"};
	const auto                  t0       = std::chrono::steady_clock::now();
	const int                   r        = ExecuteAmmMapCommand(command);
	const auto                  t1       = std::chrono::steady_clock::now();
	Kind&                       k        = kinds[static_cast<uint32_t>(command.kind) & 7u];
	k.n.fetch_add(1, std::memory_order_relaxed);
	k.bytes.fetch_add(command.size, std::memory_order_relaxed);
	k.small.fetch_add(command.size <= 0x10000 ? 1 : 0, std::memory_order_relaxed);
	k.ns.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count()),
	               std::memory_order_relaxed);
	const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(t1.time_since_epoch()).count();
	int64_t       since = since_ns.load(std::memory_order_relaxed);
	if (since == 0) {
		since_ns.compare_exchange_strong(since, now, std::memory_order_relaxed);
	} else if (now - since >= 10'000'000'000ll && since_ns.compare_exchange_strong(since, now, std::memory_order_relaxed)) {
		const double span = static_cast<double>(now - since) * 1e-9;
		std::string  line;
		for (uint32_t i = 0; i < 8; i++) {
			const uint64_t n = kinds[i].n.exchange(0, std::memory_order_relaxed);
			const uint64_t bytes = kinds[i].bytes.exchange(0, std::memory_order_relaxed);
			const uint64_t small = kinds[i].small.exchange(0, std::memory_order_relaxed);
			const double   s     = static_cast<double>(kinds[i].ns.exchange(0, std::memory_order_relaxed)) * 1e-9;
			if (n == 0) {
				continue;
			}
			char buf[200];
			std::snprintf(buf, sizeof(buf), " %s %.0f/s (%.0f%% <=64K) %.1f MiB/s %.2f ms/s (%.1f us each) |", names[i],
			              static_cast<double>(n) / span, 100.0 * static_cast<double>(small) / static_cast<double>(n),
			              static_cast<double>(bytes) / span / 1048576.0, s * 1e3 / span, s * 1e6 / static_cast<double>(n));
			line += buf;
		}
		std::fprintf(stderr, "amm stats:%s\n", line.c_str());
	}
	return r;
}

static int ExecuteCommand(const CommandBufferState::Command& entry) {
	// Reads: CommandEngine issues them in pieces.
	if (const auto* payload =
	               std::get_if<CommandBufferState::KernelEventCommand>(&entry.data)) {
		const auto& command = *payload;
		const auto  eq      = static_cast<LibKernel::EventQueue::KernelEqueue>(command.eq);
		auto        result  = LibKernel::EventQueue::KernelTriggerEvent(
		    eq, static_cast<uintptr_t>(command.id), LibKernel::EventQueue::KERNEL_EVFILT_AMPR,
		    reinterpret_cast<void*>(command.data));
		if (result != OK) {
			LOGF("\tAPR submit event failed: eq=0x%016" PRIx64 ", id=%" PRId32
			     ", result=0x%08" PRIx32 "\n",
			     command.eq, command.id, static_cast<uint32_t>(result));
			return result;
		}
	} else if (const auto* payload =
	               std::get_if<CommandBufferState::WriteAddressCommand>(&entry.data)) {
		const auto& command = *payload;
		uint64_t value=command.value;
        if(command.source!=CommandBufferState::WriteAddressCommand::Source::Immediate) {
            const auto index=static_cast<uint8_t>(command.value);
            value=g_counters[index].load(std::memory_order_acquire);
            if(command.source==CommandBufferState::WriteAddressCommand::Source::CounterPair)
                value|=uint64_t(g_counters[index+1u].load(std::memory_order_acquire))<<32u;
        }
        if(!AprShared::IsValidGuestRange(command.address,8,true)) return LibKernel::KERNEL_ERROR_EFAULT;
		std::atomic_ref(*reinterpret_cast<uint64_t*>(command.address))
		    .store(value, std::memory_order_release);
	} else if (const auto* command =
	               std::get_if<CommandBufferState::WriteCounterCommand>(&entry.data)) {
		g_counters[command->index].store(command->value, std::memory_order_release);
	} else if (const auto* payload = std::get_if<CommandBufferState::AmmMapCommand>(&entry.data)) {
		const auto& command = *payload;
		const int   result  = ExecuteAmmMapCommandStats(command);

		if (result != OK) {
			LOGF("\tAMM submit command failed: kind=%u va=0x%016" PRIx64 " dmem=0x%016" PRIx64
			     " size=0x%016" PRIx64 " type=%" PRId32 " prot=0x%08" PRIx32 " result=0x%08" PRIx32
			     "\n",
			     static_cast<uint32_t>(command.kind), command.va, command.dmem_offset, command.size,
			     command.type, static_cast<uint32_t>(command.prot), static_cast<uint32_t>(result));
			return result;
		}
	}
	return OK;
}

// Sectors read by the whole disks (nvmeXnY, sdX, vdX) since boot, from /proc/diskstats.
static uint64_t DiskReadBytes() {
	FILE* f = std::fopen("/proc/diskstats", "r");
	if (f == nullptr) {
		return 0;
	}
	char               line[256];
	unsigned long long total = 0;
	while (std::fgets(line, sizeof(line), f) != nullptr) {
		unsigned           major = 0, minor = 0;
		char               name[64] {};
		unsigned long long reads = 0, merged = 0, sectors = 0;
		if (std::sscanf(line, "%u %u %63s %llu %llu %llu", &major, &minor, name, &reads, &merged, &sectors) != 6) {
			continue;
		}
		const std::string n = name;
		const bool nvme = n.rfind("nvme", 0) == 0 && n.find('p') == std::string::npos;
		const bool sd   = (n.rfind("sd", 0) == 0 || n.rfind("vd", 0) == 0) && n.size() == 3;
		if (nvme || sd) {
			total += sectors * 512ull;
		}
	}
	std::fclose(f);
	return total;
}

// KYTY_APR_VIA_ALIAS (PreadToGuest): buffered reads only; a direct read (KYTY_APR_DIRECT) goes to the guest's own mapping.
static std::atomic<uint64_t> g_alias_reads {0}, g_alias_bytes {0}, g_alias_no_view {0}, g_alias_efault {0};
static const Common::Live::Int g_apr_via_alias("KYTY_APR_VIA_ALIAS", 0);
// KYTY_APR_DIRECT (AprHostFd)
static const Common::Live::Int g_apr_direct("KYTY_APR_DIRECT", 0);
[[gnu::format(printf, 1, 2)]] static void StreamLog(const char* format, ...);

// "[streaming-io]" every 5 s (KYTY_LOG_STREAMING_TIMING=1): what the disk delivered, what the archive reader produced,
// and where a read's time went (the reader: pread + decompress; the copy into guest memory, with its page faults).
static void ReportStreamingIo(double now) {
	static std::mutex m;
	static double     last_t = 0;
	static uint64_t   last_disk = 0, last_io[4] {};
	std::scoped_lock  lock(m);
	if (last_t != 0 && now - last_t < 5.0) {
		return;
	}
	uint64_t io[4];
	Common::ArchiveIoStats(io);
	const uint64_t disk = DiskReadBytes();
	if (last_t != 0) {
		const double   secs  = now - last_t;
		const uint64_t calls = io[2] - last_io[2];
		const double   rd_ms = static_cast<double>(io[0] - last_io[0]) / 1e6;
		const double   cp_ms = static_cast<double>(io[1] - last_io[1]) / 1e6;
		StreamLog(
		             "[streaming-io] %llu ms window=%.2fs disk=%.0fMB/s archive_out=%.0fMB/s calls=%llu read_avg=%.3fms copy_avg=%.3fms "
		             "copy_share=%.0f%% reader_busy=%.2f threads\n",
		             static_cast<unsigned long long>(Loader::Timer::GetTimeMs()), secs, static_cast<double>(disk - last_disk) / secs / 1e6,
		             static_cast<double>(io[3] - last_io[3]) / secs / 1e6, static_cast<unsigned long long>(calls),
		             calls != 0 ? rd_ms / static_cast<double>(calls) : 0.0, calls != 0 ? cp_ms / static_cast<double>(calls) : 0.0,
		             rd_ms + cp_ms > 0 ? 100.0 * cp_ms / (rd_ms + cp_ms) : 0.0, (rd_ms + cp_ms) / 1e3 / secs);
	}
	last_t    = now;
	last_disk = disk;
	std::memcpy(last_io, io, sizeof(io));
}

// Superkeka c78e0e8d (ported onto the lookahead engine).
// The AMM and APR queues as one consumer in submit order: a submit takes a number from one sequence for both.
// - A read of an APR stream is not issued while a mapper submit numbered below the stream still has a record to run
//   that changes the mapping or protection of the read's destination: the read lands where the map submitted first put
//   it.
// - A mapper record that changes a range does not run while an APR stream numbered below the mapper submit has a read
//   into an overlapping range not done (pending from its submit): a later map never pulls the memory from under an
//   earlier read.
// Only overlapping ranges wait. KYTY_AMM_APR_ORDER=0 turns both off.
static bool QueueOrderOn() {
	static const bool on = [] {
		const char* v = std::getenv("KYTY_AMM_APR_ORDER");
		return v == nullptr || v[0] != '0';
	}();
	return on;
}

class QueueOrder {
public:
	// Takes the submit's number and publishes its ranges: the map records of a mapper submit, the reads of a stream.
	uint64_t Register(bool mapper, const std::vector<CommandBufferState::Command>& commands) {
		Entry e;
		if (QueueOrderOn()) {
			for (size_t i = 0; i < commands.size(); i++) {
				uint64_t start = 0;
				uint64_t size  = 0;
				if (const auto* m = std::get_if<CommandBufferState::AmmMapCommand>(&commands[i].data); mapper && m != nullptr) {
					start = m->va;
					size  = m->size;
				} else if (const auto* r = std::get_if<CommandBufferState::ReadFileCommand>(&commands[i].data); !mapper && r != nullptr) {
					start = r->destination;
					size  = r->size;
				}
				if (size == 0) {
					continue;
				}
				const uint64_t end = start + size < start ? UINT64_MAX : start + size;
				e.ranges.push_back({i, start, end, false});
				e.lo = std::min(e.lo, start);
				e.hi = std::max(e.hi, end);
			}
		}
		std::scoped_lock lock(m_mutex);
		const uint64_t   seq = ++m_seq;
		if (!e.ranges.empty()) {
			(mapper ? m_mappers : m_streams).emplace(seq, std::move(e));
		}
		return seq;
	}

	// The mapper submit `seq` has run its commands before `cursor`.
	void MapperRan(uint64_t seq, size_t cursor) {
		std::scoped_lock lock(m_mutex);
		if (auto it = m_mappers.find(seq); it != m_mappers.end()) {
			auto& e = it->second;
			while (e.next < e.ranges.size() && e.ranges[e.next].index < cursor) {
				e.next++;
			}
			if (e.next == e.ranges.size()) {
				m_mappers.erase(it);
			}
		}
	}

	// The read at command `index` of the stream `seq` is done.
	void ReadDone(uint64_t seq, size_t index) {
		std::scoped_lock lock(m_mutex);
		if (auto it = m_streams.find(seq); it != m_streams.end()) {
			auto& e = it->second;
			for (auto& r: e.ranges) {
				if (r.index == index && !r.done) {
					r.done = true;
					e.next++; // here: the count of reads done
					break;
				}
			}
			if (e.next == e.ranges.size()) {
				m_streams.erase(it);
			}
		}
	}

	// A submit that ended, also by a failed command, holds nothing.
	void Done(bool mapper, uint64_t seq) {
		std::scoped_lock lock(m_mutex);
		(mapper ? m_mappers : m_streams).erase(seq);
	}

	// The mapper submit numbered below `before` with a record left to run that changes [start, end), 0 for none.
	uint64_t MapperHolds(uint64_t before, uint64_t start, uint64_t end) {
		std::scoped_lock lock(m_mutex);
		for (auto it = m_mappers.begin(); it != m_mappers.end() && it->first < before; ++it) {
			const auto& e = it->second;
			if (e.hi <= start || e.lo >= end) {
				continue;
			}
			for (size_t i = e.next; i < e.ranges.size(); i++) {
				if (e.ranges[i].start < end && start < e.ranges[i].end) {
					return it->first;
				}
			}
		}
		return 0;
	}

	// The APR stream numbered below `before` with a read into [start, end) not done, 0 for none.
	uint64_t ReadHolds(uint64_t before, uint64_t start, uint64_t end) {
		std::scoped_lock lock(m_mutex);
		for (auto it = m_streams.begin(); it != m_streams.end() && it->first < before; ++it) {
			const auto& e = it->second;
			if (e.hi <= start || e.lo >= end) {
				continue;
			}
			for (const auto& r: e.ranges) {
				if (!r.done && r.start < end && start < r.end) {
					return it->first;
				}
			}
		}
		return 0;
	}

private:
	struct Range {
		size_t   index;
		uint64_t start;
		uint64_t end;
		bool     done;
	};
	struct Entry {
		std::vector<Range> ranges;
		size_t             next = 0; // a mapper: the first record not run; a stream: the count of reads done
		uint64_t           lo   = UINT64_MAX;
		uint64_t           hi   = 0;
	};
	std::mutex                m_mutex;
	uint64_t                  m_seq = 0;
	std::map<uint64_t, Entry> m_mappers;
	std::map<uint64_t, Entry> m_streams;
};

static QueueOrder g_queue_order;

struct Submission {
    // Diagnostic only: times are owned by CommandEngine's existing mutex.
    double diag_head = 0, diag_since = 0;
    std::array<double, 4> diag_time {};
    unsigned diag_stage = 0;
    uint64_t diag_wait_source = 0, diag_wait_value = 0;
    unsigned diag_wait_cmp = 0;
    bool diag_wait_counter = false;
	std::vector<CommandBufferState::Command> commands;
	size_t                                   cursor    = 0; // the next command not yet issued (a read) or run
	void*                                    result    = nullptr;
	uint32_t                                 id        = 0;
	double                                   submitted = 0;
	uint32_t                                 priority  = 0;

	// Reads issued ahead of the cursor's position and not yet done, by command index.
	struct ReadState {
		const AprShared::HostFile* host_file   = nullptr;
		uint32_t                   pieces_left = 0;
		int                        result      = OK;
		uint64_t                   bytes_read  = 0;
	};
	std::vector<ReadState> reads;         // sized to commands on the first read
	std::vector<size_t>    in_flight;     // indices of the reads not done
	uint64_t               pending_bytes = 0;
	size_t                 error_index   = std::numeric_limits<size_t>::max(); // the first command that failed
	int                    error         = 0;
	bool                   busy          = false; // a worker runs the command at the cursor
	// KYTY_APR_LOOKAHEAD: the next command not yet looked at for issuing (>= cursor; the cursor is then the next command
	// not yet done), and the address writes passed on the way (indices; the ones at or after the cursor have not run).
	size_t              issue = 0;
	std::vector<size_t> writes;
	size_t              passed = std::numeric_limits<size_t>::max(); // the last command issuing went past (not a read)
	uint64_t            seq    = 0;     // the submit order across the AMM and APR queues (QueueOrder)
	double              held   = 0;     // when the order between the queues first held a command of it
	bool                warned = false;
	// KYTY_AMM_WAIT_AT_EVENTS: at its end, the maps made by then are in the GPU's page tables (`landed`); a worker waits
	// for them without the engine lock (`landing`, with `busy`).
	bool landed  = false;
	bool landing = false;
};

// KYTY_AMM_WAIT_AT_EVENTS=1 (off by default; superkeka's 6068915c8, github.com/superkeka/KytyPS5-Native): the
// page-table updates of the title's AMM maps land some 100 us after the map call. Where nothing waits for them
// (KYTY_NATIVE_GPU_VA_DEFER, on: only KFD submissions wait, and a CS job only for the updates issued before it), GPU
// work submitted before a map can see its range only once they land, and nothing tells the title when that is. With
// this switch what may follow a map waits for the maps made by then: a read before its bytes go into the pages, and
// whatever the title can see (an address written, a kernel event, the end of a submission), so GPU work waiting on
// such a label or event runs on the new page tables, as on the PS5. The maps themselves wait as before (VA_DEFER,
// KYTY_AMM_VA_BATCH, carves, the KFD flush on map). Read once, logged once when on.
static bool AmmWaitAtEvents() {
#if KYTY_PLATFORM == KYTY_PLATFORM_LINUX && KYTY_GEM_BACKING_SUPPORTED
	static const bool on = [] {
		const char* v = std::getenv("KYTY_AMM_WAIT_AT_EVENTS");
		const bool  r = v != nullptr && v[0] == '1';
		if (r) {
			std::fprintf(stderr, "AMPR: KYTY_AMM_WAIT_AT_EVENTS=1: address writes, kernel events, reads and the end of a "
			                     "submission wait for the page-table updates of the AMM maps before them\n");
		}
		return r;
	}();
	return on;
#else
	return false;
#endif
}

// KYTY_AMM_WAIT_AT_EVENTS: the GemBacking timeline point after the latest map an engine ran (0: none, or the switch off).
static std::atomic<uint64_t> g_maps_made {0};

// After a map command ran: the point its page-table updates (and every one before them) reach.
static void NoteMapsMade() {
#if KYTY_PLATFORM == KYTY_PLATFORM_LINUX && KYTY_GEM_BACKING_SUPPORTED
	if (!AmmWaitAtEvents()) {
		return;
	}
	if (const auto* gem = LibKernel::Memory::GetGemBacking(); gem != nullptr) {
		const uint64_t point = gem->VaIssuedPoint();
		for (uint64_t cur = g_maps_made.load(std::memory_order_relaxed);
		     cur < point && !g_maps_made.compare_exchange_weak(cur, point, std::memory_order_release, std::memory_order_relaxed);) {
		}
	}
#endif
}

static bool MapsLanded(uint64_t maps) {
#if KYTY_PLATFORM == KYTY_PLATFORM_LINUX && KYTY_GEM_BACKING_SUPPORTED
	const auto* gem = maps != 0 ? LibKernel::Memory::GetGemBacking() : nullptr;
	return gem == nullptr || gem->VaLanded(maps);
#else
	(void)maps;
	return true;
#endif
}

// Without the engine lock: the updates up to `maps` are in the page tables (or 50 ms passed).
static void WaitMapsLanded(uint64_t maps) {
#if KYTY_PLATFORM == KYTY_PLATFORM_LINUX && KYTY_GEM_BACKING_SUPPORTED
	if (const auto* gem = maps != 0 ? LibKernel::Memory::GetGemBacking() : nullptr; gem != nullptr) {
		(void)gem->WaitVaLanded(maps);
	}
#else
	(void)maps;
#endif
}

// KYTY_AMM_WAIT_AT_EVENTS: whether the end of `s` must first wait for the maps made so far.
static bool EndWaitsForMaps(const Submission& s) {
	return AmmWaitAtEvents() && !s.landed && !MapsLanded(g_maps_made.load(std::memory_order_acquire));
}

// KYTY_APR_LOOKAHEAD (the APR engine; unset: 2, for every title): 0, a submission issues its reads up to its next command
// that is not a read, and the next submission starts once it has completed. 1: reads are also issued past write*OnCompletion commands
// (counter, address, kernel event). They still run in order at the cursor, once every read before them is done: the SDK
// says they wait for the preceding commands of their buffer, and nothing says later commands wait for them. 2: also,
// the next submissions of the priority issue their reads while the one before finishes, when no wait or map is left
// before them. 3: also past a wait whose condition holds when issuing gets to it: the SDK has a wait suspend the later
// commands until its condition passes, not wait for the commands before it, so the PS5 tests it when it gets there with
// earlier reads still in flight (the cursor then counts it as done). Never past a wait whose condition does not hold
// yet, or a map (later reads must not write the range before the map completes), never onto bytes an earlier read
// still writes or an earlier address write has not written yet.
static int AprLookahead() {
	static const int mode = [] {
		const char* v = std::getenv("KYTY_APR_LOOKAHEAD");
		if (v == nullptr || v[0] == '\0') {
			return 2; // 2 cut slow-storage startup stalls (USB, SAROS) and was neutral elsewhere (etisare, 12-16)
		}
		return v[0] >= '0' && v[0] <= '3' ? v[0] - '0' : 0;
	}();
	return mode;
}

// KYTY_LOG_AMM=1: every command as the engine runs it, with the CLOCK_MONOTONIC time.
static bool LogAmm() {
	static const bool on = [] {
		const char* v = std::getenv("KYTY_LOG_AMM");
		return v != nullptr && v[0] == '1';
	}();
	return on;
}

#if KYTY_PLATFORM == KYTY_PLATFORM_LINUX && KYTY_GEM_BACKING_SUPPORTED
// KYTY_AMM_WINMAP with windows open (GemBacking::EnableWindows).
static bool AmmWinMapActive() {
	const auto* gem = LibKernel::Memory::GetGemBacking();
	return gem != nullptr && gem->WinActive();
}
#endif

// Live (common/liveFlags.h): the statistics can be switched on and off while a game runs; their lines also go to
// logs/live.log, so a measurement needs no KYTYPS5_LOG.
static bool LogStreamingTiming() {
	static const Common::Live::Int on("KYTY_LOG_STREAMING_TIMING", 0);
	return on.Get() == 1;
}

// A statistics line: stderr (the game's log) and live.log.
[[gnu::format(printf, 1, 2)]] static void StreamLog(const char* format, ...) {
	char    line[1024];
	va_list args;
	va_start(args, format);
	std::vsnprintf(line, sizeof(line), format, args);
	va_end(args);
	std::fputs(line, stderr);
	if (const size_t n = std::strlen(line); n != 0 && line[n - 1] == '\n') {
		line[n - 1] = '\0';
	}
	Common::Live::Stat(line);
}

static double NowSeconds() {
	return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

static bool IsWaitSatisfied(const CommandBufferState::WaitCommand& wait) {
	const uint64_t value = wait.is_counter
	                           ? g_counters[wait.source].load(std::memory_order_acquire)
	                           : std::atomic_ref(*reinterpret_cast<uint64_t*>(wait.source))
	                                 .load(std::memory_order_acquire);
	// Superkeka aaf8860f: the compare modes of WaitOnCounter and WaitOnAddress, on 64-bit values (a counter reads as its
	// 32 bits), as the A53 does.
	switch (wait.compare) {
		case 0: return value == wait.value;
		case 1: return value > wait.value;
		case 2: return value < wait.value;
		case 3: return value != wait.value;
		case 4: return ((value - wait.value) >> 63u) == 0;
		case 5: return static_cast<int64_t>(value) > static_cast<int64_t>(wait.value);
		case 6: return static_cast<int64_t>(value) < static_cast<int64_t>(wait.value);
		default: return false;
	}
}

// The engine of a queue kind (APR, AMM): a ring of submissions per priority, each with its own cursor, so a wait or a
// barrier in one priority holds up no other. Submissions of one priority run in order: the next starts once the one
// before has completed.
//
// Within a submission the cursor issues file reads without waiting for them, up to kMaxPendingReads reads or
// kMaxPendingBytes bytes not done, as the I/O hardware keeps many in flight. A read whose destination overlaps a read
// of the submission not yet done waits for it, so the later bytes land last. A command that is not a read, and the end
// of the submission, wait for every read before them. The first command that fails ends the submission with its offset
// (reads already issued finish first).
//
// Reads go to the workers in pieces of about 256 KiB (aprPieces.h). A free worker takes a command that is not a read
// when one is ready, otherwise the next piece of the most urgent priority with pieces queued (the lower number), in
// order within a priority: an urgent read waits for one piece, not for the gigabytes of a less urgent stream.
class CommandEngine {
public:
	static constexpr size_t   kMaxPendingReads = 64;
	static constexpr uint64_t kMaxPendingBytes = 64ull * 1024 * 1024;

	const Submission* m_va_batch_sub = nullptr; // (bc250) the submission whose VA batch is open on this worker
#if KYTY_PLATFORM == KYTY_PLATFORM_LINUX && KYTY_GEM_BACKING_SUPPORTED
	// (#61, KYTY_AMM_VA_BATCH) A submission's consecutive map commands wait once for their page-table updates, at the
	// end of the run (at most kMaxAmmDefer of them), instead of once each: opened and closed like the VA batch above.
	static constexpr uint32_t                                         kMaxAmmDefer = 64;
	std::optional<Libs::Graphics::NativeGpu::GemBacking::DeferVaSync> m_va_defer;
	const Submission*                                                 m_va_defer_sub = nullptr;
	uint32_t                                                          m_va_defer_n   = 0;
#endif
	CommandEngine(Engine engine, size_t priorities, uint32_t workers):
	    m_engine(engine), m_crew(workers), m_queues(priorities), m_pieces(priorities), m_timing(priorities) {
		for (uint32_t i = 0; i < workers; i++) {
			m_workers.emplace_back([this, i](std::stop_token stop) { Run(stop, i); });
		}
		s_engines[Slot(engine)].store(this, std::memory_order_seq_cst); // the other engine's PokeOther may reach it now
	}

	~CommandEngine() {
		// First, while everything is alive: the other engine's workers (still running, the engines are function statics
		// destroyed one after the other at exit) stop reaching this one, and a PokeOther that already holds the pointer
		// finishes. seq_cst on both sides (PokeOther counts itself, then loads the pointer; this clears it, then reads
		// the count): either this sees the poke counted and waits, or the poke sees nullptr. The count is 0 unless
		// KYTY_AMPR_CROSS_WAKE=1, and a poke is a few atomics and notifies, so the wait is short.
		s_engines[Slot(m_engine)].store(nullptr, std::memory_order_seq_cst);
		while (s_pokes[Slot(m_engine)].load(std::memory_order_seq_cst) != 0) {
			std::this_thread::yield();
		}
		std::unique_lock lock(m_mutex);
		for (auto& w: m_workers) {
			w.request_stop();
		}
		auto bell = m_crew.Stop();
		lock.unlock();
		bell.Ring();
	}

	// What a command waits for (Apr::Crew::Look::waiting).
	static constexpr uint32_t kValue   = 1; // in memory: written by commands, and by the title's threads and the GPU, which tell nobody
	static constexpr uint32_t kCounter = 2; // written by commands only
	static constexpr uint32_t kOrder   = 4; // maps and reads of the other engine that come before it
	static constexpr uint32_t WaitsFor(const CommandBufferState::WaitCommand& wait) { return wait.is_counter ? kCounter : kValue; }

	// KYTY_AMPR_CROSS_WAKE=1 (live; off by default, as erewego has it, until measured): what a map, a write or a
	// finished read piece may have ended the wait of wakes the other engine's worker that watches at once (superkeka
	// ecdcf1e4). Off: it sees it at its next look, 100 us later at most. Lock-free, so either engine may poke the other
	// under its own lock.
	static bool CrossWake() {
		static const Common::Live::Int cross_wake("KYTY_AMPR_CROSS_WAKE", 0);
		return cross_wake.Get() != 0;
	}
	void PokeOther(uint32_t kinds) const {
		if (!CrossWake()) {
			return;
		}
		const size_t slot = Slot(m_engine == Engine::Amm ? Engine::Apr : Engine::Amm);
		s_pokes[slot].fetch_add(1, std::memory_order_seq_cst); // before the load: see ~CommandEngine
		if (CommandEngine* other = s_engines[slot].load(std::memory_order_seq_cst); other != nullptr) {
			other->m_crew.Stir(kinds);
		}
		s_pokes[slot].fetch_sub(1, std::memory_order_release);
	}

	void Submit(uint32_t priority, Submission submission) {
		std::unique_lock lock(m_mutex);
		submission.priority = priority;
		if (m_engine == Engine::Apr && LogStreamingTiming()) {
			m_mix_subs++;
			bool after_read = false;
			for (const auto& c: submission.commands) {
				if (std::holds_alternative<CommandBufferState::ReadFileCommand>(c.data)) {
					m_mix_reads++;
					after_read = true;
				} else if (std::holds_alternative<CommandBufferState::WaitCommand>(c.data)) {
					m_mix_waits++;
					after_read = false;
				} else if (std::holds_alternative<CommandBufferState::AmmMapCommand>(c.data)) {
					m_mix_maps++;
					after_read = false;
				} else {
					m_mix_writes++;
					m_mix_write_after_read += after_read ? 1 : 0;
				}
			}
		}
		const uint32_t reads = m_queues[priority].empty() ? CanStart(submission) : 0;
		m_queues[priority].push_back(std::move(submission));
		m_crew.Changed(1u << priority);
		auto bell = m_crew.Call(WakeAll() ? Apr::Roster::kMax : std::max(reads, 1u));
		lock.unlock();
		bell.Ring();
	}

private:
	static constexpr size_t kNone = std::numeric_limits<size_t>::max();

	struct Piece {
		Submission* s;
		size_t      read; // command index
		uint64_t    offset;
		uint64_t    size;
		double      queued;
		uint64_t    maps = 0; // KYTY_AMM_WAIT_AT_EVENTS: g_maps_made as the read was issued
	};

	struct Timing {
		uint64_t count = 0;
		uint64_t over_8ms = 0;
		double   max_ms = 0;
		double   sum_ms = 0;

		void Add(double seconds) {
			const double ms = seconds * 1000.0;
			sum_ms += ms;
			count++;
			over_8ms += ms > 8.0;
			max_ms = std::max(max_ms, ms);
		}
	};

	struct PriorityTiming {
		Timing   queue;
		Timing   host_read;
		Timing   map;
		Timing   submission;
		uint64_t bytes = 0;
		uint64_t short_reads = 0;
		uint64_t errors = 0;
	};

	// Called under m_mutex. Aggregate over five seconds to avoid a log write per read piece.
	void ReportTiming(double now) {
		if (m_engine == Engine::Apr) {
			ReportStreamingIo(now);
		}
		if (m_timing_start == 0) {
			m_timing_start = now;
			return;
		}
		if (now - m_timing_start < 5.0) {
			return;
		}
		const auto game_ms = static_cast<unsigned long long>(Loader::Timer::GetTimeMs());
		if (m_engine == Engine::Amm) {
			StreamLog("[amm-order] %llu ms map records held by earlier APR reads=%llu\n", game_ms, (unsigned long long)m_order_held);
			m_order_held = 0;
			StreamLog("[amm-prot] %llu ms window=%.2fs maps with CPU access=%llu, GPU/AMPR only=%llu (%llu MiB), unmaps=%llu\n", game_ms,
			             now - m_timing_start, (unsigned long long)g_amm_prot_cpu.exchange(0), (unsigned long long)g_amm_prot_nocpu.exchange(0),
			             (unsigned long long)(g_amm_prot_bytes_nocpu.exchange(0) >> 20u), (unsigned long long)g_amm_prot_unmaps.exchange(0));
			{
				static const char* const kKinds[6] = {"map_auto", "map_direct", "unmap", "map_prt", "alloc_prt", "unmap_to_prt"};
				std::string             kinds;
				for (size_t k = 0; k < 6; k++) {
					const uint64_t n = g_amm_kind_n[k].exchange(0), adj = g_amm_kind_adjacent[k].exchange(0);
					if (n != 0) {
						char one[80];
						std::snprintf(one, sizeof(one), " %s=%llu(adjacent %llu)", kKinds[k], (unsigned long long)n, (unsigned long long)adj);
						kinds += one;
					}
				}
				StreamLog("[amm-kinds] %llu ms window=%.2fs%s\n", game_ms, now - m_timing_start, kinds.c_str());
			}
		}
		StreamLog("[apr-rests] %llu ms %s window=%.2fs no command waits=%llu, for memory=%llu, a counter=%llu, the other engine=%llu, several=%llu\n",
		          game_ms, m_engine == Engine::Apr ? "APR" : "AMM", now - m_timing_start, (unsigned long long)m_rests[0],
		          (unsigned long long)m_rests[kValue], (unsigned long long)m_rests[kCounter], (unsigned long long)m_rests[kOrder],
		          (unsigned long long)(m_rests[3] + m_rests[5] + m_rests[6] + m_rests[7]));
		m_rests = {};
		if (const uint64_t ar = g_alias_reads.exchange(0), ab = g_alias_bytes.exchange(0), anv = g_alias_no_view.exchange(0),
		                   aef = g_alias_efault.exchange(0);
		    ar + anv + aef != 0) {
			StreamLog("[apr-alias] %llu ms window=%.2fs via_alias=%d reads=%llu MiB=%llu no_view=%llu efault=%llu\n", game_ms,
			          now - m_timing_start, g_apr_via_alias.Get(), (unsigned long long)ar, (unsigned long long)(ab >> 20u),
			          (unsigned long long)anv, (unsigned long long)aef);
		}
		if (auto& dr = Common::DirectRead::Counters(); m_engine == Engine::Apr) {
			const uint64_t to_dst = dr.destination_bytes.exchange(0), bounced = dr.bounce_bytes.exchange(0),
			               unpinnable = dr.unpinnable.exchange(0), gated = dr.gated.exchange(0),
			               misaligned = dr.misaligned.exchange(0), fallbacks = dr.fallbacks.exchange(0);
			if (to_dst + bounced + unpinnable + gated + misaligned + fallbacks != 0) {
				StreamLog("[apr-direct] %llu ms window=%.2fs mode=%d to_destination_MiB=%llu bounced_MiB=%llu unpinnable=%llu "
				          "gated=%llu misaligned=%llu fallbacks=%llu\n",
				          game_ms, now - m_timing_start, g_apr_direct.Get(), (unsigned long long)(to_dst >> 20u),
				          (unsigned long long)(bounced >> 20u), (unsigned long long)unpinnable, (unsigned long long)gated,
				          (unsigned long long)misaligned, (unsigned long long)fallbacks);
			}
		}
		if (m_engine == Engine::Apr) {
			StreamLog(
			             "[apr-lookahead] %llu ms mode=%d window=%.2fs submissions=%llu reads=%llu completion_writes=%llu (after a read %llu) "
			             "waits=%llu maps=%llu reads_issued_past_writes=%llu reads_issued_for_later_submissions=%llu waits_passed_ahead=%llu\n",
			             game_ms, AprLookahead(), now - m_timing_start, static_cast<unsigned long long>(m_mix_subs),
			             static_cast<unsigned long long>(m_mix_reads), static_cast<unsigned long long>(m_mix_writes),
			             static_cast<unsigned long long>(m_mix_write_after_read), static_cast<unsigned long long>(m_mix_waits),
			             static_cast<unsigned long long>(m_mix_maps), static_cast<unsigned long long>(m_ahead_past),
			             static_cast<unsigned long long>(m_ahead_later), static_cast<unsigned long long>(m_ahead_waits));
			StreamLog("[amm-order] %llu ms APR reads held by earlier AMM map records=%llu\n", game_ms, (unsigned long long)m_order_held);
			m_order_held = 0;
			m_mix_subs = m_mix_reads = m_mix_writes = m_mix_write_after_read = m_mix_waits = m_mix_maps = m_ahead_past = m_ahead_later = m_ahead_waits = 0;
		}
		for (size_t p = 0; p < m_timing.size(); p++) {
			auto& timing = m_timing[p];
			if (timing.host_read.count + timing.map.count + timing.submission.count == 0) {
				continue;
			}
			StreamLog("[streaming] %.3f %llu ms %s priority=%zu window=%.2fs pieces=%" PRIu64
			                     " bytes=%" PRIu64 " short=%" PRIu64 " errors=%" PRIu64
			                     " queue_max=%.2fms queue_over_8ms=%" PRIu64 " host_max=%.2fms host_over_8ms=%" PRIu64
			                     " maps=%" PRIu64 " map_max=%.2fms map_sum=%.0fms map_over_8ms=%" PRIu64
			                     " submissions=%" PRIu64 " submission_max=%.2fms submission_over_8ms=%" PRIu64 "\n",
			             now, game_ms, m_engine == Engine::Apr ? "APR" : "AMM", p, now - m_timing_start,
			             timing.host_read.count, timing.bytes, timing.short_reads, timing.errors,
			             timing.queue.max_ms, timing.queue.over_8ms, timing.host_read.max_ms, timing.host_read.over_8ms,
			             timing.map.count, timing.map.max_ms, timing.map.sum_ms, timing.map.over_8ms,
			             timing.submission.count, timing.submission.max_ms, timing.submission.over_8ms);
			timing = {};
		}
		m_timing_start = now;
	}

	static bool IsRead(const Submission& s, size_t index) {
		return std::holds_alternative<CommandBufferState::ReadFileCommand>(s.commands[index].data);
	}
	// The command at the cursor of `s` is a map (not its end, or its end's wait for maps: KYTY_AMM_WAIT_AT_EVENTS).
	static bool AtMap(const Submission& s) {
		return !s.landing && s.cursor < s.commands.size() &&
		       std::holds_alternative<CommandBufferState::AmmMapCommand>(s.commands[s.cursor].data);
	}
	static const CommandBufferState::ReadFileCommand& Read(const Submission& s, size_t index) {
		return std::get<CommandBufferState::ReadFileCommand>(s.commands[index].data);
	}

    void DiagStage(Submission& s, unsigned stage) {
        if (!LogStreamingTiming()) return;
        const double now = NowSeconds();
        if (s.diag_head == 0) s.diag_head = now;
        if (s.diag_since != 0) s.diag_time[s.diag_stage] += now - s.diag_since;
        s.diag_since = now;
        s.diag_stage = stage;
    }

	bool Mapper() const { return m_engine == Engine::Amm; }

	void Complete(Submission& submission, int result, uint32_t error_offset) {
		g_queue_order.Done(Mapper(), submission.seq);
		if (LibKernel::Memory::AmmTraceOn()) [[unlikely]] {
			// KYTY_AMM_TRACE_FILE: the end of a command buffer that held map commands, after the lines of those commands.
			uint64_t maps = 0;
			for (const auto& c: submission.commands) {
				maps += std::holds_alternative<CommandBufferState::AmmMapCommand>(c.data) ? 1 : 0;
			}
			if (maps != 0) {
				LibKernel::Memory::AmmTraceBatchEnd(maps);
			}
		}
        if (LogStreamingTiming()) {
            DiagStage(submission, 0);
            const double now = NowSeconds();
            if (now - m_diag_window >= 5.0) { m_diag_window = now; m_diag_count = 0; }
            if (now - submission.submitted >= 0.1 && m_diag_count < 20) {
                ++m_diag_count;
                std::fprintf(stderr, "[ampr-deps] %llu ms %s prio=%u id=%u commands=%zu total=%.2fms head_queue=%.2fms ready=%.2fms wait=%.2fms read_drain=%.2fms busy=%.2fms last_wait=%s:0x%llx cmp=%u ref=0x%llx result=0x%x\n",
                    static_cast<unsigned long long>(Loader::Timer::GetTimeMs()), m_engine == Engine::Apr ? "APR" : "AMM",
                    submission.priority, submission.id, submission.commands.size(), (now-submission.submitted)*1000,
                    (submission.diag_head-submission.submitted)*1000, submission.diag_time[0]*1000,
                    submission.diag_time[1]*1000, submission.diag_time[2]*1000, submission.diag_time[3]*1000,
                    submission.diag_wait_counter ? "counter":"address", (unsigned long long)submission.diag_wait_source,
                    submission.diag_wait_cmp, (unsigned long long)submission.diag_wait_value, (unsigned)result);
            }
        }
		if (Common::DipRecorder::On() && submission.submitted != 0) [[unlikely]] {
			const uint64_t end = Common::DipRecorder::Now();
			const double   dur = std::max(0.0, NowSeconds() - submission.submitted);
			Common::DipRecorder::AddEnd(Common::DipRecorder::Kind::Submission, end - static_cast<uint64_t>(dur * 1e9), end, Mapper() ? 1 : 0,
			                            submission.commands.size(), submission.priority);
		}
		AprShared::WriteResult(submission.result, result, error_offset);
		AprShared::SetSubmissionComplete(submission.id);
		if (LogStreamingTiming()) {
			const double now = NowSeconds();
			if (submission.submitted != 0) { // submitted while the statistics were on
				m_timing[submission.priority].submission.Add(now - submission.submitted);
			}
			ReportTiming(now);
		}
		if (LogAmm()) {
			const double t = NowSeconds();
			std::fprintf(stderr, "amm %.6f %llu ms %p done %zu commands prio %u %.3f ms after submit\n", t,
			             static_cast<unsigned long long>(Loader::Timer::GetTimeMs()), static_cast<const void*>(this),
			             submission.commands.size(), submission.priority, (t - submission.submitted) * 1000.0);
		}
	}

	static void Fail(Submission& s, size_t index, int result) {
		if (index < s.error_index) {
			s.error_index = index;
			s.error       = result;
		}
	}

	// Under m_mutex: issues the reads at the cursor that may go, as pieces. False when the read at the cursor waits
	// (the pending limits, an overlap) or failed.
	bool IssueReads(Submission& s, std::deque<Piece>& pieces) {
		while (s.cursor < s.commands.size() && IsRead(s, s.cursor)) {
			const auto& r = Read(s, s.cursor);
			if (s.in_flight.size() >= kMaxPendingReads || (s.pending_bytes != 0 && s.pending_bytes + r.size > kMaxPendingBytes)) {
				return false;
			}
			if (r.size != 0 && QueueOrderOn() &&
			    Held(s, g_queue_order.MapperHolds(s.seq, r.destination, r.destination + r.size), r.destination, r.size)) {
				m_order_wait = true;
				return false;
			}
			for (size_t k: s.in_flight) {
				const auto& o = Read(s, k);
				if (r.size != 0 && o.size != 0 && r.destination < o.destination + o.size && o.destination < r.destination + r.size) {
					return false;
				}
			}
			if (s.reads.empty()) {
				s.reads.resize(s.commands.size());
			}
			auto& state = s.reads[s.cursor];
			int   bad   = OK;
			state.host_file = AprShared::TryGetHostFile(r.file_id);
			if (state.host_file == nullptr) {
				LOGF("\tAPR submit failed for unknown file id: 0x%08" PRIx32 "\n", r.file_id);
				bad = LibKernel::KERNEL_ERROR_ENOENT;
			} else if (r.size != 0 && !AprShared::IsValidGuestRange(r.destination, r.size, true)) {
				bad = LibKernel::KERNEL_ERROR_EFAULT;
			}
			if (bad != OK) {
				LogCommand(s.commands[s.cursor], bad, s.priority);
				Fail(s, s.cursor, bad);
				return false;
			}
			if (r.size == 0) {
				LogCommand(s.commands[s.cursor], OK, s.priority);
				s.cursor++;
				continue;
			}
			const double queued = !LogStreamingTiming() && !Common::DipRecorder::On() ? 0.0 : NowSeconds();
			for (uint64_t at = 0; at < r.size;) {
				const uint64_t next = Apr::PieceEnd(r.file_offset, r.size, at, state.host_file->block, state.host_file->phase);
				pieces.push_back({&s, s.cursor, at, next - at, queued, g_maps_made.load(std::memory_order_acquire)});
				state.pieces_left++;
				at = next;
			}
			s.in_flight.push_back(s.cursor);
			s.pending_bytes += r.size;
			s.cursor++;
		}
		return true;
	}

	// Under m_mutex: moves the priority's submissions on as far as they go without a worker; returns the submission
	// whose command at the cursor (not a read) is ready to run, or nullptr. Sets `waiting` when one waits on a value
	// (CPU and GPU fence writes do not notify the engine).
	Submission* Advance(std::deque<Submission>& q, std::deque<Piece>& pieces, uint32_t* waiting) {
		if (m_engine == Engine::Apr && AprLookahead() != 0) {
			return AdvanceAhead(q, pieces, waiting);
		}
		while (!q.empty()) {
			Submission& s = q.front();
            DiagStage(s, s.busy ? 3 : 0);
			if (s.busy) {
				return nullptr;
			}
			if (s.error_index == kNone) {
				IssueReads(s, pieces);
			}
			if (!s.in_flight.empty()) {
                DiagStage(s, 2);
				return nullptr; // a barrier, the end or a failure waits for the reads before it
			}
			if ((s.error_index != kNone || s.cursor == s.commands.size()) && EndWaitsForMaps(s)) {
				s.busy    = true;
				s.landing = true;
				return &s; // KYTY_AMM_WAIT_AT_EVENTS: Run waits for the maps without the lock
			}
			if (s.error_index != kNone) {
				Complete(s, s.error, static_cast<uint32_t>(s.commands[s.error_index].record_offset));
				q.pop_front();
				continue;
			}
			if (s.cursor == s.commands.size()) {
				Complete(s, OK, 0);
				q.pop_front();
				continue;
			}
			if (IsRead(s, s.cursor)) {
				return nullptr;
			}
			if (const auto* wait = std::get_if<CommandBufferState::WaitCommand>(&s.commands[s.cursor].data);
			    wait != nullptr && !IsWaitSatisfied(*wait)) {
                if (LogStreamingTiming()) {
                    s.diag_wait_source=wait->source; s.diag_wait_value=wait->value;
                    s.diag_wait_cmp=wait->compare; s.diag_wait_counter=wait->is_counter;
                }
                DiagStage(s,1);
				*waiting |= WaitsFor(*wait);
				return nullptr;
			}
			if (const auto* m = std::get_if<CommandBufferState::AmmMapCommand>(&s.commands[s.cursor].data);
			    Mapper() && m != nullptr && m->size != 0 && QueueOrderOn() &&
			    Held(s, g_queue_order.ReadHolds(s.seq, m->va, m->va + m->size), m->va, m->size)) {
				m_order_held++;
				*waiting |= kOrder;
				return nullptr;
			}
			s.busy = true;
            DiagStage(s,3);
			return &s;
		}
		return nullptr;
	}

	static constexpr size_t   kAheadReads       = 2 * kMaxPendingReads;  // in flight in one priority, all submissions
	static constexpr uint64_t kAheadBytes       = 2 * kMaxPendingBytes;
	static constexpr size_t   kAheadSubmissions = 8;                     // submissions issuing at once in one priority

	static bool InFlight(const Submission& s, size_t index) {
		return std::find(s.in_flight.begin(), s.in_flight.end(), index) != s.in_flight.end();
	}
	static bool IsCompletionWrite(const Submission& s, size_t index) {
		const auto& d = s.commands[index].data;
		return std::holds_alternative<CommandBufferState::WriteCounterCommand>(d) ||
		       std::holds_alternative<CommandBufferState::WriteAddressCommand>(d) ||
		       std::holds_alternative<CommandBufferState::KernelEventCommand>(d);
	}
	// A read in q[k] writing [dest, dest + size): true when an earlier read in q[0..k] still writes there or an earlier
	// address write there has not run (program order: the writes q[j] passed at or after its cursor).
	static bool Conflicts(const std::deque<Submission>& q, size_t k, uint64_t dest, uint64_t size) {
		if (size == 0) {
			return false;
		}
		for (size_t j = 0; j <= k; j++) {
			const Submission& o = q[j];
			for (size_t x: o.in_flight) {
				const auto& r = Read(o, x);
				if (r.size != 0 && dest < r.destination + r.size && r.destination < dest + size) {
					return true;
				}
			}
			for (size_t x: o.writes) {
				const auto& a = std::get<CommandBufferState::WriteAddressCommand>(o.commands[x].data);
				if (x >= o.cursor && dest < a.address + 8 && a.address < dest + size) {
					return true;
				}
			}
		}
		return false;
	}

	// Under m_mutex: issues the reads of q[k] from its issue pointer, past completion writes, up to a wait or a map, the
	// limits or a conflict. True when it got to the end of q[k] with nothing in the way (a later submission may go).
	bool IssueAhead(std::deque<Submission>& q, size_t k, std::deque<Piece>& pieces) {
		Submission& s = q[k];
		if (s.error_index != kNone) {
			return false;
		}
		s.issue = std::max(s.issue, s.cursor);
		while (s.issue < s.commands.size()) {
			const size_t i = s.issue;
			if (!IsRead(s, i)) {
				if (const auto* wait = std::get_if<CommandBufferState::WaitCommand>(&s.commands[i].data);
				    wait != nullptr && AprLookahead() >= 3) {
					if (!IsWaitSatisfied(*wait)) {
						return false; // what follows waits until its condition passes
					}
					m_ahead_waits++;
					s.passed = i;
					s.issue++; // passed as the PS5 would pass it here; the cursor counts it as done
					continue;
				}
				if (!IsCompletionWrite(s, i)) {
					return false; // a wait or a map: what follows waits for it to run
				}
				if (std::holds_alternative<CommandBufferState::WriteAddressCommand>(s.commands[i].data)) {
					s.writes.push_back(i);
				}
				s.passed = i;
				s.issue++;
				continue;
			}
			const auto& r = Read(s, i);
			size_t   reads = 0;
			uint64_t bytes = 0;
			for (size_t j = 0; j <= k; j++) {
				reads += q[j].in_flight.size();
				bytes += q[j].pending_bytes;
			}
			if (s.in_flight.size() >= kMaxPendingReads || (s.pending_bytes != 0 && s.pending_bytes + r.size > kMaxPendingBytes) ||
			    reads >= kAheadReads || (bytes != 0 && bytes + r.size > kAheadBytes) || Conflicts(q, k, r.destination, r.size)) {
				return false;
			}
			if (r.size != 0 && QueueOrderOn() &&
			    Held(s, g_queue_order.MapperHolds(s.seq, r.destination, r.destination + r.size), r.destination, r.size)) {
				m_order_wait = true; // the AMM engine does not notify this one: poll
				m_order_held++;
				return false;
			}
			if (s.reads.empty()) {
				s.reads.resize(s.commands.size());
			}
			auto& state = s.reads[i];
			int   bad   = OK;
			state.host_file = AprShared::TryGetHostFile(r.file_id);
			if (state.host_file == nullptr) {
				LOGF("\tAPR submit failed for unknown file id: 0x%08" PRIx32 "\n", r.file_id);
				bad = LibKernel::KERNEL_ERROR_ENOENT;
			} else if (r.size != 0 && !AprShared::IsValidGuestRange(r.destination, r.size, true)) {
				bad = LibKernel::KERNEL_ERROR_EFAULT;
			}
			if (bad != OK) {
				LogCommand(s.commands[i], bad, s.priority);
				Fail(s, i, bad);
				return false;
			}
			s.issue++;
			if (k > 0) {
				m_ahead_later++;
			} else if (s.passed != std::numeric_limits<size_t>::max() && s.passed >= s.cursor) {
				m_ahead_past++;
			}
			if (r.size == 0) {
				LogCommand(s.commands[i], OK, s.priority);
				continue;
			}
			const double queued = !LogStreamingTiming() && !Common::DipRecorder::On() ? 0.0 : NowSeconds();
			for (uint64_t at = 0; at < r.size;) {
				const uint64_t next = Apr::PieceEnd(r.file_offset, r.size, at, state.host_file->block, state.host_file->phase);
				pieces.push_back({&s, i, at, next - at, queued, g_maps_made.load(std::memory_order_acquire)});
				state.pieces_left++;
				at = next;
			}
			s.in_flight.push_back(i);
			s.pending_bytes += r.size;
		}
		return true;
	}

	// Under m_mutex, mode 2: the submissions after the head issue their reads, each once everything before it is issued
	// with no wait or map left (and no failure).
	void IssueLater(std::deque<Submission>& q, std::deque<Piece>& pieces) {
		if (AprLookahead() < 2) {
			return;
		}
		for (size_t k = 0; k + 1 < q.size() && k + 1 < kAheadSubmissions; k++) {
			const Submission& prev = q[k];
			if (prev.error_index != kNone || prev.issue < prev.commands.size()) {
				return;
			}
			if (!IssueAhead(q, k + 1, pieces)) {
				return;
			}
		}
	}

	// Under m_mutex: Advance with lookahead. The cursor is the next command not yet done; reads before it are done, the
	// command at it (not a read) runs once they are, in order, as before. Completion and results stay in order.
	Submission* AdvanceAhead(std::deque<Submission>& q, std::deque<Piece>& pieces, uint32_t* waiting) {
		// Periodically dispatch a wait normally so long wait-only buffers release the engine lock.
		constexpr size_t max_inline_waits = 32;
		size_t inline_waits = 0;
		while (!q.empty()) {
			Submission& s = q.front();
			DiagStage(s, s.busy ? 3 : 0);
			IssueAhead(q, 0, pieces);
			if (s.busy) {
				IssueLater(q, pieces);
				return nullptr;
			}
			while (s.cursor < s.issue && s.cursor < s.error_index && IsRead(s, s.cursor) && !InFlight(s, s.cursor)) {
				s.cursor++;
			}
			std::erase_if(s.writes, [&](size_t x) { return x < s.cursor; });
			if (s.error_index != kNone && s.cursor >= s.error_index) {
				if (!s.in_flight.empty()) {
					DiagStage(s, 2);
					return nullptr; // reads already issued finish first
				}
				if (EndWaitsForMaps(s)) {
					s.busy    = true;
					s.landing = true;
					return &s; // KYTY_AMM_WAIT_AT_EVENTS: Run waits for the maps without the lock
				}
				Complete(s, s.error, static_cast<uint32_t>(s.commands[s.error_index].record_offset));
				q.pop_front();
				continue;
			}
			if (s.cursor == s.commands.size()) {
				if (EndWaitsForMaps(s)) {
					s.busy    = true;
					s.landing = true;
					return &s;
				}
				Complete(s, OK, 0); // every read was done for the cursor to pass it
				q.pop_front();
				continue;
			}
			if (IsRead(s, s.cursor)) {
				DiagStage(s, 2); // in flight, or held by the limits or an overlap
				IssueLater(q, pieces);
				return nullptr;
			}
			if (const auto* wait = std::get_if<CommandBufferState::WaitCommand>(&s.commands[s.cursor].data)) {
				if (!(AprLookahead() >= 3 && s.cursor < s.issue) && !IsWaitSatisfied(*wait)) {
					if (LogStreamingTiming()) {
						s.diag_wait_source  = wait->source;
						s.diag_wait_value   = wait->value;
						s.diag_wait_cmp     = wait->compare;
						s.diag_wait_counter = wait->is_counter;
					}
					DiagStage(s, 1);
					*waiting |= WaitsFor(*wait);
					return nullptr;
				}
				// ExecuteCommand has no side effect for a satisfied wait. Keep verbose logging
				// on its ordinary path outside the engine lock.
				if (!LogAmm() && inline_waits < max_inline_waits) {
					++s.cursor;
					++inline_waits;
					continue;
				}
			}
			s.busy = true;
			DiagStage(s, 3);
			IssueLater(q, pieces);
			return &s;
		}
		return nullptr;
	}

	// Under m_mutex: a piece is done.
	void PieceDone(const Piece& piece, int result, uint64_t bytes_read) {
		Submission& s     = *piece.s;
		auto&       state = s.reads[piece.read];
		if (result != OK && state.result == OK) {
			state.result = result;
		}
		state.bytes_read += bytes_read;
		if (--state.pieces_left != 0) {
			return;
		}
		const auto& r = Read(s, piece.read);
		std::erase(s.in_flight, piece.read);
		g_queue_order.ReadDone(s.seq, piece.read);
		s.pending_bytes -= r.size;
		LogCommand(s.commands[piece.read], state.result, s.priority);
		static std::atomic<uint32_t> s_logged_dlc_reads {0};
		if (state.host_file != nullptr && state.host_file->is_dlc_pak && s_logged_dlc_reads.fetch_add(1) < 32) {
			LOGF("\tAPR read dlc: id=0x%08" PRIx32 ", offset=0x%016" PRIx64 ", size=0x%016" PRIx64 ", read=0x%016" PRIx64
			     ", result=0x%08" PRIx32 "\n",
			     r.file_id, r.file_offset, r.size, state.bytes_read, static_cast<uint32_t>(state.result));
		}
		if (state.result != OK) {
			LOGF("\tAPR submit read failed: id=0x%08" PRIx32 ", result=0x%08" PRIx32 ", path=%s\n", r.file_id,
			     static_cast<uint32_t>(state.result),
			     state.host_file != nullptr ? Common::PathToString(state.host_file->path).c_str() : "");
			Fail(s, piece.read, state.result);
		}
		state.host_file = nullptr;
	}

	// KYTY_APR_WAKE_ALL=1 (live, for comparing): every worker is woken for everything, as it was before Apr::Crew.
	static bool WakeAll() {
		static const Common::Live::Int all("KYTY_APR_WAKE_ALL", 0);
		return all.Get() != 0;
	}
	// Under m_mutex: how many reads of a new submission can start at once, as far as is easily seen. Submit calls that many
	// workers; else the first one that comes would call the others.
	[[nodiscard]] uint32_t CanStart(const Submission& s) const {
		uint32_t reads = 0;
		for (size_t i = 0; i < s.commands.size() && reads < m_workers.size(); i++) {
			if (IsRead(s, i)) {
				const auto& r = Read(s, i);
				if (reads == 0 && QueueOrderOn() && g_queue_order.MapperHolds(s.seq, r.destination, r.destination + r.size) != 0) {
					break; // its memory is not mapped yet
				}
				reads++;
			} else if (!IsCompletionWrite(s, i)) {
				break; // what follows a wait or a map waits for it
			}
		}
		return reads;
	}
	// Under m_mutex: the priorities that are not empty, one bit each.
	[[nodiscard]] uint32_t Queued() const {
		uint32_t queued = 0;
		for (size_t p = 0; p < m_queues.size(); p++) {
			queued |= m_queues[p].empty() ? 0u : 1u << p;
		}
		return queued;
	}
	// The worker goes off without m_mutex, with the command or the piece it found, and calls others for the rest.
	void GoOff(std::unique_lock<std::mutex>& lock, const Apr::Crew::Look& look) {
		size_t pieces = 0;
		for (const auto& queued: m_pieces) {
			pieces += queued.size();
		}
		auto bell = WakeAll() ? m_crew.Call(Apr::Roster::kMax) : m_crew.GoOff(look, pieces, Queued());
		lock.unlock();
		bell.Ring();
	}
	// Under m_mutex: something of this priority changed; `all`: a value that commands of any priority may wait for. The
	// worker that says so looks at the whole engine next.
	void Changed(uint32_t priority, bool all = false) {
		m_crew.Changed(all ? (1u << m_queues.size()) - 1u : 1u << priority);
		if (WakeAll()) {
			m_crew.Call(Apr::Roster::kMax).Ring();
		}
	}

	void Run(const std::stop_token& stop, uint32_t me) {
#if KYTY_PLATFORM == KYTY_PLATFORM_LINUX && !defined(__APPLE__)
		// A name of their own: KYTY_GUEST_CPU_THREADS can then send the archive readers to the title's CPUs
		// (kernel/pthread.cpp keeps CPU 12, the main thread's, out of that mask) without taking every other unnamed Kyty
		// thread along. On the BC-250, CPU 13 is CPU 12's SMT twin: with the readers on Kyty's 13-15, the title's main
		// thread and the PM4 translator lose part of their core (about 22 % of the main thread's throughput, measured on a BC-250).
		pthread_setname_np(pthread_self(), m_engine == Engine::Apr ? "kyty-apr" : "kyty-amm");
		// KYTY_APR_DEVICE_PRIO=N (default 0: off): the APR readers run SCHED_FIFO N, as a device beside the title (the
		// console's storage controller decompresses in hardware), like the audio devices (Common::Thread::RunAsDevice):
		// on the title's CPUs a busy title then cannot leave the streaming behind.
		if (m_engine == Engine::Apr) {
			if (const char* v = std::getenv("KYTY_APR_DEVICE_PRIO"); v != nullptr && std::atoi(v) > 0) {
				const bool ok = Common::Thread::RunAsDevice("KYTY_APR_DEVICE_PRIO", std::clamp(std::atoi(v), 1, 9)); // below the audio devices' 10
				// What the thread really got: policy, level and CPUs, once per thread; a refusal says so,
				// and the thread goes on as an ordinary one.
				sched_param sp {};
				int         pol = -1;
				pthread_getschedparam(pthread_self(), &pol, &sp);
				cpu_set_t cs;
				CPU_ZERO(&cs);
				sched_getaffinity(0, sizeof(cs), &cs);
				std::fprintf(stderr, "apr device: %s %s, policy %d level %d, %d CPUs\n", m_engine == Engine::Apr ? "kyty-apr" : "kyty-amm",
				             ok ? "real-time" : "REFUSED (ordinary thread)", pol, sp.sched_priority, CPU_COUNT(&cs));
			}
		}
#endif
        // Only the APR engine's ordinary host-stack workers can use the direct archive route.
        const char* direct = std::getenv("KYTY_APR_HOST_ARCHIVE");
        if (m_engine == Engine::Apr && direct && direct[0]=='1') Common::SetArchiveHostWorker(true);
		std::unique_lock lock(m_mutex);
		while (!stop.stop_requested()) {
			auto        look    = m_crew.Looks();
			Submission* barrier = nullptr;
			while (barrier == nullptr && look.next < m_queues.size()) {
				const uint32_t p = m_crew.Next(&look);
				barrier          = Advance(m_queues[p], m_pieces[p], &look.waiting);
			}
			if (m_order_wait) {
				m_order_wait = false;
				look.waiting |= kOrder; // a read held by the other queue's order
			}
			// (bc250) An open VA batch closes before anything but its submission's next map command runs, and before
			// the worker sleeps: its TLB flush is never left owed.
			if (m_va_batch_sub != nullptr && (barrier != m_va_batch_sub || !AtMap(*barrier))) {
				m_va_batch_sub = nullptr;
				lock.unlock();
				LibKernel::Memory::GpuVaBatchEnd();
				lock.lock();
				if (barrier == nullptr) {
					continue; // what it saw may be old
				}
			}
#if KYTY_PLATFORM == KYTY_PLATFORM_LINUX && KYTY_GEM_BACKING_SUPPORTED
			if (m_va_defer_sub != nullptr && (barrier != m_va_defer_sub || !AtMap(*barrier))) {
				m_va_defer_sub = nullptr;
				lock.unlock();
				m_va_defer.reset();
				lock.lock();
				if (barrier == nullptr) {
					continue;
				}
			}
#endif
			if (barrier != nullptr && barrier->landing) {
				// KYTY_AMM_WAIT_AT_EVENTS: the end of the submission waits for the maps made so far, without the lock.
				GoOff(lock, look);
				WaitMapsLanded(g_maps_made.load(std::memory_order_acquire));
				lock.lock();
				barrier->landing = false;
				barrier->busy    = false;
				barrier->landed  = true;
				Changed(barrier->priority);
				continue;
			}
			if (barrier != nullptr) {
#if KYTY_PLATFORM == KYTY_PLATFORM_LINUX && KYTY_GEM_BACKING_SUPPORTED
				// KYTY_AMM_VA_BATCH (dev c955d5b0; its default: GemBacking::VaBatchSyncWanted): up to 64 consecutive map commands of the submission
				// run in one go under one GemBacking::DeferVaSync, so the page-table waits they still make become one wait at
				// the end. The (bc250) VA batch and the timing of the one-command path below apply as there.
				// KYTY_AMM_WINMAP: the group also runs under one GemBacking::WinScope, so its window ops go to the kernel
				// as one batch per window and side, before the submission can complete or a read be issued.
				if (Mapper() && (Libs::Graphics::NativeGpu::GemBacking::VaBatchSyncWanted() || AmmWinMapActive()) &&
				    std::holds_alternative<CommandBufferState::AmmMapCommand>(barrier->commands[barrier->cursor].data)) {
					constexpr size_t kMaxAmmBatch = 64;
					const size_t     start        = barrier->cursor;
					size_t           end          = start + 1;
					while (end < barrier->commands.size() && end - start < kMaxAmmBatch) {
						const auto* next = std::get_if<CommandBufferState::AmmMapCommand>(&barrier->commands[end].data);
						if (next == nullptr) {
							break;
						}
						if (next->size != 0 && QueueOrderOn() &&
						    g_queue_order.ReadHolds(barrier->seq, next->va, next->va + next->size) != 0) {
							break;
						}
						end++;
					}
					const bool profile_map = LogStreamingTiming();
					GoOff(lock, look);
					size_t                           failed_at     = kNone;
					int                              failed_rc     = OK;
					size_t                           ran           = 0;
					bool                             va_batch_open = false;
					std::array<double, kMaxAmmBatch> took {};
					{
						Libs::Graphics::NativeGpu::GemBacking::DeferVaSync defer_va(LibKernel::Memory::GetGemBacking());
						const Libs::Graphics::NativeGpu::GemBacking::WinScope win_scope(LibKernel::Memory::GetGemBacking());
						for (size_t i = start; i < end; i++) {
							const auto&  cmd     = barrier->commands[i];
							const double started = profile_map ? NowSeconds() : 0.0;
							LibKernel::Memory::GpuVaBatchBegin();
							const int rc = ExecuteCommand(cmd);
							took[i - start] = profile_map ? NowSeconds() - started : 0.0;
							LogCommand(cmd, rc, barrier->priority);
							ran++;
							if (rc != OK) {
								failed_at = i;
								failed_rc = rc;
								break;
							}
						}
						const size_t next = start + ran;
						const bool   more = failed_at == kNone && next < barrier->commands.size() &&
						                  std::holds_alternative<CommandBufferState::AmmMapCommand>(barrier->commands[next].data);
						if (!more) {
							LibKernel::Memory::GpuVaBatchEnd();
						}
						va_batch_open = more && LibKernel::Memory::GpuVaBatchOpen();
					}
					NoteMapsMade(); // after the WinScope: its window ops went to the kernel at its end
					lock.lock();
					if (profile_map) {
						for (size_t k = 0; k < ran; k++) {
							m_timing[barrier->priority].map.Add(took[k]);
							if (took[k] >= 0.008 && m_diag_maps < 3000) {
								++m_diag_maps;
								const auto& m = std::get<CommandBufferState::AmmMapCommand>(barrier->commands[start + k].data);
								std::fprintf(stderr, "[ampr-map] %llu ms %s prio=%u kind=%u bytes=%llu total=%.2fms result=0x%x\n",
								             (unsigned long long)Loader::Timer::GetTimeMs(), m_engine == Engine::Apr ? "APR" : "AMM",
								             barrier->priority, (unsigned)m.kind, (unsigned long long)m.size, took[k] * 1000,
								             (unsigned)(start + k == failed_at ? failed_rc : OK));
							}
						}
						ReportTiming(NowSeconds());
					}
					DiagStage(*barrier, 0);
					m_va_batch_sub = va_batch_open ? barrier : nullptr;
					barrier->busy  = false;
					if (failed_at != kNone) {
						Fail(*barrier, failed_at, failed_rc);
					}
					barrier->cursor += ran;
					g_queue_order.MapperRan(barrier->seq, barrier->cursor);
					Changed(barrier->priority);
					PokeOther(kOrder); // a read the queue order held may wait for these maps
					continue;
				}
#endif
				const auto& command = barrier->commands[barrier->cursor];
				const bool profile_map = LogStreamingTiming() && std::holds_alternative<CommandBufferState::AmmMapCommand>(command.data);
				// (bc250) A submission's consecutive map commands share one GPU TLB flush (KYTY_NATIVE_GPU_VA_BATCH=1): the
				// batch closes after the last of them, before the submission can complete or anything else runs.
				const bool va_batch = m_engine == Engine::Amm && std::holds_alternative<CommandBufferState::AmmMapCommand>(command.data);
				const bool va_batch_more =
				    va_batch && barrier->cursor + 1 < barrier->commands.size() &&
				    std::holds_alternative<CommandBufferState::AmmMapCommand>(barrier->commands[barrier->cursor + 1].data);
				GoOff(lock, look);
				const double started = profile_map ? NowSeconds() : 0.0;
				if (va_batch) {
					LibKernel::Memory::GpuVaBatchBegin();
				}
#if KYTY_PLATFORM == KYTY_PLATFORM_LINUX && KYTY_GEM_BACKING_SUPPORTED
				if (va_batch && !m_va_defer) {
					m_va_defer.emplace(LibKernel::Memory::GetGemBacking());
					m_va_defer_n = 0;
				}
#endif
				// KYTY_AMM_WAIT_AT_EVENTS: what the title can see waits for the maps made before it.
				if (AmmWaitAtEvents() && (std::holds_alternative<CommandBufferState::WriteAddressCommand>(command.data) ||
				                          std::holds_alternative<CommandBufferState::KernelEventCommand>(command.data))) {
					WaitMapsLanded(g_maps_made.load(std::memory_order_acquire));
				}
				const int result = ExecuteCommand(command);
				if (va_batch && (!va_batch_more || result != OK)) {
					LibKernel::Memory::GpuVaBatchEnd();
				}
#if KYTY_PLATFORM == KYTY_PLATFORM_LINUX && KYTY_GEM_BACKING_SUPPORTED
				// The run's updates are in the page tables before the submission can complete or anything else runs.
				const bool va_defer_open = va_batch && va_batch_more && result == OK && ++m_va_defer_n < kMaxAmmDefer;
				if (m_va_defer && !va_defer_open) {
					m_va_defer.reset();
				}
#endif
				if (std::holds_alternative<CommandBufferState::AmmMapCommand>(command.data)) {
					NoteMapsMade();
				}
				const bool va_batch_open = va_batch && va_batch_more && result == OK && LibKernel::Memory::GpuVaBatchOpen();
				const double ended = profile_map ? NowSeconds() : 0.0;
				LogCommand(command, result, barrier->priority);
				lock.lock();
				if (profile_map) {
					m_timing[barrier->priority].map.Add(ended - started);
                    if (ended-started >= 0.008 && m_diag_maps < 3000) {
                        ++m_diag_maps;
                        const auto& m=std::get<CommandBufferState::AmmMapCommand>(command.data);
                        std::fprintf(stderr,"[ampr-map] %llu ms %s prio=%u kind=%u bytes=%llu total=%.2fms result=0x%x\n",
                          (unsigned long long)Loader::Timer::GetTimeMs(), m_engine==Engine::Apr?"APR":"AMM",
                          barrier->priority,(unsigned)m.kind,(unsigned long long)m.size,(ended-started)*1000,(unsigned)result);
                    }
					ReportTiming(NowSeconds());
				}
                DiagStage(*barrier,0);
				m_va_batch_sub = va_batch_open ? barrier : nullptr;
#if KYTY_PLATFORM == KYTY_PLATFORM_LINUX && KYTY_GEM_BACKING_SUPPORTED
				m_va_defer_sub = m_va_defer ? barrier : nullptr;
#endif
				barrier->busy = false;
				if (result != OK) {
					Fail(*barrier, barrier->cursor, result);
				}
				barrier->cursor++;
				if (Mapper()) {
					g_queue_order.MapperRan(barrier->seq, barrier->cursor);
				}
				// The other engine may wait for this too: a value written or, after a map, a read the queue order held.
				const uint32_t wrote = std::holds_alternative<CommandBufferState::WriteCounterCommand>(command.data)   ? kCounter
				                       : std::holds_alternative<CommandBufferState::WriteAddressCommand>(command.data) ? kValue
				                                                                                                       : 0;
				Changed(barrier->priority, wrote != 0);
				if (const uint32_t kinds = wrote | (Mapper() ? kOrder : 0); kinds != 0) {
					PokeOther(kinds);
				}
				continue;
			}
			auto queue = std::find_if(m_pieces.begin(), m_pieces.end(), [](const auto& pieces) { return !pieces.empty(); });
			if (queue == m_pieces.end()) {
				if (!Mapper()) {
					Common::DipRecorder::Count(Common::DipRecorder::g_counters.reader_empty); // woke (or came back) to nothing to read
				}
				// While a command waits for a value, one worker looks every 100 us whether it is there (superkeka #68, txjc,
				// as KYTY_APR_ONE_POLLER asked for). KYTY_APR_POLL_US (live, default 100): the period. What the engines do
				// themselves wakes that worker (Crew::Stir); it looks for what the GPU and the title's threads write. At
				// 100 us it makes ~10 000 wakeups/s on Kyty's saturated CPUs (500 us cut overrun time by 18 % on a BC-250,
				// three routes). For what only the engines do, it does not have to look that often.
				static const Common::Live::Int poll_us("KYTY_APR_POLL_US", 100);
				int64_t                        period = std::clamp<int64_t>(poll_us.Get(), 20, 5000);
				if ((look.waiting & kValue) == 0 && CrossWake()) {
					period = std::max<int64_t>(period, 1000);
				}
				m_rests[look.waiting & 7u]++;
				m_crew.Rests(lock, me, look, Queued(), std::chrono::microseconds(period));
				continue;
			}
			const Piece piece = queue->front();
			queue->pop_front();
			const auto& r = Read(*piece.s, piece.read);
			const auto* host_file = piece.s->reads[piece.read].host_file;
			const bool profile_read = LogStreamingTiming();
			GoOff(lock, look);
			if (piece.maps != 0) {
				WaitMapsLanded(piece.maps); // KYTY_AMM_WAIT_AT_EVENTS: the maps made before the read was issued
			}
			const bool     dips    = Common::DipRecorder::On();
			const double   started = profile_read || dips ? NowSeconds() : 0.0;
			const uint64_t dip0    = dips ? Common::DipRecorder::Now() : 0;
			const uint64_t dip_cpu = dips ? Common::DipRecorder::CpuNow() : 0;
			uint64_t  bytes_read = 0;
			const int result     = host_file != nullptr
			                           ? ReadHostFileToGuest(r.file_id, host_file->path, r.file_offset + piece.offset,
			                                                 r.destination + piece.offset, piece.size, &bytes_read)
			                           : LibKernel::KERNEL_ERROR_ENOENT;
			const double ended = profile_read ? NowSeconds() : 0.0;
			if (dips) [[unlikely]] {
				Common::DipRecorder::Add(Common::DipRecorder::Kind::Piece, dip0, bytes_read,
				                         piece.queued != 0 ? static_cast<uint64_t>(std::max(0.0, started - piece.queued) * 1e6) : 0,
				                         Common::DipRecorder::CpuNow() - dip_cpu);
				Common::DipRecorder::g_counters.piece_bytes.fetch_add(bytes_read, std::memory_order_relaxed);
			}
			lock.lock();
			if (profile_read) {
				auto& timing = m_timing[piece.s->priority];
				if (piece.queued != 0) { // queued while the statistics were on
					timing.queue.Add(started - piece.queued);
				}
				timing.host_read.Add(ended - started);
				timing.bytes += bytes_read;
				timing.short_reads += result == OK && bytes_read < piece.size;
				timing.errors += result != OK;
				ReportTiming(NowSeconds());
			}
			PieceDone(piece, result, bytes_read);
			Changed(piece.s->priority);
			PokeOther(kOrder); // a map may wait for this read (queue order)
		}
	}

	// Under m_mutex: whether the command at the cursor of `s` (on [va, va + size)) waits for the submit `holder` of the
	// other queue (0: none). Logs the hold and its end with KYTY_LOG_AMM=1, and always a hold over 1 s.
	bool Held(Submission& s, uint64_t holder, uint64_t va, uint64_t size) const {
		if (holder == 0 && s.held == 0) {
			return false;
		}
		const double now = NowSeconds();
		if (holder == 0) {
			if (LogAmm()) {
				std::fprintf(stderr, "amq %.6f %s seq %llu va 0x%llx released after %.3f ms\n", now, Mapper() ? "map" : "read",
				             static_cast<unsigned long long>(s.seq), static_cast<unsigned long long>(va), (now - s.held) * 1000.0);
			}
			s.held   = 0;
			s.warned = false;
			return false;
		}
		if (s.held == 0) {
			s.held = now;
			if (LogAmm()) {
				std::fprintf(stderr, "amq %.6f %s seq %llu va 0x%llx size 0x%llx held by %s seq %llu\n", now, Mapper() ? "map" : "read",
				             static_cast<unsigned long long>(s.seq), static_cast<unsigned long long>(va),
				             static_cast<unsigned long long>(size), Mapper() ? "read" : "map", static_cast<unsigned long long>(holder));
			}
		} else if (!s.warned && now - s.held > 1.0) {
			s.warned = true;
			std::fprintf(stderr, "amm: %s of submit %llu at 0x%llx (+0x%llx) held over 1 s by %s submit %llu\n",
			             Mapper() ? "mapper record" : "APR read", static_cast<unsigned long long>(s.seq),
			             static_cast<unsigned long long>(va), static_cast<unsigned long long>(size), Mapper() ? "APR" : "mapper",
			             static_cast<unsigned long long>(holder));
		}
		return true;
	}

	void LogCommand(const CommandBufferState::Command& entry, int result, uint32_t priority) const {
		if (!LogAmm()) {
			return;
		}
		const double t = NowSeconds();
		if (const auto* m = std::get_if<CommandBufferState::AmmMapCommand>(&entry.data)) {
			std::fprintf(stderr, "amm %.6f %p map kind %u va 0x%llx size 0x%llx dmem 0x%llx type %d prot 0x%x -> 0x%x\n", t,
			             static_cast<const void*>(this), static_cast<unsigned>(m->kind), static_cast<unsigned long long>(m->va),
			             static_cast<unsigned long long>(m->size), static_cast<unsigned long long>(m->dmem_offset), m->type,
			             static_cast<unsigned>(m->prot), static_cast<unsigned>(result));
		} else if (const auto* w = std::get_if<CommandBufferState::WaitCommand>(&entry.data)) {
			std::fprintf(stderr, "amm %.6f %p wait %s 0x%llx cmp %u value 0x%llx\n", t, static_cast<const void*>(this),
			             w->is_counter ? "counter" : "address", static_cast<unsigned long long>(w->source), static_cast<unsigned>(w->compare),
			             static_cast<unsigned long long>(w->value));
		} else if (const auto* a = std::get_if<CommandBufferState::WriteAddressCommand>(&entry.data)) {
			std::fprintf(stderr, "amm %.6f %p write 0x%llx = 0x%llx\n", t, static_cast<const void*>(this),
			             static_cast<unsigned long long>(a->address), static_cast<unsigned long long>(a->value));
		} else if (const auto* c = std::get_if<CommandBufferState::WriteCounterCommand>(&entry.data)) {
			std::fprintf(stderr, "amm %.6f %p counter %u = 0x%x\n", t, static_cast<const void*>(this), static_cast<unsigned>(c->index),
			             c->value);
		} else if (const auto* r = std::get_if<CommandBufferState::ReadFileCommand>(&entry.data)) {
			std::filesystem::path host_path;
			AprShared::TryGetHostPath(r->file_id, &host_path);
			std::fprintf(stderr, "amm %.6f %llu ms %p read file 0x%x dst 0x%llx size 0x%llx -> 0x%x off 0x%llx prio %u %s\n", t,
			             static_cast<unsigned long long>(Loader::Timer::GetTimeMs()), static_cast<const void*>(this), r->file_id, static_cast<unsigned long long>(r->destination),
			             static_cast<unsigned long long>(r->size), static_cast<unsigned>(result),
			             static_cast<unsigned long long>(r->file_offset), priority, host_path.filename().string().c_str());
		}
	}

	Engine                              m_engine;
	std::mutex                          m_mutex;
	Apr::Crew                           m_crew;                      // the workers' sleep
	// APR, AMM (PokeOther): written by the engines' constructors and destructors, read by the other engine's workers.
	inline static std::atomic<CommandEngine*> s_engines[2] = {};
	inline static std::atomic<uint32_t>       s_pokes[2]   = {}; // PokeOther calls in progress on each engine
	static constexpr size_t Slot(Engine engine) { return engine == Engine::Amm ? 1 : 0; }
	std::vector<std::deque<Submission>> m_queues;
	std::vector<std::deque<Piece>>      m_pieces; // the pieces of each priority's reads, in order
	std::vector<PriorityTiming>         m_timing;
	double                              m_timing_start = 0;
    double m_diag_window=0;
    unsigned m_diag_count=0, m_diag_maps=0;
	uint64_t m_ahead_past = 0, m_ahead_later = 0, m_ahead_waits = 0; // KYTY_APR_LOOKAHEAD: reads issued past a completion write, for a later submission; waits passed early
	bool     m_order_wait = false; // under m_mutex: a read waited for the AMM queue's order
	uint64_t m_order_held = 0;     // reads (APR) or map records (AMM) the order held, in the 5 s window
	std::array<uint64_t, 8> m_rests {}; // KYTY_LOG_STREAMING_TIMING: how often a worker went to rest, by what commands waited for then
	uint64_t m_mix_subs = 0, m_mix_reads = 0, m_mix_writes = 0, m_mix_write_after_read = 0, m_mix_waits = 0, m_mix_maps = 0;
	std::vector<std::jthread>           m_workers;
};

static int QueueCommandBuffer(Engine engine, uint64_t command_buffer, uint32_t bytes,
                              uint32_t priority, void* result, uint32_t* out_submission_id) {
	const bool amm = engine == Engine::Amm;
	if (command_buffer == 0 || priority > (amm ? 2u : 6u)) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}
	if ((result != nullptr &&
	     !AprShared::IsValidGuestRange(reinterpret_cast<uint64_t>(result),
	                                   sizeof(AprShared::ResultBuffer), true)) ||
	    (out_submission_id != nullptr &&
	     !AprShared::IsValidGuestRange(reinterpret_cast<uint64_t>(out_submission_id),
	                                   sizeof(uint32_t), true))) {
		return LibKernel::KERNEL_ERROR_EFAULT;
	}
	CommandBufferState state {};
	if (!TryGetCommandBufferState(command_buffer, &state)) {
		return LibKernel::KERNEL_ERROR_EFAULT;
	}
	const uint64_t end = amm ? bytes : state.write_offset;
	if (end == 0 || end > state.write_offset) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}
	if (AmprFullLogOn()) {
		std::scoped_lock lock(g_command_buffer_mutex);
		if (const auto it = ResolveCommandBufferStateLocked(command_buffer); it != g_command_buffers.end()) {
			it->second.submits++;
			it->second.submitted_past = end;
		}
	}
	state.commands.erase(std::lower_bound(state.commands.begin(), state.commands.end(), end,
	                                      [](const auto& command, uint64_t offset) {
		                                      return command.record_offset < offset;
	                                      }),
	                     state.commands.end());
	const uint32_t id = out_submission_id != nullptr ? AprShared::AllocateSubmissionId() : 0;

	if (out_submission_id != nullptr) {
		AprShared::WriteGuest(reinterpret_cast<uint64_t>(out_submission_id), id);
	}
	// KYTY_APR_WORKERS=N: N threads run the APR engine's reads (8 by default) (superkeka ecdcf1e4).
	static const uint32_t apr_workers = [] {
		const char*         v = std::getenv("KYTY_APR_WORKERS");
		const unsigned long n = v != nullptr ? std::strtoul(v, nullptr, 0) : 0ul;
		return n >= 1 && n <= 32 ? static_cast<uint32_t>(n) : 8u;
	}();
	static_assert(Apr::Roster::kMax >= 32);
	static CommandEngine apr_engine(Engine::Apr, 7, apr_workers);
	static CommandEngine amm_engine(Engine::Amm, 3, 1);
	Submission submission;
	submission.seq       = g_queue_order.Register(amm, state.commands);
	submission.commands  = std::move(state.commands);
	submission.result    = result;
	submission.id        = id;
	submission.submitted = LogAmm() || LogStreamingTiming() || Common::DipRecorder::On() ? NowSeconds() : 0.0;
	(amm ? amm_engine : apr_engine).Submit(priority, std::move(submission));
	return OK;
}

static bool AdvanceCommandBuffer(uint64_t command_buffer, uint64_t record_size, uint32_t first_word=0) {
	std::scoped_lock      lock(g_command_buffer_mutex);
	CommandBufferIterator it;
	if (!GetOrCreateCommandBufferStateLocked(command_buffer, &it)) {
		return false;
	}

	auto& state = it->second;
	bool  in_guest = true;
	if (!EnsureCommandBufferRecordSpace(command_buffer, &state, record_size, &in_guest)) {
		return false;
	}

	void* record_addr = CommandBufferRecordAddress(&state, in_guest, record_size);
	if (record_addr == nullptr) {
		return false;
	}
	std::memset(record_addr, 0, static_cast<size_t>(record_size));
    if(first_word && record_size>=4) std::memcpy(record_addr,&first_word,4);
	return CommitCommandBufferRecord(command_buffer, &state, record_size);
}

#if KYTY_PLATFORM != KYTY_PLATFORM_WINDOWS
// KYTY_APR_DIRECT (live; off by default; superkeka ecdcf1e4 brought mode 1): APR reads of plain host files go from the
// disk to the title's buffer without the page cache (O_DIRECT, common/directRead.h), as the PS5's APR does (device to
// title memory; the console has no host cache). A big title keeps most of the BC-250's RAM resident, and a buffered
// read path keeps refilling and evicting a page cache that cannot hold the title's re-reads anyway.
//   0  buffered reads (pread into the guest's memory).
//   1  every read lands in an aligned buffer of its APR thread and is copied to the destination: no page cache, one
//      copy as before (out of a buffer that stays in the CPU's cache instead of out of the page cache).
//   2  the whole blocks of a read go straight into the destination, without a copy; only its partial first and last
//      blocks go through the thread's buffer. Reads that cannot go that way are done as in mode 1: a destination that
//      is not aligned like the file offset, fewer than 32 KiB of whole blocks, and a destination the kernel cannot pin
//      (EFAULT). With the GEM backing that last one is every block that is resident in a GPU buffer (a TTM mapping,
//      VM_PFNMAP: get_user_pages does not work on it); only blocks still in the memfd take a read without a copy.
//      The kernel writes such a read into the pages it pinned, past the page tables: GemBacking keeps block moves away
//      for the time of the syscall (DirectWriteEnter), but a page write-protected after the read began (the GPU
//      resource tracker's protection) gets the rest of the read without a fault.
// The file system's alignment is asked per file (statx, else the block size). A file whose file system refuses
// O_DIRECT, and a direct read that fails (EINVAL, an I/O error), are read buffered instead, the rest of that read
// included; one stderr line the first time. Archive members stay buffered (KYTY_APR_HOST_ARCHIVE,
// KYTY_APR_ARCHIVE_CACHE: they go through the archive reader).
// What the other switches do with it: KYTY_APR_LOOKAHEAD only changes when the engine issues its reads, not how one is
// read, and works the same. KYTY_APR_FADVISE sets the page cache's read-ahead of the buffered descriptor; a direct
// read has no read-ahead (the kernel reads exactly the aligned span asked for, as FADVISE=random does), so it only
// counts for reads that fall back. KYTY_APR_VIA_ALIAS is for buffered reads too: a direct read writes (mode 2) or
// copies (mode 1) into the guest's own mapping.

// The host files of APR reads, opened at their first read and kept open: a title's reads come by the thousand a second
// from a few hundred files, and pread serves them from any thread. fd -1: an archive member or a file that did not open
// (read the old way, which reports it). `direct`: a second descriptor with O_DIRECT, opened at the file's first read
// with KYTY_APR_DIRECT on (-1: not yet, -2: the file system does not take it).
struct AprFile {
	int                       fd     = -1;
	int                       direct = -1;
	Common::DirectRead::Align align;
};
static AprFile AprHostFd(uint32_t file_id, const std::filesystem::path& host_path, bool want_direct) {
	static std::mutex                            mutex;
	static std::unordered_map<uint32_t, AprFile> fds;
	std::scoped_lock                             lock(mutex);
	auto                                         it = fds.find(file_id);
	if (it == fds.end()) {
		if (fds.size() >= 512 || Common::IsArchivePath(host_path)) {
			return {};
		}
		AprFile f;
		f.fd = ::open(host_path.c_str(), O_RDONLY | O_CLOEXEC);
		if (f.fd < 0) {
			return {};
		}
		// KYTY_APR_FADVISE=random (default) | normal | sequential: the access hint for the title's files. A title's
		// streamer reads small pieces spread over huge files; the kernel's read-ahead (read_ahead_kb, often 1 MiB)
		// then reads data nobody asked for. With RANDOM the disk reads only what the title asks (and what
		// AprReadahead asks with WILLNEED, which still works). On the BC-250's PCIe 2.0 x2 M.2 that bandwidth counts.
		static const int advice = [] {
			const char* v = std::getenv("KYTY_APR_FADVISE");
			if (v != nullptr && std::strcmp(v, "normal") == 0) {
				return POSIX_FADV_NORMAL;
			}
			if (v != nullptr && std::strcmp(v, "sequential") == 0) {
				return POSIX_FADV_SEQUENTIAL;
			}
			return POSIX_FADV_RANDOM;
		}();
		if (advice != POSIX_FADV_NORMAL) {
			::posix_fadvise(f.fd, 0, 0, advice);
		}
		it = fds.emplace(file_id, f).first;
	}
	if (want_direct && it->second.direct == -1) {
		it->second.direct = Common::DirectRead::Open(host_path.c_str(), &it->second.align);
		if (it->second.direct < 0) {
			it->second.direct = -2;
			static bool told = false;
			if (!told) {
				told = true;
				std::fprintf(stderr, "APR: no O_DIRECT for %s (and maybe more files): read buffered\n", host_path.c_str());
			}
		}
	}
	return it->second;
}

// Reads straight into guest memory; a destination the kernel cannot write (EFAULT: a page Kyty keeps protected) goes
// through a buffer, so the copy takes the fault the way a CPU store does.
// KYTY_APR_VIA_ALIAS=1 (live): reads land in the GEM backing's alias instead of the guest's mapping. The guest's view
// then never gets CPU page tables from streaming, so its later unmap frees none and sends no TLB shootdown (city
// 12-03: ~56% of all shootdowns came from tearing down views). Outside a view, or on EFAULT (a promotion has the alias
// write-protected), the read goes the usual way. [apr-alias] counts it per window.

static bool PreadViaAlias(int fd, uint64_t file_offset, uint64_t destination, uint64_t size, uint64_t* bytes_read) {
	while (*bytes_read < size) {
		uint64_t       n_span = 0;
		uint8_t* const span   = LibKernel::Memory::GuestAliasSpan(destination + *bytes_read, size - *bytes_read, &n_span);
		if (span == nullptr || n_span == 0) {
			g_alias_no_view.fetch_add(1, std::memory_order_relaxed);
			return false;
		}
		uint64_t done = 0;
		while (done < n_span) {
			const ssize_t n = ::pread(fd, span + done, static_cast<size_t>(std::min<uint64_t>(n_span - done, 1ull << 30u)),
			                          static_cast<off_t>(file_offset + *bytes_read + done));
			if (n < 0 && errno == EINTR) {
				continue;
			}
			if (n < 0 && errno == EFAULT) {
				g_alias_efault.fetch_add(1, std::memory_order_relaxed);
				*bytes_read += done;
				return false;
			}
			if (n <= 0) {
				*bytes_read += done;
				return true; // end of file or an error: as the plain path, stop here
			}
			done += static_cast<uint64_t>(n);
		}
		*bytes_read += done;
		g_alias_bytes.fetch_add(done, std::memory_order_relaxed);
	}
	g_alias_reads.fetch_add(1, std::memory_order_relaxed);
	return true;
}

static void PreadToGuest(int fd, uint64_t file_offset, uint64_t destination, uint64_t size, uint64_t* bytes_read) {
	static thread_local std::vector<uint8_t> buffer;
	if (g_apr_via_alias.Get() != 0 && PreadViaAlias(fd, file_offset, destination, size, bytes_read)) {
		return;
	}
	while (*bytes_read < size) {
		const uint64_t left = size - *bytes_read;
		const auto     at   = static_cast<off_t>(file_offset + *bytes_read);
		ssize_t        n    = ::pread(fd, reinterpret_cast<void*>(destination + *bytes_read),
		                              static_cast<size_t>(std::min<uint64_t>(left, 1ull << 30u)), at);
		if (n < 0 && errno == EINTR) {
			continue;
		}
		if (n < 0 && errno == EFAULT) {
			const auto request = static_cast<size_t>(std::min<uint64_t>(left, APR_HOST_READ_CHUNK_SIZE));
			if (buffer.size() < request) {
				buffer.resize(request);
			}
			n = ::pread(fd, buffer.data(), request, at);
			if (n > 0) {
				std::memcpy(reinterpret_cast<void*>(destination + *bytes_read), buffer.data(), static_cast<size_t>(n));
			}
		}
		if (n <= 0) {
			return;
		}
		*bytes_read += static_cast<uint64_t>(n);
	}
}
#endif

static int ReadHostFileToGuestHost(uint32_t file_id, const std::filesystem::path& host_path, uint64_t file_offset,
                                   uint64_t destination, uint64_t size, uint64_t* bytes_read) {
	if (bytes_read == nullptr) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	*bytes_read = 0;
	if (size == 0) {
		return OK;
	}
	if (!AprShared::IsValidGuestRange(destination, size, true)) {
		return LibKernel::KERNEL_ERROR_EFAULT;
	}
#if KYTY_PLATFORM != KYTY_PLATFORM_WINDOWS
	const int direct = g_apr_direct.Get();
	if (const AprFile f = AprHostFd(file_id, host_path, direct != 0); f.fd >= 0) {
		if (direct != 0 && f.direct >= 0) {
#if KYTY_PLATFORM == KYTY_PLATFORM_LINUX && KYTY_GEM_BACKING_SUPPORTED
			static const Common::DirectRead::Gate gate {
			    [](void*) { return Libs::Graphics::NativeGpu::GemBacking::DirectWriteEnter(); },
			    [](void*) { Libs::Graphics::NativeGpu::GemBacking::DirectWriteLeave(); }, nullptr};
			const Common::DirectRead::Gate* const moves = &gate;
#else
			const Common::DirectRead::Gate* const moves = nullptr;
#endif
			if (Common::DirectRead::Read(f.direct, f.align, file_offset, reinterpret_cast<uint8_t*>(destination), size,
			                             direct == 2 ? Common::DirectRead::Mode::Destination : Common::DirectRead::Mode::Bounce,
			                             moves, bytes_read)) {
				return OK;
			}
			static std::atomic<bool> told {false};
			if (!told.exchange(true)) {
				std::fprintf(stderr, "APR: a direct read of %s failed: read buffered (said once)\n", host_path.c_str());
			}
		}
		// Buffered: the whole read, or what a failed direct read left.
		PreadToGuest(f.fd, file_offset, destination, size, bytes_read);
		return OK;
	}
#else
	(void)file_id;
#endif

    const bool archive = Common::IsArchivePath(host_path);
    static const bool cache_on=[] {const char* p=std::getenv("KYTY_APR_ARCHIVE_CACHE");return p && p[0]=='1';}();
    static thread_local Common::AprArchiveCache cache;
    std::unique_ptr<Common::File> local;
    Common::File* file=nullptr;
    if (archive && cache_on) file=cache.Get(file_id,host_path);
    else {
        local=std::make_unique<Common::File>();
        if(local->Open(host_path,Common::File::Mode::Read)) file=local.get();
    }
    if (!file) {
		LOGF("\tAPR read missing host file: %s\n", Common::PathToString(host_path).c_str());
		return LibKernel::KERNEL_ERROR_ENOENT;
	}
	const auto file_size = file->Size();
	if (file_offset >= file_size) {
		return OK;
	}
	if (!file->Seek(file_offset)) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	const auto readable = std::min<uint64_t>(size, file_size - file_offset);
	if (readable == 0) {
		return OK;
	}

	// ArchiveFile decompresses on a worker and copies on this calling thread,
	// so its copy can write to guest memory and take any tracking faults itself.
	static thread_local std::vector<uint8_t> buffer;
	const auto buffer_size = static_cast<size_t>(std::min<uint64_t>(APR_HOST_READ_CHUNK_SIZE, readable));
	if (!archive && buffer.size() < buffer_size) {
		buffer.resize(buffer_size);
	}
	while (*bytes_read < readable) {
		const auto request =
		    static_cast<uint32_t>(std::min<uint64_t>(buffer_size, readable - *bytes_read));
		auto* target = reinterpret_cast<uint8_t*>(destination + *bytes_read);
		uint32_t read = 0;
		file->Read(archive ? target : buffer.data(), request, &read);
		if (read == 0) {
			break;
		}
		if (!archive) {
			std::memcpy(target, buffer.data(), read);
		}
		*bytes_read += read;
	}

	return OK;
}

// KYTY_PAD_GLYPHS (loader/padGlyphs.h): a read of the Settings picture's file gets the picture of the set shown.
static int ReadHostFileToGuest(uint32_t file_id, const std::filesystem::path& host_path, uint64_t file_offset,
                               uint64_t destination, uint64_t size, uint64_t* bytes_read) {
	const int result = ReadHostFileToGuestHost(file_id, host_path, file_offset, destination, size, bytes_read);
	if (result == OK && bytes_read != nullptr && *bytes_read != 0) {
		Loader::PadGlyphs::PatchAprRead(file_id, file_offset, destination, *bytes_read);
	}
	return result;
}

static int KYTY_SYSV_ABI CommandBufferConstructor(void* command_buffer) {
	PRINT_NAME();

	if (command_buffer == nullptr) {
		return OK;
	}

	return InitializeBaseCommandBuffer(reinterpret_cast<uint64_t>(command_buffer))
	           ? OK
	           : LibKernel::KERNEL_ERROR_EFAULT;
}

static int KYTY_SYSV_ABI AprCommandBufferConstructor(void* command_buffer, void* reserved_state0,
                                                     void* reserved_state1) {
	PRINT_NAME();

	if (command_buffer == nullptr) {
		return OK;
	}

	return InitializeAprReservedState(reinterpret_cast<uint64_t>(command_buffer),
	                                  reinterpret_cast<uint64_t>(reserved_state0),
	                                  reinterpret_cast<uint64_t>(reserved_state1))
	           ? OK
	           : LibKernel::KERNEL_ERROR_EFAULT;
}

static int KYTY_SYSV_ABI AprCommandBufferDestructor(void* command_buffer) {
	PRINT_NAME();

	if (command_buffer == nullptr) {
		return OK;
	}

	const auto       command_buffer_addr = reinterpret_cast<uint64_t>(command_buffer);
	std::scoped_lock lock(g_command_buffer_mutex);
	EraseCommandBufferStateLocked(command_buffer_addr);
	return OK;
}

static int KYTY_SYSV_ABI CommandBufferDestructor(void* command_buffer) {
	PRINT_NAME();

	if (command_buffer == nullptr) {
		return OK;
	}

	const auto       command_buffer_addr = reinterpret_cast<uint64_t>(command_buffer);
	std::scoped_lock lock(g_command_buffer_mutex);
	EraseCommandBufferStateLocked(command_buffer_addr);
	return OK;
}

static int KYTY_SYSV_ABI CommandBufferSetBuffer(void* command_buffer, void* buffer, uint32_t size) {
	PRINT_NAME();

	if (command_buffer == nullptr) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	const auto command_buffer_addr = reinterpret_cast<uint64_t>(command_buffer);
	if (!ValidateCommandBufferHeader(command_buffer_addr)) {
		return LibKernel::KERNEL_ERROR_EFAULT;
	}
	if (buffer == nullptr || (reinterpret_cast<uint64_t>(buffer) & 0x3u) != 0 || size == 0 ||
	    size > COMMAND_BUFFER_SIZE_MAX || (size & 0x3u) != 0) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	const auto old_buffer =
	    ReadCommandBufferUnchecked<uint64_t>(command_buffer_addr + COMMAND_BUFFER_DATA_OFFSET);
	if (old_buffer != 0) {
		return LibKernel::KERNEL_ERROR_EBUSY;
	}

	if (!WriteCommandBufferPointers(command_buffer_addr, reinterpret_cast<uint64_t>(buffer),
	                                size)) {
		return LibKernel::KERNEL_ERROR_EFAULT;
	}

	WriteCommandBufferUnchecked(command_buffer_addr + COMMAND_BUFFER_NUM_OFFSET, int32_t {0});
	return OK;
}

static int KYTY_SYSV_ABI CommandBufferReset(void* command_buffer) {
	PRINT_NAME();

	if (command_buffer == nullptr) {
		return LibKernel::KERNEL_ERROR_EPERM;
	}

	const auto         command_buffer_addr = reinterpret_cast<uint64_t>(command_buffer);
	CommandBufferState state {};
	if (!TryGetCommandBufferState(command_buffer_addr, &state)) {
		return LibKernel::KERNEL_ERROR_EFAULT;
	}
	if (state.buffer == 0) {
		return LibKernel::KERNEL_ERROR_EPERM;
	}

	if (!WriteCommandBufferPointers(command_buffer_addr, state.buffer, state.size)) {
		return LibKernel::KERNEL_ERROR_EFAULT;
	}

	WriteCommandBufferUnchecked(command_buffer_addr + COMMAND_BUFFER_NUM_OFFSET, int32_t {0});
	return OK;
}

static void* KYTY_SYSV_ABI CommandBufferClearBuffer(void* command_buffer) {
	PRINT_NAME();

	if (command_buffer == nullptr) {
		return nullptr;
	}

	const auto command_buffer_addr = reinterpret_cast<uint64_t>(command_buffer);
	if (!ValidateCommandBufferHeader(command_buffer_addr)) {
		return nullptr;
	}
	const auto buffer =
	    ReadCommandBufferUnchecked<uint64_t>(command_buffer_addr + COMMAND_BUFFER_DATA_OFFSET);
	const auto size =
	    ReadCommandBufferUnchecked<uint32_t>(command_buffer_addr + COMMAND_BUFFER_SIZE_OFFSET);
	if (buffer == 0 || size == 0) {
		return nullptr;
	}

	if (!WriteVisibleCommandBufferPointers(command_buffer_addr, 0, 0)) {
		return nullptr;
	}

	std::scoped_lock lock(g_command_buffer_mutex);
	EraseCommandBufferStateLocked(command_buffer_addr);
	return reinterpret_cast<void*>(buffer);
}

static int KYTY_SYSV_ABI AprCommandBufferReadFile(void*    command_buffer, uint64_t, uint64_t,
                                                  uint32_t file_id, void* destination,
                                                  uint64_t size, uint64_t file_offset) {
	PRINT_NAME();

	const auto destination_addr = reinterpret_cast<uint64_t>(destination);
	if (command_buffer == nullptr || !IsValidAprReadRange(destination_addr, size) ||
	    !IsValidAprFileOffset(file_offset)) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	const auto append_ok = AppendReadFileRecord(reinterpret_cast<uint64_t>(command_buffer), 0x17,
	                                            file_id, destination_addr, size, file_offset,
	                                            AprReadFileRecordSize(file_offset));
	return append_ok ? OK : LibKernel::KERNEL_ERROR_EFAULT;
}

static uint64_t AlignUp4(uint64_t value) {
	return (value + 3u) & ~uint64_t {3};
}

static uint64_t MarkerCommandSize(const char* msg, bool with_color) {
	const uint64_t msg_size = (msg == nullptr ? 0 : std::strlen(msg) + 1);
	return AlignUp4((with_color ? 8u : 4u) + msg_size);
}

static uint64_t KYTY_SYSV_ABI MeasureCommandSizeReadFile(uint64_t, uint64_t destination,
                                                         uint64_t size, uint64_t file_offset) {
	PRINT_NAME();

	return IsValidAprReadRange(destination, size) && IsValidAprFileOffset(file_offset)
	           ? AprReadFileRecordSize(file_offset)
	           : KernelErrorU64(LibKernel::KERNEL_ERROR_EINVAL);
}

static uint64_t KYTY_SYSV_ABI MeasureCommandSizeWriteKernelEventQueue(uint64_t, uint64_t, uint64_t,
                                                                      uint64_t, uint64_t,
                                                                      uint64_t) {
	PRINT_NAME();

	return KERNEL_EVENT_RECORD_SIZE;
}

static uint64_t KYTY_SYSV_ABI MeasureWaitAddress(uint64_t address,uint64_t value,uint8_t compare,uint8_t flush) {
    if(!address || (address&0xffff000000000007ull) || compare>6 || flush>1)
        return uint32_t(LibKernel::KERNEL_ERROR_EINVAL);
    return WaitAddressRecordSize(value);
}
static uint64_t KYTY_SYSV_ABI MeasureWaitCounter(uint8_t,uint8_t access,uint64_t value,uint8_t compare,uint8_t mask_op,uint64_t mask,uint8_t flush) {
    if(access>7 || compare>6 || mask_op>1 || flush>1) return uint32_t(LibKernel::KERNEL_ERROR_EINVAL);
    return WaitCounterRecordSize(access,value,mask_op,mask);
}
static uint64_t KYTY_SYSV_ABI MeasureWriteCounter(uint8_t index,uint8_t access,uint64_t value,uint8_t operation) {
    if(index>=128 || access>7 || operation>4) return uint32_t(LibKernel::KERNEL_ERROR_EINVAL);
    return WriteCounterRecordSize(access,value,operation);
}
static uint64_t KYTY_SYSV_ABI MeasureTimeAddress(volatile uint64_t* addr) {
    if(!addr || (reinterpret_cast<uint64_t>(addr)&0xffff000000000007ull)) return uint32_t(LibKernel::KERNEL_ERROR_EINVAL);
    return 8;
}
static uint64_t KYTY_SYSV_ABI MeasureCounterAddress(volatile uint64_t* addr,uint8_t index) {
    if(!addr || (reinterpret_cast<uint64_t>(addr)&0xffff000000000007ull) || index>=128) return uint32_t(LibKernel::KERNEL_ERROR_EINVAL);
    return CounterAddressRecordSize(index);
}
static uint64_t KYTY_SYSV_ABI MeasureCounterPairAddress(volatile uint64_t* addr,uint8_t index) {
    if(index&1u) return uint32_t(LibKernel::KERNEL_ERROR_EINVAL);
    return MeasureCounterAddress(addr,index);
}

static uint64_t KYTY_SYSV_ABI MeasureCommandSizeFixed32(uint64_t, uint64_t, uint64_t, uint64_t,
                                                        uint64_t, uint64_t) {
	PRINT_NAME();

	return 0x20;
}

static uint64_t KYTY_SYSV_ABI MeasureCommandSizeWriteAddress(volatile uint64_t*, uint64_t value) {
	PRINT_NAME();

	return WriteAddressRecordSize(value);
}

static uint64_t KYTY_SYSV_ABI
MeasureCommandSizeWriteAddressFromTimeCounterOnCompletion(volatile uint64_t*) {
	PRINT_NAME();

	return 0x20;
}

static uint64_t KYTY_SYSV_ABI
MeasureCommandSizeWriteAddressFromCounterOnCompletion(volatile uint64_t*, uint8_t) {
	PRINT_NAME();

	return 0x20;
}

static uint64_t KYTY_SYSV_ABI
MeasureCommandSizeWriteAddressFromCounterPairOnCompletion(volatile uint64_t*, uint8_t) {
	PRINT_NAME();

	return 0x20;
}

static uint64_t KYTY_SYSV_ABI MeasureCommandSizeWriteCounterOnCompletion(uint8_t index, uint32_t value) {
	PRINT_NAME();

	if (!IsApplicationCounter(index)) {
		return static_cast<uint32_t>(LibKernel::KERNEL_ERROR_EINVAL);
	}
	return WriteCounterOnCompletionRecordSize(value);
}

static int64_t KYTY_SYSV_ABI MeasureAmmCommandSizeMap(uint64_t, uint64_t, int32_t, int32_t) {
	PRINT_NAME();

	return AMM_MAP_RECORD_SIZE;
}

static int64_t KYTY_SYSV_ABI MeasureAmmCommandSizeMapWithGpuMaskId(uint64_t, uint64_t, int32_t,
                                                                   int32_t, uint8_t) {
	PRINT_NAME();

	return AMM_MAP_RECORD_SIZE;
}

static int64_t KYTY_SYSV_ABI MeasureAmmCommandSizeMapDirect(uint64_t, uint64_t, uint64_t, int32_t,
                                                            int32_t) {
	PRINT_NAME();

	return AMM_MAP_DIRECT_RECORD_SIZE;
}

static int64_t KYTY_SYSV_ABI MeasureAmmCommandSizeMapDirectWithGpuMaskId(uint64_t, uint64_t,
                                                                         uint64_t, int32_t, int32_t,
                                                                         uint8_t) {
	PRINT_NAME();

	return AMM_MAP_DIRECT_RECORD_SIZE;
}

static int64_t KYTY_SYSV_ABI MeasureAmmCommandSizeUnmap(uint64_t, uint64_t) {
	PRINT_NAME();

	return AMM_UNMAP_RECORD_SIZE;
}

static int64_t KYTY_SYSV_ABI MeasureAprCommandSizeMapBegin(uint64_t va, uint64_t size, int32_t,
                                                           int32_t) {
	PRINT_NAME();

	return ValidateAmmMapArgs(va, size) ? APR_MAP_BEGIN_RECORD_SIZE
	                                    : LibKernel::KERNEL_ERROR_EINVAL;
}

static int64_t KYTY_SYSV_ABI MeasureAprCommandSizeMapDirectBegin(uint64_t va, uint64_t dmem_offset,
                                                                 uint64_t size, int32_t, int32_t) {
	PRINT_NAME();

	return ValidateAmmMapArgs(va, size) && (dmem_offset & (AMM_PAGE_SIZE - 1u)) == 0
	           ? APR_MAP_DIRECT_BEGIN_SIZE
	           : LibKernel::KERNEL_ERROR_EINVAL;
}

static uint64_t KYTY_SYSV_ABI MeasureCommandSizeNop(uint32_t num_u32) {
	PRINT_NAME();

	return num_u32 == 0 ? sizeof(uint32_t)
	                    : AlignUp4(static_cast<uint64_t>(num_u32) * sizeof(uint32_t));
}

static uint64_t KYTY_SYSV_ABI MeasureCommandSizeNopWithData(uint32_t num_u32, const uint32_t*) {
	PRINT_NAME();

	return AlignUp4((static_cast<uint64_t>(num_u32) + 1u) * sizeof(uint32_t));
}

static uint64_t KYTY_SYSV_ABI MeasureCommandSizeReadFileGather(uint64_t size,
                                                               uint64_t file_offset) {
	PRINT_NAME();

	return IsValidAprReadSize(size) && IsValidAprFileOffset(file_offset)
	           ? AprReadGatherRecordSize(file_offset)
	           : KernelErrorU64(LibKernel::KERNEL_ERROR_EINVAL);
}

static uint64_t KYTY_SYSV_ABI MeasureCommandSizeReadFileScatter(uint64_t destination,
                                                                uint64_t size) {
	PRINT_NAME();

	return IsValidAprReadRange(destination, size) ? READ_SCATTER_RECORD_SIZE
	                                              : KernelErrorU64(LibKernel::KERNEL_ERROR_EINVAL);
}

static uint64_t KYTY_SYSV_ABI MeasureCommandSizeReadFileGatherScatter(uint64_t destination,
                                                                      uint64_t size,
                                                                      uint64_t file_offset) {
	PRINT_NAME();

	return IsValidAprReadRange(destination, size) && IsValidAprFileOffset(file_offset)
	           ? AprReadGatherScatterRecordSize(file_offset)
	           : KernelErrorU64(LibKernel::KERNEL_ERROR_EINVAL);
}

static uint64_t KYTY_SYSV_ABI MeasureCommandSizeMarkerWithColor(const char* msg, uint32_t) {
	PRINT_NAME();

	return MarkerCommandSize(msg, true);
}

static uint64_t KYTY_SYSV_ABI MeasureCommandSizeMarker(const char* msg) {
	PRINT_NAME();

	return MarkerCommandSize(msg, false);
}

static uint64_t KYTY_SYSV_ABI MeasureCommandSizePopMarker() {
	PRINT_NAME();

	return sizeof(uint32_t);
}

static uint64_t KYTY_SYSV_ABI CommandBufferGetSize(void* command_buffer) {
	PRINT_NAME();

	if (command_buffer == nullptr) {
		return 0;
	}

	uint32_t size = 0;
	AprShared::ReadGuest(reinterpret_cast<uint64_t>(command_buffer) + COMMAND_BUFFER_SIZE_OFFSET,
	                     &size);
	return size;
}

static uint64_t KYTY_SYSV_ABI CommandBufferGetCurrentOffset(void* command_buffer) {
	PRINT_NAME();

	if (command_buffer == nullptr) {
		return 0;
	}

	uint32_t offset = 0;
	AprShared::ReadGuest(reinterpret_cast<uint64_t>(command_buffer) + COMMAND_BUFFER_OFFSET_OFFSET,
	                     &offset);
	return offset;
}

static int KYTY_SYSV_ABI CommandBufferGetType(void* command_buffer) {
	PRINT_NAME();

	if (command_buffer == nullptr) {
		return 0;
	}

	uint32_t type = 0;
	AprShared::ReadGuest(reinterpret_cast<uint64_t>(command_buffer) + COMMAND_BUFFER_TYPE_OFFSET,
	                     &type);
	return static_cast<int>(type);
}

static void* KYTY_SYSV_ABI CommandBufferGetBufferBaseAddress(void* command_buffer) {
	PRINT_NAME();

	if (command_buffer == nullptr) {
		return nullptr;
	}

	uint64_t buffer = 0;
	AprShared::ReadGuest(reinterpret_cast<uint64_t>(command_buffer) + COMMAND_BUFFER_DATA_OFFSET,
	                     &buffer);
	return reinterpret_cast<void*>(buffer);
}

static uint32_t KYTY_SYSV_ABI CommandBufferGetNumCommands(void* command_buffer) {
	PRINT_NAME();

	if (command_buffer == nullptr) {
		return 0;
	}

	uint32_t num = 0;
	AprShared::ReadGuest(reinterpret_cast<uint64_t>(command_buffer) + COMMAND_BUFFER_NUM_OFFSET,
	                     &num);
	return num;
}

static int AppendNoOpCommand(void* command_buffer, uint64_t size) {
	if (command_buffer == nullptr) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	return AdvanceCommandBuffer(reinterpret_cast<uint64_t>(command_buffer), AlignUp4(size))
	           ? OK
	           : LibKernel::KERNEL_ERROR_EFAULT;
}

static int KYTY_SYSV_ABI CommandBufferWriteKernelEventQueue(void* command_buffer, uint64_t eq,
                                                            uint64_t id, uint64_t data, uint32_t mode) {
	PRINT_NAME();

	if (command_buffer == nullptr) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	return AppendKernelEventRecord(reinterpret_cast<uint64_t>(command_buffer), eq,
	                               static_cast<int32_t>(id), data, (mode&0xffu)!=0)
	           ? OK
	           : LibKernel::KERNEL_ERROR_EFAULT;
}
static int KYTY_SYSV_ABI CommandBufferWriteKernelEventQueueCompletion(void* command_buffer,uint64_t eq,
                                                                    uint64_t id,uint64_t data) {
    return CommandBufferWriteKernelEventQueue(command_buffer,eq,id,data,0);
}

static int KYTY_SYSV_ABI CommandBufferNop(void* command_buffer, uint32_t num_u32) {
	PRINT_NAME();

	if (num_u32 == 0 || num_u32 > 16) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}
	return AppendNoOpCommand(command_buffer, static_cast<uint64_t>(num_u32) * sizeof(uint32_t));
}

static int KYTY_SYSV_ABI CommandBufferNopWithData(void* command_buffer, uint32_t num_u32,
                                                  const uint32_t*) {
	PRINT_NAME();

	if (num_u32 > 15) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}
	return AppendNoOpCommand(command_buffer,
	                         (static_cast<uint64_t>(num_u32) + 1u) * sizeof(uint32_t));
}

static int KYTY_SYSV_ABI CommandBufferConstructNop(void*    command_buffer, uint32_t, const void*,
                                                   uint32_t bytes, const uint32_t*) {
	PRINT_NAME();

	return AppendNoOpCommand(command_buffer, sizeof(uint32_t) + bytes);
}

static int KYTY_SYSV_ABI CommandBufferConstructMarker(void*       command_buffer, uint32_t,
                                                      const char* msg, const uint32_t* color) {
	PRINT_NAME();

	return AppendNoOpCommand(command_buffer, MarkerCommandSize(msg, color != nullptr));
}

static int KYTY_SYSV_ABI CommandBufferSetMarker(void* command_buffer, const char* msg) {
	PRINT_NAME();

	return AppendNoOpCommand(command_buffer, MarkerCommandSize(msg, false));
}

static int KYTY_SYSV_ABI CommandBufferSetMarkerWithColor(void* command_buffer, const char* msg,
                                                         uint32_t) {
	PRINT_NAME();

	return AppendNoOpCommand(command_buffer, MarkerCommandSize(msg, true));
}

static int KYTY_SYSV_ABI CommandBufferPushMarker(void* command_buffer, const char* msg) {
	PRINT_NAME();

	return AppendNoOpCommand(command_buffer, MarkerCommandSize(msg, false));
}

static int KYTY_SYSV_ABI CommandBufferPushMarkerWithColor(void* command_buffer, const char* msg,
                                                          uint32_t) {
	PRINT_NAME();

	return AppendNoOpCommand(command_buffer, MarkerCommandSize(msg, true));
}

static int KYTY_SYSV_ABI CommandBufferPopMarker(void* command_buffer) {
	PRINT_NAME();

	return AppendNoOpCommand(command_buffer, sizeof(uint32_t));
}

static int KYTY_SYSV_ABI CommandBufferWaitOnAddress(void*              command_buffer,
                                                    volatile uint64_t* address, uint64_t value,
                                                    uint8_t compare, uint8_t flush) {
	PRINT_NAME();
	if (command_buffer == nullptr || address == nullptr ||
	    (reinterpret_cast<uint64_t>(address) & 0xffff000000000007ull) != 0 || compare > 6 || flush > 1) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}
	return AppendCommandRecord(reinterpret_cast<uint64_t>(command_buffer),
	                           CommandBufferState::WaitCommand {
	                               reinterpret_cast<uint64_t>(address), value, compare, false},
	                           WaitAddressRecordSize(value))
	           ? OK
	           : LibKernel::KERNEL_ERROR_EBUSY;
}

static int KYTY_SYSV_ABI CommandBufferWaitOnCounter(void* command_buffer, uint8_t index,
                                                    uint8_t access, uint64_t value, uint8_t compare,
                                                    uint8_t mask_op, uint64_t, uint8_t flush) {
	PRINT_NAME();

	if (command_buffer == nullptr || access > 7 || compare > 6 || mask_op > 1 || flush > 1) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}
	EXIT_NOT_IMPLEMENTED(access != 1 || mask_op != 0 || flush != 0 || value > UINT32_MAX);
	return AppendCommandRecord(reinterpret_cast<uint64_t>(command_buffer),
	                           CommandBufferState::WaitCommand {index, value, compare, true},
	                           WaitCounterRecordSize(access,value,mask_op,0))
	           ? OK
	           : LibKernel::KERNEL_ERROR_EBUSY;
}

static int AppendWriteAddressCommand(void* command_buffer, volatile uint64_t* address,
                                     uint64_t value, uint64_t record_size) {
	if (command_buffer == nullptr || address == nullptr ||
	    (reinterpret_cast<uint64_t>(address) & 7) != 0) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}
	return AppendCommandRecord(
	           reinterpret_cast<uint64_t>(command_buffer),
	           CommandBufferState::WriteAddressCommand {reinterpret_cast<uint64_t>(address), value},
	           record_size)
	           ? OK
	           : LibKernel::KERNEL_ERROR_EBUSY;
}

static int KYTY_SYSV_ABI CommandBufferWriteAddress(void* command_buffer, volatile uint64_t* address,
                                                   uint64_t value, uint32_t) {
	PRINT_NAME();

	return AppendWriteAddressCommand(command_buffer, address, value, WriteAddressRecordSize(value));
}

static int KYTY_SYSV_ABI CommandBufferWriteAddressOnCompletion(void*              command_buffer,
                                                               volatile uint64_t* address,
                                                               uint64_t           value) {
	PRINT_NAME();

	return AppendWriteAddressCommand(command_buffer, address, value, WriteAddressRecordSize(value));
}

static int KYTY_SYSV_ABI CommandBufferWriteCounter(void* command_buffer, uint8_t index,
                                                   uint8_t access, uint64_t value,
                                                   uint8_t operation, uint32_t mode) {
	PRINT_NAME();

	if (command_buffer == nullptr || index >= 128 || access > 7 || operation > 4 || mode > 1) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}
	EXIT_NOT_IMPLEMENTED(access != 1 || operation != 0 || mode != 0);
	return AppendCommandRecord(reinterpret_cast<uint64_t>(command_buffer),
	                           CommandBufferState::WriteCounterCommand {
	                               index, static_cast<uint32_t>(value)},
	                           WriteCounterRecordSize(access,value,operation))
	           ? OK
	           : LibKernel::KERNEL_ERROR_EBUSY;
}

// Writes `value` to counter `index` once the commands before it are done (the engine runs them in order); a stream of
// the other engine can wait for it (CommandBufferWaitOnCounter).
static int KYTY_SYSV_ABI CommandBufferWriteCounterOnCompletion(void* command_buffer, uint8_t index, uint32_t value) {
	PRINT_NAME();

	if (command_buffer == nullptr) {
		return LibKernel::KERNEL_ERROR_EPERM;
	}
	if (!IsApplicationCounter(index)) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}
	uint32_t type = 0;
	if (!AprShared::ReadGuest(reinterpret_cast<uint64_t>(command_buffer) + COMMAND_BUFFER_TYPE_OFFSET, &type)) {
		return LibKernel::KERNEL_ERROR_EFAULT;
	}
	if ((type & APR_TYPE_MAP_ACTIVE) != 0) {
		return LibKernel::KERNEL_ERROR_EPERM;
	}
	return AppendCommandRecord(reinterpret_cast<uint64_t>(command_buffer), CommandBufferState::WriteCounterCommand {index, value},
	                           WriteCounterOnCompletionRecordSize(value))
	           ? OK
	           : LibKernel::KERNEL_ERROR_EBUSY;
}

static int KYTY_SYSV_ABI CommandBufferWriteAddressFromTimeCounter(void* command_buffer, volatile uint64_t* address, uint32_t mode) {
    PRINT_NAME();
    if(mode>1) return LibKernel::KERNEL_ERROR_EINVAL;
    return AppendWriteAddressCommand(command_buffer,address,uint64_t{0},8);
}

static int KYTY_SYSV_ABI CommandBufferWriteAddressFromTimeCounterOnCompletion(void* command_buffer, volatile uint64_t* address) {
    PRINT_NAME();
    return AppendWriteAddressCommand(command_buffer,address,uint64_t{0},8);
}

static int KYTY_SYSV_ABI CommandBufferWriteAddressFromCounter(void* command_buffer, volatile uint64_t* address, uint8_t index, uint32_t mode) {
    PRINT_NAME();
    if(!command_buffer || !address || (reinterpret_cast<uint64_t>(address)&0xffff000000000007ull) || index>=128 || mode>1) return LibKernel::KERNEL_ERROR_EINVAL;
    return AppendCommandRecord(reinterpret_cast<uint64_t>(command_buffer),
        CommandBufferState::WriteAddressCommand{reinterpret_cast<uint64_t>(address),index,CommandBufferState::WriteAddressCommand::Source::Counter},CounterAddressRecordSize(index)) ? OK : LibKernel::KERNEL_ERROR_EBUSY;
}

static int KYTY_SYSV_ABI CommandBufferWriteAddressFromCounterOnCompletion(void* command_buffer, volatile uint64_t* address, uint8_t index) {
    PRINT_NAME();
    if(!command_buffer || !address || (reinterpret_cast<uint64_t>(address)&0xffff000000000007ull) || index>=128) return LibKernel::KERNEL_ERROR_EINVAL;
    return AppendCommandRecord(reinterpret_cast<uint64_t>(command_buffer),
        CommandBufferState::WriteAddressCommand{reinterpret_cast<uint64_t>(address),index,CommandBufferState::WriteAddressCommand::Source::Counter},CounterAddressRecordSize(index)) ? OK : LibKernel::KERNEL_ERROR_EBUSY;
}

static int KYTY_SYSV_ABI CommandBufferWriteAddressFromCounterPair(void* command_buffer, volatile uint64_t* address, uint8_t index, uint32_t mode) {
    PRINT_NAME();
    if(!command_buffer || !address || (reinterpret_cast<uint64_t>(address)&0xffff000000000007ull) || index>=128 || (index&1u) || mode>1) return LibKernel::KERNEL_ERROR_EINVAL;
    return AppendCommandRecord(reinterpret_cast<uint64_t>(command_buffer),
        CommandBufferState::WriteAddressCommand{reinterpret_cast<uint64_t>(address),index,CommandBufferState::WriteAddressCommand::Source::CounterPair},CounterAddressRecordSize(index)) ? OK : LibKernel::KERNEL_ERROR_EBUSY;
}

static int KYTY_SYSV_ABI CommandBufferWriteAddressFromCounterPairOnCompletion(void* command_buffer, volatile uint64_t* address, uint8_t index) {
    PRINT_NAME();
    if(!command_buffer || !address || (reinterpret_cast<uint64_t>(address)&0xffff000000000007ull) || index>=128 || (index&1u)) return LibKernel::KERNEL_ERROR_EINVAL;
    return AppendCommandRecord(reinterpret_cast<uint64_t>(command_buffer),
        CommandBufferState::WriteAddressCommand{reinterpret_cast<uint64_t>(address),index,CommandBufferState::WriteAddressCommand::Source::CounterPair},CounterAddressRecordSize(index)) ? OK : LibKernel::KERNEL_ERROR_EBUSY;
}

static int KYTY_SYSV_ABI AprCommandBufferReadFileGather(void*    command_buffer, uint64_t, uint64_t,
                                                        uint64_t size, uint64_t file_offset) {
	PRINT_NAME();

	if (command_buffer == nullptr || !IsValidAprReadSize(size) ||
	    !IsValidAprFileOffset(file_offset)) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	CommandBufferState state {};
	const auto         command_buffer_addr = reinterpret_cast<uint64_t>(command_buffer);
	if (!TryGetCommandBufferState(command_buffer_addr, &state)) {
		return LibKernel::KERNEL_ERROR_EFAULT;
	}
	if (!state.gather_scatter_valid ||
	    !IsValidAprReadRange(state.gather_scatter_destination, size)) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	return AppendReadFileRecord(command_buffer_addr, 0x18, state.gather_scatter_file_id,
	                            state.gather_scatter_destination, size, file_offset,
	                            AprReadGatherRecordSize(file_offset))
	           ? OK
	           : LibKernel::KERNEL_ERROR_EFAULT;
}

static int KYTY_SYSV_ABI AprCommandBufferReadFileScatter(void* command_buffer, uint64_t, uint64_t,
                                                         void* destination, uint64_t size) {
	PRINT_NAME();

	const auto destination_addr = reinterpret_cast<uint64_t>(destination);
	if (command_buffer == nullptr || !IsValidAprReadRange(destination_addr, size)) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	CommandBufferState state {};
	const auto         command_buffer_addr = reinterpret_cast<uint64_t>(command_buffer);
	if (!TryGetCommandBufferState(command_buffer_addr, &state)) {
		return LibKernel::KERNEL_ERROR_EFAULT;
	}
	if (!state.gather_scatter_valid || !IsValidAprFileOffset(state.gather_scatter_file_offset)) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	return AppendReadFileRecord(command_buffer_addr, 0x19, state.gather_scatter_file_id,
	                            destination_addr, size, state.gather_scatter_file_offset,
	                            READ_SCATTER_RECORD_SIZE)
	           ? OK
	           : LibKernel::KERNEL_ERROR_EFAULT;
}

static int KYTY_SYSV_ABI AprCommandBufferReadFileGatherScatter(void* command_buffer, uint64_t,
                                                               uint64_t, void* destination,
                                                               uint64_t size,
                                                               uint64_t file_offset) {
	PRINT_NAME();

	const auto destination_addr = reinterpret_cast<uint64_t>(destination);
	if (command_buffer == nullptr || !IsValidAprReadRange(destination_addr, size) ||
	    !IsValidAprFileOffset(file_offset)) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	CommandBufferState state {};
	const auto         command_buffer_addr = reinterpret_cast<uint64_t>(command_buffer);
	if (!TryGetCommandBufferState(command_buffer_addr, &state)) {
		return LibKernel::KERNEL_ERROR_EFAULT;
	}
	if (!state.gather_scatter_valid) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	return AppendReadFileRecord(command_buffer_addr, 0x1a, state.gather_scatter_file_id,
	                            destination_addr, size, file_offset,
	                            AprReadGatherScatterRecordSize(file_offset))
	           ? OK
	           : LibKernel::KERNEL_ERROR_EFAULT;
}

static int KYTY_SYSV_ABI AprCommandBufferResetGatherScatterState(void* command_buffer, uint64_t,
                                                                 uint64_t) {
	PRINT_NAME();

	if (command_buffer == nullptr) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	const auto command_buffer_addr = reinterpret_cast<uint64_t>(command_buffer);
	if (!AdvanceCommandBuffer(command_buffer_addr, RESET_GATHER_SCATTER_SIZE,0x2fu)) {
		return LibKernel::KERNEL_ERROR_EFAULT;
	}

	std::scoped_lock lock(g_command_buffer_mutex);
	auto             it = g_command_buffers.find(command_buffer_addr);
	if (it != g_command_buffers.end()) {
		it->second.gather_scatter_valid       = false;
		it->second.gather_scatter_file_id     = 0;
		it->second.gather_scatter_destination = 0;
		it->second.gather_scatter_file_offset = 0;
	}
	UpdateCommandBufferTypeFlags(command_buffer_addr, 0, APR_TYPE_GATHER_SCATTER_VALID);
	return OK;
}

static int KYTY_SYSV_ABI AprCommandBufferMapBegin(void* command_buffer, uint64_t va, uint64_t size,
                                                  int32_t type, int32_t prot) {
    if (!command_buffer || !ValidateAmmMapArgs(va,size)) return LibKernel::KERNEL_ERROR_EINVAL;
    CommandBufferState::AmmMapCommand command {};
    command.kind=AmmCommandKind::MapAuto; command.va=va; command.size=size; command.type=type; command.prot=prot;
    if (!AppendCommandRecord(reinterpret_cast<uint64_t>(command_buffer),command,APR_MAP_BEGIN_RECORD_SIZE))
        return LibKernel::KERNEL_ERROR_EFAULT;
    UpdateCommandBufferTypeFlags(reinterpret_cast<uint64_t>(command_buffer),APR_TYPE_MAP_ACTIVE,0);

    return OK;
}
static int KYTY_SYSV_ABI AprCommandBufferMapDirectBegin(void* command_buffer, uint64_t va,
                                                        uint64_t dmem_offset, uint64_t size,
                                                        int32_t type, int32_t prot) {
    if (!command_buffer || !ValidateAmmMapArgs(va,size) || (dmem_offset & (AMM_PAGE_SIZE-1)))
        return LibKernel::KERNEL_ERROR_EINVAL;
    CommandBufferState::AmmMapCommand command {};
    command.kind=AmmCommandKind::MapDirect; command.va=va; command.size=size; command.type=type; command.prot=prot; command.dmem_offset=dmem_offset;
    if (!AppendCommandRecord(reinterpret_cast<uint64_t>(command_buffer),command,APR_MAP_DIRECT_BEGIN_SIZE))
        return LibKernel::KERNEL_ERROR_EFAULT;
    UpdateCommandBufferTypeFlags(reinterpret_cast<uint64_t>(command_buffer),APR_TYPE_MAP_ACTIVE,0);

    return OK;
}

static int KYTY_SYSV_ABI AprCommandBufferMapEnd(void* command_buffer) {
	PRINT_NAME();

	if (command_buffer == nullptr) {
		return LibKernel::KERNEL_ERROR_EPERM;
	}

	uint32_t   type                = 0;
	const auto command_buffer_addr = reinterpret_cast<uint64_t>(command_buffer);
	if (!AprShared::ReadGuest(command_buffer_addr + COMMAND_BUFFER_TYPE_OFFSET, &type)) {
		return LibKernel::KERNEL_ERROR_EFAULT;
	}
	if ((type & APR_TYPE_MAP_ACTIVE) == 0) {
		return LibKernel::KERNEL_ERROR_EPERM;
	}

	if (AppendNoOpCommand(command_buffer, APR_MAP_END_RECORD_SIZE) != OK) {
		return LibKernel::KERNEL_ERROR_EFAULT;
	}

	UpdateCommandBufferTypeFlags(command_buffer_addr, 0, APR_TYPE_MAP_ACTIVE);
	return OK;
}

static int KYTY_SYSV_ABI AmmCommandBufferMap(void* command_buffer, uint64_t va, uint64_t size,
                                             int32_t type, int32_t prot) {
	PRINT_NAME();

	if (command_buffer == nullptr || !ValidateAmmMapArgs(va, size)) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	CommandBufferState::AmmMapCommand command {};
	command.kind = AmmCommandKind::MapAuto;
	command.va   = va;
	command.size = size;
	command.type = type;
	command.prot = prot;

	return AppendCommandRecord(reinterpret_cast<uint64_t>(command_buffer), command,
	                           AMM_MAP_RECORD_SIZE)
	           ? OK
	           : LibKernel::KERNEL_ERROR_EBUSY;
}

static int KYTY_SYSV_ABI AmmCommandBufferMapWithGpuMaskId(void* command_buffer, uint64_t va,
                                                          uint64_t size, int32_t type, int32_t prot,
                                                          uint8_t gpu_mask_id) {
	PRINT_NAME();

	if (command_buffer == nullptr || !ValidateAmmMapArgs(va, size)) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	CommandBufferState::AmmMapCommand command {};
	command.kind        = AmmCommandKind::MapAuto;
	command.va          = va;
	command.size        = size;
	command.type        = type;
	command.prot        = prot;
	command.gpu_mask_id = gpu_mask_id;

	return AppendCommandRecord(reinterpret_cast<uint64_t>(command_buffer), command,
	                           AMM_MAP_RECORD_SIZE)
	           ? OK
	           : LibKernel::KERNEL_ERROR_EBUSY;
}

static int KYTY_SYSV_ABI AmmCommandBufferMapDirect(void* command_buffer, uint64_t va,
                                                   uint64_t dmem_offset, uint64_t size,
                                                   int32_t type, int32_t prot) {
	PRINT_NAME();

	if (command_buffer == nullptr || !ValidateAmmMapArgs(va, size) ||
	    (dmem_offset & (AMM_PAGE_SIZE - 1u)) != 0) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	CommandBufferState::AmmMapCommand command {};
	command.kind        = AmmCommandKind::MapDirect;
	command.va          = va;
	command.dmem_offset = dmem_offset;
	command.size        = size;
	command.type        = type;
	command.prot        = prot;

	return AppendCommandRecord(reinterpret_cast<uint64_t>(command_buffer), command,
	                           AMM_MAP_DIRECT_RECORD_SIZE)
	           ? OK
	           : LibKernel::KERNEL_ERROR_EBUSY;
}

static int KYTY_SYSV_ABI AmmCommandBufferMapDirectWithGpuMaskId(void* command_buffer, uint64_t va,
                                                                uint64_t dmem_offset, uint64_t size,
                                                                int32_t type, int32_t prot,
                                                                uint8_t gpu_mask_id) {
	PRINT_NAME();

	if (command_buffer == nullptr || !ValidateAmmMapArgs(va, size) ||
	    (dmem_offset & (AMM_PAGE_SIZE - 1u)) != 0) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	CommandBufferState::AmmMapCommand command {};
	command.kind        = AmmCommandKind::MapDirect;
	command.va          = va;
	command.dmem_offset = dmem_offset;
	command.size        = size;
	command.type        = type;
	command.prot        = prot;
	command.gpu_mask_id = gpu_mask_id;

	return AppendCommandRecord(reinterpret_cast<uint64_t>(command_buffer), command,
	                           AMM_MAP_DIRECT_RECORD_SIZE)
	           ? OK
	           : LibKernel::KERNEL_ERROR_EBUSY;
}

static int KYTY_SYSV_ABI AmmCommandBufferUnmap(void* command_buffer, uint64_t va, uint64_t size) {
	PRINT_NAME();

	if (command_buffer == nullptr || !ValidateAmmMapArgs(va, size)) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	CommandBufferState::AmmMapCommand command {};
	command.kind = AmmCommandKind::Unmap;
	command.va   = va;
	command.size = size;

	return AppendCommandRecord(reinterpret_cast<uint64_t>(command_buffer), command,
	                           AMM_UNMAP_RECORD_SIZE)
	           ? OK
	           : LibKernel::KERNEL_ERROR_EBUSY;
}

static int AppendAmmPrtCommand(void* command_buffer, AmmCommandKind kind, uint64_t va,
                               uint64_t size, int32_t type, int32_t prot, uint64_t record_size) {
	if (command_buffer == nullptr || !ValidateAmmMapArgs(va, size)) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	CommandBufferState::AmmMapCommand command {};
	command.kind = kind;
	command.va   = va;
	command.size = size;
	command.type = type;
	command.prot = prot;

	return AppendCommandRecord(reinterpret_cast<uint64_t>(command_buffer), command, record_size)
	           ? OK
	           : LibKernel::KERNEL_ERROR_EBUSY;
}

static int KYTY_SYSV_ABI AmmCommandBufferMapAsPrt(void* command_buffer, uint64_t va,
                                                  uint64_t size) {
	PRINT_NAME();

	return AppendAmmPrtCommand(command_buffer, AmmCommandKind::MapPrt, va, size, 0, 0,
	                           AMM_MAP_PRT_RECORD_SIZE);
}

static int KYTY_SYSV_ABI AmmCommandBufferAllocatePaForPrt(void* command_buffer, uint64_t va,
                                                          uint64_t size, int32_t type,
                                                          int32_t prot) {
	PRINT_NAME();

	if ((prot & ~AMM_PRT_PROT_MASK) != 0) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}
	return AppendAmmPrtCommand(command_buffer, AmmCommandKind::AllocatePrt, va, size, type, prot,
	                           AMM_ALLOCATE_PRT_RECORD_SIZE);
}

static int KYTY_SYSV_ABI AmmCommandBufferUnmapToPrt(void* command_buffer, uint64_t va,
                                                    uint64_t size) {
	PRINT_NAME();

	return AppendAmmPrtCommand(command_buffer, AmmCommandKind::UnmapToPrt, va, size, 0, 0,
	                           AMM_UNMAP_TO_PRT_RECORD_SIZE);
}

static int KYTY_SYSV_ABI AmmCommandBufferRemapIntoPrt(void* command_buffer, uint64_t va, uint64_t old_va,
                                                      uint64_t size, int32_t prot, int32_t prot_mask) {
	PRINT_NAME();

	if (command_buffer == nullptr || (prot & PROT_CPU_EXEC) != 0 ||
	    LibKernel::Memory::KernelWriteRemapIntoPrtCommand(nullptr, va, old_va, size, prot, prot_mask, nullptr) != OK) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	CommandBufferState::AmmMapCommand command {};
	command.kind   = AmmCommandKind::RemapIntoPrt;
	command.va     = va;
	command.old_va = old_va;
	command.size   = size;
	command.prot   = prot;

	return AppendCommandRecord(reinterpret_cast<uint64_t>(command_buffer), command, AMM_REMAP_INTO_PRT_RECORD_SIZE)
	           ? OK
	           : LibKernel::KERNEL_ERROR_EBUSY;
}

static int KYTY_SYSV_ABI AmmGiveDirectMemory(int64_t search_start, int64_t search_end,
                                             uint64_t size, uint64_t align, int32_t usage,
                                             int64_t* dmem_offset) {
	PRINT_NAME();

	constexpr uint64_t block_size = 0x200000;
	if (dmem_offset == nullptr || size == 0 || (size & (block_size - 1)) != 0 ||
	    (align & (block_size - 1)) != 0 || (usage != AMM_USAGE_DIRECT && usage != AMM_USAGE_AUTO)) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	return LibKernel::Memory::AllocateDirectMemory(search_start, search_end, size,
	                                               align != 0 ? align : block_size, 0, dmem_offset,
	                                               usage == AMM_USAGE_AUTO);
}

static void KYTY_SYSV_ABI AmmGetVirtualAddressRanges(uint64_t* va_start, uint64_t* va_end,
                                                     uint64_t* multimap_va_start,
                                                     uint64_t* multimap_va_end) {
	PRINT_NAME();

	constexpr auto end = LibKernel::Memory::kExtendedMemoryBase + LibKernel::Memory::kExtendedMemorySize;
	if (va_start != nullptr) {
		AprShared::WriteGuest(reinterpret_cast<uint64_t>(va_start), LibKernel::Memory::kExtendedMemoryBase);
	}
	if (va_end != nullptr) {
		AprShared::WriteGuest(reinterpret_cast<uint64_t>(va_end), end);
	}
	if (multimap_va_start != nullptr) {
		AprShared::WriteGuest(reinterpret_cast<uint64_t>(multimap_va_start), end);
	}
	if (multimap_va_end != nullptr) {
		AprShared::WriteGuest(reinterpret_cast<uint64_t>(multimap_va_end), end);
	}
}

static int KYTY_SYSV_ABI AmmGetUsageStatsData(AmmUsageStatsData* stats) {
	PRINT_NAME();

	if (stats == nullptr || stats->size_in_bytes > sizeof(AmmUsageStatsData)) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}

	AmmUsageStatsData out {};
	out.size_in_bytes               = stats->size_in_bytes;
	out.num_page_table_pool_entries = 512;
	out.ring_idle_flags             = 0x7;
	const auto write_size           = std::min<uint64_t>(stats->size_in_bytes, sizeof(out));
	return AprShared::WriteGuestBytes(reinterpret_cast<uint64_t>(stats), &out, write_size)
	           ? OK
	           : LibKernel::KERNEL_ERROR_EFAULT;
}

static int KYTY_SYSV_ABI AmmSetPageTablePoolOccupancyNotificationThreshold(uint32_t) {
	PRINT_NAME();

	return OK;
}

static int KYTY_SYSV_ABI AmmSubmitCommandBuffer(void* command_buffer_base, uint32_t bytes,
                                                uint32_t priority) {
	PRINT_NAME();
	return QueueCommandBuffer(Engine::Amm, reinterpret_cast<uint64_t>(command_buffer_base), bytes,
	                          priority, nullptr, nullptr);
}

static int KYTY_SYSV_ABI AmmSubmitCommandBufferAndGetId(void* command_buffer_base, uint32_t bytes,
                                                        uint32_t  priority,
                                                        uint32_t* out_submission_id) {
	PRINT_NAME();
	if (out_submission_id == nullptr) {
		return LibKernel::KERNEL_ERROR_EINVAL;
	}
	return QueueCommandBuffer(Engine::Amm, reinterpret_cast<uint64_t>(command_buffer_base), bytes,
	                          priority, nullptr, out_submission_id);
}

static int KYTY_SYSV_ABI AmmSubmitCommandBufferAndGetResult(void*    command_buffer_base,
                                                            uint32_t bytes, uint32_t priority,
                                                            void*     result,
                                                            uint32_t* out_submission_id) {
	PRINT_NAME();
	return QueueCommandBuffer(Engine::Amm, reinterpret_cast<uint64_t>(command_buffer_base), bytes,
	                          priority, result, out_submission_id);
}

static int KYTY_SYSV_ABI AmmWaitCommandBufferCompletion(uint32_t submission_id) {
	PRINT_NAME();
	return AprShared::CompleteSubmission(submission_id) ? OK : LibKernel::KERNEL_ERROR_ESRCH;
}

} // namespace Ampr

LIB_DEFINE(InitAmpr_1) {
	LIB_FUNC("8aI7R7WaOlc", Ampr::CommandBufferConstructor);
	LIB_FUNC("a8uLzYY--tM", Ampr::AprCommandBufferConstructor);
	LIB_FUNC("Qs1xtplKo0U", Ampr::AprCommandBufferDestructor);
	LIB_FUNC("GuchCTefuZw", Ampr::CommandBufferDestructor);
	LIB_FUNC("N-FSPA4S3nI", Ampr::CommandBufferSetBuffer);
	LIB_FUNC("baQO9ez2gL4", Ampr::CommandBufferReset);
	LIB_FUNC("ULvXMDz56po", Ampr::CommandBufferClearBuffer);
	LIB_FUNC("VEDMaQmJZng", Ampr::CommandBufferGetType);
	LIB_FUNC("RPCAhx-aabE", Ampr::CommandBufferGetBufferBaseAddress);
	LIB_FUNC("gzndltBEzWc", Ampr::CommandBufferGetNumCommands);
	LIB_FUNC("GmOguNIsuKk", Ampr::CommandBufferConstructNop);
	LIB_FUNC("tNn5WBkta60", Ampr::CommandBufferNop);
	LIB_FUNC("pFQ9UHpO52s", Ampr::CommandBufferNopWithData);
	LIB_FUNC("4UkZbYKVF7c", Ampr::CommandBufferConstructMarker);
	LIB_FUNC("sWbST0oQKsc", Ampr::CommandBufferSetMarkerWithColor);
	LIB_FUNC("4quckD2y7Pg", Ampr::CommandBufferSetMarker);
	LIB_FUNC("f12ObAMEi9A", Ampr::CommandBufferPushMarkerWithColor);
	LIB_FUNC("dXPaz65HNmk", Ampr::CommandBufferPushMarker);
	LIB_FUNC("mv0O8Zg0woU", Ampr::CommandBufferPopMarker);
	LIB_FUNC("DLfoNxTFNVk", Ampr::CommandBufferWaitOnAddress);
	LIB_FUNC("V7GQTEeUfhw", Ampr::CommandBufferWaitOnAddress);
	LIB_FUNC("cQb8Zr8Q0Y0", Ampr::CommandBufferWaitOnCounter);
	LIB_FUNC("j0+3uJMxYJY", Ampr::CommandBufferWriteAddress);
	LIB_FUNC("sJXyWHjP-F8", Ampr::CommandBufferWriteAddressOnCompletion);
	LIB_FUNC("jK+yuYCI7MA", Ampr::CommandBufferWriteCounter);
	LIB_FUNC("3wn42MWTzTs", Ampr::CommandBufferWriteCounterOnCompletion);
	LIB_FUNC("bt3LHR9xjK4", Ampr::CommandBufferWriteAddressFromTimeCounter);
	LIB_FUNC("FI2JD0jAHCs", Ampr::CommandBufferWriteAddressFromTimeCounterOnCompletion);
	LIB_FUNC("t4ExS+SwLjs", Ampr::CommandBufferWriteAddressFromCounter);
	LIB_FUNC("gSF5OsXdfIg", Ampr::CommandBufferWriteAddressFromCounterOnCompletion);
	LIB_FUNC("enZm-6GjWqw", Ampr::CommandBufferWriteAddressFromCounterPair);
	LIB_FUNC("ZLWtNUP6R5E", Ampr::CommandBufferWriteAddressFromCounterPairOnCompletion);
	LIB_FUNC("vWU-odnS+fU", Ampr::MeasureCommandSizeReadFile);
	LIB_FUNC("sSAUCCU1dv4", Ampr::MeasureCommandSizeWriteKernelEventQueue);
	LIB_FUNC("Zi3dBUjgyXI", Ampr::MeasureCommandSizeWriteKernelEventQueue);
	LIB_FUNC("C+IEj+BsAFM", Ampr::MeasureCommandSizeWriteAddress);
	LIB_FUNC("x7SQEXfeovg", Ampr::MeasureTimeAddress);
	LIB_FUNC("32AcaTaBPSY", Ampr::MeasureCounterAddress);
	LIB_FUNC("vxC58+DRk-U", Ampr::MeasureCounterPairAddress);
	LIB_FUNC("4muPEJ-x5N8", Ampr::MeasureCommandSizeWriteCounterOnCompletion);
	LIB_FUNC("0BMj1hgG+kE", Ampr::MeasureWaitAddress);
	LIB_FUNC("jIlc4p5dSD0", Ampr::MeasureWaitAddress);
	LIB_FUNC("ClnsFLLLcss", Ampr::MeasureWaitCounter);
	LIB_FUNC("4fgtGfXDrFc", Ampr::MeasureCommandSizeWriteAddress);
	LIB_FUNC("gAtc79UTt5E", Ampr::MeasureTimeAddress);
	LIB_FUNC("JYd9g9L+TmE", Ampr::MeasureCounterAddress);
	LIB_FUNC("2Hw8gjMdwSY", Ampr::MeasureCounterPairAddress);
	LIB_FUNC("I-Qm+MEso5c", Ampr::MeasureWriteCounter);
	LIB_FUNC("6hbai6KIXkk", Ampr::MeasureAmmCommandSizeMap);
	LIB_FUNC("m+fYyX8oFqw", Ampr::MeasureAmmCommandSizeMapWithGpuMaskId);
	LIB_FUNC("ZFDZoN9IbVU", Ampr::MeasureAmmCommandSizeMapDirect);
	LIB_FUNC("KUjtdPZJo5I", Ampr::MeasureAmmCommandSizeMapDirectWithGpuMaskId);
	LIB_FUNC("Ayg6PIon2wA", Ampr::MeasureAmmCommandSizeUnmap);
	LIB_FUNC("NNIZ-FMyz3M", Ampr::MeasureCommandSizeNop);
	LIB_FUNC("Xp85BP3+BBI", Ampr::MeasureCommandSizeNopWithData);
	LIB_FUNC("qesF88X4DRg", Ampr::MeasureCommandSizeReadFileGather);
	LIB_FUNC("7nXGDGMXSqo", Ampr::MeasureCommandSizeReadFileScatter);
	LIB_FUNC("DXmgc5op8Yw", Ampr::MeasureCommandSizeReadFileGatherScatter);
	LIB_FUNC("rddQYXM0CjM", Ampr::MeasureCommandSizePopMarker);
	LIB_FUNC("kdFImtTD0hc", Ampr::MeasureAprCommandSizeMapBegin);
	LIB_FUNC("qvbdJc7bG+s", Ampr::MeasureAprCommandSizeMapDirectBegin);
	LIB_FUNC("iwTNhyaemnw", Ampr::MeasureCommandSizePopMarker);
	LIB_FUNC("tmfr97+ED5I", Ampr::MeasureCommandSizeMarkerWithColor);
	LIB_FUNC("VGkEj4d6-Kg", Ampr::MeasureCommandSizeMarker);
	LIB_FUNC("3OfeY4pzDV0", Ampr::MeasureCommandSizeMarkerWithColor);
	LIB_FUNC("0RdLmAh7WVo", Ampr::MeasureCommandSizeMarker);
	LIB_FUNC("pbnNnahE8vk", Ampr::MeasureCommandSizePopMarker);
	LIB_FUNC("tZDDEo2tE5k", Ampr::CommandBufferGetSize);
	LIB_FUNC("GnxKOHEawhk", Ampr::CommandBufferGetCurrentOffset);
	LIB_FUNC("H896Pt-yB4I", Ampr::CommandBufferWriteKernelEventQueue);
	LIB_FUNC("o67gODLFpls", Ampr::CommandBufferWriteKernelEventQueueCompletion);
	LIB_FUNC("mQ16-QdKv7k", Ampr::AprCommandBufferReadFile);
	LIB_FUNC("mZSbNJVJpV8", Ampr::AprCommandBufferReadFileGather);
	LIB_FUNC("Jg-AgkdJHkk", Ampr::AprCommandBufferReadFileScatter);
	LIB_FUNC("BVmR1H8l+XI", Ampr::AprCommandBufferReadFileGatherScatter);
	LIB_FUNC("YPxkUDhgoNI", Ampr::AprCommandBufferResetGatherScatterState);
	LIB_FUNC("Eul7AGEpjLo", Ampr::AprCommandBufferMapBegin);
	LIB_FUNC("bFEs0Gs6D2A", Ampr::AprCommandBufferMapDirectBegin);
	LIB_FUNC("X169CE6G3Y4", Ampr::AprCommandBufferMapEnd);
	LIB_FUNC("Q07J7XpvhrU", Ampr::AmmGiveDirectMemory);
	LIB_FUNC("wkQR9+xTFKY", Ampr::AmmGetVirtualAddressRanges);
	LIB_FUNC("KqiWXLgCVe0", Ampr::AmmGetUsageStatsData);
	LIB_FUNC("touqMEt6qXQ", Ampr::AmmSetPageTablePoolOccupancyNotificationThreshold);
	LIB_FUNC("EDq5bqCqYpA", Ampr::AmmCommandBufferConstructor);
	LIB_FUNC("pvUFDOHilnE", Ampr::AmmCommandBufferDestructor);
	LIB_FUNC("JEVYGhDc97M", Ampr::AmmCommandBufferMap);
	LIB_FUNC("ojBkmG7+CgE", Ampr::AmmCommandBufferMapWithGpuMaskId);
	LIB_FUNC("8TBE+9XCZbI", Ampr::AmmCommandBufferMapDirect);
	LIB_FUNC("kOfZlhbVAkc", Ampr::AmmCommandBufferMapDirectWithGpuMaskId);
	LIB_FUNC("M-VFI2DJWQA", Ampr::AmmCommandBufferUnmap);
	LIB_FUNC("ZJCgt+aPHAU", Ampr::AmmCommandBufferMapAsPrt);
	LIB_FUNC("d3lKWPM6odc", Ampr::AmmCommandBufferAllocatePaForPrt);
	LIB_FUNC("3A2X6OCHtnA", Ampr::AmmCommandBufferUnmapToPrt);
	LIB_FUNC("0Xo9g4goDXU", Ampr::AmmCommandBufferRemapIntoPrt);
	LIB_FUNC("lwS-7y3jcBI", Ampr::AmmSubmitCommandBuffer);
	LIB_FUNC("NnKhlMJtIsI", Ampr::AmmSubmitCommandBufferAndGetId);
	LIB_FUNC("OJf3vCckPAM", Ampr::AmmSubmitCommandBufferAndGetResult);
	LIB_FUNC("HXymib4T8gc", Ampr::AmmWaitCommandBufferCompletion);
}

} // namespace LibAmpr

} // namespace Libs

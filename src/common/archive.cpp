#include "common/archive.h"
#include "common/blockReader.h"
#include "common/liveFlags.h"
#include <ctime>
#include <atomic>

#include "common/stringUtils.h"
#ifdef KYTY_ENABLE_PKG
#include "common/pkgArchive.h"
#endif

#include <algorithm>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <optional>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <zarchive/zarchivereader.h>

#if defined(__linux__)
#include <cstdio>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

// POSIX hosts and MinGW's pthread-backed libstdc++ have cancellable condition waits.
// MSVC/ClangCL and MinGW's native Win32 threading backend do not use pthread waits.
#if !defined(_WIN32) || defined(_GLIBCXX_GCC_GTHR_POSIX_H)
#include <pthread.h>
#define KYTY_ARCHIVE_PTHREAD_CANCELLATION
#endif

namespace Common {
static thread_local bool g_archive_host_worker = false;
void SetArchiveHostWorker(bool enabled) { g_archive_host_worker = enabled; }

// KYTY_LOG_STREAMING_TIMING=1: time in the reader (pread + decompress, on this thread or an archive worker) and in the
// copy into the caller's (guest) buffer, summed over every ArchiveFile::Read; libAmpr reports them every 5 s.
namespace {
std::atomic<uint64_t> g_io_read_ns {0}, g_io_copy_ns {0}, g_io_calls {0}, g_io_bytes {0};
bool                  IoTiming() {
    static const bool on = [] {
        const char* v = std::getenv("KYTY_LOG_STREAMING_TIMING");
        return v != nullptr && v[0] == '1';
    }();
    return on;
}
uint64_t IoNowNs() {
	struct timespec t {};
	clock_gettime(CLOCK_MONOTONIC, &t);
	return static_cast<uint64_t>(t.tv_sec) * 1000000000ull + static_cast<uint64_t>(t.tv_nsec);
}
} // namespace
void ArchiveIoStats(uint64_t out[4]) {
	out[0] = g_io_read_ns.load(std::memory_order_relaxed);
	out[1] = g_io_copy_ns.load(std::memory_order_relaxed);
	out[2] = g_io_calls.load(std::memory_order_relaxed);
	out[3] = g_io_bytes.load(std::memory_order_relaxed);
}

// Backends expose immutable metadata and offset-based reads. Cursor management, path routing,
// reader lifetime and the host-stack worker are shared by every archive format.
class ArchiveReader {
public:
	struct Entry {
		uint64_t id;
		uint64_t size;
		bool     is_file;
	};

	virtual ~ArchiveReader()                                                       = default;
	virtual std::optional<Entry>        Find(std::string_view member)              = 0;
	virtual std::vector<File::DirEntry> List(std::string_view member)              = 0;
	virtual uint64_t Read(uint64_t id, uint64_t offset, uint32_t size, void* data) = 0;
	// As Read, with the title's memory as `data`: only the calling thread's own stores go there, never the kernel's (which
	// cannot take the fault of a page Kyty write-protects), and nothing is held while they do. nullopt, and nothing done:
	// this archive's reads go through a buffer.
	virtual std::optional<uint64_t> ReadInPlace(uint64_t /*id*/, uint64_t /*offset*/, uint32_t /*size*/, void* /*data*/) { return {}; }
	// Where in one of the archive's blocks the file begins, and the size of these; 0: the archive has no blocks.
	virtual uint32_t BlockSize(uint64_t /*id*/, uint32_t* /*phase*/) const { return 0; }
};

namespace {

// How a .zar is read (Linux; elsewhere always as with 0). Both live, for comparing them within one session:
// KYTY_ZAR_DIRECT=1 (default): common/blockReader.h: one request to the disk for a read, past the page cache.
//   0: ZArchiveReader's own way, through the page cache and block by block.
// KYTY_ZAR_IN_PLACE=1 (default, with the above): what Kyty's own reading threads (the APR engine's) read is unpacked in
//   the title's memory. 0: into a buffer, and copied. Unpacking reads back what it wrote, so the experiments that make
//   the title's memory write-combined (KYTY_NATIVE_GPU_GARLIC, KYTY_NATIVE_GPU_BO_USWC) mean 0.
const Live::Int g_zar_direct("KYTY_ZAR_DIRECT", 1);
const Live::Int g_zar_in_place("KYTY_ZAR_IN_PLACE", 1);

bool TitleMemoryIsCached() {
	static const bool cached = [] {
		const auto on = [](const char* name) {
			const char* const v = std::getenv(name);
			return v != nullptr && v[0] == '1';
		};
		return !on("KYTY_NATIVE_GPU_GARLIC") && !on("KYTY_NATIVE_GPU_BO_USWC");
	}();
	return cached;
}

class ZArchiveReaderBackend final: public ArchiveReader, private BlockReader::Source {
public:
	// KYTY_ZAR_DONTNEED (0: off, the default; 1: on), from David's bf81e0d2a: a .zar of 256 MiB or more gets its own
	// descriptor, and after every 64 MiB read through it the kernel is told to drop the file's page cache
	// (POSIX_FADV_DONTNEED), and once more when the archive is closed. That bounds what the archive keeps in RAM beside
	// the title; re-reads come from the disk again. Not measured on its own.
	ZArchiveReaderBackend(std::unique_ptr<ZArchiveReader> reader, const std::filesystem::path& path)
	    : m_reader(std::move(reader)) {
#if defined(__linux__)
		static const bool on = [] {
			const char* v = std::getenv("KYTY_ZAR_DONTNEED");
			return v != nullptr && v[0] == '1';
		}();
		struct stat st {};
		if (on && ::stat(path.c_str(), &st) == 0 && st.st_size >= (256ll << 20u)) {
			m_cache_fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
			if (m_cache_fd >= 0) {
				std::fprintf(stderr, "archive: %s: page cache dropped every 64 MiB read (KYTY_ZAR_DONTNEED=1)\n",
				             path.filename().string().c_str());
			}
		}
#endif
		m_blocks = BlockReader::Open(path, *this, true);
		if (UseBlocks()) {
			std::fprintf(stderr, "archive: %s: %s, unpacked %s (KYTY_ZAR_DIRECT, KYTY_ZAR_IN_PLACE)\n", path.filename().string().c_str(),
			             m_blocks->Direct() ? "read past the page cache" : "no direct reads here, read through the page cache",
			             InPlace() ? "in the title's memory" : "into a buffer");
		}
	}
	~ZArchiveReaderBackend() override {
#if defined(__linux__)
		if (m_cache_fd >= 0) {
			::posix_fadvise(m_cache_fd, 0, 0, POSIX_FADV_DONTNEED);
			::close(m_cache_fd);
		}
#endif
	}
	ZArchiveReaderBackend(const ZArchiveReaderBackend&)            = delete;
	ZArchiveReaderBackend& operator=(const ZArchiveReaderBackend&) = delete;

	std::optional<Entry> Find(std::string_view member) override {
		const auto node = m_reader->LookUp(member);
		if (node == ZARCHIVE_INVALID_NODE) {
			return {};
		}
		return Entry {node, m_reader->GetFileSize(node), m_reader->IsFile(node)};
	}

	std::vector<File::DirEntry> List(std::string_view member) override {
		const auto node = m_reader->LookUp(member);
		if (!m_reader->IsDirectory(node)) {
			return {};
		}
		const auto count = m_reader->GetDirEntryCount(node);
		if (count > (1u << 20u)) {
			return {};
		}
		std::vector<File::DirEntry> result;
		result.reserve(count);
		for (uint32_t index = 0; index < count; ++index) {
			ZArchiveReader::DirEntry entry {};
			if (m_reader->GetDirEntry(node, index, entry)) {
				result.push_back({std::string(entry.name), entry.isFile});
			}
		}
		return result;
	}

	uint64_t Read(uint64_t id, uint64_t offset, uint32_t size, void* data) override {
		// Both are thread-safe: blocks load in parallel, the cache has its own lock.
		const uint64_t got = UseBlocks() ? ReadBlocks(id, offset, size, data)
		                                 : m_reader->ReadFromFile(static_cast<ZArchiveNodeHandle>(id), offset, size, data);
		DropPageCache(got);
		return got;
	}

	std::optional<uint64_t> ReadInPlace(uint64_t id, uint64_t offset, uint32_t size, void* data) override {
		if (!UseBlocks() || !InPlace()) {
			return {};
		}
		const uint64_t got = ReadBlocks(id, offset, size, data);
		DropPageCache(got);
		return got;
	}

	uint32_t BlockSize(uint64_t id, uint32_t* phase) const override {
		uint64_t begin = 0;
		uint64_t size  = 0;
		if (!UseBlocks() || !m_reader->GetFileRange(static_cast<ZArchiveNodeHandle>(id), &begin, &size)) {
			return 0;
		}
		*phase = static_cast<uint32_t>(begin % BlockReader::kBlock);
		return BlockReader::kBlock;
	}

private:
	bool        UseBlocks() const { return m_blocks != nullptr && g_zar_direct.Get() != 0; }
	static bool InPlace() { return g_zar_in_place.Get() != 0 && TitleMemoryIsCached(); }

	void DropPageCache(uint64_t got) {
#if defined(__linux__)
		if (m_cache_fd >= 0 && got != 0) {
			constexpr uint64_t kDropEvery = 64ull << 20u;
			uint64_t           total      = m_read_since_drop.fetch_add(got, std::memory_order_relaxed) + got;
			if (total >= kDropEvery && m_read_since_drop.compare_exchange_strong(total, 0, std::memory_order_relaxed)) {
				::posix_fadvise(m_cache_fd, 0, 0, POSIX_FADV_DONTNEED);
			}
		}
#else
		(void)got;
#endif
	}

	uint64_t ReadBlocks(uint64_t id, uint64_t offset, uint32_t size, void* data) {
		uint64_t begin  = 0;
		uint64_t length = 0;
		if (!m_reader->GetFileRange(static_cast<ZArchiveNodeHandle>(id), &begin, &length) || offset >= length) {
			return 0;
		}
		return m_blocks->Read(begin + offset, std::min<uint64_t>(size, length - offset), static_cast<uint8_t*>(data));
	}
	// BlockReader::Source
	bool Find(uint64_t block, BlockReader::Packed* packed) const override {
		return m_reader->FindBlock(block, &packed->offset, &packed->size);
	}
	bool Unpack(const uint8_t* packed, uint32_t size, uint8_t* out) const override {
		return m_reader->UnpackBlock(packed, size, out);
	}

	std::unique_ptr<ZArchiveReader> m_reader;
	std::unique_ptr<BlockReader>    m_blocks; // over m_reader's table of blocks
#if defined(__linux__)
	int                   m_cache_fd = -1;
	std::atomic<uint64_t> m_read_since_drop {0};
#endif
};

std::shared_ptr<ArchiveReader> OpenZArchive(const std::filesystem::path& path) {
	auto reader = std::unique_ptr<ZArchiveReader>(ZArchiveReader::OpenFromFile(path));
	return reader ? std::make_shared<ZArchiveReaderBackend>(std::move(reader), path) : nullptr;
}

#ifdef KYTY_ENABLE_PKG
class PkgArchiveReaderBackend final: public ArchiveReader {
public:
	explicit PkgArchiveReaderBackend(std::unique_ptr<PkgArchive> reader)
	    : m_reader(std::move(reader)) {}

	std::optional<Entry> Find(std::string_view member) override {
		const auto entry = m_reader->Find(member);
		if (!entry) {
			return {};
		}
		return Entry {entry->id, entry->size, entry->is_file};
	}

	std::vector<File::DirEntry> List(std::string_view member) override {
		std::vector<File::DirEntry> result;
		for (const auto& entry: m_reader->List(member)) {
			result.push_back({entry.name, entry.is_file});
		}
		return result;
	}

	uint64_t Read(uint64_t id, uint64_t offset, uint32_t size, void* data) override {
		return m_reader->Read(id, offset, size, data);
	}

private:
	std::unique_ptr<PkgArchive> m_reader;
};

std::shared_ptr<ArchiveReader> OpenPkgArchive(const std::filesystem::path& path) {
	auto reader = PkgArchive::Open(path);
	return reader ? std::make_shared<PkgArchiveReaderBackend>(std::move(reader)) : nullptr;
}

#endif

struct ArchiveFormat {
	std::string_view extension;
	std::shared_ptr<ArchiveReader> (*open)(const std::filesystem::path&);
};

constexpr ArchiveFormat Formats[] = {
    {".zar", OpenZArchive},
#ifdef KYTY_ENABLE_PKG
    {".pkg", OpenPkgArchive},
    {".fpkg", OpenPkgArchive},
#endif
};
using NativeView                  = std::basic_string_view<std::filesystem::path::value_type>;

const ArchiveFormat* FindFormat(NativeView path) {
	for (const auto& format: Formats) {
		if (path.size() < format.extension.size()) {
			continue;
		}
		const auto extension = path.substr(path.size() - format.extension.size());
		if (std::equal(
		        extension.begin(), extension.end(), format.extension.begin(),
		        [](auto a, char b) { return (a >= 'A' && a <= 'Z' ? a + ('a' - 'A') : a) == b; })) {
			return &format;
		}
	}
	return nullptr;
}

size_t FindMarker(NativeView path) {
	// Native files use this check on every operation. The usual path has no marker and allocates
	// nothing.
	for (auto marker = path.find('!'); marker != NativeView::npos;
	     marker      = path.find('!', marker + 1)) {
		if ((marker + 1 == path.size() || path[marker + 1] == '/' || path[marker + 1] == '\\') &&
		    FindFormat(path.substr(0, marker)) != nullptr) {
			return marker;
		}
	}
	return NativeView::npos;
}

struct ParsedPath {
	std::filesystem::path archive;
	std::string           member;
};

std::optional<ParsedPath> ParsePath(const std::filesystem::path& path) {
	const auto& native = path.native();
	const auto  marker = FindMarker(native);
	if (marker == NativeView::npos) {
		return {};
	}
	ParsedPath parsed {.archive = std::filesystem::path(native.substr(0, marker))};
	auto       member = PathToGenericString(std::filesystem::path(native.substr(marker + 1)));
	std::replace(member.begin(), member.end(), '\\', '/');
	std::string_view remaining = member;
	while (!remaining.empty()) {
		const auto separator = remaining.find('/');
		const auto component = remaining.substr(0, separator);
		remaining.remove_prefix(separator == std::string_view::npos ? remaining.size() : separator + 1);
		if (component.empty() || component == ".") {
			continue;
		}
		if (component == "..") {
			if (parsed.member.empty()) {
				return {};
			}
			const auto separator = parsed.member.rfind('/');
			parsed.member.resize(separator == std::string::npos ? 0 : separator);
		} else {
			if (!parsed.member.empty()) {
				parsed.member += '/';
			}
			parsed.member += component;
		}
	}
	return parsed;
}

std::mutex                                                              g_readers_mutex;
std::unordered_map<std::filesystem::path, std::weak_ptr<ArchiveReader>> g_readers;

// Guest stacks can be only 64 KiB. Decompress on an ordinary host stack, then copy into guest
// memory on the caller so GPU-tracked writes use its fault handler. A few workers (the reader loads
// and decompresses blocks in parallel, sharing one block cache) so a streaming title's reads do not
// queue behind each other one 64 KiB block at a time; KYTY_ARCHIVE_IO_THREADS sets how many (1: one
// worker, as before). Requests live on waiting callers.
class ArchiveIoThread {
public:
	static ArchiveIoThread& Instance() {
		// Guest exit can run static destructors while other guest threads are still reading.
		// Keep the worker alive until process termination, as with the guest threads themselves.
		static auto* instance = new ArchiveIoThread;
		return *instance;
	}

	uint64_t Read(ArchiveReader& reader, uint64_t id, uint64_t offset, uint32_t size, void* data) {
		Request          request {reader, id, offset, size, data};
		std::unique_lock lock(m_mutex);
		if (m_last != nullptr) {
			m_last->next = &request;
		} else {
			m_first = &request;
		}
		m_last = &request;
		m_wake.notify_one();
		request.ready.wait(lock, [&] { return request.done; });
		return request.result;
	}

	KYTY_CLASS_NO_COPY(ArchiveIoThread);

private:
	struct Request {
		ArchiveReader&          reader;
		uint64_t                id;
		uint64_t                offset;
		uint32_t                size;
		void*                   data;
		Request*                next   = nullptr;
		uint64_t                result = 0;
		bool                    done   = false;
		std::condition_variable ready {};
	};

	ArchiveIoThread() {
		static const unsigned workers = [] {
			const char* v = std::getenv("KYTY_ARCHIVE_IO_THREADS");
			const int   n = v != nullptr ? std::atoi(v) : 4;
			return static_cast<unsigned>(n < 1 ? 1 : n > 16 ? 16 : n);
		}();
		for (unsigned i = 0; i < workers; i++) {
			std::thread([this] { Loop(); }).detach();
		}
	}

	void Loop() {
		for (;;) {
			Request* request;
			{
				std::unique_lock lock(m_mutex);
				m_wake.wait(lock, [this] { return m_first != nullptr; });
				request = m_first;
				m_first = request->next;
				if (m_first == nullptr) {
					m_last = nullptr;
				}
			}
			const auto result =
			    request->reader.Read(request->id, request->offset, request->size, request->data);
			{
				std::lock_guard lock(m_mutex);
				request->result = result;
				request->done   = true;
				// Notify before releasing the mutex: the waiting caller owns the condition
				// variable.
				request->ready.notify_one();
			}
		}
	}

	std::mutex              m_mutex;
	std::condition_variable m_wake;
	Request*                m_first = nullptr;
	Request*                m_last  = nullptr;
};

} // namespace

struct ArchiveFile::Private {
	std::shared_ptr<ArchiveReader> reader;
	ArchiveReader::Entry           entry;
	uint64_t                       position = 0;
};

ArchiveFile::ArchiveFile(std::unique_ptr<Private> p): m_p(std::move(p)) {}
ArchiveFile::~ArchiveFile() = default;

uint64_t ArchiveFile::Size() const {
	return m_p->entry.size;
}
uint64_t ArchiveFile::Tell() const {
	return m_p->position;
}
bool ArchiveFile::Seek(uint64_t offset) {
	m_p->position = offset;
	return true;
}

void ArchiveFile::Read(void* data, uint32_t size, uint32_t* bytes_read) {
#if defined(KYTY_ARCHIVE_PTHREAD_CANCELLATION)
	// A pending cancellation must not destroy the waiting request or its TLS buffer while the
	// worker still uses them. Restore the caller's state only after the copy is complete.
	int cancellation_state = PTHREAD_CANCEL_ENABLE;
	pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &cancellation_state);
#endif
	constexpr uint32_t                chunk_size = 1u << 20u;
	thread_local std::vector<uint8_t> chunk;
	uint32_t                          read = 0;
	if (data != nullptr && size != 0 && m_p->position < Size()) {
		const auto requested =
		    static_cast<uint32_t>(std::min<uint64_t>(size, Size() - m_p->position));
		// The APR engine's threads: from the disk through the unpacker into the title's memory, no buffer in between.
		const uint64_t io_start = g_archive_host_worker && IoTiming() ? IoNowNs() : 0;
		const auto     in_place = g_archive_host_worker ? m_p->reader->ReadInPlace(m_p->entry.id, m_p->position, requested, data) : std::nullopt;
		if (in_place) {
			read = static_cast<uint32_t>(*in_place);
			m_p->position += read;
			if (io_start != 0) {
				g_io_read_ns.fetch_add(IoNowNs() - io_start, std::memory_order_relaxed);
				g_io_calls.fetch_add(1, std::memory_order_relaxed);
				g_io_bytes.fetch_add(read, std::memory_order_relaxed);
			}
		} else if (chunk.size() < std::min(chunk_size, requested)) {
			chunk.resize(std::min(chunk_size, requested));
		}
		while (!in_place && read < requested) {
			const auto step = std::min(chunk_size, requested - read);
			const uint64_t io_t0 = IoTiming() ? IoNowNs() : 0;
            // Keep decompression into host TLS staging, and keep the copy on the caller.
            // Avoid a second worker queue only when the caller owns a host stack.
            const auto got = g_archive_host_worker
                ? m_p->reader->Read(m_p->entry.id, m_p->position, step, chunk.data())
                : ArchiveIoThread::Instance().Read(*m_p->reader, m_p->entry.id,
                                                   m_p->position, step, chunk.data());
			if (got == 0 || got > step) {
				break;
			}
			const uint64_t io_t1 = io_t0 != 0 ? IoNowNs() : 0;
			std::memcpy(static_cast<uint8_t*>(data) + read, chunk.data(), got);
			if (io_t0 != 0) {
				const uint64_t io_t2 = IoNowNs();
				g_io_read_ns.fetch_add(io_t1 - io_t0, std::memory_order_relaxed);
				g_io_copy_ns.fetch_add(io_t2 - io_t1, std::memory_order_relaxed);
				g_io_calls.fetch_add(1, std::memory_order_relaxed);
				g_io_bytes.fetch_add(got, std::memory_order_relaxed);
			}
			read += static_cast<uint32_t>(got);
			m_p->position += got;
			if (got < step) {
				break;
			}
		}
	}
	if (bytes_read != nullptr) {
		*bytes_read = read;
	}
#if defined(KYTY_ARCHIVE_PTHREAD_CANCELLATION)
	pthread_setcancelstate(cancellation_state, nullptr);
#endif
}

std::filesystem::path MakeArchivePath(const std::filesystem::path& archive,
                                      const std::filesystem::path& member) {
	auto root = archive;
	root += "!";
	return member.empty() ? root : root / member.relative_path();
}

bool IsSupportedArchive(const std::filesystem::path& path) {
	return FindFormat(path.native()) != nullptr;
}

bool IsArchivePath(const std::filesystem::path& path) {
	return FindMarker(path.native()) != NativeView::npos;
}

std::filesystem::path GetArchiveHostPath(const std::filesystem::path& path) {
	const auto marker = FindMarker(path.native());
	return marker == NativeView::npos ? std::filesystem::path {}
	                                  : std::filesystem::path(path.native().substr(0, marker));
}

std::shared_ptr<ArchiveReader> OpenArchive(const std::filesystem::path& path) {
	const auto  archive = IsArchivePath(path) ? GetArchiveHostPath(path) : path;
	const auto* format  = FindFormat(archive.native());
	if (format == nullptr) {
		return {};
	}
	std::error_code error;
	auto            key = std::filesystem::absolute(archive, error);
	if (error) {
		return {};
	}
	{
		std::lock_guard lock(g_readers_mutex);
		if (auto it = g_readers.find(key); it != g_readers.end()) {
			if (auto reader = it->second.lock()) {
				return reader;
			}
		}
	}
	// Do not hold the cache mutex while opening an unrelated archive from disk.
	auto reader = format->open(archive);
	if (reader == nullptr) {
		return {};
	}
	std::lock_guard lock(g_readers_mutex);
	std::erase_if(g_readers, [](const auto& entry) { return entry.second.expired(); });
	auto& cached = g_readers[key];
	if (auto existing = cached.lock()) {
		return existing;
	}
	cached = reader;
	return reader;
}

std::optional<File::Info> GetArchiveInfo(const std::filesystem::path& path) {
	const auto parsed = ParsePath(path);
	if (parsed) {
		if (auto reader = OpenArchive(parsed->archive)) {
			if (auto entry = reader->Find(parsed->member)) {
				return File::Info {entry->is_file, entry->size};
			}
		}
	}
	return {};
}

uint32_t GetArchiveBlocks(const std::filesystem::path& path, uint32_t* phase) {
	*phase = 0;
	if (const auto parsed = ParsePath(path)) {
		if (auto reader = OpenArchive(parsed->archive)) {
			if (const auto entry = reader->Find(parsed->member); entry && entry->is_file) {
				return reader->BlockSize(entry->id, phase);
			}
		}
	}
	return 0;
}

std::vector<File::DirEntry> GetArchiveDirEntries(const std::filesystem::path& path) {
	const auto parsed = ParsePath(path);
	if (parsed) {
		if (auto reader = OpenArchive(parsed->archive)) {
			return reader->List(parsed->member);
		}
	}
	return {};
}

std::unique_ptr<ArchiveFile> OpenArchiveFile(const std::filesystem::path& path) {
	auto parsed = ParsePath(path);
	if (!parsed) {
		return {};
	}
	auto       reader = OpenArchive(parsed->archive);
	const auto entry  = reader ? reader->Find(parsed->member) : std::nullopt;
	if (!entry || !entry->is_file) {
		return {};
	}
	auto p     = std::make_unique<ArchiveFile::Private>();
	p->reader  = std::move(reader);
	p->entry   = *entry;
	return std::unique_ptr<ArchiveFile>(new ArchiveFile(std::move(p)));
}

} // namespace Common

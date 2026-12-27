#include "common/blockReader.h"

#if defined(__linux__)

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <sys/types.h>
#include <unistd.h>

namespace Common {

namespace {

constexpr uint64_t kMaxAlign = 64u * 1024u; // the most DirectRead::QueryAlign returns

// What a reading thread needs for itself: the packed bytes of one request, and a block nobody else wants.
struct ThreadBuffers {
	uint8_t* packed = nullptr;
	uint8_t* block  = nullptr;
	~ThreadBuffers() {
		std::free(packed);
		std::free(block);
	}
};
thread_local ThreadBuffers t_buffers;

uint8_t* PackedBuffer() {
	if (t_buffers.packed == nullptr) {
		// A request's blocks and the rest of the disk's blocks on both sides; only what is used of it ever takes memory.
		t_buffers.packed = static_cast<uint8_t*>(
		    std::aligned_alloc(kMaxAlign, uint64_t {BlockReader::kRun} * BlockReader::kBlock + 2 * kMaxAlign));
	}
	return t_buffers.packed;
}

uint8_t* BlockBuffer() {
	if (t_buffers.block == nullptr) {
		t_buffers.block = static_cast<uint8_t*>(std::aligned_alloc(4096, BlockReader::kBlock));
	}
	return t_buffers.block;
}

// KYTY_ARCHIVE_TRACE=FILE: every read, for looking at a title's reading pattern without the title.
struct TraceRecord {
	uint64_t start_ns;
	uint64_t offset; // in the stream
	uint64_t out;
	uint32_t size;
	uint32_t took_us;
	uint32_t thread;
	uint32_t zero;
};
FILE* TraceFile() {
	static FILE* const file = [] {
		const char* const path = std::getenv("KYTY_ARCHIVE_TRACE");
		return path != nullptr && path[0] != '\0' ? std::fopen(path, "wb") : nullptr;
	}();
	return file;
}
uint64_t NowNs() {
	struct timespec t {};
	::clock_gettime(CLOCK_MONOTONIC, &t);
	return static_cast<uint64_t>(t.tv_sec) * 1000000000ull + static_cast<uint64_t>(t.tv_nsec);
}

} // namespace

std::unique_ptr<BlockReader> BlockReader::Open(const std::filesystem::path& path, const Source& source, bool direct) {
	const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		return nullptr;
	}
	(void)::posix_fadvise(fd, 0, 0, POSIX_FADV_RANDOM); // reads ask for all they want: nothing to read ahead
	std::unique_ptr<BlockReader> reader(new BlockReader(source, fd));
	reader->m_data.reset(new uint8_t[size_t {kSlots} * kBlock]); // left as it is: a slot takes memory once it is used
	if (direct) {
		reader->m_direct_fd = DirectRead::Open(path.c_str(), &reader->m_align);
		reader->m_direct    = reader->m_direct_fd >= 0;
	}
	return reader;
}

BlockReader::~BlockReader() {
	::close(m_fd);
	if (m_direct_fd >= 0) {
		::close(m_direct_fd);
	}
}

uint64_t BlockReader::Read(uint64_t offset, uint64_t size, uint8_t* out) {
	FILE* const    trace = TraceFile();
	const uint64_t start = trace != nullptr ? NowNs() : 0;
	uint64_t       done  = 0;
	while (done < size) {
		const uint64_t at   = offset + done;
		const uint64_t end  = std::min(offset + size, (at / kBlock + kRun) * kBlock);
		const auto     want = static_cast<uint32_t>(end - at);
		const uint32_t got  = ReadRun(at, want, out + done);
		done += got;
		if (got != want) {
			break;
		}
	}
	if (trace != nullptr) {
		const TraceRecord r {start, offset, reinterpret_cast<uint64_t>(out), static_cast<uint32_t>(size), static_cast<uint32_t>((NowNs() - start) / 1000),
		                     static_cast<uint32_t>(::gettid()), 0};
		(void)std::fwrite(&r, sizeof(r), 1, trace);
	}
	return done;
}

// At most kRun blocks.
uint32_t BlockReader::ReadRun(uint64_t offset, uint32_t size, uint8_t* out) {
	const uint64_t first = offset / kBlock;
	const auto     n     = static_cast<uint32_t>((offset + size - 1) / kBlock - first + 1);
	Part           part[kRun];
	for (uint32_t i = 0; i < n; i++) {
		const uint64_t block = (first + i) * kBlock;
		const uint64_t begin = std::max(offset, block);
		const uint64_t end   = std::min(offset + size, block + kBlock);
		part[i].out          = out + (begin - offset);
		part[i].from         = static_cast<uint32_t>(begin - block);
		part[i].size         = static_cast<uint32_t>(end - begin);
	}

	// Only the first and the last block can be wanted in part. What another read has loaded or is loading of these two
	// is not read again: the blocks left to load are neighbours either way.
	const uint32_t last      = n - 1;
	const bool     first_cut = part[0].size != kBlock;
	const bool     last_cut  = last != 0 && part[last].size != kBlock;
	uint32_t       begin     = 0;
	uint32_t       end       = n;
	if (first_cut || last_cut) {
		std::scoped_lock lock(m_mutex);
		if (first_cut) {
			Take(first, &part[0]);
			begin = part[0].how == How::Kept || part[0].how == How::Theirs ? 1 : 0;
		}
		if (last_cut) {
			Take(first + last, &part[last]);
			end = part[last].how == How::Kept || part[last].how == How::Theirs ? last : n;
		}
	}
	if (begin < end) {
		Load(first + begin, part + begin, end - begin);
	}

	// First give the others what they wait for, then wait for theirs: two reads never wait for each other.
	bool pinned = false;
	bool mine   = false;
	for (const uint32_t i: {0u, last}) {
		pinned = pinned || part[i].slot >= 0;
		mine   = mine || part[i].how == How::Mine;
	}
	if (mine) {
		{
			std::scoped_lock lock(m_mutex);
			for (const uint32_t i: {0u, last}) {
				if (part[i].how == How::Mine) {
					m_slot[part[i].slot].loading = false;
					if (!part[i].there) {
						m_block[part[i].slot] = kNone;
					}
				}
			}
		}
		m_loaded.notify_all();
	}

	uint32_t got  = 0;
	bool     good = true;
	for (uint32_t i = 0; i < n && good; i++) {
		Part& p = part[i];
		if (p.how == How::Theirs) {
			std::unique_lock lock(m_mutex);
			m_loaded.wait(lock, [&] { return !m_slot[p.slot].loading; });
			p.there = m_block[p.slot] == first + i;
		}
		if (p.slot >= 0 && p.there) {
			std::memcpy(p.out, Data(p.slot) + p.from, p.size);
			if (p.how != How::Mine) {
				m_stats.shared.fetch_add(1, std::memory_order_relaxed);
			}
		} else if (p.how == How::Theirs) { // the other thread could not load it: try for ourselves
			Part alone = p;
			alone.how  = How::Alone;
			alone.slot = -1;
			Load(first + i, &alone, 1);
			p.there = alone.there;
		}
		good = p.there;
		got += good ? p.size : 0;
	}
	if (pinned) {
		std::scoped_lock lock(m_mutex);
		for (uint32_t i = 0; i < n; i += std::max(last, 1u)) {
			if (part[i].slot >= 0) {
				m_slot[part[i].slot].pins--;
			}
		}
	}
	return got;
}

// Under m_mutex: the slot for a block that is wanted in part, pinned.
void BlockReader::Take(uint64_t block, Part* part) {
	const auto it = std::find(m_block.begin(), m_block.end(), block);
	int        k  = it != m_block.end() ? static_cast<int>(it - m_block.begin()) : -1;
	if (k >= 0) {
		part->how   = m_slot[k].loading ? How::Theirs : How::Kept;
		part->there = part->how == How::Kept;
	} else {
		for (int i = 0; i < static_cast<int>(kSlots); i++) { // the one not used for longest
			if (m_slot[i].pins == 0 && (k < 0 || m_slot[i].used < m_slot[k].used)) {
				k = i;
			}
		}
		if (k < 0) {
			part->how = How::Alone;
			return;
		}
		part->how         = How::Mine;
		m_block[k]        = block;
		m_slot[k].loading = true;
	}
	m_slot[k].pins++;
	m_slot[k].used = ++m_clock;
	part->slot     = k;
}

// Reads and unpacks `count` neighbours from block `first` on (Whole, Mine or Alone parts); `there` of each says whether it
// worked.
void BlockReader::Load(uint64_t first, Part* part, uint32_t count) {
	for (uint32_t i = 0; i < count;) {
		// The blocks that follow each other in the file (the writer stores all of them that way): one request.
		Packed   packed[kRun];
		uint32_t n = 0;
		while (i + n < count && m_source.Find(first + i + n, &packed[n]) && packed[n].size <= kBlock &&
		       (n == 0 || packed[n].offset == packed[n - 1].offset + packed[n - 1].size)) {
			n++;
		}
		if (n == 0) {
			i++; // not a block of this archive
			continue;
		}
		const uint64_t       begin = packed[0].offset;
		const uint8_t* const all   = Fetch(begin, static_cast<uint32_t>(packed[n - 1].offset + packed[n - 1].size - begin));
		for (uint32_t k = 0; k < n; k++) {
			// A spot of the disk that cannot be read costs its own block, not its neighbours.
			const uint8_t* const bytes = all != nullptr ? all + (packed[k].offset - begin) : n > 1 ? Fetch(packed[k].offset, packed[k].size) : nullptr;
			Part&                p     = part[i + k];
			uint8_t* const       to    = p.how == How::Whole ? p.out : p.how == How::Mine ? Data(p.slot) : BlockBuffer();
			p.there                    = bytes != nullptr && to != nullptr && m_source.Unpack(bytes, packed[k].size, to);
			if (p.there && p.how == How::Alone) {
				std::memcpy(p.out, to + p.from, p.size);
			}
			m_stats.unpacked.fetch_add(1, std::memory_order_relaxed);
			if (p.how == How::Whole) {
				m_stats.in_place.fetch_add(1, std::memory_order_relaxed);
			}
		}
		i += n;
	}
}

// Bytes [offset, offset + size) of the archive's file in the thread's buffer, until its next Fetch; nullptr: not readable.
const uint8_t* BlockReader::Fetch(uint64_t offset, uint32_t size) {
	uint8_t* const buffer = PackedBuffer();
	if (buffer == nullptr) {
		return nullptr;
	}
	m_stats.requests.fetch_add(1, std::memory_order_relaxed);
	m_stats.packed_bytes.fetch_add(size, std::memory_order_relaxed);
	if (m_direct.load(std::memory_order_relaxed)) {
		const uint64_t a    = m_align.offset;
		const uint64_t from = offset & ~(a - 1u);
		const uint64_t need = offset - from + size;
		ssize_t        n    = 0;
		do {
			n = ::pread(m_direct_fd, buffer, static_cast<size_t>((need + a - 1u) & ~(a - 1u)), static_cast<off_t>(from));
		} while (n < 0 && errno == EINTR);
		if (n >= 0 && static_cast<uint64_t>(n) >= need) {
			return buffer + (offset - from);
		}
		if (n < 0 && (errno == EINVAL || errno == ENOTSUP) && m_direct.exchange(false)) {
			std::fprintf(stderr, "archive: the file system takes no direct reads after all: read through the page cache\n");
		}
	}
	for (uint32_t done = 0; done < size;) {
		const ssize_t n = ::pread(m_fd, buffer + done, size - done, static_cast<off_t>(offset + done));
		if (n < 0 && errno == EINTR) {
			continue;
		}
		if (n <= 0) {
			return nullptr;
		}
		done += static_cast<uint32_t>(n);
	}
	return buffer;
}

} // namespace Common

#else

namespace Common {

std::unique_ptr<BlockReader> BlockReader::Open(const std::filesystem::path& /*path*/, const Source& /*source*/, bool /*direct*/) {
	return nullptr;
}
BlockReader::~BlockReader() = default;
uint64_t BlockReader::Read(uint64_t /*offset*/, uint64_t /*size*/, uint8_t* /*out*/) {
	return 0;
}

} // namespace Common

#endif

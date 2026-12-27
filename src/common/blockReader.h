#ifndef EMULATOR_SRC_COMMON_BLOCKREADER_H_
#define EMULATOR_SRC_COMMON_BLOCKREADER_H_

#include "common/common.h"
#include "common/directRead.h"

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>

namespace Common {

// Reads of an archive whose files are one stream of 64 KiB blocks, packed one by one and stored back to back (ZArchive,
// KYL4), for archive.cpp.
//
// The console's storage goes from the disk through its unpacker into the title's memory, and nothing else. This keeps to
// that as far as a PC does:
// - one request to the disk brings all the blocks a read touches, past the page cache (O_DIRECT, common/directRead.h)
//   and into a buffer of the reading thread. (Through the page cache a read of 64 KiB cost two requests one after the
//   other, and filling and emptying the cache took more of the CPU than unpacking.)
// - a block that is wanted whole is unpacked where the reader wants it, without a copy;
// - a block that is wanted in part (a read's first and last one: files begin anywhere in the stream) is unpacked into a
//   small cache all threads share, for the read that wants the rest of it, and its part is copied from there. Of two
//   threads that want such a block at the same time one loads it and the other one waits.
// A file system that takes no direct reads is read through the page cache, the same way otherwise.
class BlockReader {
public:
	static constexpr uint32_t kBlock = 64u * 1024u;
	static constexpr uint32_t kRun   = 17;  // blocks one request brings at most: 1 MiB from anywhere in the stream
	static constexpr uint32_t kSlots = 256; // blocks the cache holds: 16 MiB

	struct Packed {
		uint64_t offset = 0; // in the archive's file
		uint32_t size   = 0; // at most kBlock
	};

	// The archive's table of blocks and its unpacker. Any thread calls them, several at once.
	class Source {
	public:
		virtual ~Source() = default;
		// Where block `block` of the stream is; false: there is none.
		virtual bool Find(uint64_t block, Packed* packed) const = 0;
		// All kBlock bytes of a block to `out`; false: damaged. Reads back what it wrote, so `out` is memory the CPU caches.
		virtual bool Unpack(const uint8_t* packed, uint32_t size, uint8_t* out) const = 0;
	};

	struct Stats {
		std::atomic<uint64_t> requests {0};     // to the disk
		std::atomic<uint64_t> packed_bytes {0}; // what they asked for, without the rest of the disk's blocks
		std::atomic<uint64_t> unpacked {0};     // blocks
		std::atomic<uint64_t> in_place {0};     // of them, right where the reader wanted them
		std::atomic<uint64_t> shared {0};       // parts that came from a block another read had loaded
	};

	// `source` outlives the reader. nullptr: the file does not open, or this is not Linux. With `direct` false every read
	// goes through the page cache.
	static std::unique_ptr<BlockReader> Open(const std::filesystem::path& path, const Source& source, bool direct);
	~BlockReader();
	KYTY_CLASS_NO_COPY(BlockReader);

	// Bytes [offset, offset + size) of the stream to `out`; how many of them, from the first one on, are there (fewer: the
	// block they end at could not be read or is damaged; what lies behind them in `out` is then undefined). `out` may be
	// memory whose pages are write-protected until something faults on them: only this thread's own stores go there, never
	// the kernel's. No lock is held while they do.
	uint64_t Read(uint64_t offset, uint64_t size, uint8_t* out);

	[[nodiscard]] bool         Direct() const { return m_direct.load(std::memory_order_relaxed); }
	[[nodiscard]] const Stats& Counters() const { return m_stats; }

private:
	static constexpr uint64_t kNone = ~0ull;

	enum class How : uint8_t {
		Whole,  // unpacked where it is wanted
		Mine,   // in part, into a slot of the cache this thread fills
		Alone,  // in part, but every slot is in use: into a buffer of the thread
		Kept,   // in part, out of a slot that has it
		Theirs, // in part, out of a slot another thread is filling
	};
	struct Part {
		uint8_t* out   = nullptr;
		uint32_t from  = 0; // in the block
		uint32_t size  = 0;
		int      slot  = -1;
		How      how   = How::Whole;
		bool     there = false;
	};
	struct Slot {
		uint64_t used    = 0;
		uint32_t pins    = 0; // reads that fill it, copy from it or wait for it: it keeps its block
		bool     loading = false;
	};

	BlockReader(const Source& source, int fd): m_source(source), m_fd(fd) { m_block.fill(kNone); }

	uint32_t       ReadRun(uint64_t offset, uint32_t size, uint8_t* out);
	void           Take(uint64_t block, Part* part);
	void           Load(uint64_t first, Part* part, uint32_t count);
	const uint8_t* Fetch(uint64_t offset, uint32_t size);
	uint8_t*       Data(int slot) const { return m_data.get() + static_cast<size_t>(slot) * kBlock; }

	const Source&     m_source;
	int               m_fd        = -1; // through the page cache
	int               m_direct_fd = -1;
	std::atomic<bool> m_direct {false};
	DirectRead::Align m_align;
	Stats             m_stats;

	std::mutex                   m_mutex; // the cache's table, never its bytes
	std::condition_variable      m_loaded;
	uint64_t                     m_clock = 0;
	std::array<uint64_t, kSlots> m_block {}; // the block each slot has or is getting
	std::array<Slot, kSlots>     m_slot {};
	std::unique_ptr<uint8_t[]>   m_data;
};

} // namespace Common

#endif // EMULATOR_SRC_COMMON_BLOCKREADER_H_

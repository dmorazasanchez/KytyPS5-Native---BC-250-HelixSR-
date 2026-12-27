// Common::BlockReader (KYTY_ZAR_DIRECT) over a made-up archive: blocks of random packed sizes, damaged ones, holes, an end that
// is missing, many threads at once, and a destination whose pages are write-protected. The file is made in the current
// directory, so that direct reads are really used where the file system takes them.
#include "common/blockReader.h"
#include "libs/aprPieces.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>

#if defined(__linux__)

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <functional>
#include <mutex>
#include <random>
#include <string>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <thread>
#include <unistd.h>
#include <vector>

// Every read of this program goes through here instead of the C library's function, so that some can come back with less
// than was asked for (a disk or a file system may do that) or interrupted.
static std::atomic<bool>     g_reads_fall_short {false};
static std::atomic<uint32_t> g_reads {0}, g_reads_short {0};

extern "C" ssize_t pread(int fd, void* data, size_t size, off_t offset) {
	const uint32_t n = g_reads.fetch_add(1);
	if (g_reads_fall_short.load() && n % 7 == 3) {
		errno = EINTR;
		return -1;
	}
	ssize_t got = syscall(SYS_pread64, fd, data, size, offset);
	if (g_reads_fall_short.load() && n % 3 != 0 && got > 1) {
		// (what did not come is not there)
		const auto less = n % 2 == 0 ? got / 2 : std::max<ssize_t>(1, got - 4096);
		std::memset(static_cast<uint8_t*>(data) + less, 0xee, static_cast<size_t>(got - less));
		got = less;
		g_reads_short.fetch_add(1);
	}
	return got;
}

namespace {

using Common::BlockReader;
constexpr uint32_t kBlock = BlockReader::kBlock;

void Check(bool value, const char* text) {
	if (!value) {
		std::fprintf(stderr, "BlockReaderTests: failed: %s\n", text);
		std::abort();
	}
}

uint8_t Content(uint64_t block, uint32_t i) {
	return static_cast<uint8_t>((block * 2654435761u >> 7u) + i * 31u + (i >> 8u) * 7u);
}
uint8_t PackedByte(uint64_t block, uint32_t i) {
	return i < 8 ? static_cast<uint8_t>(block >> (8u * i)) : static_cast<uint8_t>(block * 151u + i * 13u + (i >> 7u));
}

// The file, its table and an unpacker that takes nothing but the very bytes a block was written with.
class Archive final: public BlockReader::Source {
public:
	explicit Archive(uint32_t blocks, uint32_t hole_every = 0, bool backwards = false) {
		static int count = 0;
		m_path           = "block_reader_tests_" + std::to_string(::getpid()) + "_" + std::to_string(count++) + ".bin";
		std::mt19937_64      rng(blocks * 7919u + hole_every);
		std::vector<uint8_t> file(777); // the first block begins at an odd place
		m_table.resize(blocks);
		for (uint32_t k = 0; k < blocks; k++) {
			const uint32_t b = backwards ? blocks - 1 - k : k;
			if (hole_every != 0 && b % hole_every == 0) {
				file.resize(file.size() + 5000);
			}
			const auto size = static_cast<uint32_t>(b % 11 == 3 ? kBlock : b % 7 == 2 ? 16 + rng() % 300 : 16 + rng() % (kBlock - 16));
			m_table[b] = {file.size(), size};
			for (uint32_t i = 0; i < size; i++) {
				file.push_back(PackedByte(b, i));
			}
		}
		const int fd = ::open(m_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
		Check(fd >= 0, "create the test archive");
		for (size_t done = 0; done < file.size();) {
			const ssize_t n = ::write(fd, file.data() + done, file.size() - done);
			Check(n > 0, "write the test archive");
			done += static_cast<size_t>(n);
		}
		Check(::fsync(fd) == 0, "write the test archive out");
		::close(fd);
	}
	~Archive() override { ::unlink(m_path.c_str()); }

	bool Find(uint64_t block, BlockReader::Packed* packed) const override {
		if (block >= m_table.size()) {
			return false;
		}
		*packed = m_table[block];
		return true;
	}
	bool Unpack(const uint8_t* packed, uint32_t size, uint8_t* out) const override {
		unpacks++;
		uint64_t block = 0;
		std::memcpy(&block, packed, 8);
		if (on_unpack && !on_unpack(block)) {
			return false;
		}
		if (block >= m_table.size() || m_table[block].size != size) {
			return false;
		}
		for (uint32_t i = 0; i < size; i++) {
			if (packed[i] != PackedByte(block, i)) {
				return false;
			}
		}
		for (uint32_t i = 0; i < kBlock; i++) {
			out[i] = Content(block, i);
		}
		return true;
	}

	void Damage(uint32_t block) {
		const int fd = ::open(m_path.c_str(), O_WRONLY | O_CLOEXEC);
		Check(fd >= 0 && ::pwrite(fd, "\x5a\xa5\x5a", 3, static_cast<off_t>(m_table[block].offset + m_table[block].size - 5)) == 3 && ::fsync(fd) == 0,
		      "damage a block");
		::close(fd);
	}
	void Truncate(uint32_t block) { // the file ends inside this block, and with one of the disk's
		const uint64_t end = (m_table[block].offset + m_table[block].size / 2) & ~uint64_t {4095};
		Check(end > m_table[block].offset, "the block is long enough to be cut");
		Check(::truncate(m_path.c_str(), static_cast<off_t>(end)) == 0, "cut the archive off");
	}
	[[nodiscard]] std::unique_ptr<BlockReader> Open(bool direct = true) const {
		auto reader = BlockReader::Open(m_path, *this, direct);
		Check(reader != nullptr, "open the archive");
		return reader;
	}
	[[nodiscard]] uint64_t Size() const { return m_table.size() * uint64_t {kBlock}; }

	std::function<bool(uint64_t block)> on_unpack;
	mutable std::atomic<uint32_t>       unpacks {0};

private:
	std::string                      m_path;
	std::vector<BlockReader::Packed> m_table;
};

void CheckBytes(const uint8_t* data, uint64_t offset, uint64_t size, const char* text) {
	for (uint64_t i = 0; i < size; i++) {
		if (data[i] != Content((offset + i) / kBlock, static_cast<uint32_t>((offset + i) % kBlock))) {
			std::fprintf(stderr, "byte %llu of a read at %llu\n", static_cast<unsigned long long>(i), static_cast<unsigned long long>(offset));
			Check(false, text);
		}
	}
}

// Reads and compares, and looks for bytes written outside the destination.
void ReadAndCheck(BlockReader& reader, uint64_t offset, uint64_t size, uint64_t expected, const char* text) {
	constexpr uint64_t   kGuard = 300;
	std::vector<uint8_t> area(size + 2 * kGuard, 0xEE);
	const uint64_t       got = reader.Read(offset, size, area.data() + kGuard);
	if (got != expected) {
		std::fprintf(stderr, "read at %llu, %llu bytes: got %llu, not %llu\n", static_cast<unsigned long long>(offset), static_cast<unsigned long long>(size),
		             static_cast<unsigned long long>(got), static_cast<unsigned long long>(expected));
		Check(false, text);
	}
	CheckBytes(area.data() + kGuard, offset, got, text);
	for (uint64_t i = 0; i < kGuard; i++) {
		Check(area[i] == 0xEE && area[kGuard + size + i] == 0xEE, "nothing is written outside the destination");
	}
}

void TestEverywhere(bool direct) {
	const Archive   archive(90);
	auto            reader = archive.Open(direct);
	std::mt19937_64 rng(5);
	for (int i = 0; i < 500; i++) {
		const uint64_t offset = i % 5 == 0 ? rng() % 90 * kBlock : rng() % archive.Size();
		uint64_t       size   = 1 + (i % 3 == 0 ? rng() % 200 : i % 3 == 1 ? rng() % (3 * kBlock) : rng() % (40 * kBlock));
		size                  = i % 7 == 0 ? (size / kBlock + 1) * kBlock : size;
		size                  = std::min(size, archive.Size() - offset);
		ReadAndCheck(*reader, offset, size, size, "read anywhere");
	}
	ReadAndCheck(*reader, 0, archive.Size(), archive.Size(), "read all of it");
	ReadAndCheck(*reader, archive.Size() - 10, 10, 10, "read the end");
	ReadAndCheck(*reader, archive.Size() - 10, 500, 10, "read past the end");
	ReadAndCheck(*reader, 5, 0, 0, "read nothing");
	Check(!direct || reader->Direct() || !archive.Open()->Direct(), "direct reads stay on");
}

// A read of the disk that brings less than was asked for: the rest is read again, and nothing wrong is handed out.
void TestShortReads() {
	const Archive   archive(90);
	auto            reader = archive.Open();
	std::mt19937_64 rng(6);
	g_reads_fall_short = true;
	for (int i = 0; i < 3000; i++) {
		const uint64_t offset = rng() % archive.Size();
		const uint64_t size   = std::min<uint64_t>(1 + rng() % (rng() % 4 == 0 ? 9 * kBlock : kBlock), archive.Size() - offset);
		ReadAndCheck(*reader, offset, size, size, "reads that fall short");
	}
	g_reads_fall_short = false;
	Check(g_reads_short.load() > 1000, "reads fell short");
}

void TestOneRequest() {
	const Archive archive(40);
	auto          reader = archive.Open();
	const auto&   c      = reader->Counters();
	ReadAndCheck(*reader, 3578, kBlock, kBlock, "a block's worth from an odd place");
	Check(c.requests == 1 && c.unpacked == 2 && c.in_place == 0 && c.shared == 0, "two blocks come with one request");
	ReadAndCheck(*reader, 3578 + kBlock, kBlock, kBlock, "its neighbour");
	Check(c.requests == 2 && c.unpacked == 3 && c.shared == 1, "the block both want is loaded once");
	ReadAndCheck(*reader, 20 * kBlock + 100, 4 * kBlock, 4 * kBlock, "a piece from an odd place");
	Check(c.requests == 3 && c.unpacked == 8 && c.in_place == 3, "its whole blocks are unpacked in place");
	ReadAndCheck(*reader, 30 * kBlock, 4 * kBlock, 4 * kBlock, "whole blocks");
	Check(c.requests == 4 && c.unpacked == 12 && c.in_place == 7 && c.shared == 1, "whole blocks leave the cache alone");
	ReadAndCheck(*reader, 20 * kBlock + 5, 50, 50, "a few bytes of a block that is there");
	Check(c.requests == 4 && c.unpacked == 12 && c.shared == 2, "need nothing from the disk");
	ReadAndCheck(*reader, 19 * kBlock + 5, kBlock, kBlock, "from a new block into one that is there");
	ReadAndCheck(*reader, 24 * kBlock + 5, kBlock, kBlock, "from one that is there into a new one");
	Check(c.requests == 6 && c.unpacked == 14 && c.shared == 4, "only the blocks that are not there are loaded");
	// The cache forgets what was not used for longest.
	const Archive many(BlockReader::kSlots + 20);
	auto          other = many.Open();
	const auto&   m     = other->Counters();
	ReadAndCheck(*other, 1, 5, 5, "the first block");
	ReadAndCheck(*other, kBlock + 1, 5, 5, "the second block");
	for (uint32_t b = 2; b < BlockReader::kSlots; b++) {
		ReadAndCheck(*other, uint64_t {b} * kBlock + 1, 5, 5, "one block after the other");
	}
	ReadAndCheck(*other, 7, 5, 5, "the first block again");
	Check(m.unpacked == BlockReader::kSlots, "as many blocks as it has room for are kept");
	ReadAndCheck(*other, uint64_t {BlockReader::kSlots} * kBlock + 1, 5, 5, "one block more");
	ReadAndCheck(*other, 7, 5, 5, "the first block was used lately");
	Check(m.unpacked == BlockReader::kSlots + 1, "it is still there");
	ReadAndCheck(*other, kBlock + 1, 5, 5, "the second block was not");
	Check(m.unpacked == BlockReader::kSlots + 2, "it is loaded again");
}

void TestDamage() {
	Archive archive(40);
	archive.Damage(12);
	auto reader = archive.Open();
	for (int again = 0; again < 2; again++) {
		ReadAndCheck(*reader, 10 * kBlock + 9, 4 * kBlock, 2 * kBlock - 9, "the bytes before a damaged block");
		ReadAndCheck(*reader, 10 * kBlock, 4 * kBlock, 2 * kBlock, "the blocks before a damaged one");
		ReadAndCheck(*reader, 12 * kBlock + 5, 10, 0, "nothing of a damaged block");
		ReadAndCheck(*reader, 11 * kBlock + 5, kBlock, kBlock - 5, "up to a damaged last block");
		ReadAndCheck(*reader, 12 * kBlock + 5, 2 * kBlock, 0, "from a damaged first block");
		ReadAndCheck(*reader, 13 * kBlock, 2 * kBlock + 7, 2 * kBlock + 7, "the blocks behind it");
	}
}

void TestHolesAndEnd() {
	const Archive holes(40, 6);
	auto          reader = holes.Open();
	ReadAndCheck(*reader, 0, holes.Size(), holes.Size(), "blocks that are not all back to back");
	ReadAndCheck(*reader, 5 * kBlock + 3, 3 * kBlock, 3 * kBlock, "a read over a hole");

	const Archive backwards(40, 0, true);
	reader = backwards.Open();
	ReadAndCheck(*reader, 0, backwards.Size(), backwards.Size(), "blocks in any order");
	ReadAndCheck(*reader, 5 * kBlock + 3, 3 * kBlock, 3 * kBlock, "a read of blocks in any order");

	Archive cut(30);
	reader = cut.Open();
	ReadAndCheck(*reader, 25 * kBlock, kBlock, kBlock, "a block of a file that is whole");
	cut.Truncate(25);
	ReadAndCheck(*reader, 25 * kBlock, kBlock, 0, "the same after it was cut off: nothing that was read before");
	ReadAndCheck(*reader, 22 * kBlock + 3, 6 * kBlock, 3 * kBlock - 3, "the blocks before the end of a file that was cut off");
	ReadAndCheck(*reader, 25 * kBlock + 3, 8, 0, "nothing behind it");
}

void TestManyThreads() {
	const Archive            archive(36);
	auto                     reader = archive.Open();
	std::vector<std::thread> threads;
	for (uint32_t t = 0; t < 16; t++) {
		threads.emplace_back([&, t] {
			std::mt19937_64 rng(t);
			for (int i = 0; i < 250; i++) {
				const uint64_t offset = rng() % archive.Size();
				const uint64_t size   = std::min(1 + rng() % (i % 4 == 0 ? 5 * kBlock : 20000), archive.Size() - offset);
				ReadAndCheck(*reader, offset, size, size, "many threads at once");
			}
		});
	}
	for (auto& t: threads) {
		t.join();
	}

	// Eight threads want a part of the same block at the same time: one loads it.
	Archive slow(10);
	slow.on_unpack = [](uint64_t) {
		std::this_thread::sleep_for(std::chrono::milliseconds(60));
		return true;
	};
	reader = slow.Open();
	threads.clear();
	for (uint32_t t = 0; t < 8; t++) {
		threads.emplace_back([&, t] { ReadAndCheck(*reader, 4 * kBlock + 1000 * t + 1, 900, 900, "a part each of one block"); });
	}
	for (auto& t: threads) {
		t.join();
	}
	Check(slow.unpacks == 1 && reader->Counters().requests == 1 && reader->Counters().shared == 7, "one thread loads it for all");
}

// A block that is being loaded keeps its place in the cache, however long it takes.
void TestSlowLoad() {
	constexpr uint32_t kOthers = BlockReader::kSlots;
	Archive            archive(kOthers + 1);
	std::atomic<bool>  loading {false};
	std::atomic<bool>  go_on {false};
	archive.on_unpack = [&](uint64_t block) {
		if (block == 0) {
			loading = true;
			while (!go_on) {
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
		}
		return true;
	};
	auto        reader = archive.Open();
	std::thread slow([&] { ReadAndCheck(*reader, 100, 500, 500, "a block that takes long to load"); });
	while (!loading) {
		std::this_thread::yield();
	}
	const auto others = [&](const char* text) {
		for (uint32_t b = 1; b <= kOthers; b++) {
			ReadAndCheck(*reader, uint64_t {b} * kBlock + 9, 300, 300, text);
		}
	};
	others("as many others in the meantime as the cache has room for");
	go_on = true;
	slow.join();
	others("and again");
	ReadAndCheck(*reader, 50, 600, 600, "the block that took long");
}

// More reads at once than the cache has room for: the rest go without it.
void TestCrowd() {
	constexpr uint32_t kThreads = BlockReader::kSlots + 30;
	Archive            archive(kThreads);
	std::atomic<uint32_t> inside {0};
	archive.on_unpack = [&](uint64_t) {
		inside++;
		for (int i = 0; i < 10000 && inside < kThreads; i++) {
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		return true;
	};
	auto                     reader = archive.Open();
	std::vector<std::thread> threads;
	for (uint32_t t = 0; t < kThreads; t++) {
		threads.emplace_back([&, t] { ReadAndCheck(*reader, uint64_t {t} * kBlock + t, 700, 700, "more reads at once than the cache has room for"); });
	}
	for (auto& t: threads) {
		t.join();
	}
	Check(inside == kThreads && reader->Counters().shared == 0, "each of them loaded its block");
}

// A thread waits for a block another one is loading, and that one fails.
void TestFailedElsewhere() {
	Archive          archive(10);
	std::atomic<int> calls {0};
	archive.on_unpack = [&](uint64_t) {
		if (calls++ == 0) {
			std::this_thread::sleep_for(std::chrono::milliseconds(80));
			return false;
		}
		return true;
	};
	auto        reader = archive.Open();
	std::thread first([&] { ReadAndCheck(*reader, 3 * kBlock + 5, 10, 0, "the thread whose load fails"); });
	while (calls == 0) {
		std::this_thread::yield();
	}
	ReadAndCheck(*reader, 3 * kBlock + 50, 100, 100, "the thread that waited tries for itself");
	first.join();
	ReadAndCheck(*reader, 3 * kBlock + 5, 10, 10, "and it is not remembered as damaged");
}

uint8_t*              g_area      = nullptr;
size_t                g_area_size = 0;
std::atomic<uint32_t> g_faults {0};
void                  OnFault(int, siginfo_t* info, void*) {
	auto* const at = static_cast<uint8_t*>(info->si_addr);
	if (g_area == nullptr || at < g_area || at >= g_area + g_area_size) {
		std::signal(SIGSEGV, SIG_DFL);
		return;
	}
	g_faults++;
	::mprotect(reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(at) & ~uintptr_t {4095}), 4096, PROT_READ | PROT_WRITE);
}

// The title's memory while the GPU's resource tracker watches it: a page takes a write only after a fault. The kernel's own
// writes would fail there (EFAULT).
void TestProtectedDestination() {
	const Archive archive(40);
	auto          reader = archive.Open();
	g_area_size          = 8 * kBlock;
	g_area               = static_cast<uint8_t*>(::mmap(nullptr, g_area_size, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
	Check(g_area != MAP_FAILED, "map the destination");
	struct sigaction action {};
	struct sigaction before {};
	action.sa_sigaction = OnFault;
	action.sa_flags     = SA_SIGINFO | SA_ONSTACK;
	Check(::sigaction(SIGSEGV, &action, &before) == 0, "take the faults");
	Check(reader->Read(2 * kBlock + 77, 6 * kBlock, g_area + 4096) == 6 * kBlock, "read into protected pages");
	CheckBytes(g_area + 4096, 2 * kBlock + 77, 6 * kBlock, "read into protected pages");
	Check(g_faults == 6 * kBlock / 4096, "each page faulted once");
	Check(::sigaction(SIGSEGV, &before, nullptr) == 0, "give the faults back");
	::munmap(g_area, g_area_size);
	g_area = nullptr;
}

void TestPieces() {
	using Libs::Apr::kPiece;
	using Libs::Apr::PieceEnd;
	std::mt19937_64 rng(9);
	for (int i = 0; i < 20000; i++) {
		const uint32_t block  = i % 3 == 0 ? 0 : kBlock;
		const auto     phase  = static_cast<uint32_t>(block == 0 ? 0 : i % 5 == 0 ? 0 : rng() % kBlock);
		const uint64_t offset = i % 2 == 0 ? rng() % 1000 * kBlock : rng() % (1ull << 40u);
		const uint64_t size   = i % 4 == 0 ? (1 + rng() % 40) * kBlock : 1 + rng() % (3u << 20u);
		uint64_t       at     = 0;
		uint32_t       n      = 0;
		while (at < size) {
			const uint64_t end = PieceEnd(offset, size, at, block, phase);
			Check(end > at && end <= size, "pieces go on to the end of the read");
			Check(end - at < kPiece + std::max(block, 1u), "a piece is not much bigger than it should be");
			if (end != size) {
				Check((offset + phase + end) % (block != 0 ? block : kPiece) == 0, "pieces are cut between blocks");
				Check(block == 0 || (size - end >= block && end - at > kPiece - block), "no small pieces");
			}
			at = end;
			n++;
		}
		Check(n >= size / (kPiece + kBlock) && n <= size / kPiece + 2, "as many pieces as it takes");
	}
	Check(PieceEnd(0, 4 * kBlock, 0, kBlock, 3578) == 4 * kBlock, "256 KiB from an odd place stay one piece");
	Check(PieceEnd(0, 16 * kBlock, 0, kBlock, 3578) == 4 * kBlock - 3578, "1 MiB is cut between blocks");
	Check(PieceEnd(100, 16 * kBlock, 0, 0, 0) == kPiece - 100, "a plain file is cut at its own boundaries");
}

} // namespace

int main() {
	TestPieces();
	TestEverywhere(true);
	TestEverywhere(false);
	TestShortReads();
	TestOneRequest();
	TestDamage();
	TestHolesAndEnd();
	TestManyThreads();
	TestSlowLoad();
	TestCrowd();
	TestFailedElsewhere();
	TestProtectedDestination();
	std::printf("BlockReaderTests: all cases passed\n");
	return 0;
}

#else

int main() {
	std::printf("BlockReaderTests: Linux only\n");
	return 0;
}

#endif

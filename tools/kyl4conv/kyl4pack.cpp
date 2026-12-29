// kyl4pack: writes a KYL4 archive (the ZArchive layout with LZ4 blocks, as kyl4conv writes it) from a tar stream,
// in one pass and without seeking, so both ends can be pipes:
//     <something that writes tar> | kyl4pack - out.zar        tar c -C DUMP . | kyl4pack - out.zar
//     ... | kyl4pack - - | <something that stores the bytes>  (messages go to stderr)
// The payload of every file is appended to one stream, cut into 64 KiB blocks, LZ4-HC encoded, decoded again and
// compared before it is written. Then come the offset records, the name table, the file tree and the footer
// (version "KYL4", SHA-256 over the whole output with the footer's hash zeroed), as ZArchiveWriter lays them out.
// The tar must end with its zero block: a stream that just stops is an error, so a reader that died upstream
// cannot leave a valid-looking archive. A failed run removes its output file.
// Reads ustar, pax (path, size) and GNU (long names, base-256 sizes) headers; links and devices are skipped with a note.
// usage: kyl4pack in.tar|- out.zar|- [hc_level=6] [threads=all]
#include <cstdint>
#include <cstdlib>
#include <algorithm>
#include "zarchive/zarchivecommon.h"
#include <lz4.h>
#include <lz4hc.h>
#include "sha_256.h"
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#include <fcntl.h>
#include <unistd.h>
using namespace _ZARCHIVE;
static constexpr size_t BS = COMPRESSED_BLOCK_SIZE;
static constexpr size_t BATCH = 2048; // blocks handed on at a time: 128 MiB raw
static constexpr size_t QUEUED = 2;   // batches waiting between two stages; bounds memory at about 1 GB

static int ofd = -1; static const char* opath = nullptr; static uint64_t opos = 0;
static Sha_256 sha; static uint8_t shaHash[SIZE_OF_SHA_256_HASH];
[[noreturn]] static void fail(const std::string& what) {
	static std::mutex once; once.lock(); // the first failure reports; the lock is kept so no second one gets here
	fprintf(stderr, "kyl4pack: %s\n", what.c_str());
	if (opath != nullptr) { unlink(opath); fprintf(stderr, "kyl4pack: removed %s\n", opath); }
	fflush(stderr); _exit(1); }
static void out(const void* b, size_t n) {
	sha_256_write(&sha, b, n); const uint8_t* p = (const uint8_t*)b;
	while (n) { ssize_t w = ::write(ofd, p, n); if (w < 0 && errno == EINTR) continue; if (w <= 0) fail(std::string("write failed: ") + strerror(errno)); p += w; n -= w; opos += w; } }

// A bounded queue between two stages.
template <class T> struct Chan {
	std::mutex m; std::condition_variable cv; std::deque<T> q; bool closed = false;
	void push(T v) { std::unique_lock<std::mutex> l(m); cv.wait(l, [&] { return q.size() < QUEUED; }); q.push_back(std::move(v)); cv.notify_all(); }
	void close() { std::lock_guard<std::mutex> l(m); closed = true; cv.notify_all(); }
	bool pop(T& v) { std::unique_lock<std::mutex> l(m); cv.wait(l, [&] { return !q.empty() || closed; }); if (q.empty()) return false; v = std::move(q.front()); q.pop_front(); cv.notify_all(); return true; } };

struct Entry { std::string path; bool isFile; uint64_t offset, size; };
struct Packed { std::vector<uint8_t> data; std::vector<uint32_t> size; }; // one batch: block i is at i * bound

// ---------------------------------------------------------------- tar reader

static int ifd = 0;
// Reads exactly n bytes; false on end of input before the first byte.
static bool readAll(void* b, size_t n) {
	uint8_t* p = (uint8_t*)b; size_t got = 0;
	while (got < n) { ssize_t r = ::read(ifd, p + got, n - got); if (r < 0 && errno == EINTR) continue; if (r < 0) fail(std::string("read failed: ") + strerror(errno));
		if (r == 0) { if (got == 0) return false; fail("the tar stream ends inside a header or a file"); } got += r; }
	return true; }
static void skip(uint64_t n) { std::vector<uint8_t> t(1 << 16); while (n) { size_t k = (size_t)std::min<uint64_t>(n, t.size()); if (!readAll(t.data(), k)) fail("the tar stream ends inside a file"); n -= k; } }
static uint64_t tarNumber(const uint8_t* f, size_t n) {
	uint64_t v = 0;
	if (f[0] & 0x80) { v = f[0] & 0x7f; for (size_t i = 1; i < n; i++) v = (v << 8) | f[i]; return v; } // GNU base-256
	size_t i = 0; while (i < n && f[i] == ' ') i++;
	for (; i < n && f[i] >= '0' && f[i] <= '7'; i++) v = (v << 3) | (uint64_t)(f[i] - '0');
	return v; }
static std::string field(const uint8_t* f, size_t n) { size_t l = 0; while (l < n && f[l]) l++; return std::string((const char*)f, l); }
// "a/./b//c" -> "a/b/c"; a ".." part is refused.
static std::string cleanPath(const std::string& p) {
	std::string r; size_t i = 0;
	while (i < p.size()) { size_t j = i; while (j < p.size() && p[j] != '/' && p[j] != '\\') j++;
		std::string part = p.substr(i, j - i); i = j + 1;
		if (part.empty() || part == ".") continue;
		if (part == "..") fail("the tar has a path with '..': " + p);
		if (!r.empty()) r += '/'; r += part; }
	return r; }

static void readTar(Chan<std::vector<uint8_t>>& ch, std::vector<Entry>& entries, uint64_t& total) {
	std::vector<uint8_t> cur; cur.reserve(BATCH * BS); uint64_t pos = 0; uint8_t h[512];
	std::string longName, paxPath; bool paxHasSize = false; uint64_t paxSize = 0; bool ended = false;
	auto payload = [&](uint64_t size) { // a header's own data (a long name, pax records), with its padding
		if (size > (1u << 20)) fail("a tar extension header is larger than 1 MiB");
		std::string s((size_t)size, '\0'); if (size && !readAll(&s[0], (size_t)size)) fail("the tar stream ends inside a header"); skip((512 - size % 512) % 512); return s; };
	while (readAll(h, 512)) {
		bool zero = true; for (int i = 0; i < 512 && zero; i++) zero = h[i] == 0;
		if (zero) { ended = true; break; }
		uint32_t sum = 0; for (int i = 0; i < 512; i++) sum += (i >= 148 && i < 156) ? ' ' : h[i];
		if (sum != (uint32_t)tarNumber(h + 148, 8)) fail("bad tar header checksum at input offset of entry " + std::to_string(entries.size()));
		uint64_t size = tarNumber(h + 124, 12); char type = (char)h[156];
		if (type == 'x') { // pax: "<length> key=value\n" records for the next entry
			std::string s = payload(size); size_t i = 0;
			while (i < s.size()) { size_t sp = s.find(' ', i); if (sp == std::string::npos) break; size_t len = (size_t)strtoull(s.c_str() + i, nullptr, 10);
				if (len == 0 || i + len > s.size() || sp >= i + len) fail("bad pax record");
				std::string rec = s.substr(sp + 1, i + len - sp - 1); if (!rec.empty() && rec.back() == '\n') rec.pop_back();
				size_t eq = rec.find('='); if (eq != std::string::npos) { std::string k = rec.substr(0, eq), v = rec.substr(eq + 1);
					if (k == "path") paxPath = v; else if (k == "size") { paxHasSize = true; paxSize = strtoull(v.c_str(), nullptr, 10); } }
				i += len; }
			continue; }
		if (type == 'L') { longName = payload(size); while (!longName.empty() && longName.back() == '\0') longName.pop_back(); continue; }
		if (type == 'g' || type == 'K') { payload(size); continue; }
		std::string name = field(h, 100);
		if (memcmp(h + 257, "ustar\0", 6) == 0 && h[345]) name = field(h + 345, 155) + "/" + name;
		if (!longName.empty()) name = longName;
		if (!paxPath.empty()) name = paxPath;
		if (paxHasSize) size = paxSize;
		longName.clear(); paxPath.clear(); paxHasSize = false;
		bool dir = type == '5' || ((type == '0' || type == 0) && !name.empty() && name.back() == '/');
		std::string path = cleanPath(name);
		if (dir) { if (!path.empty()) entries.push_back({path, false, 0, 0}); skip(size + (512 - size % 512) % 512); continue; }
		if (type != '0' && type != 0 && type != '7') { // a link or a device: no payload to store
			fprintf(stderr, "kyl4pack: skipped (tar type '%c'): %s\n", type, name.c_str());
			if (type != '1' && type != '2') skip(size + (512 - size % 512) % 512);
			continue; }
		if (path.empty()) fail("the tar has a file without a name");
		entries.push_back({path, true, pos, size});
		for (uint64_t left = size; left;) {
			size_t k = (size_t)std::min<uint64_t>(left, BATCH * BS - cur.size()), old = cur.size(); cur.resize(old + k);
			if (!readAll(cur.data() + old, k)) fail("the tar stream ends inside " + path);
			left -= k; pos += k;
			if (cur.size() == BATCH * BS) { ch.push(std::move(cur)); cur = std::vector<uint8_t>(); cur.reserve(BATCH * BS); } }
		skip((512 - size % 512) % 512); }
	if (!ended) fail("the tar stream has no end marker: the program writing it stopped early");
	{ std::vector<uint8_t> t(1 << 16); for (;;) { ssize_t r = ::read(ifd, t.data(), t.size()); if (r < 0 && errno == EINTR) continue; if (r <= 0) break; } } // the tar's trailing padding
	if (cur.size() % BS) cur.resize(cur.size() + (BS - cur.size() % BS), 0); // the last block is padded with zeros
	if (!cur.empty()) ch.push(std::move(cur));
	total = pos; ch.close(); }

// ---------------------------------------------------------------- file tree

struct Node { bool isFile; uint32_t nameIndex; uint64_t offset = 0, size = 0; uint32_t start = 0;
	std::vector<Node*> sub; std::unordered_map<std::string, Node*> byName; };
static std::string lowerKey(const std::string& s) { std::string r = s; for (char& c : r) if (c >= 'A' && c <= 'Z') c += 'a' - 'A'; return r; }

int main(int argc, char** argv) {
	if (argc < 3) { fprintf(stderr, "usage: %s in.tar|- out.zar|- [hc_level=6] [threads=all]\n", argv[0]); return 2; }
	int level = argc > 3 ? atoi(argv[3]) : 6, nth = argc > 4 ? atoi(argv[4]) : (int)std::thread::hardware_concurrency();
	if (nth < 1) nth = 1;
	if (strcmp(argv[1], "-") != 0) { ifd = ::open(argv[1], O_RDONLY); if (ifd < 0) { perror(argv[1]); return 1; } }
	if (strcmp(argv[2], "-") == 0) ofd = 1;
	else { ofd = ::open(argv[2], O_WRONLY | O_CREAT | O_TRUNC, 0644); if (ofd < 0) { perror(argv[2]); return 1; } opath = argv[2]; }
	sha_256_init(&sha, shaHash);
	fprintf(stderr, "kyl4pack: %s -> %s, LZ4-HC level %d, %d threads\n", argv[1], argv[2], level, nth);
	auto t0 = std::chrono::steady_clock::now();

	Chan<std::vector<uint8_t>> rawCh; Chan<Packed> packedCh;
	std::vector<Entry> entries; uint64_t total = 0;
	std::thread reader([&] { readTar(rawCh, entries, total); });
	std::vector<uint32_t> blockSize; uint64_t rawStored = 0; // written by the writer thread, read after it has ended
	std::thread writer([&] { const size_t bound = (size_t)LZ4_compressBound((int)BS); Packed p; uint64_t batches = 0;
		while (packedCh.pop(p)) {
			for (size_t i = 0; i < p.size.size(); i++) { out(p.data.data() + i * bound, p.size[i]); blockSize.push_back(p.size[i]); rawStored += p.size[i] == BS; }
			if (++batches % 16 == 0) { double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
				fprintf(stderr, "  raw %.1f GB  out %.1f GB  %.0f MB/s raw  %.0f s\n", blockSize.size() * (double)BS / 1e9, opos / 1e9, blockSize.size() * (double)BS / 1e6 / s, s); } } });

	const size_t bound = (size_t)LZ4_compressBound((int)BS);
	std::vector<uint8_t> raw;
	while (rawCh.pop(raw)) {
		size_t n = raw.size() / BS; Packed p; p.data.resize(n * bound); p.size.resize(n); std::atomic<size_t> idx{0};
		auto work = [&]() { std::vector<uint8_t> back(BS); void* hc = malloc((size_t)LZ4_sizeofStateHC()); if (hc == nullptr) fail("out of memory");
			for (size_t b; (b = idx++) < n;) {
				const uint8_t* src = raw.data() + b * BS; uint8_t* dst = p.data.data() + b * bound;
				int c = LZ4_compress_HC_extStateHC(hc, (const char*)src, (char*)dst, (int)BS, (int)bound, level);
				if (c <= 0 || (size_t)c >= BS) { memcpy(dst, src, BS); p.size[b] = BS; continue; } // stored uncompressed
				if (LZ4_decompress_safe((const char*)dst, (char*)back.data(), c, (int)BS) != (int)BS || memcmp(back.data(), src, BS) != 0) fail("LZ4 round trip failed");
				p.size[b] = (uint32_t)c; }
			free(hc); };
		std::vector<std::thread> th; for (int i = 0; i < nth; i++) th.emplace_back(work); for (auto& t : th) t.join();
		packedCh.push(std::move(p)); }
	reader.join(); packedCh.close(); writer.join();
	if (blockSize.size() * BS < total || blockSize.empty()) fail(blockSize.empty() ? "the tar holds no file data" : "blocks are missing");

	// the tree: directories from the paths, files with their place in the uncompressed stream
	std::vector<std::string> names; std::unordered_map<std::string, uint32_t> nameIndex; std::deque<Node> nodes;
	auto nameOf = [&](const std::string& s) { auto it = nameIndex.find(s); if (it != nameIndex.end()) return it->second; names.push_back(s); nameIndex.emplace(s, (uint32_t)names.size() - 1); return (uint32_t)names.size() - 1; };
	Node root{false, 0}; uint64_t files = 0;
	for (const Entry& e : entries) {
		Node* at = &root; size_t i = 0;
		for (;;) { size_t j = e.path.find('/', i); bool last = j == std::string::npos; std::string part = e.path.substr(i, last ? std::string::npos : j - i);
			auto it = at->byName.find(lowerKey(part));
			if (last && e.isFile) { if (it != at->byName.end()) fail("the tar has this path twice: " + e.path);
				nodes.push_back(Node{true, nameOf(part), e.offset, e.size}); at->sub.push_back(&nodes.back()); at->byName.emplace(lowerKey(part), &nodes.back()); files++; break; }
			if (it == at->byName.end()) { nodes.push_back(Node{false, nameOf(part)}); at->sub.push_back(&nodes.back()); it = at->byName.emplace(lowerKey(part), &nodes.back()).first; }
			else if (it->second->isFile) fail("a file and a folder share a path: " + e.path);
			at = it->second; if (last) break; i = j + 1; } }
	if (files == 0) fail("the tar holds no files");

	Footer f{}; f.sectionCompressedData = {0, opos};
	while (opos % 8) { uint8_t z = 0; out(&z, 1); }
	// offset records: the full offset for every 16th block, sizes - 1 for the blocks between; unused entries stay 0
	std::vector<CompressionOffsetRecord> rec((blockSize.size() + ENTRIES_PER_OFFSETRECORD - 1) / ENTRIES_PER_OFFSETRECORD); uint64_t o = 0;
	for (size_t b = 0; b < blockSize.size(); b++) { CompressionOffsetRecord& r = rec[b / ENTRIES_PER_OFFSETRECORD];
		if (b % ENTRIES_PER_OFFSETRECORD == 0) { r.baseOffset = o; memset(r.size, 0, sizeof r.size); }
		r.size[b % ENTRIES_PER_OFFSETRECORD] = (uint16_t)(blockSize[b] - 1); o += blockSize[b]; }
	CompressionOffsetRecord::Serialize(rec.data(), rec.size(), rec.data());
	f.sectionOffsetRecords = {opos, rec.size() * sizeof(CompressionOffsetRecord)}; out(rec.data(), rec.size() * sizeof(CompressionOffsetRecord));
	// names: a length byte (two when the name has 128 characters or more), then the name
	f.sectionNames.offset = opos; std::vector<uint32_t> nameOffset(names.size()); uint32_t no = 0;
	for (size_t i = 0; i < names.size(); i++) { nameOffset[i] = no; size_t l = std::min<size_t>(names[i].size(), 0x7FFF);
		if (l >= 0x80) { uint8_t hd[2] = {(uint8_t)((l & 0x7F) | 0x80), (uint8_t)(l >> 7)}; out(hd, 2); no += 2; } else { uint8_t hd = (uint8_t)l; out(&hd, 1); no += 1; }
		out(names[i].data(), l); no += (uint32_t)l; }
	f.sectionNames.size = opos - f.sectionNames.offset;
	// tree: breadth first, every directory's entries sorted (the reader searches them) and in one run
	std::queue<Node*> q; q.push(&root); uint32_t next = 1;
	while (!q.empty()) { Node* n = q.front(); q.pop(); if (n->isFile) { n->start = 0xFFFFFFFF; continue; }
		std::sort(n->sub.begin(), n->sub.end(), [&](Node* a, Node* b) { return CompareNodeName(names[a->nameIndex], names[b->nameIndex]) > 0; });
		n->start = next; next += (uint32_t)n->sub.size(); for (Node* s : n->sub) q.push(s); }
	f.sectionFileTree.offset = opos; q.push(&root);
	while (!q.empty()) { Node* n = q.front(); q.pop(); FileDirectoryEntry e{};
		e.SetTypeAndNameOffset(n->isFile, n == &root ? 0x7FFFFFFF : nameOffset[n->nameIndex]);
		if (n->isFile) { e.SetFileOffset(n->offset); e.SetFileSize(n->size); }
		else { e.directoryRecord.count = (uint32_t)n->sub.size(); e.directoryRecord.nodeStartIndex = n->start; e.directoryRecord._reserved = 0; }
		FileDirectoryEntry::Serialize(&e, 1, &e); out(&e, sizeof e); for (Node* s : n->sub) q.push(s); }
	f.sectionFileTree.size = opos - f.sectionFileTree.offset;
	f.sectionMetaDirectory = {opos, 0}; f.sectionMetaData = {opos, 0};
	f.version = 0x4b594c34u /* KYL4, as kyl4conv.cpp */; f.magic = Footer::kMagic; f.totalSize = opos + sizeof(Footer);
	memset(f.integrityHash, 0, sizeof f.integrityHash); Footer tmp; Footer::Serialize(&f, &tmp); sha_256_write(&sha, &tmp, sizeof tmp);
	sha_256_close(&sha); memcpy(f.integrityHash, shaHash, sizeof f.integrityHash); Footer::Serialize(&f, &tmp);
	{ const uint8_t* p = (const uint8_t*)&tmp; size_t n = sizeof tmp; while (n) { ssize_t w = ::write(ofd, p, n); if (w < 0 && errno == EINTR) continue; if (w <= 0) fail(std::string("footer not written: ") + strerror(errno)); p += w; n -= w; opos += w; } }
	if (opath != nullptr && fsync(ofd) != 0) fail(std::string("fsync failed: ") + strerror(errno));
	if (close(ofd) != 0) fail(std::string("close failed: ") + strerror(errno));
	double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
	char hex[65]; for (int i = 0; i < 32; i++) snprintf(hex + 2 * i, 3, "%02x", shaHash[i]);
	fprintf(stderr, "kyl4pack: done: %llu files, %.2f GB raw -> %.2f GB (%llu bytes), %llu of %zu blocks stored raw, %.0f s, %.0f MB/s raw\nkyl4pack: footer sha256 %s\n",
		(unsigned long long)files, total / 1e9, opos / 1e9, (unsigned long long)opos, (unsigned long long)rawStored, blockSize.size(), s, total / 1e6 / s, hex);
	return 0; }

// kyl4conv: converts a ZArchive (.zar, zstd blocks) into KYL4 (the same layout with LZ4 blocks, as HelixSR reads).
// Every block is decoded, LZ4-HC encoded, decoded again and compared before it is written. Names, file tree and
// metadata sections are copied unchanged (file offsets are in uncompressed space). Footer: version "KYL4", SHA-256
// over the whole output with the footer's hash zeroed, as ZArchiveWriter does (with ZArchive's own SHA-256).
// A failed conversion removes its output file.
// usage: kyl4conv in.zar out.lz4.zar [hc_level=6] [threads=10]
#include <cstdint>
#include <cstdlib>
#include <algorithm>
#include "zarchive/zarchivecommon.h"
#include <zstd.h>
#include <lz4.h>
#include <lz4hc.h>
#include "sha_256.h"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <future>
#include <thread>
#include <vector>
#include <fcntl.h>
#include <unistd.h>
using namespace _ZARCHIVE;
static constexpr size_t BS = COMPRESSED_BLOCK_SIZE;
static bool pread_all(int fd, void* b, size_t n, uint64_t off) {
	uint8_t* p = (uint8_t*)b; while (n) { ssize_t r = ::pread(fd, p, n, (off_t)off); if (r <= 0) return false; p += r; n -= r; off += r; } return true; }
static int ofd = -1; static const char* opath; static Sha_256 sha; static uint8_t shaHash[SIZE_OF_SHA_256_HASH];
static uint64_t opos = 0;
[[noreturn]] static void fail(const char* what) {
	fprintf(stderr, "%s\n", what); if (ofd >= 0) { close(ofd); unlink(opath); fprintf(stderr, "removed %s\n", opath); } exit(1); }
static void out(const void* b, size_t n) {
	sha_256_write(&sha, b, n); const uint8_t* p = (const uint8_t*)b;
	while (n) { ssize_t w = ::write(ofd, p, n); if (w <= 0) { perror("write"); fail("write failed"); } p += w; n -= w; opos += w; } }
int main(int argc, char** argv) {
	if (argc < 3) { fprintf(stderr, "usage: %s in.zar out.lz4.zar [hc_level] [threads]\n", argv[0]); return 2; }
	int level = argc > 3 ? atoi(argv[3]) : 6, nth = argc > 4 ? atoi(argv[4]) : 10;
	int ifd = ::open(argv[1], O_RDONLY); if (ifd < 0) { perror(argv[1]); return 1; }
	uint64_t fsize = lseek(ifd, 0, SEEK_END);
	Footer f; if (fsize < sizeof f || !pread_all(ifd, &f, sizeof f, fsize - sizeof f)) { fprintf(stderr, "not a zstd ZArchive\n"); return 1; }
	Footer::Deserialize(&f, &f);
	if (f.magic != Footer::kMagic || f.version != Footer::kVersion1 || f.totalSize != fsize) { fprintf(stderr, "not a zstd ZArchive\n"); return 1; }
	size_t nrec = f.sectionOffsetRecords.size / sizeof(CompressionOffsetRecord);
	std::vector<CompressionOffsetRecord> rec(nrec);
	if (!pread_all(ifd, rec.data(), nrec * sizeof(CompressionOffsetRecord), f.sectionOffsetRecords.offset)) { fprintf(stderr, "cannot read the offset records\n"); return 1; }
	CompressionOffsetRecord::Deserialize(rec.data(), nrec, rec.data());
	// per-block offset and size in the input
	uint64_t nblk = nrec * ENTRIES_PER_OFFSETRECORD;
	std::vector<uint64_t> ioff(nblk); std::vector<uint32_t> isz(nblk);
	for (size_t r = 0; r < nrec; r++) { uint64_t o = rec[r].baseOffset; for (size_t i = 0; i < ENTRIES_PER_OFFSETRECORD; i++) { ioff[r*ENTRIES_PER_OFFSETRECORD+i] = o; isz[r*ENTRIES_PER_OFFSETRECORD+i] = rec[r].size[i] + 1u; o += rec[r].size[i] + 1u; } }
	// the last record may be padded past the real data: drop blocks that start at or past the end
	while (nblk && ioff[nblk-1] >= f.sectionCompressedData.size) nblk--;
	printf("%s: %.1f GB, %llu blocks (%.1f GB raw), %zu offset records, LZ4-HC level %d, %d threads\n", argv[1], fsize/1e9,
		(unsigned long long)nblk, nblk*(double)BS/1e9, nrec, level, nth); fflush(stdout);
	opath = argv[2]; ofd = ::open(opath, O_WRONLY | O_CREAT | O_TRUNC, 0644); if (ofd < 0) { perror(opath); return 1; }
	sha_256_init(&sha, shaHash);
	std::vector<uint32_t> osz(nblk);
	const uint64_t BATCH = 4096; auto t0 = std::chrono::steady_clock::now();
	auto readBatch = [&](uint64_t b0) { std::vector<uint8_t> v; if (b0 >= nblk) return v; uint64_t b1 = std::min(nblk, b0 + BATCH);
		uint64_t a = ioff[b0], e = ioff[b1-1] + isz[b1-1]; v.resize(e - a); if (!pread_all(ifd, v.data(), v.size(), f.sectionCompressedData.offset + a)) fail("read failed"); return v; };
	auto next = std::async(std::launch::async, readBatch, 0);
	std::vector<std::vector<uint8_t>> enc(BATCH); std::atomic<bool> bad{false}; uint64_t rawBlocks = 0;
	for (uint64_t b0 = 0; b0 < nblk; b0 += BATCH) {
		std::vector<uint8_t> in = next.get(); next = std::async(std::launch::async, readBatch, b0 + BATCH);
		uint64_t b1 = std::min(nblk, b0 + BATCH); std::atomic<uint64_t> idx{b0};
		auto work = [&]() { ZSTD_DCtx* dc = ZSTD_createDCtx(); std::vector<uint8_t> raw(BS), back(BS); std::vector<uint8_t> tmp(LZ4_compressBound(BS));
			void* hc = malloc(LZ4_sizeofStateHC()); if (hc == nullptr || dc == nullptr) { fprintf(stderr, "out of memory\n"); bad = true; free(hc); ZSTD_freeDCtx(dc); return; }
			for (uint64_t b; (b = idx++) < b1;) {
				const uint8_t* src = in.data() + (ioff[b] - ioff[b0]);
				if (isz[b] == BS) memcpy(raw.data(), src, BS);
				else if (ZSTD_decompressDCtx(dc, raw.data(), BS, src, isz[b]) != BS) { fprintf(stderr, "zstd failed at block %llu\n", (unsigned long long)b); bad = true; break; }
				int n = LZ4_compress_HC_extStateHC(hc, (const char*)raw.data(), (char*)tmp.data(), BS, tmp.size(), level);
				auto& o = enc[b - b0];
				if (n <= 0 || (size_t)n >= BS) { o.assign(raw.begin(), raw.end()); continue; } // stored uncompressed
				if (LZ4_decompress_safe((const char*)tmp.data(), (char*)back.data(), n, BS) != (int)BS || memcmp(back.data(), raw.data(), BS)) { fprintf(stderr, "LZ4 round trip failed at block %llu\n", (unsigned long long)b); bad = true; break; }
				o.assign(tmp.begin(), tmp.begin() + n); }
			free(hc); ZSTD_freeDCtx(dc); };
		std::vector<std::thread> th; for (int i = 0; i < nth; i++) th.emplace_back(work); for (auto& t : th) t.join();
		if (bad) fail("conversion stopped");
		for (uint64_t b = b0; b < b1; b++) { auto& o = enc[b - b0]; osz[b] = o.size(); rawBlocks += o.size() == BS; out(o.data(), o.size()); }
		double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
		if ((b0 / BATCH) % 16 == 0 || b1 == nblk) { printf("  %5.1f%%  in %.1f GB  out %.1f GB  %.0f MB/s raw  %.0f s\n", 100.0*b1/nblk, ioff[b1-1]/1e9, opos/1e9, b1*(double)BS/1e6/s, s); fflush(stdout); }
	}
	next.get();
	Footer nf = f; nf.sectionCompressedData = {0, opos};
	// offset records for the new sizes; padded entries of the last record stay at size 1
	std::vector<CompressionOffsetRecord> nr(nrec); uint64_t o = 0;
	for (size_t r = 0; r < nrec; r++) { nr[r].baseOffset = o; for (size_t i = 0; i < ENTRIES_PER_OFFSETRECORD; i++) { uint64_t b = r*ENTRIES_PER_OFFSETRECORD+i; uint32_t s = b < nblk ? osz[b] : 1; nr[r].size[i] = (uint16_t)(s - 1); if (b < nblk) o += s; } }
	if (f.sectionCompressedData.offset != 0) fail("unexpected compressed data offset");
	CompressionOffsetRecord::Serialize(nr.data(), nrec, nr.data());
	nf.sectionOffsetRecords = {opos, nrec * sizeof(CompressionOffsetRecord)}; out(nr.data(), nrec * sizeof(CompressionOffsetRecord));
	auto copySec = [&](Footer::OffsetInfo src, Footer::OffsetInfo& dst) { std::vector<uint8_t> v(src.size); if (src.size && !pread_all(ifd, v.data(), src.size, src.offset)) fail("cannot read a metadata section"); dst = {opos, src.size}; if (src.size) out(v.data(), v.size()); };
	copySec(f.sectionNames, nf.sectionNames); copySec(f.sectionFileTree, nf.sectionFileTree);
	copySec(f.sectionMetaDirectory, nf.sectionMetaDirectory); copySec(f.sectionMetaData, nf.sectionMetaData);
	nf.version = 0x4b594c34u /* KYL4 */; nf.magic = Footer::kMagic; nf.totalSize = opos + sizeof(Footer);
	memset(nf.integrityHash, 0, sizeof nf.integrityHash); Footer tmp; Footer::Serialize(&nf, &tmp); sha_256_write(&sha, &tmp, sizeof tmp);
	sha_256_close(&sha); memcpy(nf.integrityHash, shaHash, sizeof nf.integrityHash);
	Footer::Serialize(&nf, &tmp); { ssize_t w = ::write(ofd, &tmp, sizeof tmp); if (w != (ssize_t)sizeof tmp) { perror("footer"); fail("footer not written"); } opos += w; }
	if (fsync(ofd) != 0 || close(ofd) != 0) { perror(opath); ofd = -1; unlink(opath); return 1; }
	printf("done: %.1f GB -> %.1f GB (%.1f%% of zstd), %llu blocks stored raw\n", fsize/1e9, opos/1e9, 100.0*opos/fsize, (unsigned long long)rawBlocks);
	return 0; }

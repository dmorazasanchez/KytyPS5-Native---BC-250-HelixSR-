// Tests for loader/rpf9Archive (PPSA38500 RPF9 table decryption and plain rebuild). No game data: the white-box tables
// are built here from a standard AES-256 key (the equivalent inverse cipher in table form, the shape the game's
// tables have), checked against the FIPS-197 and SP 800-38A known answers, then used on a synthetic archive.
#include "loader/rpf9Archive.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

using Loader::Rpf9::WhiteBoxKey;
using Loader::Rpf9::WhiteBoxTables;

int g_failed = 0;

void Check(bool value, const char* message) {
	if (!value) {
		std::fprintf(stderr, "Rpf9ArchiveTests: failed: %s\n", message);
		g_failed++;
	}
}

std::vector<uint8_t> Hex(const char* s) {
	std::vector<uint8_t> v;
	for (; s[0] != 0 && s[1] != 0; s += 2) v.push_back(static_cast<uint8_t>(std::strtoul(std::string(s, 2).c_str(), nullptr, 16)));
	return v;
}

// --- reference AES-256 (byte-oriented, test only)

uint8_t g_sbox[256], g_inv[256];

uint8_t Mul(uint8_t a, uint8_t b) {
	uint8_t r = 0;
	while (b != 0) {
		if ((b & 1) != 0) r ^= a;
		a = static_cast<uint8_t>((a << 1) ^ ((a & 0x80) != 0 ? 0x1B : 0));
		b >>= 1;
	}
	return r;
}

void InitSbox() {
	for (int x = 0; x < 256; x++) {
		uint8_t inv = 0;
		for (int y = 1; y < 256 && x != 0; y++) {
			if (Mul(static_cast<uint8_t>(x), static_cast<uint8_t>(y)) == 1) inv = static_cast<uint8_t>(y);
		}
		uint8_t s = inv;
		uint8_t r = inv;
		for (int i = 0; i < 4; i++) {
			r = static_cast<uint8_t>((r << 1) | (r >> 7));
			s ^= r;
		}
		g_sbox[x] = static_cast<uint8_t>(s ^ 0x63);
	}
	for (int x = 0; x < 256; x++) g_inv[g_sbox[x]] = static_cast<uint8_t>(x);
}

// 60 words, big-endian (row 0 in the high byte)
void Expand(const uint8_t key[32], uint32_t w[60]) {
	for (int i = 0; i < 8; i++) w[i] = (uint32_t {key[4 * i]} << 24) | (key[4 * i + 1] << 16) | (key[4 * i + 2] << 8) | key[4 * i + 3];
	uint8_t rcon = 1;
	for (int i = 8; i < 60; i++) {
		uint32_t t = w[i - 1];
		if (i % 8 == 0) {
			t = (t << 8) | (t >> 24);
			t = (uint32_t {g_sbox[t >> 24]} << 24) | (g_sbox[(t >> 16) & 0xFF] << 16) | (g_sbox[(t >> 8) & 0xFF] << 8) | g_sbox[t & 0xFF];
			t ^= uint32_t {rcon} << 24;
			rcon = Mul(rcon, 2);
		} else if (i % 8 == 4) {
			t = (uint32_t {g_sbox[t >> 24]} << 24) | (g_sbox[(t >> 16) & 0xFF] << 16) | (g_sbox[(t >> 8) & 0xFF] << 8) | g_sbox[t & 0xFF];
		}
		w[i] = w[i - 8] ^ t;
	}
}

void EncryptBlock(const uint32_t w[60], const uint8_t in[16], uint8_t out[16]) {
	uint8_t s[16];
	for (int i = 0; i < 16; i++) s[i] = in[i] ^ static_cast<uint8_t>(w[i / 4] >> (24 - 8 * (i % 4)));
	for (int round = 1; round <= 14; round++) {
		uint8_t t[16];
		for (int c = 0; c < 4; c++) {
			for (int r = 0; r < 4; r++) t[4 * c + r] = g_sbox[s[4 * ((c + r) & 3) + r]];
		}
		if (round != 14) {
			for (int c = 0; c < 4; c++) {
				const uint8_t a0 = t[4 * c], a1 = t[4 * c + 1], a2 = t[4 * c + 2], a3 = t[4 * c + 3];
				t[4 * c]     = Mul(a0, 2) ^ Mul(a1, 3) ^ a2 ^ a3;
				t[4 * c + 1] = a0 ^ Mul(a1, 2) ^ Mul(a2, 3) ^ a3;
				t[4 * c + 2] = a0 ^ a1 ^ Mul(a2, 2) ^ Mul(a3, 3);
				t[4 * c + 3] = Mul(a0, 3) ^ a1 ^ a2 ^ Mul(a3, 2);
			}
		}
		for (int i = 0; i < 16; i++) s[i] = t[i] ^ static_cast<uint8_t>(w[4 * round + i / 4] >> (24 - 8 * (i % 4)));
	}
	std::memcpy(out, s, 16);
}

void CbcEncrypt(const uint32_t w[60], const uint8_t iv[16], uint8_t* data, size_t size) {
	uint8_t prev[16];
	std::memcpy(prev, iv, 16);
	for (size_t at = 0; at + 16 <= size; at += 16) {
		uint8_t x[16];
		for (int i = 0; i < 16; i++) x[i] = data[at + i] ^ prev[i];
		EncryptBlock(w, x, data + at);
		std::memcpy(prev, data + at, 16);
	}
}

uint32_t InvMixWord(uint32_t v) {
	const uint8_t a[4] = {static_cast<uint8_t>(v >> 24), static_cast<uint8_t>(v >> 16), static_cast<uint8_t>(v >> 8), static_cast<uint8_t>(v)};
	const uint8_t c[4] = {0x0E, 0x0B, 0x0D, 0x09};
	uint32_t out = 0;
	for (int i = 0; i < 4; i++) {
		uint8_t b = 0;
		for (int k = 0; k < 4; k++) b ^= Mul(a[k], c[(k - i + 4) & 3]);
		out |= uint32_t {b} << (24 - 8 * i);
	}
	return out;
}

// The equivalent inverse cipher in the white-box form the game's tables have (ViceViewerVI WhiteBox.cs `Block`).
void MakeWhiteBox(const uint8_t key[32], WhiteBoxTables* t, WhiteBoxKey* k) {
	uint32_t w[60];
	Expand(key, w);
	for (int i = 0; i < 16; i++) {
		for (int x = 0; x < 256; x++) t->b[i * 256 + x] = static_cast<uint8_t>(x);
	}
	for (int j = 0; j < 4; j++) {
		for (int r = 0; r < 4; r++) {
			for (int x = 0; x < 256; x++) {
				// InvSubBytes of x in row r, then InvMixColumns: column with x' in row r only
				t->t[(4 * j + r) * 256 + x] = InvMixWord(uint32_t {g_inv[x]} << (24 - 8 * r));
			}
		}
	}
	std::memset(k, 0, sizeof(*k));
	for (int c = 0; c < 4; c++) k->k[c] = w[56 + c];
	for (int round = 0; round < 13; round++) {
		for (int c = 0; c < 4; c++) k->k[4 + 4 * round + c] = InvMixWord(w[4 * (13 - round) + c]);
	}
	for (int c = 0; c < 4; c++) {
		for (int r = 0; r < 4; r++) {
			for (int x = 0; x < 256; x++) k->f[(4 * c + r) * 256 + x] = g_inv[x] ^ static_cast<uint8_t>(w[c] >> (24 - 8 * r));
		}
	}
}

void TestKnownAnswers() {
	// FIPS-197 C.3
	const auto key = Hex("000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f");
	const auto pt  = Hex("00112233445566778899aabbccddeeff");
	const auto ct  = Hex("8ea2b7ca516745bfeafc49904b496089");
	uint32_t w[60];
	Expand(key.data(), w);
	uint8_t out[16];
	EncryptBlock(w, pt.data(), out);
	Check(std::memcmp(out, ct.data(), 16) == 0, "reference AES-256 encrypt (FIPS-197 C.3)");
	static WhiteBoxTables t;
	static WhiteBoxKey k;
	MakeWhiteBox(key.data(), &t, &k);
	Loader::Rpf9::DecryptBlock(t, k, ct.data(), out);
	Check(std::memcmp(out, pt.data(), 16) == 0, "white-box decrypt (FIPS-197 C.3)");

	// SP 800-38A F.2.5 CBC-AES256
	const auto key2 = Hex("603deb1015ca71be2b73aef0857d77811f352c073b6108d72d9810a30914dff4");
	const auto iv   = Hex("000102030405060708090a0b0c0d0e0f");
	auto data       = Hex("f58c4c04d6e5f1ba779eabfb5f7bfbd69cfc4e967edb808d679f777bc6702c7d");
	const auto want = Hex("6bc1bee22e409f96e93d7e117393172aae2d8a571e03ac9c9eb76fac45af8e51");
	MakeWhiteBox(key2.data(), &t, &k);
	Loader::Rpf9::CbcDecrypt(t, k, iv.data(), data.data(), data.size());
	Check(data == want, "white-box CBC decrypt (SP 800-38A F.2.5)");
}

void Put16(std::vector<uint8_t>& b, size_t at, uint16_t v) { std::memcpy(b.data() + at, &v, 2); }
void Put32(std::vector<uint8_t>& b, size_t at, uint32_t v) { std::memcpy(b.data() + at, &v, 4); }
void Put64(std::vector<uint8_t>& b, size_t at, uint64_t v) { std::memcpy(b.data() + at, &v, 8); }

// A plain archive shaped like the game's prompt archive: chunk directory { 1, 5 }, columns location (main), name
// (main), digest (trailer); two stored files.
std::vector<uint8_t> PlainArchive(bool with_chunk1, const uint8_t rest_iv[16], uint32_t rest_key) {
	const size_t dir_n = with_chunk1 ? 2 : 1;
	const size_t a_end = 0x40 + 16;          // directory, 16-byte aligned
	const size_t data_len = 0x20 + 0x10;     // chunk data (22 bytes of chunk 1 + chunk 5), plus a 0x10 digest part
	const size_t digest_len = 0x10;
	const size_t desc = 0x40 + 16 + data_len; // 0x80
	const size_t ncol = 3, count = 2, w = 1;
	const size_t idx = desc + ncol * 24;           // 0xC8
	const size_t data = (idx + 2 * count * w + 7) / 8 * 8;
	const size_t toc_end = (data + 2 * 24 + 2 * 8 + 15) / 16 * 16;
	const size_t tidx = toc_end, tdata = (tidx + count + 7) / 8 * 8;
	const size_t toc_size = (tdata + 2 * 8 + 15) / 16 * 16;
	std::vector<uint8_t> b(0x400, 0);
	std::memcpy(b.data(), "9FPR", 4);
	Put32(b, 4, static_cast<uint32_t>(toc_size));
	Put32(b, 8, static_cast<uint32_t>(toc_end));
	Put16(b, 0x1A, static_cast<uint16_t>(dir_n));
	Put32(b, 0x1C, static_cast<uint32_t>(data_len));
	Put16(b, 0x20, static_cast<uint16_t>(ncol));
	Put16(b, 0x22, 1);
	Put32(b, 0x24, static_cast<uint32_t>(count));
	b[0x2C] = 1;
	b[0x2D] = 1;
	b[0x2E] = with_chunk1 ? 7 : 0;
	Put32(b, 0x30, static_cast<uint32_t>(digest_len));
	// directory: chunk 1 at 0, chunk 5 at 0x18 (from a_end)
	size_t d = 0x40;
	if (with_chunk1) {
		Put16(b, d, 1); Put16(b, d + 2, 0); Put32(b, d + 4, 0); d += 8;
		Put32(b, a_end, rest_key); Put16(b, a_end + 4, 0x10); std::memcpy(b.data() + a_end + 6, rest_iv, 16);
	}
	Put16(b, d, 5); Put16(b, d + 2, 0); Put32(b, d + 4, 0x18);
	for (int i = 0; i < 8; i++) b[a_end + 0x18 + i] = static_cast<uint8_t>(0xA0 + i);
	// columns: { hash, rows, offset, stride, ... }
	const uint64_t hashes[3] = {0x33F70DFAF2C50989ull, 0x73BCB72DCE74F11Full, 0xB6F5BDB2C66DA2E9ull};
	const uint32_t offs[3] = {0, 48, 0};
	const uint16_t strides[3] = {24, 8, 8};
	for (size_t j = 0; j < ncol; j++) {
		Put64(b, desc + j * 24, hashes[j]); Put32(b, desc + j * 24 + 8, 2); Put32(b, desc + j * 24 + 12, offs[j]);
		Put16(b, desc + j * 24 + 16, strides[j]);
	}
	for (size_t e = 0; e < count; e++) {
		b[idx + e * 2] = static_cast<uint8_t>(e);     // location row e
		b[idx + e * 2 + 1] = static_cast<uint8_t>(e); // name row e
		b[tidx + e] = static_cast<uint8_t>(e);        // digest row e
	}
	// files at 0x400 (16 bytes "first file......") and 0x410 (5 bytes "second")
	const uint64_t off[2] = {0x400, 0x410}, size[2] = {16, 6};
	for (size_t e = 0; e < count; e++) {
		const size_t o = data + e * 24;
		Put64(b, o, (off[e] >> 4) | (uint64_t {0x42} << 40));
		Put64(b, o + 8, (size[e] + 15) / 16);
		Put64(b, o + 16, size[e]);
		Put64(b, data + 48 + e * 8, 0x1111111111111111ull * (e + 1));
		Put64(b, tdata + e * 8, 0xD0D0D0D0D0D0D000ull + e);
	}
	b.resize(0x420, 0);
	std::memcpy(b.data() + 0x400, "first file......", 16);
	std::memcpy(b.data() + 0x410, "second", 6);
	return b;
}

void TestMakePlainAndReplace() {
	static WhiteBoxTables t;
	static WhiteBoxKey root, rest;
	const auto root_key = Hex("1f1e1d1c1b1a191817161514131211100f0e0d0c0b0a09080706050403020100");
	const auto rest_key = Hex("00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff");
	const auto root_iv  = Hex("a0a1a2a3a4a5a6a7a8a9aaabacadaeaf");
	const auto rest_iv  = Hex("b0b1b2b3b4b5b6b7b8b9babbbcbdbebf");
	MakeWhiteBox(root_key.data(), &t, &root);
	MakeWhiteBox(rest_key.data(), &t, &rest); // the tables do not depend on the key

	// encrypted archive: A+B under the root key, the rest and the trailer under chunk 1's key, each from its IV
	auto enc = PlainArchive(true, rest_iv.data(), 0x10000006);
	const size_t toc_size = 0, a_end = 0x50;
	(void)toc_size;
	uint32_t wr[60], ws[60];
	Expand(root_key.data(), wr);
	Expand(rest_key.data(), ws);
	uint32_t ts, te;
	std::memcpy(&ts, enc.data() + 4, 4);
	std::memcpy(&te, enc.data() + 8, 4);
	const size_t ab_end = a_end + 0x30 - 0x10;
	auto clear_with_chunk1 = enc;
	CbcEncrypt(wr, root_iv.data(), enc.data() + 0x40, ab_end - 0x40);
	CbcEncrypt(ws, rest_iv.data(), enc.data() + ab_end, te - ab_end);
	CbcEncrypt(ws, rest_iv.data(), enc.data() + te, ts - te);
	Check(enc != clear_with_chunk1, "synthetic archive encrypted");

	Loader::Rpf9::Keys keys;
	keys.Set(t, root_iv.data(), 0x10000005);
	keys.Add(0x10000005, root);
	keys.Add(0x10000006, rest);
	std::vector<uint8_t> plain;
	std::string error;
	Check(Loader::Rpf9::MakePlain(enc, keys, &plain, &error), ("MakePlain: " + error).c_str());

	// expected: the clear archive without chunk 1 in the directory, count 1, descriptor 0; chunk 1's bytes stay
	auto want = clear_with_chunk1;
	std::memset(want.data() + 0x40, 0, 16);
	std::memcpy(want.data() + 0x40, clear_with_chunk1.data() + 0x48, 8);
	want[0x1A] = 1;
	want[0x2E] = 0;
	Check(plain == want, "MakePlain gives the clear table, chunk 1 dropped");

	std::vector<Loader::Rpf9::Entry> entries;
	Check(Loader::Rpf9::ListEntries(plain, &entries, &error), ("ListEntries: " + error).c_str());
	Check(entries.size() == 2 && entries[0].offset == 0x400 && entries[0].size == 16 && entries[1].offset == 0x410 &&
	          entries[1].size == 6 && entries[1].type == 0x42 && entries[1].name == 0x2222222222222222ull &&
	          !entries[1].resource && !entries[1].encrypted,
	      "ListEntries reads locations, names, types");

	const std::vector<uint8_t> contents(37, 0x5A);
	std::vector<uint8_t> out;
	Check(Loader::Rpf9::ReplaceEntry(plain, 1, contents, &out, &error), ("ReplaceEntry: " + error).c_str());
	Check(out.size() == 0x420 + 48, "ReplaceEntry appends 16-byte aligned");
	std::vector<Loader::Rpf9::Entry> after;
	Loader::Rpf9::ListEntries(out, &after, &error);
	Check(after.size() == 2 && after[1].offset == 0x420 && after[1].size == 37 && after[1].stored == 48 &&
	          after[1].type == 0x42 && after[0].offset == 0x400 && after[0].size == 16,
	      "ReplaceEntry rewrites only the entry's location");
	Check(std::memcmp(out.data() + 0x420, contents.data(), 37) == 0, "new contents in place");
	size_t diff = 0;
	for (size_t i = 0; i < plain.size(); i++) diff += plain[i] != out[i] ? 1 : 0;
	Check(diff <= 8, "nothing but the location row changes in the old bytes");

	// refusals
	Check(!Loader::Rpf9::MakePlain(plain, keys, &out, &error), "MakePlain refuses a plain table");
	Loader::Rpf9::Keys none;
	none.Set(t, root_iv.data(), 0x10000005);
	Check(!Loader::Rpf9::MakePlain(enc, none, &out, &error), "MakePlain refuses without the root key");
	Loader::Rpf9::Keys wrong;
	wrong.Set(t, root_iv.data(), 0x10000005);
	wrong.Add(0x10000005, rest);
	Check(!Loader::Rpf9::MakePlain(enc, wrong, &out, &error), "MakePlain refuses when the root key is wrong");
	Check(!Loader::Rpf9::ReplaceEntry(plain, 5, contents, &out, &error), "ReplaceEntry refuses a missing entry");
}

void TestKeysLoad() {
	// a fake executable: tables, IV, a key table with one decrypting and one encrypting blob, pointers relocated
	std::vector<uint8_t> image(0x40000, 0);
	const uint64_t base = 0x900000000ull;
	const Loader::Rpf9::EbootLayout layout {0x100, 0x1000, 0x2000, 0x6000, 0x10000005};
	const uint64_t blob_va = 0x8000;
	const uint64_t entries[2][3] = {{(0x10000005ull << 32) | 0x02000000u, base + blob_va, 0x10F4},
	                                {(0x10000005ull << 32) | 0x01000000u, base + blob_va + 0x2000, 0x10F4}};
	std::memcpy(image.data() + layout.key_table, entries, sizeof(entries));
	image[blob_va + 4] = 0x77; // k[0] low byte
	auto read = [&](uint64_t va, void* dst, size_t size) {
		if (va + size > image.size()) return false;
		std::memcpy(dst, image.data() + va, size);
		return true;
	};
	Loader::Rpf9::Keys keys;
	std::string error;
	Check(keys.Load(layout, read, base, &error), ("Keys::Load: " + error).c_str());
	Check(keys.Count() == 1 && keys.Find(0x10000005) != nullptr && keys.Find(0x10000005)->k[0] == 0x77,
	      "Keys::Load takes only decrypting blobs and un-relocates their pointers");
}

} // namespace

int main() {
	InitSbox();
	TestKnownAnswers();
	TestMakePlainAndReplace();
	TestKeysLoad();
	if (g_failed != 0) {
		std::fprintf(stderr, "Rpf9ArchiveTests: %d failed\n", g_failed);
		return 1;
	}
	std::printf("Rpf9ArchiveTests: all passed\n");
	return 0;
}

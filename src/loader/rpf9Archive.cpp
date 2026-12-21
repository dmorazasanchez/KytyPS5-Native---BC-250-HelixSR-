#include "loader/rpf9Archive.h"

#include <algorithm>
#include <cstring>

namespace Loader::Rpf9 {

namespace {

constexpr size_t   kKeyBlobSize     = 0x10F4; // u32 magic, 60 u32 round words, 4096 bytes final tables
constexpr int      kKeyTableEntries = 64;
constexpr uint32_t kDecryptKey      = 0x02000000; // low word of a decrypting blob's id
constexpr size_t   kMaxArchive      = size_t {256} << 20;

// Column hashes (vicerpf core/src/rpf.rs).
constexpr uint64_t kColCipher = 0x286030A358A789FBull;
constexpr uint64_t kColLoc    = 0x33F70DFAF2C50989ull;
constexpr uint64_t kColLocRsc = 0xBA180AFB232D1B4Bull;
constexpr uint64_t kColName   = 0x73BCB72DCE74F11Full;
constexpr uint64_t kColChunks = 0xE0C12D7A5D4884C5ull;

uint16_t U16(const uint8_t* p) { uint16_t v; std::memcpy(&v, p, 2); return v; }
uint32_t U32(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }
uint64_t U64(const uint8_t* p) { uint64_t v; std::memcpy(&v, p, 8); return v; }
void Put16(uint8_t* p, uint16_t v) { std::memcpy(p, &v, 2); }
void Put64(uint8_t* p, uint64_t v) { std::memcpy(p, &v, 8); }

size_t Align(size_t x, size_t a) { return (x + a - 1) / a * a; }

uint32_t Byte(uint32_t w, int r) { return (w >> (24 - 8 * r)) & 0xFFu; }

bool Fail(std::string* error, const std::string& text) {
	if (error != nullptr) *error = text;
	return false;
}

// The plain table's layout (vicerpf rpf.rs `sections`).
struct Layout {
	size_t   toc_size = 0, toc_end = 0;
	size_t   columns = 0, trailer_columns = 0, count = 0, width = 0;
	size_t   desc = 0, index = 0, data = 0, tindex = 0, tdata = 0;
	uint32_t null = 0;
};

bool ReadLayout(const std::vector<uint8_t>& a, Layout* l, std::string* error) {
	if (a.size() < 0x40 || std::memcmp(a.data(), "9FPR", 4) != 0) return Fail(error, "not an RPF9 archive");
	const uint8_t* h = a.data();
	if (h[0x2E] != 0) return Fail(error, "table is encrypted");
	l->toc_size = U32(h + 4);
	l->toc_end  = U32(h + 8);
	const size_t dir_n    = U16(h + 0x1A);
	const size_t data_len = U32(h + 0x1C);
	l->columns         = U16(h + 0x20);
	l->trailer_columns = U16(h + 0x22);
	l->count           = U32(h + 0x24);
	l->width           = h[0x2C];
	if ((h[0x2D] & 1) == 0 || (l->width != 1 && l->width != 2 && l->width != 4) || l->trailer_columns > l->columns ||
	    l->toc_end > l->toc_size || l->toc_size > a.size() || l->count > 0x100000 || l->columns > 64) {
		return Fail(error, "table layout not handled");
	}
	l->desc   = Align(0x40 + Align(dir_n * 8, 16) + data_len, 16);
	l->index  = Align(l->desc + l->columns * 24, l->width);
	l->data   = Align(l->index + (l->columns - l->trailer_columns) * l->count * l->width, 8);
	l->tindex = Align(l->toc_end, l->width);
	l->tdata  = Align(l->tindex + l->trailer_columns * l->count * l->width, 8);
	l->null   = l->width == 4 ? 0xFFFFFFFFu : (1u << (8 * l->width)) - 1;
	if (l->desc + l->columns * 24 > l->toc_end || l->tdata > l->toc_size) return Fail(error, "table sections out of range");
	return true;
}

struct Column {
	uint64_t hash;
	uint32_t rows, offset;
	uint16_t stride;
};

Column ColumnAt(const std::vector<uint8_t>& a, const Layout& l, size_t j) {
	const uint8_t* p = a.data() + l.desc + j * 24;
	return {U64(p), U32(p + 8), U32(p + 12), U16(p + 16)};
}

// Row index of entry e in column j, or -1 when absent.
int64_t RowOf(const std::vector<uint8_t>& a, const Layout& l, size_t e, size_t j) {
	const size_t nmain = l.columns - l.trailer_columns;
	const size_t at = (j < nmain) ? l.index + (e * nmain + j) * l.width : l.tindex + (e * l.trailer_columns + (j - nmain)) * l.width;
	uint32_t i = 0;
	std::memcpy(&i, a.data() + at, l.width);
	return i == l.null ? -1 : int64_t {i};
}

// Where entry e's value of column j lies, or 0 when absent or out of range.
size_t ValueAt(const std::vector<uint8_t>& a, const Layout& l, size_t e, size_t j) {
	const int64_t i = RowOf(a, l, e, j);
	if (i < 0) return 0;
	const Column c = ColumnAt(a, l, j);
	const size_t base = j < l.columns - l.trailer_columns ? l.data : l.tdata;
	const size_t at   = base + c.offset + static_cast<size_t>(i) * c.stride;
	return at + c.stride <= l.toc_size ? at : 0;
}

int FindColumn(const std::vector<uint8_t>& a, const Layout& l, uint64_t hash) {
	for (size_t j = 0; j < l.columns; j++) {
		if (ColumnAt(a, l, j).hash == hash) return static_cast<int>(j);
	}
	return -1;
}

} // namespace

EbootLayout Ppsa38500V010020001() {
	return {0x9ED4620, 0x9B33D80, 0x9B34D80, 0x9AC0A80, 0x10000005};
}

bool Keys::Load(const EbootLayout& layout, const EbootReader& read, uint64_t image_base, std::string* error) {
	m_keys.clear();
	if (!read(layout.dec_bytes, m_tables.b, sizeof(m_tables.b)) || !read(layout.dec_words, m_tables.t, sizeof(m_tables.t)) ||
	    !read(layout.root_iv, m_root_iv, sizeof(m_root_iv))) {
		return Fail(error, "cipher tables not readable");
	}
	m_root_key_id = layout.root_key_id;
	for (int i = 0; i < kKeyTableEntries; i++) {
		uint64_t entry[3] = {};
		if (!read(layout.key_table + 24 * static_cast<uint64_t>(i), entry, sizeof(entry))) return Fail(error, "key table not readable");
		if (entry[1] == 0 && entry[2] == 0) break;
		if (entry[2] != kKeyBlobSize || (entry[0] & 0xFFFFFFFFull) != kDecryptKey) continue;
		const uint64_t va = (image_base != 0 && entry[1] >= image_base) ? entry[1] - image_base : entry[1];
		std::vector<uint8_t> blob(kKeyBlobSize);
		if (!read(va, blob.data(), blob.size())) return Fail(error, "key blob not readable");
		WhiteBoxKey key {};
		std::memcpy(key.k, blob.data() + 4, sizeof(key.k));
		std::memcpy(key.f, blob.data() + 4 + sizeof(key.k), sizeof(key.f));
		m_keys[static_cast<uint32_t>(entry[0] >> 32)] = key;
	}
	if (m_keys.empty()) return Fail(error, "no key blobs in the key table");
	return true;
}

const WhiteBoxKey* Keys::Find(uint32_t key_id) const {
	auto it = m_keys.find(key_id);
	return it == m_keys.end() ? nullptr : &it->second;
}

void DecryptBlock(const WhiteBoxTables& tables, const WhiteBoxKey& key, const uint8_t in[16], uint8_t out[16]) {
	uint32_t s[4];
	for (int c = 0; c < 4; c++) {
		s[c] = key.k[c];
		for (int r = 0; r < 4; r++) s[c] ^= uint32_t {tables.b[(4 * c + r) * 256 + in[4 * c + r]]} << (24 - 8 * r);
	}
	for (int round = 0; round < 13; round++) {
		uint32_t v[4];
		for (int c = 0; c < 4; c++) {
			v[c] = key.k[4 + 4 * round + c];
			for (int r = 0; r < 4; r++) {
				const int j = (c + 3 * r) & 3;
				v[c] ^= tables.t[(4 * j + r) * 256 + Byte(s[j], r)];
			}
		}
		std::memcpy(s, v, sizeof(s));
	}
	for (int c = 0; c < 4; c++) {
		for (int r = 0; r < 4; r++) out[4 * c + r] = key.f[(4 * c + r) * 256 + Byte(s[(c + 3 * r) & 3], r)];
	}
}

void CbcDecrypt(const WhiteBoxTables& tables, const WhiteBoxKey& key, const uint8_t iv[16], uint8_t* data, size_t size) {
	uint8_t prev[16], cur[16], plain[16];
	std::memcpy(prev, iv, 16);
	for (size_t at = 0; at + 16 <= size; at += 16) {
		std::memcpy(cur, data + at, 16);
		DecryptBlock(tables, key, cur, plain);
		for (int i = 0; i < 16; i++) data[at + i] = plain[i] ^ prev[i];
		std::memcpy(prev, cur, 16);
	}
}

bool MakePlain(const std::vector<uint8_t>& archive, const Keys& keys, std::vector<uint8_t>* plain, std::string* error) {
	if (archive.size() < 0x40 || archive.size() > kMaxArchive || std::memcmp(archive.data(), "9FPR", 4) != 0) {
		return Fail(error, "not an RPF9 archive");
	}
	const uint8_t* h = archive.data();
	if (h[0x2E] != 7) return Fail(error, "table descriptor " + std::to_string(h[0x2E]) + " not handled (7 is)");
	const size_t toc_size   = U32(h + 4);
	const size_t toc_end    = U32(h + 8);
	const size_t dir_n      = U16(h + 0x1A);
	const size_t data_len   = U32(h + 0x1C);
	const size_t digest_len = U32(h + 0x30);
	const size_t a_end      = 0x40 + Align(dir_n * 8, 16);
	if (digest_len > data_len) return Fail(error, "table spans out of range");
	const size_t ab_end = a_end + data_len - digest_len;
	if (ab_end > toc_end || toc_end > toc_size || toc_size > archive.size() || (ab_end - 0x40) % 16 != 0 ||
	    (toc_end - ab_end) % 16 != 0 || (toc_size - toc_end) % 16 != 0) {
		return Fail(error, "table spans out of range");
	}
	const WhiteBoxKey* root = keys.Find(keys.RootKeyId());
	if (root == nullptr) return Fail(error, "root key not in the executable");

	std::vector<uint8_t> a = archive;
	CbcDecrypt(keys.Tables(), *root, keys.RootIv(), a.data() + 0x40, ab_end - 0x40);
	// chunk directory: { u16 id, u16 n, u32 offset from a_end }; chunk 1 = { u32 key, u16 alg, iv[16] } of the rest
	std::vector<uint64_t> kept;
	size_t chunk1 = 0;
	bool have1 = false;
	for (size_t i = 0; i < dir_n; i++) {
		const uint8_t* d = a.data() + 0x40 + i * 8;
		if (U16(d) == 1) {
			chunk1 = a_end + U32(d + 4);
			have1  = true;
		} else {
			kept.push_back(U64(d));
		}
	}
	if (!have1 || chunk1 + 22 > ab_end) return Fail(error, "no chunk 1 (wrong key or executable version?)");
	if (Align(kept.size() * 8, 16) != a_end - 0x40) return Fail(error, "chunk directory would change size");
	const uint32_t rest_key = U32(a.data() + chunk1);
	const uint16_t rest_alg = U16(a.data() + chunk1 + 4);
	uint8_t iv[16];
	std::memcpy(iv, a.data() + chunk1 + 6, 16);
	const WhiteBoxKey* rk = keys.Find(rest_key);
	if (rest_alg != 0x10 || rk == nullptr) return Fail(error, "chunk 1 names a key or cipher not handled");
	CbcDecrypt(keys.Tables(), *rk, iv, a.data() + ab_end, toc_end - ab_end);
	CbcDecrypt(keys.Tables(), *rk, iv, a.data() + toc_end, toc_size - toc_end); // the trailer: a second stream

	std::memset(a.data() + 0x40, 0, a_end - 0x40);
	for (size_t i = 0; i < kept.size(); i++) Put64(a.data() + 0x40 + i * 8, kept[i]);
	Put16(a.data() + 0x1A, static_cast<uint16_t>(kept.size()));
	a[0x2E] = 0;
	*plain = std::move(a);
	return true;
}

bool ListEntries(const std::vector<uint8_t>& plain, std::vector<Entry>* entries, std::string* error) {
	Layout l;
	if (!ReadLayout(plain, &l, error)) return false;
	const int name = FindColumn(plain, l, kColName), loc = FindColumn(plain, l, kColLoc);
	const int rsc = FindColumn(plain, l, kColLocRsc), cipher = FindColumn(plain, l, kColCipher);
	const int chunks = FindColumn(plain, l, kColChunks);
	entries->clear();
	for (size_t e = 0; e < l.count; e++) {
		Entry en;
		const uint8_t* b = plain.data();
		if (name >= 0) {
			if (size_t o = ValueAt(plain, l, e, name)) en.name = U64(b + o);
		}
		size_t o = rsc >= 0 ? ValueAt(plain, l, e, rsc) : 0;
		if (o != 0) {
			// { u32 virtual size | flags, u32 physical size, u32 stored >> 4, u32 offset >> 4, u8 type, ... }
			const uint64_t virt = U32(b + o) & 0x7FFFFFF0u;
			en.resource    = true;
			en.offset      = uint64_t {U32(b + o + 12)} << 4;
			en.stored      = uint64_t {U32(b + o + 8)} << 4;
			en.size        = (U32(b + o + 4) & 0xFFFFFFF0u) + virt;
			en.type        = b[o + 0x10];
			en.location_at = o;
		} else {
			o = loc >= 0 ? ValueAt(plain, l, e, loc) : 0;
			if (o == 0) return Fail(error, "an entry has no location");
			// { u40 offset >> 4, u8 type at +5, ...; u40 stored >> 4; u44 size }
			en.offset      = (U64(b + o) & 0xFFFFFFFFFFull) << 4;
			en.stored      = (U64(b + o + 8) & 0xFFFFFFFFFFull) << 4;
			en.size        = U64(b + o + 16) & 0xFFFFFFFFFFFull;
			en.type        = b[o + 5];
			en.location_at = o;
		}
		en.encrypted = cipher >= 0 && RowOf(plain, l, e, cipher) >= 0;
		en.chunked   = chunks >= 0 && RowOf(plain, l, e, chunks) >= 0;
		entries->push_back(en);
	}
	return true;
}

bool ReplaceEntry(const std::vector<uint8_t>& plain, size_t index, const std::vector<uint8_t>& contents,
                  std::vector<uint8_t>* out, std::string* error) {
	Layout l;
	if (!ReadLayout(plain, &l, error)) return false;
	std::vector<Entry> entries;
	if (!ListEntries(plain, &entries, error)) return false;
	if (index >= entries.size()) return Fail(error, "no such entry");
	const Entry& en = entries[index];
	if (en.resource || en.encrypted || en.chunked) return Fail(error, "only stored, unencrypted files are replaced");
	const int loc = FindColumn(plain, l, kColLoc);
	const int64_t row = RowOf(plain, l, index, loc);
	for (size_t e = 0; e < l.count; e++) {
		if (e != index && RowOf(plain, l, e, loc) == row) return Fail(error, "location row shared with another entry");
	}
	const size_t at     = Align(plain.size(), 16);
	const size_t stored = Align(contents.size(), 16);
	if (at + stored > kMaxArchive || (at >> 4) > 0xFFFFFFFFFFull) return Fail(error, "archive too large");
	std::vector<uint8_t> a(at + stored, 0);
	std::memcpy(a.data(), plain.data(), plain.size());
	if (!contents.empty()) std::memcpy(a.data() + at, contents.data(), contents.size());
	uint8_t* p = a.data() + en.location_at;
	const uint64_t q0 = U64(p), q1 = U64(p + 8), q2 = U64(p + 16);
	Put64(p, (q0 & ~0xFFFFFFFFFFull) | (at >> 4));
	Put64(p + 8, (q1 & ~0xFFFFFFFFFFull) | (stored >> 4));
	Put64(p + 16, (q2 & ~0xFFFFFFFFFFFull) | contents.size());
	*out = std::move(a);
	return true;
}

} // namespace Loader::Rpf9

#ifndef KYTY_LOADER_RPF9_ARCHIVE_H_
#define KYTY_LOADER_RPF9_ARCHIVE_H_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

// RPF9 archives of GTA VI (PPSA38500) for the controller-glyph switch (design-pad-glyphs.md, KYTY_PAD_GLYPHS): turn a
// nested archive's encrypted table of contents into a plain one and replace one stored file in it. Nothing here
// touches the game: the caller hands in the archive's bytes and a reader of the game's own executable, and serves the
// result as a loose file.
//
// Format from the community notes this follows: vicerpf (github.com/0x000NULL/vicerpf, MIT: docs/FORMAT.md,
// core/src/rpf.rs, core/src/write.rs) and ViceViewerVI (github.com/rpfexplorer/ViceViewerVI, MIT: src/Core/Eboot.cs,
// WhiteBox.cs, Rpf9.cs). The table is decrypted with the game's "white-box" AES tables and per-key blobs read from
// the user's executable; no key is stored in Kyty. The executable holds only the decrypting direction, so a rebuilt
// table is written in the clear (header +0x2E = 0, chunk 1 dropped), which the game loads once its signature check is
// skipped (P0e2, 2026-12-17).
namespace Loader::Rpf9 {

// Where the tables live in an executable (virtual addresses of the ELF, before relocation).
struct EbootLayout {
	uint64_t key_table;   // 64 entries of { u64 id, u64 pointer to the key blob, u64 blob length }
	uint64_t dec_bytes;   // 4096 bytes: the input byte tables of the decrypting direction
	uint64_t dec_words;   // 4096 u32: its round tables
	uint64_t root_iv;     // 16 bytes: the IV of the table's first stream
	uint32_t root_key_id; // key of the table's first stream
};

// GTA VI 01.002.001 (ViceViewerVI's addresses; the root key id and loader address match the user's eboot read).
EbootLayout GtaVi010020001();

// Reads `size` bytes at executable virtual address `va`; false when unmapped.
using EbootReader = std::function<bool(uint64_t va, void* dst, size_t size)>;

struct WhiteBoxKey {
	uint32_t k[60];   // round words (big-endian columns, row 0 in the high byte)
	uint8_t  f[4096]; // last-round byte tables, key folded in
};

struct WhiteBoxTables {
	uint8_t  b[4096]; // input byte tables
	uint32_t t[4096]; // round tables
};

class Keys {
public:
	// Reads the tables and the decrypting key blobs. `image_base`: subtracted from the key table's pointers when they
	// are already relocated (an image mapped by Kyty); 0 for pointers that are virtual addresses.
	bool Load(const EbootLayout& layout, const EbootReader& read, uint64_t image_base, std::string* error);

	const WhiteBoxKey* Find(uint32_t key_id) const; // the decrypting blob of `key_id`, or nullptr
	const WhiteBoxTables& Tables() const { return m_tables; }
	const uint8_t* RootIv() const { return m_root_iv; }
	uint32_t RootKeyId() const { return m_root_key_id; }
	size_t Count() const { return m_keys.size(); }

	// For tests: tables and keys made elsewhere.
	void Set(const WhiteBoxTables& tables, const uint8_t root_iv[16], uint32_t root_key_id) {
		m_tables = tables;
		for (int i = 0; i < 16; i++) m_root_iv[i] = root_iv[i];
		m_root_key_id = root_key_id;
	}
	void Add(uint32_t key_id, const WhiteBoxKey& key) { m_keys[key_id] = key; }

private:
	WhiteBoxTables m_tables {};
	uint8_t m_root_iv[16] {};
	uint32_t m_root_key_id = 0;
	std::unordered_map<uint32_t, WhiteBoxKey> m_keys;
};

// One 16-byte block through the decrypting white-box.
void DecryptBlock(const WhiteBoxTables& tables, const WhiteBoxKey& key, const uint8_t in[16], uint8_t out[16]);
// CBC over whole blocks, in place; a tail shorter than a block is left as it is.
void CbcDecrypt(const WhiteBoxTables& tables, const WhiteBoxKey& key, const uint8_t iv[16], uint8_t* data, size_t size);

// The archive with its table decrypted and stored in the clear. False (and `error`) for anything not handled: only
// table descriptor 7 (the PS5 build's: one A+B stream under the root key, chunk 1 keying the rest) is.
bool MakePlain(const std::vector<uint8_t>& archive, const Keys& keys, std::vector<uint8_t>* plain, std::string* error);

struct Entry {
	bool     resource = false; // a resource (its own location column), not handled by Replace
	uint64_t name = 0;         // name hash
	uint64_t offset = 0;       // from the archive start
	uint64_t stored = 0;       // bytes stored (16-byte units in the table)
	uint64_t size = 0;         // bytes of contents
	uint8_t  type = 0;
	bool     encrypted = false;
	bool     chunked = false;  // compressed in chunks
	size_t   location_at = 0;  // where its location row lies in the archive
};

// Entries of a plain archive (MakePlain's output).
bool ListEntries(const std::vector<uint8_t>& plain, std::vector<Entry>* entries, std::string* error);

// A new plain archive in which entry `index` (a stored, unencrypted file) holds `contents`: appended at the end,
// 16-byte aligned, and its location row rewritten. The old bytes stay, unreferenced. False if the entry's form is not
// that, or its location row is shared with another entry.
bool ReplaceEntry(const std::vector<uint8_t>& plain, size_t index, const std::vector<uint8_t>& contents,
                  std::vector<uint8_t>* out, std::string* error);

} // namespace Loader::Rpf9

#endif /* KYTY_LOADER_RPF9_ARCHIVE_H_ */

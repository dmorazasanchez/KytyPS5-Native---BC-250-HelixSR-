#ifndef KYTY_LOADER_GFX_ABC_H_
#define KYTY_LOADER_GFX_ABC_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

// ActionScript 3 bytecode (ABC) inside Scaleform GFx movies, for the controller-glyph switch (design-pad-glyphs.md,
// KYTY_PAD_GLYPHS). Two edits of PPSA38500's UI movies, both proven in game (P0g2/P0h, 2026-12-18):
//  - AddPlatformSets: the icon movie gets copies of its `platform_ps5.input_icons::Main_Button_<n>` classes under
//    `platform_<tag>` packages, inside its one ABC block (copies in extra blocks are not found by the game);
//  - AddPlatformReinit: `InputIconV2.init` calls `initPlatformPackagePath` first, so each prompt reads the platform
//    name (Capabilities.os) again when it is set up, instead of once per movie.
// The block is read into entries that keep their original bytes and written back unchanged unless edited (Parse +
// Write is the identity, checked by the tests). Format: Adobe "ActionScript Virtual Machine 2 Overview" (2007).
// Inputs are bounded (kMaxAbc) and every read is checked; anything not understood is refused with a reason.
namespace Loader::GfxAbc {

constexpr size_t kMaxAbc   = size_t {16} << 20;
constexpr size_t kMaxMovie = size_t {64} << 20;

struct Trait {
	uint32_t              name = 0;
	uint8_t               kind_byte = 0; // low 4 bits kind, 0x40 = has metadata
	uint32_t              slot = 0, type = 0, vindex = 0;
	uint8_t               vkind = 0;
	uint32_t              disp = 0, method = 0, classi = 0;
	std::vector<uint32_t> meta;
	int                   Kind() const { return kind_byte & 0xf; }
};

struct Instance {
	uint32_t              name = 0, super_name = 0;
	uint8_t               flags = 0;
	uint32_t              protected_ns = 0; // when flags & 0x08
	std::vector<uint32_t> interfaces;
	uint32_t              iinit = 0;
	std::vector<Trait>    traits;
};

struct Class {
	uint32_t           cinit = 0;
	std::vector<Trait> traits;
};

struct Script {
	uint32_t           init = 0;
	std::vector<Trait> traits;
};

struct Body {
	uint32_t                             method = 0, max_stack = 0, locals = 0, init_scope = 0, max_scope = 0;
	std::vector<uint8_t>                 code;
	std::vector<std::array<uint32_t, 5>> exceptions; // from, to, target, type, name
	std::vector<Trait>                   traits;
};

struct Multiname {
	uint8_t               kind = 0;
	uint32_t              a = 0, b = 0; // QName: ns, name; Multiname: name, nsset; RTQName: name; MultinameL: nsset
	std::vector<uint32_t> params;       // TypeName: a = base
	bool operator==(const Multiname& o) const { return kind == o.kind && a == o.a && b == o.b && params == o.params; }
};

struct Instruction {
	size_t                                     offset = 0;
	uint8_t                                    op     = 0;
	std::vector<std::pair<char, int64_t>>      args; // kind: n u30, b byte, o s24, m multiname, c class, f method, s ns
	std::vector<int32_t>                       cases; // lookupswitch: default, then cases
};

// Instructions of a method body; false for a truncated one.
bool Decode(const std::vector<uint8_t>& code, std::vector<Instruction>* out);
std::vector<uint8_t> Encode(const std::vector<Instruction>& ins);

class File {
public:
	bool                 Parse(const uint8_t* data, size_t size, std::string* error);
	std::vector<uint8_t> Write() const;

	std::string Name(uint32_t mn) const;  // "pkg::name" (QName) or the plain name
	std::string Short(uint32_t mn) const; // the name part of a QName, Multiname or RTQName
	int         BodyOf(uint32_t method) const;

	uint32_t AddString(const std::string& s);
	uint32_t AddNamespace(uint8_t kind, uint32_t name, bool unique);
	uint32_t AddNsSet(const std::vector<uint32_t>& set);
	uint32_t AddMultiname(const Multiname& m);
	uint32_t AddMethod(const std::vector<uint8_t>& raw);
	uint32_t AddInstance(const Instance& v);
	uint32_t AddClass(const Class& v);
	uint32_t AddScript(const Script& v);
	uint32_t AddBody(const Body& v);
	void     SetBody(size_t i, const Body& v);
	void     SetInstance(size_t i, const Instance& v);

	// Parsed values (index 0 of the pools is the implicit entry).
	std::vector<std::string>                   strings {""};
	std::vector<std::pair<uint8_t, uint32_t>>  namespaces {{0, 0}};
	std::vector<std::vector<uint32_t>>         nssets {{}};
	std::vector<Multiname>                     multinames {{}};
	std::vector<Instance>                      instances;
	std::vector<Class>                         classes;
	std::vector<Script>                        scripts;
	std::vector<Body>                          bodies;
	size_t MethodCount() const { return m_raw[kMethod].size(); }
	const std::vector<uint8_t>& MethodRaw(size_t i) const { return m_raw[kMethod][i]; }

private:
	enum Section { kInt, kUint, kDouble, kString, kNamespace, kNsSet, kMultiname, kMethod, kMetadata, kInstance, kClass,
	               kScript, kBody, kSections };
	std::array<std::vector<std::vector<uint8_t>>, kSections> m_raw;
	std::array<uint32_t, kSections>                          m_empty_count {}; // count as written for an empty pool
	uint8_t                                                  m_version[4] {};
};

// Encoders, exposed for the tests.
std::vector<uint8_t> EncodeU30(uint32_t v);
std::vector<uint8_t> EncodeInstance(const Instance& v);
std::vector<uint8_t> EncodeBody(const Body& v);

// Adds, for each tag (3 lowercase letters, e.g. "xbx"), a copy of every class `<old>.*::<prefix>N` in package
// `platform_<tag>`: same bases and bodies, own methods, scripts, namespaces, namespace sets and names.
bool AddPlatformSets(const std::vector<uint8_t>& abc, const std::vector<std::string>& tags, std::vector<uint8_t>* out,
                     std::string* error, const std::string& old_package = "platform_ps5",
                     const std::string& prefix = "Main_Button_");

// For every class named *InputIconV2: copies the `initPlatformPackagePath` call the class already makes (receiver +
// callpropvoid, no new constants) to the start of its instance method `init`, after `getlocal0; pushscope`.
// `patched`: classes changed. Refuses a block without such a class, a call it cannot copy, or one already patched.
bool AddPlatformReinit(const std::vector<uint8_t>& abc, std::vector<uint8_t>* out, int* patched, std::string* error);

// The one DoABC tag of an uncompressed GFx/SWF movie: header position, body position and length, ABC start.
struct AbcTag {
	size_t header = 0, body = 0, length = 0, abc = 0;
	int    type   = 0;
};
bool FindAbcTag(const std::vector<uint8_t>& movie, AbcTag* tag, std::string* error);
// The movie with that tag's ABC replaced (long tag header, movie length field updated).
bool ReplaceAbc(const std::vector<uint8_t>& movie, const std::vector<uint8_t>& abc, std::vector<uint8_t>* out,
                std::string* error);

} // namespace Loader::GfxAbc

#endif /* KYTY_LOADER_GFX_ABC_H_ */

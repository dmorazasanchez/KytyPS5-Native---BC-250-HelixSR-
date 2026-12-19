#include "loader/gfxAbc.h"

#include <algorithm>
#include <cstring>
#include <functional>
#include <map>

namespace Loader::GfxAbc {

namespace {

bool Fail(std::string* error, const std::string& text) {
	if (error != nullptr) *error = text;
	return false;
}

// Bounds-checked reader; after an overrun every read returns 0 and ok() is false.
class Reader {
public:
	Reader(const uint8_t* d, size_t n, size_t p = 0): m_d(d), m_n(n), m_p(p) {}
	bool   ok() const { return m_ok; }
	size_t pos() const { return m_p; }
	void   seek(size_t p) { m_p = p; }
	bool   Need(size_t k) {
		if (!m_ok || k > m_n || m_p > m_n - k) m_ok = false;
		return m_ok;
	}
	uint8_t U8() {
		if (!Need(1)) return 0;
		return m_d[m_p++];
	}
	uint16_t U16() {
		if (!Need(2)) return 0;
		uint16_t v = static_cast<uint16_t>(m_d[m_p] | (m_d[m_p + 1] << 8));
		m_p += 2;
		return v;
	}
	int32_t S24() {
		if (!Need(3)) return 0;
		int32_t v = m_d[m_p] | (m_d[m_p + 1] << 8) | (m_d[m_p + 2] << 16);
		if ((v & 0x800000) != 0) v -= 0x1000000;
		m_p += 3;
		return v;
	}
	uint32_t U30() {
		uint32_t v = 0;
		for (int sh = 0; sh < 35; sh += 7) {
			uint8_t c = U8();
			v |= static_cast<uint32_t>(c & 0x7f) << sh;
			if ((c & 0x80) == 0) break;
		}
		return v;
	}
	void Skip(size_t k) {
		if (Need(k)) m_p += k;
	}

private:
	const uint8_t* m_d;
	size_t         m_n, m_p;
	bool           m_ok = true;
};

void Put(std::vector<uint8_t>* o, const std::vector<uint8_t>& v) { o->insert(o->end(), v.begin(), v.end()); }
void PutU30(std::vector<uint8_t>* o, uint32_t v) { Put(o, EncodeU30(v)); }

bool ReadTraits(Reader* r, std::vector<Trait>* out) {
	uint32_t n = r->U30();
	if (!r->ok() || n > 1000000) return false;
	for (uint32_t i = 0; i < n && r->ok(); i++) {
		Trait t;
		t.name      = r->U30();
		t.kind_byte = r->U8();
		switch (t.Kind()) {
			case 0:
			case 6:
				t.slot   = r->U30();
				t.type   = r->U30();
				t.vindex = r->U30();
				if (t.vindex != 0) t.vkind = r->U8();
				break;
			case 1:
			case 2:
			case 3:
				t.disp   = r->U30();
				t.method = r->U30();
				break;
			case 4:
				t.slot   = r->U30();
				t.classi = r->U30();
				break;
			case 5:
				t.slot   = r->U30();
				t.method = r->U30();
				break;
			default: return false;
		}
		if ((t.kind_byte & 0x40) != 0) {
			uint32_t m = r->U30();
			if (m > 100000) return false;
			for (uint32_t k = 0; k < m && r->ok(); k++) t.meta.push_back(r->U30());
		}
		out->push_back(std::move(t));
	}
	return r->ok();
}

void WriteTraits(std::vector<uint8_t>* o, const std::vector<Trait>& ts) {
	PutU30(o, static_cast<uint32_t>(ts.size()));
	for (const auto& t: ts) {
		PutU30(o, t.name);
		o->push_back(t.kind_byte);
		switch (t.Kind()) {
			case 0:
			case 6:
				PutU30(o, t.slot);
				PutU30(o, t.type);
				PutU30(o, t.vindex);
				if (t.vindex != 0) o->push_back(t.vkind);
				break;
			case 1:
			case 2:
			case 3:
				PutU30(o, t.disp);
				PutU30(o, t.method);
				break;
			case 4:
				PutU30(o, t.slot);
				PutU30(o, t.classi);
				break;
			case 5:
				PutU30(o, t.slot);
				PutU30(o, t.method);
				break;
			default: break;
		}
		if ((t.kind_byte & 0x40) != 0) {
			PutU30(o, static_cast<uint32_t>(t.meta.size()));
			for (auto x: t.meta) PutU30(o, x);
		}
	}
}

std::vector<uint8_t> EncodeClass(const Class& v) {
	std::vector<uint8_t> o = EncodeU30(v.cinit);
	WriteTraits(&o, v.traits);
	return o;
}

std::vector<uint8_t> EncodeScript(const Script& v) {
	std::vector<uint8_t> o = EncodeU30(v.init);
	WriteTraits(&o, v.traits);
	return o;
}

std::vector<uint8_t> EncodeMultiname(const Multiname& m) {
	std::vector<uint8_t> o {m.kind};
	switch (m.kind) {
		case 0x07:
		case 0x0D:
		case 0x09:
		case 0x0E:
			PutU30(&o, m.a);
			PutU30(&o, m.b);
			break;
		case 0x0F:
		case 0x10:
		case 0x1B:
		case 0x1C: PutU30(&o, m.a); break;
		case 0x1D:
			PutU30(&o, m.a);
			PutU30(&o, static_cast<uint32_t>(m.params.size()));
			for (auto x: m.params) PutU30(&o, x);
			break;
		default: break;
	}
	return o;
}

// Operand kinds per opcode: n u30, b byte, o s24 branch, L lookupswitch; m multiname, c class, f method, s namespace.
const char* Operands(uint8_t op) {
	switch (op) {
		case 0x04:
		case 0x05:
		case 0x59:
		case 0x5D:
		case 0x5E:
		case 0x5F:
		case 0x60:
		case 0x61:
		case 0x66:
		case 0x68:
		case 0x6A:
		case 0x80:
		case 0x86:
		case 0xB2: return "m";
		case 0x45:
		case 0x46:
		case 0x4A:
		case 0x4C:
		case 0x4E:
		case 0x4F: return "mn";
		case 0x06:
		case 0x08:
		case 0x25:
		case 0x2C:
		case 0x2D:
		case 0x2E:
		case 0x2F:
		case 0x41:
		case 0x42:
		case 0x49:
		case 0x53:
		case 0x55:
		case 0x56:
		case 0x5A:
		case 0x62:
		case 0x63:
		case 0x6C:
		case 0x6D:
		case 0x6E:
		case 0x6F:
		case 0x92:
		case 0x94:
		case 0xC2:
		case 0xC3:
		case 0xF0:
		case 0xF1: return "n";
		case 0x24:
		case 0x65: return "b";
		case 0x31: return "s";
		case 0x32:
		case 0x43: return "nn";
		case 0x40: return "f";
		case 0x44: return "fn";
		case 0x58: return "c";
		case 0x1B: return "L";
		case 0xEF: return "bnbn";
		default: return (op >= 0x0C && op <= 0x1A) ? "o" : "";
	}
}

bool IsBranch(uint8_t op) { return op >= 0x0C && op <= 0x1B; }

std::string ReplaceAll(std::string s, const std::string& from, const std::string& to) {
	for (size_t p = s.find(from); p != std::string::npos; p = s.find(from, p + to.size())) s.replace(p, from.size(), to);
	return s;
}

bool EndsWith(const std::string& s, const std::string& t) {
	return s.size() >= t.size() && s.compare(s.size() - t.size(), t.size(), t) == 0;
}

} // namespace

std::vector<uint8_t> EncodeU30(uint32_t v) {
	std::vector<uint8_t> o;
	do {
		uint8_t b = v & 0x7f;
		v >>= 7;
		o.push_back(static_cast<uint8_t>(b | (v != 0 ? 0x80 : 0)));
	} while (v != 0);
	return o;
}

std::vector<uint8_t> EncodeInstance(const Instance& v) {
	std::vector<uint8_t> o = EncodeU30(v.name);
	PutU30(&o, v.super_name);
	o.push_back(v.flags);
	if ((v.flags & 0x08) != 0) PutU30(&o, v.protected_ns);
	PutU30(&o, static_cast<uint32_t>(v.interfaces.size()));
	for (auto x: v.interfaces) PutU30(&o, x);
	PutU30(&o, v.iinit);
	WriteTraits(&o, v.traits);
	return o;
}

std::vector<uint8_t> EncodeBody(const Body& v) {
	std::vector<uint8_t> o = EncodeU30(v.method);
	PutU30(&o, v.max_stack);
	PutU30(&o, v.locals);
	PutU30(&o, v.init_scope);
	PutU30(&o, v.max_scope);
	PutU30(&o, static_cast<uint32_t>(v.code.size()));
	Put(&o, v.code);
	PutU30(&o, static_cast<uint32_t>(v.exceptions.size()));
	for (const auto& e: v.exceptions)
		for (auto x: e) PutU30(&o, x);
	WriteTraits(&o, v.traits);
	return o;
}

bool Decode(const std::vector<uint8_t>& code, std::vector<Instruction>* out) {
	Reader r(code.data(), code.size());
	while (r.ok() && r.pos() < code.size()) {
		Instruction in;
		in.offset = r.pos();
		in.op     = r.U8();
		for (const char* k = Operands(in.op); *k != 0; k++) {
			switch (*k) {
				case 'b': in.args.emplace_back('b', r.U8()); break;
				case 'o': in.args.emplace_back('o', r.S24()); break;
				case 'L': {
					in.args.emplace_back('L', 0);
					in.cases.push_back(r.S24());
					uint32_t n = r.U30();
					if (n > 100000) return false;
					for (uint32_t i = 0; i <= n && r.ok(); i++) in.cases.push_back(r.S24());
					break;
				}
				default: in.args.emplace_back(*k, r.U30()); break;
			}
		}
		if (!r.ok()) return false;
		out->push_back(std::move(in));
	}
	return r.ok();
}

std::vector<uint8_t> Encode(const std::vector<Instruction>& ins) {
	std::vector<uint8_t> o;
	auto s24 = [&](int32_t v) {
		o.push_back(static_cast<uint8_t>(v));
		o.push_back(static_cast<uint8_t>(v >> 8));
		o.push_back(static_cast<uint8_t>(v >> 16));
	};
	for (const auto& in: ins) {
		o.push_back(in.op);
		for (const auto& [k, v]: in.args) {
			if (k == 'b') {
				o.push_back(static_cast<uint8_t>(v));
			} else if (k == 'o') {
				s24(static_cast<int32_t>(v));
			} else if (k == 'L') {
				s24(in.cases[0]);
				PutU30(&o, static_cast<uint32_t>(in.cases.size() - 2));
				for (size_t i = 1; i < in.cases.size(); i++) s24(in.cases[i]);
			} else {
				PutU30(&o, static_cast<uint32_t>(v));
			}
		}
	}
	return o;
}

bool File::Parse(const uint8_t* data, size_t size, std::string* error) {
	if (size > kMaxAbc || size < 4) return Fail(error, "ABC size out of range");
	*this = File();
	std::memcpy(m_version, data, 4);
	Reader r(data, size, 4);
	auto section = [&](Section s, bool pool, auto&& one) -> bool {
		uint32_t count = r.U30();
		if (!r.ok() || count > size) return false;
		uint32_t n = pool ? (count > 0 ? count - 1 : 0) : count;
		if (pool && n == 0) m_empty_count[s] = count;
		for (uint32_t i = 0; i < n; i++) {
			size_t a = r.pos();
			if (!one() || !r.ok()) return false;
			m_raw[s].emplace_back(data + a, data + r.pos());
		}
		return r.ok();
	};
	auto varint = [&] {
		for (int i = 0; i < 5; i++)
			if ((r.U8() & 0x80) == 0) break;
		return true;
	};
	bool ok = section(kInt, true, varint) && section(kUint, true, varint) &&
	          section(kDouble, true, [&] { r.Skip(8); return true; }) &&
	          section(kString, true, [&] {
		          uint32_t n = r.U30();
		          if (!r.Need(n)) return false;
		          strings.emplace_back(reinterpret_cast<const char*>(data + r.pos()), n);
		          r.Skip(n);
		          return true;
	          }) &&
	          section(kNamespace, true, [&] {
		          uint8_t  k = r.U8();
		          uint32_t n = r.U30();
		          namespaces.emplace_back(k, n);
		          return true;
	          }) &&
	          section(kNsSet, true, [&] {
		          uint32_t              n = r.U30();
		          std::vector<uint32_t> v;
		          if (n > 100000) return false;
		          for (uint32_t i = 0; i < n && r.ok(); i++) v.push_back(r.U30());
		          nssets.push_back(std::move(v));
		          return true;
	          }) &&
	          section(kMultiname, true, [&] {
		          Multiname m;
		          m.kind = r.U8();
		          switch (m.kind) {
			          case 0x07:
			          case 0x0D:
			          case 0x09:
			          case 0x0E:
				          m.a = r.U30();
				          m.b = r.U30();
				          break;
			          case 0x0F:
			          case 0x10:
			          case 0x1B:
			          case 0x1C: m.a = r.U30(); break;
			          case 0x11:
			          case 0x12: break;
			          case 0x1D: {
				          m.a        = r.U30();
				          uint32_t n = r.U30();
				          if (n > 1000) return false;
				          for (uint32_t i = 0; i < n && r.ok(); i++) m.params.push_back(r.U30());
				          break;
			          }
			          default: return false;
		          }
		          multinames.push_back(std::move(m));
		          return true;
	          }) &&
	          section(kMethod, false, [&] {
		          uint32_t pc = r.U30();
		          if (pc > 10000) return false;
		          r.U30();
		          for (uint32_t i = 0; i < pc; i++) r.U30();
		          r.U30();
		          uint8_t fl = r.U8();
		          if ((fl & 0x08) != 0) {
			          uint32_t n = r.U30();
			          for (uint32_t i = 0; i < n && r.ok(); i++) {
				          r.U30();
				          r.U8();
			          }
		          }
		          if ((fl & 0x80) != 0)
			          for (uint32_t i = 0; i < pc; i++) r.U30();
		          return true;
	          }) &&
	          section(kMetadata, false, [&] {
		          r.U30();
		          uint32_t n = r.U30();
		          for (uint32_t i = 0; i < n && r.ok(); i++) {
			          r.U30();
			          r.U30();
		          }
		          return true;
	          });
	if (!ok) return Fail(error, "ABC constant pool, method or metadata table unreadable");
	uint32_t nc = r.U30();
	if (!r.ok() || nc > size) return Fail(error, "ABC class count unreadable");
	for (uint32_t i = 0; i < nc; i++) {
		size_t   a = r.pos();
		Instance v;
		v.name       = r.U30();
		v.super_name = r.U30();
		v.flags      = r.U8();
		if ((v.flags & 0x08) != 0) v.protected_ns = r.U30();
		uint32_t ni = r.U30();
		if (ni > 10000) return Fail(error, "ABC instance interfaces");
		for (uint32_t k = 0; k < ni && r.ok(); k++) v.interfaces.push_back(r.U30());
		v.iinit = r.U30();
		if (!ReadTraits(&r, &v.traits)) return Fail(error, "ABC instance traits unreadable");
		m_raw[kInstance].emplace_back(data + a, data + r.pos());
		instances.push_back(std::move(v));
	}
	for (uint32_t i = 0; i < nc; i++) {
		size_t a = r.pos();
		Class  v;
		v.cinit = r.U30();
		if (!ReadTraits(&r, &v.traits)) return Fail(error, "ABC class traits unreadable");
		m_raw[kClass].emplace_back(data + a, data + r.pos());
		classes.push_back(std::move(v));
	}
	uint32_t ns = r.U30();
	if (!r.ok() || ns > size) return Fail(error, "ABC script count unreadable");
	for (uint32_t i = 0; i < ns; i++) {
		size_t a = r.pos();
		Script v;
		v.init = r.U30();
		if (!ReadTraits(&r, &v.traits)) return Fail(error, "ABC script traits unreadable");
		m_raw[kScript].emplace_back(data + a, data + r.pos());
		scripts.push_back(std::move(v));
	}
	uint32_t nb = r.U30();
	if (!r.ok() || nb > size) return Fail(error, "ABC body count unreadable");
	for (uint32_t i = 0; i < nb; i++) {
		size_t a = r.pos();
		Body   v;
		v.method     = r.U30();
		v.max_stack  = r.U30();
		v.locals     = r.U30();
		v.init_scope = r.U30();
		v.max_scope  = r.U30();
		uint32_t n   = r.U30();
		if (!r.Need(n)) return Fail(error, "ABC method body code truncated");
		v.code.assign(data + r.pos(), data + r.pos() + n);
		r.Skip(n);
		uint32_t ne = r.U30();
		if (ne > 100000) return Fail(error, "ABC exception table");
		for (uint32_t k = 0; k < ne && r.ok(); k++) {
			std::array<uint32_t, 5> e {};
			for (auto& x: e) x = r.U30();
			v.exceptions.push_back(e);
		}
		if (!ReadTraits(&r, &v.traits)) return Fail(error, "ABC body traits unreadable");
		m_raw[kBody].emplace_back(data + a, data + r.pos());
		bodies.push_back(std::move(v));
	}
	if (!r.ok() || r.pos() != size) return Fail(error, "ABC: bytes after the method bodies, or truncated");
	return true;
}

std::vector<uint8_t> File::Write() const {
	std::vector<uint8_t> o(m_version, m_version + 4);
	for (int s = 0; s < kSections; s++) {
		size_t n    = m_raw[s].size();
		bool   pool = s <= kMultiname;
		if (s != kClass) PutU30(&o, pool ? (n != 0 ? static_cast<uint32_t>(n + 1) : m_empty_count[s]) : static_cast<uint32_t>(n));
		for (const auto& e: m_raw[s]) Put(&o, e);
	}
	return o;
}

std::string File::Name(uint32_t mn) const {
	if (mn == 0 || mn >= multinames.size()) return "*";
	const auto& m = multinames[mn];
	if (m.kind != 0x07 && m.kind != 0x0D) return "mn" + std::to_string(mn);
	std::string ns = (m.a != 0 && m.a < namespaces.size() && namespaces[m.a].second < strings.size())
	                     ? strings[namespaces[m.a].second]
	                     : "";
	std::string nm = m.b < strings.size() ? strings[m.b] : "";
	return ns.empty() ? nm : ns + "::" + nm;
}

std::string File::Short(uint32_t mn) const {
	if (mn == 0 || mn >= multinames.size()) return "?";
	const auto& m = multinames[mn];
	uint32_t    s = 0;
	if (m.kind == 0x07 || m.kind == 0x0D) s = m.b;
	else if (m.kind == 0x09 || m.kind == 0x0E || m.kind == 0x0F || m.kind == 0x10) s = m.a;
	else return "?";
	return s < strings.size() ? strings[s] : "?";
}

int File::BodyOf(uint32_t method) const {
	for (size_t i = 0; i < bodies.size(); i++)
		if (bodies[i].method == method) return static_cast<int>(i);
	return -1;
}

uint32_t File::AddString(const std::string& s) {
	for (size_t i = 1; i < strings.size(); i++)
		if (strings[i] == s) return static_cast<uint32_t>(i);
	std::vector<uint8_t> raw = EncodeU30(static_cast<uint32_t>(s.size()));
	raw.insert(raw.end(), s.begin(), s.end());
	m_raw[kString].push_back(std::move(raw));
	strings.push_back(s);
	return static_cast<uint32_t>(strings.size() - 1);
}

uint32_t File::AddNamespace(uint8_t kind, uint32_t name, bool unique) {
	if (!unique)
		for (size_t i = 1; i < namespaces.size(); i++)
			if (namespaces[i].first == kind && namespaces[i].second == name) return static_cast<uint32_t>(i);
	std::vector<uint8_t> raw {kind};
	PutU30(&raw, name);
	m_raw[kNamespace].push_back(std::move(raw));
	namespaces.emplace_back(kind, name);
	return static_cast<uint32_t>(namespaces.size() - 1);
}

uint32_t File::AddNsSet(const std::vector<uint32_t>& set) {
	for (size_t i = 1; i < nssets.size(); i++)
		if (nssets[i] == set) return static_cast<uint32_t>(i);
	std::vector<uint8_t> raw = EncodeU30(static_cast<uint32_t>(set.size()));
	for (auto x: set) PutU30(&raw, x);
	m_raw[kNsSet].push_back(std::move(raw));
	nssets.push_back(set);
	return static_cast<uint32_t>(nssets.size() - 1);
}

uint32_t File::AddMultiname(const Multiname& m) {
	for (size_t i = 1; i < multinames.size(); i++)
		if (multinames[i] == m) return static_cast<uint32_t>(i);
	m_raw[kMultiname].push_back(EncodeMultiname(m));
	multinames.push_back(m);
	return static_cast<uint32_t>(multinames.size() - 1);
}

uint32_t File::AddMethod(const std::vector<uint8_t>& raw) {
	m_raw[kMethod].push_back(raw);
	return static_cast<uint32_t>(m_raw[kMethod].size() - 1);
}

uint32_t File::AddInstance(const Instance& v) {
	m_raw[kInstance].push_back(EncodeInstance(v));
	instances.push_back(v);
	return static_cast<uint32_t>(instances.size() - 1);
}

uint32_t File::AddClass(const Class& v) {
	m_raw[kClass].push_back(EncodeClass(v));
	classes.push_back(v);
	return static_cast<uint32_t>(classes.size() - 1);
}

uint32_t File::AddScript(const Script& v) {
	m_raw[kScript].push_back(EncodeScript(v));
	scripts.push_back(v);
	return static_cast<uint32_t>(scripts.size() - 1);
}

uint32_t File::AddBody(const Body& v) {
	m_raw[kBody].push_back(EncodeBody(v));
	bodies.push_back(v);
	return static_cast<uint32_t>(bodies.size() - 1);
}

void File::SetBody(size_t i, const Body& v) {
	bodies[i]       = v;
	m_raw[kBody][i] = EncodeBody(v);
}

void File::SetInstance(size_t i, const Instance& v) {
	instances[i]        = v;
	m_raw[kInstance][i] = EncodeInstance(v);
}

bool AddPlatformSets(const std::vector<uint8_t>& abc, const std::vector<std::string>& tags, std::vector<uint8_t>* out,
                     std::string* error, const std::string& old_package, const std::string& prefix) {
	File a;
	if (!a.Parse(abc.data(), abc.size(), error)) return false;
	std::vector<size_t> src;
	for (size_t i = 0; i < a.instances.size(); i++) {
		const auto& m = a.multinames[a.instances[i].name < a.multinames.size() ? a.instances[i].name : 0];
		if (m.kind != 0x07 && m.kind != 0x0D) continue;
		std::string ns = m.a != 0 ? a.strings[a.namespaces[m.a].second] : "";
		std::string nm = a.strings[m.b];
		if (ns.rfind(old_package + ".", 0) == 0 && nm.rfind(prefix, 0) == 0) src.push_back(i);
	}
	std::map<uint32_t, size_t> script_of;
	for (size_t s = 0; s < a.scripts.size(); s++)
		for (const auto& t: a.scripts[s].traits)
			if (t.Kind() == 4) script_of[t.classi] = s;
	if (src.empty()) return Fail(error, "no " + old_package + ".*::" + prefix + "N class in this block");
	for (size_t ci: src) {
		auto it = script_of.find(static_cast<uint32_t>(ci));
		if (it == script_of.end() || a.scripts[it->second].traits.size() != 1)
			return Fail(error, "class " + a.Name(a.instances[ci].name) + " is not defined by a script of its own");
	}
	for (const auto& tag: tags) {
		if (tag.size() != 3) return Fail(error, "platform tag must have 3 letters: " + tag);
		const std::string                     neu = "platform_" + tag;
		std::map<uint32_t, uint32_t>          nsm, ssm, mnm, cm;
		std::string                           err;
		std::function<uint32_t(uint32_t)>     ns_ = [&](uint32_t i) -> uint32_t {
            if (auto f = nsm.find(i); f != nsm.end()) return f->second;
            uint32_t r = i;
            if (i != 0) {
                auto [k, nm]    = a.namespaces[i];
                std::string txt = a.strings[nm];
                if (txt.find(old_package) != std::string::npos)
                    r = a.AddNamespace(k, a.AddString(ReplaceAll(txt, old_package, neu)), k == 0x05);
            }
            return nsm[i] = r;
		};
		auto nss_ = [&](uint32_t i) -> uint32_t {
			if (auto f = ssm.find(i); f != ssm.end()) return f->second;
			std::vector<uint32_t> v;
			for (auto x: a.nssets[i]) v.push_back(ns_(x));
			uint32_t r = v != a.nssets[i] ? a.AddNsSet(v) : i;
			return ssm[i] = r;
		};
		std::function<uint32_t(uint32_t)> mn_ = [&](uint32_t i) -> uint32_t {
			if (i == 0) return 0;
			if (auto f = mnm.find(i); f != mnm.end()) return f->second;
			Multiname m = a.multinames[i], v = m;
			switch (m.kind) {
				case 0x07:
				case 0x0D: v.a = ns_(m.a); break;
				case 0x09:
				case 0x0E: v.b = nss_(m.b); break;
				case 0x1B:
				case 0x1C: v.a = nss_(m.a); break;
				case 0x1D:
					v.a = mn_(m.a);
					for (auto& p: v.params) p = mn_(p);
					break;
				default: break;
			}
			uint32_t r = v == m ? i : a.AddMultiname(v);
			return mnm[i] = r;
		};
		std::function<uint32_t(uint32_t)>                     method_;
		std::function<bool(std::vector<Trait>*)>              traits_ = [&](std::vector<Trait>* ts) -> bool {
            for (auto& t: *ts) {
                t.name = mn_(t.name);
                int k  = t.Kind();
                if (k == 0 || k == 6) t.type = mn_(t.type);
                if (k == 4) {
                    auto f = cm.find(t.classi);
                    if (f == cm.end()) return false;
                    t.classi = f->second;
                }
                if (k == 1 || k == 2 || k == 3 || k == 5) {
                    t.method = method_(t.method);
                    if (t.method == UINT32_MAX) return false;
                }
            }
            return true;
		};
		method_ = [&](uint32_t m) -> uint32_t {
			if (m >= a.MethodCount()) return UINT32_MAX;
			int bi = a.BodyOf(m);
			if (bi < 0) {
				err = "method " + std::to_string(m) + " has no body";
				return UINT32_MAX;
			}
			uint32_t                 nm = a.AddMethod(a.MethodRaw(m));
			Body                     b  = a.bodies[bi];
			std::vector<Instruction> ins;
			if (!Decode(b.code, &ins) || !b.exceptions.empty()) {
				err = "method " + std::to_string(m) + ": body not decodable or has handlers";
				return UINT32_MAX;
			}
			for (auto& in: ins) {
				for (auto& [k, v]: in.args) {
					if (k == 'o' || k == 'L' || k == 'f') {
						err = "method " + std::to_string(m) + ": opcode not supported in a copied body";
						return UINT32_MAX;
					}
					if (k == 'm') v = mn_(static_cast<uint32_t>(v));
					if (k == 's') v = ns_(static_cast<uint32_t>(v));
					if (k == 'c') {
						auto f = cm.find(static_cast<uint32_t>(v));
						if (f == cm.end()) {
							err = "newclass of a class not copied";
							return UINT32_MAX;
						}
						v = f->second;
					}
				}
			}
			b.method = nm;
			b.code   = Encode(ins);
			if (!traits_(&b.traits)) return UINT32_MAX;
			a.AddBody(b);
			return nm;
		};
		for (size_t ci: src) {
			Instance inst = a.instances[ci];
			Class    cl   = a.classes[ci];
			inst.name       = mn_(inst.name);
			inst.super_name = mn_(inst.super_name);
			if ((inst.flags & 0x08) != 0) inst.protected_ns = ns_(inst.protected_ns);
			for (auto& x: inst.interfaces) x = mn_(x);
			inst.iinit = method_(inst.iinit);
			if (inst.iinit == UINT32_MAX || !traits_(&inst.traits)) return Fail(error, "copy of " + a.Name(a.instances[ci].name) + ": " + err);
			cl.cinit = method_(cl.cinit);
			if (cl.cinit == UINT32_MAX || !traits_(&cl.traits)) return Fail(error, "copy of " + a.Name(a.instances[ci].name) + ": " + err);
			uint32_t nci = a.AddInstance(inst);
			a.AddClass(cl);
			cm[static_cast<uint32_t>(ci)] = nci;
			Script sc = a.scripts[script_of[static_cast<uint32_t>(ci)]];
			sc.init   = method_(sc.init);
			if (sc.init == UINT32_MAX || !traits_(&sc.traits)) return Fail(error, "copy of the script of " + a.Name(inst.name) + ": " + err);
			a.AddScript(sc);
		}
	}
	*out = a.Write();
	return true;
}

bool AddPlatformReinit(const std::vector<uint8_t>& abc, std::vector<uint8_t>* out, int* patched, std::string* error) {
	static const std::string kCall = "initPlatformPackagePath";
	File                     a;
	if (!a.Parse(abc.data(), abc.size(), error)) return false;
	int count = 0;
	for (size_t ci = 0; ci < a.instances.size(); ci++) {
		const auto& inst  = a.instances[ci];
		std::string cname = a.Name(inst.name);
		if (!EndsWith(cname, "InputIconV2")) continue;
		std::vector<uint32_t> init;
		for (const auto& t: inst.traits)
			if (t.Kind() == 1 && a.Short(t.name) == "init") init.push_back(t.method);
		if (init.size() != 1) return Fail(error, cname + ": " + std::to_string(init.size()) + " init methods");
		std::vector<uint32_t> candidates;
		for (const auto& t: inst.traits)
			if (t.Kind() == 1 || t.Kind() == 2 || t.Kind() == 3 || t.Kind() == 5) candidates.push_back(t.method);
		for (const auto& t: a.classes[ci].traits)
			if (t.Kind() == 1 || t.Kind() == 2 || t.Kind() == 3 || t.Kind() == 5) candidates.push_back(t.method);
		candidates.push_back(inst.iinit);
		candidates.push_back(a.classes[ci].cinit);
		std::vector<uint8_t> call;
		for (uint32_t m: candidates) {
			int bi = a.BodyOf(m);
			if (bi < 0 || m == init[0]) continue;
			const auto&              code = a.bodies[bi].code;
			std::vector<Instruction> ins;
			if (!Decode(code, &ins)) continue;
			for (size_t i = 1; i < ins.size(); i++) {
				const auto& in = ins[i];
				if ((in.op != 0x4F && in.op != 0x46) || a.Short(static_cast<uint32_t>(in.args[0].second)) != kCall || in.args[1].second != 0)
					continue;
				const auto& rc = ins[i - 1];
				bool        receiver = rc.op == 0x5D || rc.op == 0x5E || rc.op == 0x60 || rc.op == 0xD0 || rc.op == 0x64 || rc.op == 0x65;
				if (!receiver) continue;
				if ((rc.op == 0x5D || rc.op == 0x5E) && a.Short(static_cast<uint32_t>(rc.args[0].second)) != kCall) continue;
				size_t end = i + 1 < ins.size() ? ins[i + 1].offset : code.size();
				call.assign(code.begin() + static_cast<std::ptrdiff_t>(rc.offset), code.begin() + static_cast<std::ptrdiff_t>(end));
				if (in.op == 0x46) call.push_back(0x29); // callproperty leaves a value: pop it
				break;
			}
			if (!call.empty()) break;
		}
		if (call.empty()) return Fail(error, cname + ": no call to " + kCall + " found to copy");
		int bi = a.BodyOf(init[0]);
		if (bi < 0) return Fail(error, cname + ": init has no body");
		Body   b  = a.bodies[bi];
		size_t ip = (b.code.size() >= 2 && b.code[0] == 0xD0 && b.code[1] == 0x30) ? 2 : 0;
		if (b.code.size() >= ip + call.size() && std::equal(call.begin(), call.end(), b.code.begin() + static_cast<std::ptrdiff_t>(ip)))
			return Fail(error, cname + ": init already has the call (patched before?)");
		std::vector<Instruction> ins;
		if (!Decode(b.code, &ins)) return Fail(error, cname + ": init not decodable");
		for (const auto& in: ins)
			if (in.offset < ip && IsBranch(in.op)) return Fail(error, cname + ": branch before the insert point");
		b.code.insert(b.code.begin() + static_cast<std::ptrdiff_t>(ip), call.begin(), call.end());
		auto k = static_cast<uint32_t>(call.size());
		for (auto& e: b.exceptions)
			for (int j = 0; j < 3; j++)
				if (e[j] >= ip) e[j] += k;
		b.max_stack += 1;
		a.SetBody(static_cast<size_t>(bi), b);
		count++;
	}
	if (count == 0) return Fail(error, "no InputIconV2 class in this block");
	if (patched != nullptr) *patched = count;
	*out = a.Write();
	return true;
}

bool FindAbcTag(const std::vector<uint8_t>& movie, AbcTag* tag, std::string* error) {
	if (movie.size() < 9 || movie.size() > kMaxMovie) return Fail(error, "movie size out of range");
	if (std::memcmp(movie.data(), "GFX", 3) != 0 && std::memcmp(movie.data(), "FWS", 3) != 0)
		return Fail(error, "not an uncompressed GFx/SWF movie");
	size_t nb = movie[8] >> 3;
	size_t p  = 8 + (5 + 4 * nb + 7) / 8 + 4;
	int    found = 0;
	while (p + 2 <= movie.size()) {
		size_t   hp = p;
		uint16_t h  = static_cast<uint16_t>(movie[p] | (movie[p + 1] << 8));
		int      t  = h >> 6;
		size_t   l  = h & 0x3f;
		p += 2;
		if (l == 0x3f) {
			if (p + 4 > movie.size()) return Fail(error, "tag header truncated");
			uint32_t v;
			std::memcpy(&v, movie.data() + p, 4);
			l = v;
			p += 4;
		}
		if (l > movie.size() - p) return Fail(error, "tag runs past the movie end");
		if (t == 82 || t == 72) {
			found++;
			tag->header = hp;
			tag->body   = p;
			tag->length = l;
			tag->type   = t;
			tag->abc    = p;
			if (t == 82) {
				if (l < 5) return Fail(error, "DoABC tag too short");
				const uint8_t* z = static_cast<const uint8_t*>(std::memchr(movie.data() + p + 4, 0, l - 4));
				if (z == nullptr) return Fail(error, "DoABC name not terminated");
				tag->abc = static_cast<size_t>(z - movie.data()) + 1;
			}
		}
		p += l;
		if (t == 0) break;
	}
	if (found != 1) return Fail(error, std::to_string(found) + " ABC tags, expected 1");
	return true;
}

bool ReplaceAbc(const std::vector<uint8_t>& movie, const std::vector<uint8_t>& abc, std::vector<uint8_t>* out,
                std::string* error) {
	AbcTag t;
	if (!FindAbcTag(movie, &t, error)) return false;
	size_t body = (t.abc - t.body) + abc.size();
	if (body > kMaxMovie) return Fail(error, "ABC too large");
	std::vector<uint8_t> o(movie.begin(), movie.begin() + static_cast<std::ptrdiff_t>(t.header));
	uint16_t             h = static_cast<uint16_t>((t.type << 6) | 0x3f);
	o.push_back(static_cast<uint8_t>(h));
	o.push_back(static_cast<uint8_t>(h >> 8));
	auto b32 = static_cast<uint32_t>(body);
	for (int i = 0; i < 4; i++) o.push_back(static_cast<uint8_t>(b32 >> (8 * i)));
	o.insert(o.end(), movie.begin() + static_cast<std::ptrdiff_t>(t.body), movie.begin() + static_cast<std::ptrdiff_t>(t.abc));
	o.insert(o.end(), abc.begin(), abc.end());
	o.insert(o.end(), movie.begin() + static_cast<std::ptrdiff_t>(t.body + t.length), movie.end());
	if (o.size() > kMaxMovie) return Fail(error, "movie too large");
	auto n = static_cast<uint32_t>(o.size());
	std::memcpy(o.data() + 4, &n, 4);
	*out = std::move(o);
	return true;
}

} // namespace Loader::GfxAbc

// The rules of the picture path's source (docs: src/graphics/picture/README.md), checked on the files themselves:
//   1. an include of graphics/picture/ points to the file's own or a lower layer, and one of anything else in the emulator is in kOutside;
//   2. only a source file of control/ reads an environment variable. (Not a header: its code runs wherever it is included.)
//   3. no title id: what a title needs is data (the option catalog, generated from data, may name them);
//   4. a file has at most 800 lines, a function at most 120, from its first line, wherever it stands: in a class too;
//   5. state lives in an object with an owner: no variable at namespace scope. In run/ no function keeps one either.
// What broke them when they were written is in tests/picture-rules-known.txt, one "<rule> <file> <count>" a line. A count may only go down: more
// than listed fails, less is said so that the commit that got there writes it into the list.
//
// This is no compiler: it reads text without comments and strings, by the shapes the code here has. Two things it does not see: a variable made with
// parentheses whose name does not begin with g_ or t_ (it reads as a function), and what a macro hides. A file whose braces it cannot follow is an
// error ("unread"), not a file without findings.
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <map>
#include <regex>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace {
namespace fs = std::filesystem;

// `run/` joins the modules and answers the emulator. It is made in steps (nativeUpscaler.cpp is divided first, its variables then become members):
// until the last of them its files include the emulator's headers and hold variables. True once they are done.
constexpr bool kRunOwnsItsState = true;

constexpr struct {
	std::string_view folder;
	int              level;
} kLayers[] = {{"base", 0},     {"gpu", 1},      {"memory", 1}, {"facts", 1},   {"ledger", 2}, {"upscale", 3},
               {"framegen", 3}, {"adapters", 4}, {"titles", 5}, {"control", 6}, {"run", 7}};
constexpr int kRun = 7;

// What the picture path may have of the rest of the emulator: who (a folder below graphics/picture/), and the header, or the folder of headers.
constexpr struct {
	std::string_view who, what;
} kOutside[] = {
    {"gpu/", "graphics/shader/shaderBindings.h"},                   // the T#
    {"gpu/", "graphics/native_gpu/upscaler/upscalerShaders.h"},     // Kyty's GPU programs
    {"upscale/", "common/childLauncher.h"},                         // starts the helper
    {"upscale/fsr31/", "graphics/host_gpu/vulkanCommon.h"},         // (from here on a vendor's SDK over Vulkan)
    {"upscale/fsr31/", "FidelityFX/"},
    {"framegen/fsr3/", "graphics/host_gpu/"},
    {"framegen/fsr3/", "FidelityFX/"},
    // The native KFD backend submits FidelityFX passes to the emulator's compute queue.
    {"framegen/kfd/", "graphics/native_gpu/nativeKfd.h"},
    {"framegen/kfd/", "graphics/native_gpu/nativeShadow.h"},
    {"framegen/kfd/", "kernel/memory.h"},
    {"framegen/kfd/engine.cpp", "graphics/native_gpu/fgPrograms.inc"},
    {"framegen/kfd/engine.cpp", "FidelityFX/host/ffx_frameinterpolation.h"},
    {"framegen/kfd/engine.cpp", "FidelityFX/host/ffx_opticalflow.h"},
    {"framegen/mako/", "graphics/host_gpu/"},
    {"framegen/mako/", "FidelityFX/"},
    {"framegen/mako/", "common/childLauncher.h"},                   // starts MAKO FG's program
    {"adapters/pssr/", "graphics/guest_gpu/pssr.h"},                // the packet as libPsml writes it
    {"titles/", "loader/renderResolution.h"},                       // the render levels are the loader's
    {"titles/", "loader/renderModeTable.h"},
    {"control/", "loader/renderResolution.h"},
};

constexpr int kFileLines = 800, kFunctionLines = 120;
// Written from beta/image-options.json by a script: its title ids are that file's data.
constexpr const char* kGeneratedCatalog = "graphics/picture/control/imageOptionsCatalog.h";
constexpr const char* kPicture          = "graphics/picture/";

using Found = std::map<std::string, int>; // "<rule> <file>" -> how often (or how many lines)

std::string BelowPicture(const std::string& path) { // "<layer>/..."; empty: it is elsewhere
	return path.starts_with(kPicture) ? path.substr(std::string_view(kPicture).size()) : std::string();
}
int LayerOf(const std::string& path) { // -1: none
	const std::string rest = BelowPicture(path);
	for (const auto& l: kLayers) {
		if (rest.starts_with(std::string(l.folder) + "/")) return l.level;
	}
	return -1;
}
bool MayInclude(const std::string& path, const std::string& header) {
	const std::string who = BelowPicture(path);
	return std::any_of(std::begin(kOutside), std::end(kOutside), [&](const auto& o) {
		return who.starts_with(o.who) && (o.what.ends_with("/") ? header.starts_with(o.what) : header == o.what);
	});
}

bool IsWord(char c) {
	return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
}
std::string Trimmed(const std::string& s) {
	const size_t from = s.find_first_not_of(" \t\n"), to = s.find_last_not_of(" \t\n");
	return from == std::string::npos ? std::string() : s.substr(from, to - from + 1);
}

// The text with comments, and what is between quotes, as blanks: what the compiler acts on, each thing on its line and in its column.
std::string CodeOf(const std::string& text) {
	std::string out     = text;
	const auto  blank   = [&](size_t from, size_t to) {
		for (size_t i = from; i < std::min(to, out.size()); i++) out[i] = out[i] == '\n' ? '\n' : ' ';
	};
	for (size_t i = 0; i < text.size();) {
		size_t end = i + 1;
		if (text.compare(i, 2, "//") == 0) {
			end = std::min(text.find('\n', i), text.size());
			blank(i, end);
		} else if (text.compare(i, 2, "/*") == 0) {
			end = text.find("*/", i + 2);
			end = end == std::string::npos ? text.size() : end + 2;
			blank(i, end);
		} else if (text.compare(i, 2, "R\"") == 0 && (i == 0 || !IsWord(text[i - 1]))) {
			const size_t open = text.find('(', i);
			end               = open == std::string::npos ? std::string::npos : text.find(")" + text.substr(i + 2, open - i - 2) + "\"", open);
			end               = end == std::string::npos ? text.size() : end + (open - i);
			blank(i + 2, end - 1);
		} else if (text[i] == '"' || (text[i] == '\'' && (i == 0 || !IsWord(text[i - 1])))) { // (1'000 is a number)
			while (end < text.size() && text[end] != text[i] && text[end] != '\n') end += text[end] == '\\' ? 2 : 1;
			blank(i + 1, end);
			end++;
		}
		i = end;
	}
	return out;
}

// ---- Declarations ----
const std::regex kAngles("<[^<>]*>"), kAttribute("\\[\\[[^\\]]*\\]\\]"), kAccess("^(public|private|protected)\\s*:\\s*"), kTemplate("^template\\s*(<>)?\\s*");

// A declaration as far as it says what it is: no attributes, no template arguments, no access label before it.
std::string Declared(const std::string& statement) {
	std::string s = std::regex_replace(statement, kAttribute, "");
	for (std::string before; before != s;) {
		before = s;
		s      = std::regex_replace(s, kAngles, "");
	}
	s = Trimmed(s);
	for (std::string before; before != s;) {
		before = s;
		s      = std::regex_replace(std::regex_replace(s, kAccess, ""), kTemplate, "");
	}
	return s;
}
bool Begins(const std::string& s, std::initializer_list<const char*> words) {
	const auto begins = [&s](const std::string_view w) { return s.starts_with(w) && (s.size() == w.size() || !IsWord(s[w.size()])); };
	return std::any_of(words.begin(), words.end(), begins);
}
bool Has(const std::string& s, const char* word) {
	return std::regex_search(s, std::regex(std::string("\\b") + word + "\\b"));
}

// Whether a declaration makes a variable that can change. A reference counts as what it refers to: `static auto& x = *new X` is state.
bool IsState(const std::string& statement) {
	static const std::regex kPointerToFunction("^\\(\\s*\\*\\s*(const\\b)?"), kNamedAsOne("\\b[gt]_\\w+\\s*$"), kNoName("^(struct|class|union)[^{]*\\{\\s*\\}\\s*$");
	std::string             s = Declared(statement);
	if (std::regex_search(s, kNoName)) return false; // (a type alone)
	const bool of_type = std::regex_search(s, std::regex("^(struct|class|union)[^{;=(]*\\{")); // ... and a variable of it
	if (of_type) s = "of_type " + s.substr(s.find('}') + 1);
	if (s.empty() || Begins(s, {"using", "typedef", "namespace", "static_assert", "friend", "extern", "struct", "class", "union", "enum", "template"})) return false;
	s = s.substr(0, s.find_first_of("={;")); // (what it is made with says nothing)
	if (Has(s, "constexpr")) return false;
	if (const size_t open = s.find('('); open != std::string::npos) {
		const std::string rest = s.substr(open);
		std::smatch       m;
		if (std::regex_search(rest, m, kPointerToFunction)) return !m[1].matched;
		s = s.substr(0, open);
		if (!std::regex_search(s, kNamedAsOne)) return false; // a function
	}
	if (!std::regex_search(s, std::regex("[\\w\\]&*>]\\s*[\\w\\[]"))) return false;
	if (const size_t star = s.rfind('*'); star != std::string::npos) return !Has(s.substr(star), "const");
	return !Has(s, "const");
}

struct Shape { // of a file
	int longest = 0; // function, in lines
	int state = 0, kept = 0; // variables at namespace scope (or static in a class); variables that functions keep
	bool read = false;
};

class Reader {
public:
	explicit Reader(std::string code): code_(std::move(code)) {
		bool directive = false, start = true;
		for (char& c: code_) { // (what a directive says is no part of the declarations)
			if (start && c == '#') directive = true;
			if (c == '\n') directive = directive && last_ == '\\', start = true;
			else if (c != ' ' && c != '\t') start = false, last_ = c;
			if (directive && c != '\n') c = ' ';
		}
	}
	Shape Read() {
		shape_.read = Inside(0, false) == code_.size();
		return shape_;
	}

private:
	enum class Opens { Namespace, Class, Function, Value };

	static Opens WhatOpens(const std::string& statement, int parentheses) {
		const std::string s = Declared(statement);
		if (parentheses > 0) return Opens::Value; // (a default argument)
		if (Begins(s, {"namespace", "inline namespace"}) || (Begins(s, {"extern"}) && s.ends_with("\""))) return Opens::Namespace;
		if (Begins(s, {"class", "struct", "union"})) return Opens::Class;
		const size_t open = s.find('(');
		if (open == std::string::npos || Begins(s, {"enum"})) return Opens::Value;
		if (s.find('=') < open && !Has(s.substr(0, open), "operator")) return Opens::Value;
		// (after the parameters a colon begins the members, and a member may have braces of its own: a_ {1})
		int depth = 0;
		for (size_t i = open; i < s.size(); i++) {
			depth += s[i] == '(' ? 1 : s[i] == ')' ? -1 : 0;
			if (depth == 0 && s[i] == ':' && s.compare(i, 2, "::") != 0 && s[i - 1] != ':') return IsWord(s.back()) ? Opens::Value : Opens::Function;
		}
		return Opens::Function;
	}

	// The declarations from `at` on, to the brace that closes them, or the end. Where that is; npos: the braces do not fit.
	size_t Inside(size_t at, bool in_class) {
		std::string statement;
		size_t      first       = std::string::npos; // of the statement's own text
		int         parentheses = 0;
		const auto  next        = [&] { statement.clear(), first = std::string::npos, parentheses = 0; };
		for (; at < code_.size(); at++) {
			const char c = code_[at];
			if (c == '}') return at;
			if (c == ';' && parentheses == 0) {
				if (IsState(statement) && (!in_class || Has(statement, "static"))) shape_.state++;
				next();
				continue;
			}
			if (c != '{') {
				if (first == std::string::npos && std::isspace(static_cast<unsigned char>(c)) == 0) first = at;
				parentheses += c == '(' ? 1 : c == ')' ? -1 : 0;
				statement += c;
				if (std::regex_match(Trimmed(statement), kAccess)) next();
				continue;
			}
			const Opens  what = WhatOpens(statement, parentheses);
			const bool   scope = what == Opens::Namespace || what == Opens::Class;
			const size_t end   = scope ? Inside(at + 1, what == Opens::Class) : Closing(at);
			if (end >= code_.size()) return std::string::npos;
			if (what == Opens::Function) {
				const std::string all = code_.substr(first, end - first);
				shape_.longest        = std::max(shape_.longest, static_cast<int>(std::count(all.begin(), all.end(), '\n')) + 1);
				shape_.kept += Kept(code_.substr(at, end - at));
			}
			at = end;
			if (what == Opens::Function || what == Opens::Namespace) {
				next();
			} else {
				statement += "{}"; // (a variable can follow: struct {...} g_x;)
			}
		}
		return at;
	}
	size_t Closing(size_t at) const {
		for (int depth = 0; at < code_.size(); at++) {
			depth += code_[at] == '{' ? 1 : code_[at] == '}' ? -1 : 0;
			if (depth == 0) return at;
		}
		return std::string::npos;
	}
	static int Kept(const std::string& body) {
		static const std::regex kKept("\\b(static|thread_local)\\b[^;]*;");
		int                     n = 0;
		for (std::sregex_iterator it(body.begin(), body.end(), kKept), end; it != end; ++it) n += IsState(it->str()) ? 1 : 0;
		return n;
	}

	std::string code_;
	char        last_ = 0;
	Shape       shape_;
};

// ---- The rules ----
void Includes(const std::string& line, const std::string& name, Found& found) {
	static const std::regex kInclude("^\\s*#\\s*include\\s*([\"<])([^\">]+)[\">]"), kSystems("^[^/]*$|^(sys|linux|drm|nlohmann)/");
	std::smatch             m;
	if (!std::regex_search(line, m, kInclude)) return;
	const std::string header = m[2];
	const int         layer = LayerOf(name), of = LayerOf(header);
	if (header.starts_with(kPicture)) {
		if (of < 0 || of > layer) found["include " + name]++;
	} else if ((m[1] == "\"" || !std::regex_search(header, kSystems)) && !MayInclude(name, header) && (layer != kRun || kRunOwnsItsState)) {
		found["outside " + name]++;
	}
}

void Scan(const std::string& text, const std::string& name, Found& found, bool run_owns = kRunOwnsItsState) {
	static const std::regex kTitle("PPSA[0-9]{5}", std::regex::icase), kGetenv("\\b(secure_)?getenv\\b");
	const std::string       code  = CodeOf(text);
	const int               layer = LayerOf(name);
	const bool              ours = name.starts_with(kPicture), reads_environment = BelowPicture(name).starts_with("control/") && name.ends_with(".cpp");
	if (ours && layer < 0) found["layer " + name] = 1; // (a folder that the table above does not know)
	std::istringstream lines(text), codes(code);
	int                n = 0;
	for (std::string l, c; std::getline(lines, l) && std::getline(codes, c); n++) {
		if (ours) Includes(l, name, found);
		if (!reads_environment && std::regex_search(c, kGetenv)) found["getenv " + name]++;
		if (name != kGeneratedCatalog && std::regex_search(l.substr(0, l.find("//")), kTitle)) found["title " + name]++; // (strings count, comments do not)
	}
	if (n > kFileLines) found["lines " + name] = n;
	const Shape shape = Reader(code).Read();
	if (!shape.read) found["unread " + name] = 1;
	if (shape.longest > kFunctionLines) found["function " + name] = shape.longest;
	const int state = layer == kRun ? (run_owns ? shape.state + shape.kept : 0) : ours ? shape.state : 0;
	if (state > 0) found["state " + name] = state;
}

Found Known(const fs::path& p) {
	Found         out;
	std::ifstream in(p);
	for (std::string l; std::getline(in, l);) {
		if (l.empty() || l[0] == '#') continue;
		std::istringstream words(l);
		std::string        rule, file;
		int                n = 0;
		if (words >> rule >> file >> n) out[rule + " " + file] = n;
	}
	return out;
}

// ---- The test's own test: what each rule finds in a few lines, and what it does not ----
struct Case {
	const char* file;
	std::string text;
	Found       wanted;
};
std::string Repeated(const char* line, int n) {
	std::string s;
	for (int i = 0; i < n; i++) s += line;
	return s;
}
int OwnFailures() {
	const std::string ledger = "graphics/picture/ledger/a.h", control = "graphics/picture/control/a.cpp", run = "graphics/picture/run/a.cpp";
	const std::string body = Repeated("\tx();\n", 119);
	const Case        cases[] = {
        // 1
        {"graphics/picture/framegen/mako/a.h", "#include \"graphics/native_gpu/nativeUpscaler.h\"\n", {{"outside graphics/picture/framegen/mako/a.h", 1}}},
        {"graphics/picture/control/a.cpp", "#include \"graphics/presentation/window/makoVariant.h\"\n", {{"outside " + control, 1}}},
        {"graphics/picture/framegen/mako/a.h", "#include \"graphics/host_gpu/graphicContext.h\"\n#include <vector>\n", {}},
        {"graphics/picture/framegen/a.h", "#include \"graphics/host_gpu/graphicContext.h\"\n#include <vulkan/vulkan.h>\n", {{"outside graphics/picture/framegen/a.h", 2}}},
        {"graphics/picture/ledger/a.h", "#include <graphics/native_gpu/nativeUpscaler.h>\n#include <graphics/picture/upscale/a.h>\n#include <sys/mman.h>\n#include <a.h>\n",
         {{"include " + ledger, 1}, {"outside " + ledger, 1}}},
        {"graphics/picture/ledger/a.h", "#include \"graphics/picture/upscale/a.h\"\n#include \"graphics/picture/gpu/a.h\"\n", {{"include " + ledger, 1}}},
        {"graphics/picture/control/a.cpp", "#include \"graphics/picture/run/a.h\"\n", {{"include " + control, 1}}},
        {"graphics/picture/other/a.h", "int F();\n", {{"layer graphics/picture/other/a.h", 1}}},
        // 2
        {"graphics/picture/ledger/a.h", "/* getenv(\n getenv( */ inline int F() { return getenv(\"A\") != nullptr; } // getenv(\n", {{"getenv " + ledger, 1}}},
        {"graphics/picture/ledger/a.h", "const char* F() { return std::getenv (\"A\"); }\nauto* const kRead = &secure_getenv;\nint my_getenv_count();\n", {{"getenv " + ledger, 2}}},
        {"graphics/picture/control/a.h", "inline int F() { return getenv(\"A\") != nullptr; }\n", {{"getenv graphics/picture/control/a.h", 1}}},
        {"graphics/picture/control/a.cpp", "int F() { return getenv(\"A\") != nullptr; }\n", {}},
        {"graphics/picture/run/a.cpp", "int F() { return getenv(\"A\") != nullptr; }\n", {{"getenv " + run, 1}}},
        // 4: a body in a class, a signature on two lines, members with braces; and one line less
        {"graphics/picture/ledger/a.h", "class A {\npublic:\n\tvoid F() {\n" + body + "\t}\n};\n", {{"function " + ledger, 121}}},
        {"graphics/picture/ledger/a.h", "int F(int a,\n      int b) {\n" + body + "}\n", {{"function " + ledger, 122}}},
        {"graphics/picture/ledger/a.h", "A::A(): a_ {1}, b_(2)\n{\n" + body + "}\n", {{"function " + ledger, 122}}},
        {"graphics/picture/ledger/a.h", "template <class T>\nbool operator==(T a, T b = {}) {\n" + Repeated("\n", 117) + "}\n", {}},
        {"graphics/picture/ledger/a.h", "namespace A {\nstruct B {\n" + Repeated("\tint a = 0;\n", 200) + "};\nint F();\n} // namespace A\n", {}},
        // 5
        {"graphics/picture/ledger/a.h",
         "namespace A {\nint g_a;\nstatic std::atomic<int (*)()> g_b {nullptr};\ninline thread_local const char* t_c = nullptr;\nstruct {\n\tint a;\n} g_d;\nvoid (*g_e)() = nullptr;\n"
         "X& g_f = *new X;\nstd::map<int, int> g_g(1);\nclass B {\n\tstatic inline int s_;\n};\n}\n",
         {{"state " + ledger, 8}}},
        {"graphics/picture/ledger/a.h",
         "namespace A {\nconstexpr int kA = 1, kB = 2;\nconst std::vector<int> kC {1};\nconst char* const kD = \"\";\nconst X& kE = *new X;\nstruct F;\nenum class G { H };\n"
         "extern int g_i;\nusing J = int;\nint K(int a, const char* b = nullptr);\n[[nodiscard]] std::vector<int> L(double (*now)());\nstruct M {\n\tint n = 0;\n\tstatic int O();\n};\n"
         "static_assert(kA == 1);\nint P() {\n\tstatic int kept = 0;\n\treturn kept++;\n}\nvoid (*const kQ)() = nullptr;\ntemplate <class T> T R(T a);\n}\n",
         {}},
        {"graphics/picture/ledger/a.h", "namespace A {\n", {{"unread " + ledger, 1}}},
        {"graphics/picture/ledger/a.h", "char F() { return '{'; }\nauto G() { return \"}\" R\"x( } )x\" + 1'0; }\n#define H {\\\n{\n", {}},
    };
	int bad = 0;
	for (const Case& c: cases) {
		Found found;
		Scan(c.text, c.file, found);
		if (found == c.wanted) continue;
		std::fprintf(stderr, "PictureRulesTests: its own case failed: %s\n%s", c.file, c.text.substr(0, 400).c_str());
		for (const auto& [k, n]: found) std::fprintf(stderr, "  found:  %s %d\n", k.c_str(), n);
		for (const auto& [k, n]: c.wanted) std::fprintf(stderr, "  wanted: %s %d\n", k.c_str(), n);
		bad++;
	}
	// run/: once its variables are to be members
	const std::string text = "namespace A {\nint g_a;\nvoid F() {\n\tstatic FirstFew tell {3};\n\tstatic const int b = 1;\n\tstatic constexpr int c = 1;\n\tstatic auto& d = *new D;\n}\n}\n";
	Found             owned, before;
	Scan(text, run, owned, true);
	Scan(text, run, before, false);
	if (owned != Found {{"state " + run, 3}} || !before.empty()) {
		std::fprintf(stderr, "PictureRulesTests: its own case failed: run/\n");
		bad++;
	}
	return bad;
}
} // namespace

int main(int argc, char** argv) {
	const fs::path src(KYTY_RULES_SOURCE_DIR), known_path(KYTY_RULES_KNOWN);
	Found          found;
	const auto     scan = [&](const fs::path& file) {
		std::ifstream in(file);
		Scan({std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()}, fs::relative(file, src).generic_string(), found);
	};
	// (the last two: what has yet to move)
	for (const char* dir: {"graphics/picture", "graphics/native_gpu/upscaler"}) {
		if (!fs::exists(src / dir)) continue;
		for (const auto& e: fs::recursive_directory_iterator(src / dir)) {
			const auto ext = e.path().extension();
			if (ext == ".cpp" || ext == ".h" || ext == ".cl") scan(e.path());
		}
	}
	for (const char* f: {"graphics/native_gpu/nativeUpscaler.cpp", "graphics/presentation/window/frameGen.cpp"}) {
		if (fs::exists(src / f)) scan(src / f);
	}
	if (argc > 1 && std::string(argv[1]) == "--list") { // (the list as it would be now)
		for (const auto& [k, n]: found) std::printf("%s %d\n", k.c_str(), n);
		return 0;
	}
	const Found known = Known(known_path);
	int         bad   = OwnFailures();
	for (const auto& [k, n]: found) {
		const auto it = known.find(k);
		if (it == known.end()) {
			std::fprintf(stderr, "PictureRulesTests: new: %s %d\n", k.c_str(), n);
			bad++;
		} else if (n > it->second) {
			std::fprintf(stderr, "PictureRulesTests: grew: %s %d (listed %d)\n", k.c_str(), n, it->second);
			bad++;
		} else if (n < it->second) {
			std::fprintf(stderr, "PictureRulesTests: better: %s %d (listed %d): write it into %s\n", k.c_str(), n, it->second, known_path.c_str());
		}
	}
	for (const auto& [k, n]: known) {
		if (found.count(k) == 0) {
			std::fprintf(stderr, "PictureRulesTests: done: %s (listed %d): take it off %s\n", k.c_str(), n, known_path.c_str());
			bad++;
		}
	}
	std::printf("PictureRulesTests: %s\n", bad == 0 ? "ok" : "failed (picture_rules_tests --list prints the present list)");
	return bad == 0 ? 0 : 1;
}

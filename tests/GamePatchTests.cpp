// Where a patch file's writes go (loader/gamePatch.cpp): to the one place whose bytes are the ones it replaces, or nowhere, and then the
// player reads why. A made-up executable of two segments, in memory as the loader maps one.

#include "loader/gamePatch.h"

#include "common/file.h"
#include "graphics/picture/control/imageOptionsCatalog.h"
#include "kernel/memory.h"
#include "loader/elf.h"
#include "loader/runtimeLinker.h"
#include "loader/symbolDatabase.h"
#include "loader/systemContent.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>

// What gamePatch.cpp asks of the rest of the loader.
namespace Loader {
Program::Program()  = default;
Program::~Program() = default;
ThreadLocalStorage::~ThreadLocalStorage() = default;
std::string g_running = "PPSA00001"; // the title id of the game that runs
bool        SystemContentParamSfoGetString(const char* name, std::string* value) {
	*value = std::strcmp(name, "TITLE_ID") == 0 ? g_running : "01.000.000";
	return true;
}
} // namespace Loader
namespace Libs::LibKernel::Memory {
std::map<uint64_t, uint64_t> g_caves;
uint64_t                     AllocateRuntimeMemory(uint64_t address, uint64_t size, Common::VirtualMemory::Mode, const char*, bool) {
    void* p = ::mmap(reinterpret_cast<void*>(address), size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (p == MAP_FAILED) return 0;
    g_caves[address] = size;
    return address;
}
bool FreeGuestMemory(uint64_t address, uint64_t size) {
	return g_caves.erase(address) == 1 && ::munmap(reinterpret_cast<void*>(address), size) == 0;
}
} // namespace Libs::LibKernel::Memory
namespace Libs::LibKernel {
int g_pauses = 0; // how often a patch asked for the guest's threads to stand still
bool WithGuestThreadsQuiesced(const std::function<bool(const uint64_t* rips, size_t count)>& write) {
	g_pauses++;
	return write(nullptr, 0);
}
} // namespace Libs::LibKernel

namespace {

int g_failures = 0;
#define CHECK(x)                                                                                                                                              \
	do {                                                                                                                                                      \
		if (!(x)) {                                                                                                                                           \
			std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x);                                                                                          \
			g_failures++;                                                                                                                                     \
		}                                                                                                                                                     \
	} while (false)

namespace Patch = Loader::GamePatch;
using Bytes     = std::vector<uint8_t>;

constexpr uint64_t kText = 0x4000, kData = 0x4000, kSize = 0x8000; // code from 0, data behind it
constexpr uint64_t kFirst = 0x100, kSecond = 0x900;               // the same six bytes at both
constexpr uint64_t kOnce = 0x500, kZeroData = 0x4100, kNotZero = 0x600;
const Bytes        kTwice = {0x8b, 0x83, 0xf0, 0x23, 0x00, 0x00}, kLoad = {0x48, 0x8b, 0x05, 0x7a, 0x02, 0x71};

class Game {
public:
	Game(): dir_(std::filesystem::temp_directory_path() / ("kyty-game-patch-" + std::to_string(getpid()))) {
		std::filesystem::create_directories(dir_);
		// (with room behind it for a code cave)
		auto* room = static_cast<uint8_t*>(::mmap(nullptr, kSize * 4, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
		::munmap(room, kSize * 4);
		image_ = reinterpret_cast<uint8_t*>((reinterpret_cast<uintptr_t>(room) + kSize - 1) & ~(kSize - 1));
		CHECK(::mmap(image_, kSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) == image_);
		std::fill(image_, image_ + kText, 0x90);
		for (const auto at: {kFirst, kSecond}) std::copy(kTwice.begin(), kTwice.end(), image_ + at);
		std::copy(kLoad.begin(), kLoad.end(), image_ + kOnce);
		shipped_.assign(image_, image_ + kSize);

		std::vector<uint8_t> file(0x1000 + kSize);
		Loader::Elf64_Ehdr   e {};
		std::memcpy(e.e_ident, "\x7f"
		                       "ELF\x02\x01\x01\x09",
		            8);
		e.e_type = Loader::ET_DYNEXEC, e.e_machine = Loader::EM_X86_64, e.e_version = 1, e.e_phoff = sizeof(e);
		e.e_phentsize = sizeof(Loader::Elf64_Phdr), e.e_phnum = 2;
		const Loader::Elf64_Phdr segments[2] = {{Loader::PT_LOAD, 5, 0x1000, 0, 0, kText, kText, 0x4000},
		                                        {Loader::PT_OS_RELRO, 6, 0x1000 + kData, kData, 0, kSize - kData, kSize - kData, 0x4000}};
		std::memcpy(file.data(), &e, sizeof(e));
		std::memcpy(file.data() + sizeof(e), segments, sizeof(segments));
		std::copy(shipped_.begin(), shipped_.end(), file.begin() + 0x1000);
		std::ofstream(dir_ / "eboot.bin", std::ios::binary).write(reinterpret_cast<const char*>(file.data()), static_cast<std::streamsize>(file.size()));
		program_.file_name = dir_ / "eboot.bin";
		program_.elf       = std::make_unique<Loader::Elf64>();
		program_.elf->Open(program_.file_name);
		program_.base_vaddr  = reinterpret_cast<uint64_t>(image_);
		program_.mapped_size = kSize;
	}
	~Game() {
		Patch::Clear();
		::munmap(image_, kSize);
		std::filesystem::remove_all(dir_);
	}
	// Applies a file to the executable as it was shipped; false as GamePatch::Apply.
	bool Apply(const std::string& text, const char* name = "patch.json") {
		Patch::Clear();
		std::copy(shipped_.begin(), shipped_.end(), image_);
		std::ofstream(File(name)) << text;
		return Patch::Apply(File(name), &program_, {&program_});
	}
	bool Has(uint64_t rva, const Bytes& bytes) const { return std::equal(bytes.begin(), bytes.end(), image_ + rva); }
	bool Untouched() const { return std::equal(shipped_.begin(), shipped_.end(), image_); }
	std::filesystem::path File(const char* name) const { return dir_ / name; }

private:
	std::filesystem::path dir_;
	uint8_t*              image_ = nullptr;
	Bytes                 shipped_;
	Loader::Program       program_;
};

std::string Hex(const Bytes& bytes) {
	std::string out;
	char        two[3];
	for (const uint8_t b: bytes) std::snprintf(two, sizeof(two), "%02x", b), out += two;
	return out;
}
struct W {
	uint64_t address;
	Bytes    off, on;
};
std::string File(const std::vector<W>& writes, const char* more = "") {
	std::string memory;
	char        address[32];
	for (const auto& w: writes) {
		std::snprintf(address, sizeof(address), "%llx", static_cast<unsigned long long>(w.address));
		memory += std::string(memory.empty() ? "" : ",") + R"({"offset": ")" + address + R"(", "off": ")" + Hex(w.off) + R"(", "on": ")" + Hex(w.on) + "\"}";
	}
	return R"({"id": "PPSA00001", "version": "01.000.000", "process": "eboot.bin", )" + std::string(more) + R"("mods": [{"name": "One", "memory": [)" + memory + "]}]}";
}
bool Applied() {
	const auto list = Patch::ListCheats();
	return list.size() == 1 && list[0].enabled && list[0].applied && list[0].refused.empty();
}
std::string Refused() {
	const auto list = Patch::ListCheats();
	return list.size() == 1 && list[0].enabled && !list[0].applied ? list[0].refused : "";
}
const Bytes kNew = {0xb8, 0x03, 0x00, 0x00, 0x00, 0x90};

// Bytes that are in the executable twice: the file's address says which are meant.
void TestTheAddressDecides(Game& game) {
	for (const uint64_t base: {uint64_t {0x400000}, uint64_t {0}}) {
		for (const uint64_t at: {kSecond, kFirst}) {
			CHECK(game.Apply(File({{base + at, kTwice, kNew}})) && Applied());
			CHECK(game.Has(at, kNew) && game.Has(at == kFirst ? kSecond : kFirst, kTwice));
		}
	}
}
// Addresses of another kind: only where one place alone fits.
void TestAnotherBase(Game& game) {
	constexpr uint64_t kOther = 0x926340000;
	CHECK(game.Apply(File({{kOther + kOnce, kLoad, kNew}})) && Applied() && game.Has(kOnce, kNew));
	CHECK(game.Apply(File({{kOther + kSecond, kTwice, kNew}})) && game.Untouched());
	CHECK(Refused().find("more than one place") != std::string::npos);
	// (a second write tells the two apart)
	CHECK(game.Apply(File({{kOther + kSecond, kTwice, kNew}, {kOther + kOnce, kLoad, kNew}})) && Applied());
	CHECK(game.Has(kSecond, kNew) && game.Has(kOnce, kNew) && game.Has(kFirst, kTwice));
}
void TestZeros(Game& game) {
	const Bytes zeros(4), new4 = {1, 2, 3, 4};
	CHECK(game.Apply(File({{kOnce, kLoad, kNew}, {kZeroData, zeros, new4}})) && Applied() && game.Has(kZeroData, new4)); // zeros that are there
	CHECK(game.Apply(File({{kOnce, kLoad, kNew}, {kNotZero, zeros, new4}})) && game.Untouched());                        // and not
	CHECK(Refused().find("zeros") != std::string::npos);
	CHECK(game.Apply(File({{kOnce, kLoad, kNew}, {kSize + 0x10, zeros, new4}})) && Applied()); // behind the module: a cave
	CHECK(game.Has(kOnce, kNew) && game.Has(kSize + 0x10, new4) && Libs::LibKernel::Memory::g_caves.size() == 1);
	CHECK(game.Apply(File({{kNotZero, zeros, new4}})) && game.Untouched() && !Refused().empty()); // nothing but zeros: no place to know it by
}
void TestOtherCode(Game& game) {
	Bytes other = kLoad;
	other[2]    = 0x0d;
	CHECK(game.Apply(File({{kOnce, other, kNew}})) && game.Untouched());
	CHECK(Refused().find("Another version") != std::string::npos);
}
// source_base: one place, every byte, or the start fails (the shipped start plans, whose failure must not pass unseen).
void TestExactPlace(Game& game) {
	const char* exact = R"("source_base": "0", )";
	CHECK(game.Apply(File({{kSecond, kTwice, kNew}}, exact)) && Applied() && game.Has(kSecond, kNew) && game.Has(kFirst, kTwice));
	CHECK(game.Apply(File({{kZeroData, Bytes(4), {1, 2, 3, 4}}}, exact)) && Applied() && game.Has(kZeroData, {1, 2, 3, 4})); // (any segment that is loaded)
	CHECK(!game.Apply(File({{kSecond + 1, kTwice, kNew}}, exact)) && game.Untouched());
}
// A plan names one region's copy: it fits the title's other regions, at the same version, and no other title.
void TestOtherRegions(Game& game) {
	const auto plan = [](std::string id, const char* version) {
		auto text = File({{kOnce, kLoad, kNew}}, R"("source_base": "0", )");
		text.replace(text.find("PPSA00001"), 9, id);
		return text.replace(text.find("01.000.000"), 10, version);
	};
	int regions = 0;
	for (const auto& title: Picture::Control::Catalog::kTitles) {
		if (title.region_of[0] == '\0') continue;
		regions++;
		Loader::g_running = title.title;
		CHECK(game.Apply(plan(title.region_of, "01.000.000")) && Applied() && game.Has(kOnce, kNew));
		CHECK(!game.Apply(plan(title.region_of, "01.000.001")) && game.Untouched());
		CHECK(!game.Apply(plan("PPSA00001", "01.000.000")) && game.Untouched());
		Loader::g_running = title.region_of; // (and the other way round)
		CHECK(game.Apply(plan(title.title, "01.000.000")) && Applied());
	}
	CHECK(regions >= 1);
	Loader::g_running = "PPSA00001";
}
// A patch of an XML file that is left out stays chosen, says so, and is not lost when another is switched.
void TestLeftOutStaysChosen(Game& game) {
	const char* text = R"(<Patch><TitleID><ID>PPSA00001</ID></TitleID>
	  <Metadata Name="Here" AppVer="mask" AppElf="eboot.bin"><PatchList><Line Type="mask" Address="48 8b 05 7a" Offset="0" Value="b80300000090"/></PatchList></Metadata>
	  <Metadata Name="Gone" AppVer="mask" AppElf="eboot.bin"><PatchList><Line Type="mask" Address="de ad be ef" Value="90"/></PatchList></Metadata>
	  <Metadata Name="Older" AppVer="00.900.000" AppElf="eboot.bin"><PatchList><Line Type="bytes" Address="0x400500" Value="90"/></PatchList></Metadata></Patch>)";
	std::ofstream(game.File("patch.xml.enabled")) << "Here\nGone\nOlder\n";
	CHECK(game.Apply(text, "patch.xml") && game.Has(kOnce, kNew));
	const auto list = Patch::ListCheats();
	CHECK(list.size() == 3 && list[0].applied && list[0].refused.empty());
	for (size_t i = 1; i < list.size(); i++) CHECK(list[i].enabled && !list[i].applied && !list[i].refused.empty());
	CHECK(Patch::ToggleCheat(0).ok);
	std::ifstream     in(game.File("patch.xml.enabled"));
	const std::string kept {std::istreambuf_iterator<char>(in), {}};
	CHECK(kept.find("Here\n") == std::string::npos && kept.find("Gone\n") != std::string::npos && kept.find("Older\n") != std::string::npos);
}

} // namespace

int main() {
	{
		Game game;
		TestTheAddressDecides(game);
		TestAnotherBase(game);
		TestZeros(game);
		TestOtherCode(game);
		TestExactPlace(game);
		TestOtherRegions(game);
		TestLeftOutStaysChosen(game);
	}
	std::printf(g_failures == 0 ? "game_patch_tests: ok\n" : "game_patch_tests: %d failed\n", g_failures);
	return g_failures == 0 ? 0 : 1;
}

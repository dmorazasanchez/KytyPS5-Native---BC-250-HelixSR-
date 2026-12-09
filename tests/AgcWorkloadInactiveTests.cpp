#include "libs/agc.h"
#include "loader/symbolDatabase.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>

namespace Libs {
void InitAgcDriver_1(Loader::SymbolDatabase* symbols);
}

namespace Libs::Graphics::Gen5 {
bool AgcTestWorkloadStreamInactive(decltype(&AgcDcbSetWorkloadStreamInactive) func, uint32_t stream_id,
                                  uint32_t* words, uint32_t capacity, uint32_t emitted);
}

namespace {
namespace Agc = Libs::Graphics::Gen5;
using Emit = decltype(&Agc::AgcDcbSetWorkloadStreamInactive);
using Packet = std::array<uint32_t, 9>;

void Check(bool ok, const char* message, uint32_t stream_id = 0) {
	if (!ok) {
		std::fprintf(stderr, "AgcWorkloadInactiveTests: %s (stream %u)\n", message, stream_id);
		std::exit(1);
	}
}

Emit Resolve(const Loader::SymbolDatabase& symbols, const char* nid, Emit expected) {
	const auto* symbol = symbols.Find({nid, "Graphics5", 1, "Graphics5", 1, 1, Loader::SymbolType::Func});
	Check(symbol != nullptr && symbol->vaddr == reinterpret_cast<uint64_t>(expected), nid);
	return reinterpret_cast<Emit>(symbol->vaddr);
}

void CheckNoWrite(Emit emit, uint32_t stream_id, uint32_t capacity) {
	constexpr uint32_t sentinel = 0xa5a5a5a5;
	Packet words;
	words.fill(sentinel);
	const auto original = words;
	Check(Agc::AgcTestWorkloadStreamInactive(emit, stream_id, words.data(), capacity, 0) && words == original,
	      "rejected request changed buffer", stream_id);
}
} // namespace

int main(int argc, char** argv) {
	Check(argc == 2, "expected the OpenAGC packet vector file");
	auto* reference = std::fopen(argv[1], "rb");
	Check(reference != nullptr, "could not open packet vector file");
	Loader::SymbolDatabase symbols;
	Libs::InitAgcDriver_1(&symbols);
	const auto dcb = Resolve(symbols, "FneFypEDRgY", &Agc::AgcDcbSetWorkloadStreamInactive);
	const auto acb = Resolve(symbols, "FcgdDM3MB+k", &Agc::AgcAcbSetWorkloadStreamInactive);

	const std::array<uint8_t, 32> description {};
	for (const auto emit : {dcb, acb}) {
		Check(emit(nullptr, 1) == nullptr, "null command buffer accepted");
		CheckNoWrite(emit, 0, 9);
		CheckNoWrite(emit, 32, 9);
		for (uint32_t stream_id = 1; stream_id <= 31; ++stream_id) {
			CheckNoWrite(emit, stream_id, 9);
			Check(Agc::AgcDriverRegisterWorkloadStream(stream_id, description.data()) == 0,
			      "could not register stream", stream_id);
			CheckNoWrite(emit, stream_id, 8);

			Packet expected;
			std::array<uint32_t, 10> words {};
			words.back() = 0xabcdef01;
			Check(std::fread(expected.data(), sizeof(uint32_t), expected.size(), reference) == expected.size(),
			      "truncated packet vector", stream_id);
			Check(Agc::AgcTestWorkloadStreamInactive(emit, stream_id, words.data(), 9, 9) &&
			          std::equal(expected.begin(), expected.end(), words.begin()) && words.back() == 0xabcdef01,
			      "packet or cursor differs from the nine-DWORD reference", stream_id);
			Check(Agc::AgcDriverUnregisterWorkloadStream(stream_id) == 0,
			      "could not unregister stream", stream_id);
		}
	}
	Check(std::fgetc(reference) == EOF && !std::ferror(reference), "extra or unreadable packet-vector data");
	std::fclose(reference);
	std::puts("SDK11 workload deactivation: both Graphics5 imports and all 62 reference packet vectors passed");
	return 0;
}

// Check the local keep-TAA path and guide height in both GTA profiles.
//   keep_taa_profile_test <PPSA38500-01.002.001-4a8b2d1dc72d.json> <scratch dir>
// Build (from the repository root):
//   clang++ -std=c++20 -fno-exceptions -Isrc -I3rdparty/nlohmann_json/include \
//       experiments/auto-upscaler/tests/keep_taa_profile_test.cpp -o /tmp/keep_taa_profile_test
#include "graphics/native_gpu/upscaler/titleProfile.h"

#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

using namespace NativeUpscaler::Profiles;

static int g_fail = 0;
#define CHECK(c)                                                              \
	do {                                                                      \
		if (!(c)) {                                                           \
			std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
			g_fail++;                                                         \
		}                                                                     \
	} while (0)

static TitleProfile FromJson(const std::string& dir, const char* name, const Json& j) {
	const std::string path = dir + "/" + name;
	std::ofstream(path) << j.dump();
	return LoadProfileFile(path.c_str());
}

int main(int argc, char** argv) {
	if (argc != 3) return 2;
	const TitleProfile gta = LoadProfileFile(argv[1]);
	CHECK(gta.taa && gta.taa_composite_table);
	const std::vector<uint32_t> offsets = {664, 72};
	CHECK(gta.taa_keep_flag.ud == 2 && gta.taa_keep_flag.offs == offsets);
	CHECK(gta.taa_guide_lines == 1440);

	std::ifstream     in(argv[1]);
	const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
	const Json        base = Json::parse(text, nullptr, false);
	CHECK(!base.is_discarded());
	const std::string dir = argv[2];

	Json j = base;
	j["runtime"]["taa"].erase("keep_taa_flag");
	TitleProfile p = FromJson(dir, "none.json", j);
	CHECK(p.taa_composite_table && !p.taa_keep_flag.Valid() && p.taa_composite_hash == gta.taa_composite_hash);

	j["runtime"]["taa"]["keep_taa_flag"] = Json::array({4});
	p = FromJson(dir, "inline.json", j);
	CHECK(p.taa && p.taa_keep_flag.inline_ud && p.taa_keep_flag.ud == 4);

	j["runtime"]["taa"]["keep_taa_flag"] = "invalid";
	j["runtime"]["taa"]["guide_lines"] = 350;
	p = FromJson(dir, "invalid.json", j);
	CHECK(p.taa && !p.taa_keep_flag.Valid() && p.taa_guide_lines == TitleProfile{}.taa_guide_lines);

	std::printf("%s (%d failures)\n", g_fail ? "FAILED" : "OK", g_fail);
	return g_fail ? 1 : 0;
}

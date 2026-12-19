// 12-19 merge stand-ins (Superkeka aab8ba4 onto our v0.1.9): see the block at the end of nativeShadow.h. Every
// function answers "not available" and logs its name once, so the game log shows which pre-merge feature a run
// reached. Replaced by real versions on Superkeka's design in step 3 of the merge.
#include "graphics/native_gpu/nativeShadow.h"

#include <cstdio>
#include <mutex>
#include <set>
#include <string>

namespace Libs::Graphics::NativeGpu {
namespace {
void StandIn(const char* name) {
	static std::mutex            m;
	static std::set<std::string> seen;
	std::lock_guard              lock(m);
	if (seen.insert(name).second) {
		std::fprintf(stderr, "[merge stand-in] %s: not ported to the direct backend yet (plain path)\n", name);
	}
}
} // namespace

// Our frame-ahead path's question (videoOut PrepareAhead) on Superkeka's display copies: true, with `*source` the
// plain copy, when the flip's command buffer carried the copy pass already.
bool ShadowCarriedDisplayPlain(uint64_t label, uint32_t ctx, uint64_t* source) {
	uint64_t plain = 0;
	if (source == nullptr || ShadowDisplayPlainCarried(label, ctx, &plain) != 1 || plain == 0) {
		return false;
	}
	*source = plain;
	return true;
}
bool ShadowDisplayDccOf(uint64_t /*plain*/, NativeDisplayDcc* /*out*/) {
	StandIn("ShadowDisplayDccOf");
	return false;
}
bool DccCompareCarveWanted() {
	return false;
}
void SetDccImportDriverOffered(bool /*offered*/) {}
void SetDccDecompressDriverOffered(bool /*offered*/) {}
const char* PresentDccImportSetting() {
	return "0";
}
// KYTY_NATIVE_GPU_STREAM_YIELD (our opt-in, off by default) has no counterpart in Superkeka's stream: nothing to yield.
void ShadowYieldGfxRing() {}

} // namespace Libs::Graphics::NativeGpu

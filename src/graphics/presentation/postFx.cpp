#include "graphics/presentation/postFx.h"

#include "graphics/native_gpu/imagePipeline.h"

#include "common/logging/log.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>

namespace Libs::Graphics::PostFx {

namespace {

constexpr size_t kCount = static_cast<size_t>(Value::Count);

// min, max, neutral, menu step. Percent values but for Deband (0 off, 1 low, 2 medium, 3 high) and Vibrance (-100..100).
constexpr std::array<Range, kCount> kRanges {{
    {0, 100, 0, 10},    // Sharpen: CAS sharpness 0..1
    {0, 3, 0, 1},       // Deband
    {0, 200, 100, 10},  // Saturation
    {-100, 100, 0, 10}, // Vibrance
    {50, 150, 100, 5},  // Contrast
    {50, 200, 100, 5},  // Gamma
    {50, 200, 100, 5},  // Brightness
    {0, 100, 0, 25},    // LutMix
}};
constexpr std::array<const char*, kCount> kNames {"KYTY_POSTFX_SHARPEN",   "KYTY_POSTFX_DEBAND",   "KYTY_POSTFX_SATURATION",
                                                  "KYTY_POSTFX_VIBRANCE",  "KYTY_POSTFX_CONTRAST", "KYTY_POSTFX_GAMMA",
                                                  "KYTY_POSTFX_BRIGHTNESS", "KYTY_POSTFX_LUT_MIX"};

struct State {
	std::array<std::atomic<int>, kCount> values {};
	std::atomic<int>                     sharpen_step {-1};
	std::string                          lut;
	State() {
		if (const char* l = std::getenv("KYTY_POSTFX_LUT"); l != nullptr) {
			lut = l;
		}
		bool any = false; // (not Active(): that would enter S() while it is being made)
		for (size_t i = 0; i < kCount; i++) {
			const Range r = kRanges[i];
			int         v = r.neutral;
			if (static_cast<Value>(i) == Value::LutMix && !lut.empty()) {
				v = 100; // a LUT named: at full strength unless its strength is given
			}
			if (static_cast<Value>(i) == Value::Sharpen) { // (the Sharpening row's; a Kyty upscaler takes it over later)
				const int step = ImagePipeline::StartSharpen(std::getenv("KYTY_SHARPEN"), std::getenv("KYTY_UPSCALER"),
				                                             std::getenv("KYTY_UPSCALER_SHARPNESS"), std::getenv("KYTY_POSTFX_SHARPEN"));
				sharpen_step.store(step, std::memory_order_relaxed);
				v = ImagePipeline::PostFxSharpen(step);
			} else if (const char* e = std::getenv(kNames[i]); e != nullptr && e[0] != '\0') {
				v = std::atoi(e);
			}
			v = std::clamp(v, r.min, r.max);
			values[i].store(v, std::memory_order_relaxed);
			any = any || (v != r.neutral && (static_cast<Value>(i) != Value::LutMix || !lut.empty()));
		}
		if (any) {
			LOGF("PostFx: sharpen %d, deband %d, saturation %d, vibrance %d, contrast %d, gamma %d, brightness %d, LUT %s at %d%%\n",
			            values[0].load(), values[1].load(), values[2].load(), values[3].load(), values[4].load(), values[5].load(),
			            values[6].load(), lut.empty() ? "none" : lut.c_str(), values[7].load());
		}
	}
};

State& S() {
	static State s;
	return s;
}

} // namespace

Range RangeOf(Value v) {
	return kRanges[static_cast<size_t>(v)];
}

const char* EnvName(Value v) {
	return kNames[static_cast<size_t>(v)];
}

int Get(Value v) {
	return S().values[static_cast<size_t>(v)].load(std::memory_order_relaxed);
}

void Set(Value v, int value) {
	const Range r = RangeOf(v);
	S().values[static_cast<size_t>(v)].store(std::clamp(value, r.min, r.max), std::memory_order_relaxed);
}

int SharpenStep() {
	return S().sharpen_step.load(std::memory_order_relaxed);
}

void SetSharpenStep(int step, bool kyty_upscaler) {
	step = std::clamp(step, -1, 10);
	S().sharpen_step.store(step, std::memory_order_relaxed);
	Set(Value::Sharpen, kyty_upscaler ? 0 : ImagePipeline::PostFxSharpen(step));
}

void Reset() {
	for (size_t i = 0; i < kCount; i++) {
		S().values[i].store(kRanges[i].neutral, std::memory_order_relaxed);
	}
}

bool Active() {
	for (size_t i = 0; i < kCount; i++) {
		const auto v = static_cast<Value>(i);
		if (v == Value::LutMix && LutPath().empty()) {
			continue;
		}
		if (Get(v) != kRanges[i].neutral) {
			return true;
		}
	}
	return false;
}

const std::string& LutPath() {
	return S().lut;
}

std::string SaveLines() {
	std::string out;
	for (size_t i = 0; i < kCount; i++) {
		const auto v       = static_cast<Value>(i);
		const bool lut_mix = v == Value::LutMix && !LutPath().empty();
		if (v == Value::Sharpen) continue; // (the Sharpening row: KYTY_SHARPEN, written by the menu)
		if (Get(v) != kRanges[i].neutral || lut_mix) {
			out += kNames[i];
			out += '=';
			out += std::to_string(Get(v));
			out += '\n';
		}
	}
	return out;
}

} // namespace Libs::Graphics::PostFx

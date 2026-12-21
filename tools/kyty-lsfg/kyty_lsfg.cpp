// SPDX-License-Identifier: GPL-3.0-or-later
// kyty-lsfg: a C interface over MAKO Renderer's frame generation backend (mako-backend, GPL-3.0-or-later, the lsfg-vk
// v2 backend lineage), running Lossless Scaling's LSFG model from the user's own Lossless.dll, for Kyty's presenter
// (src/graphics/presentation/window/makoFrameGen.cpp, Backend::Lsfg). Kyty dlopens this library; nothing of MAKO's C++
// (its own `vk` namespace among it) is visible outside.
//
// The caller (Kyty) owns the exchanged images and the timeline semaphore and passes their OPAQUE_FD handles; the
// backend runs on its own Vulkan device and counts the timeline as for mako-fg-host: the caller signals value v after
// writing a source, klsfg_schedule waits for v and signals v + 1 when the output is written (next source: v + 2), and
// klsfg_history waits for v and signals nothing (next source: v + 1).
//
// Interface version 2: klsfg_history (a history's first frame primes it without an output).
#include "mako-backend/mako.hpp"
#include "mako-common/configuration/config.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>

namespace {

struct KLsfg {
	std::unique_ptr<mako::backend::Instance> instance;
	mako::backend::Context*                  context   = nullptr;
	bool                                     profiling = false;
	ls::GameConf                             conf {};
};

void SetError(char* err, int len, const char* what) {
	if (err != nullptr && len > 0) {
		std::snprintf(err, static_cast<size_t>(len), "%s", what);
	}
}

} // namespace

#define KL_API extern "C" __attribute__((visibility("default")))

KL_API int klsfg_abi_version() {
	return 2;
}

// dll: the user's Lossless.dll (its shaders are the model). fp16: allow half precision.
KL_API void* klsfg_create(const char* dll, int fp16, char* err, int errlen) {
	try {
		auto k      = std::make_unique<KLsfg>();
		k->instance = std::make_unique<mako::backend::Instance>(
		    [](const std::string&, std::pair<const std::string&, const std::string&>, const std::optional<std::string>&) {
			    return true; // (the one GPU)
		    },
		    std::filesystem::path(dll != nullptr ? dll : ""), fp16 != 0, std::nullopt);
		return k.release();
	} catch (const std::exception& e) {
		SetError(err, errlen, e.what());
		return nullptr;
	}
}

KL_API int klsfg_packed_hdr10(void* h) {
	auto* k = static_cast<KLsfg*>(h);
	try {
		return k->instance->supportsPackedHdr10Transport() ? 1 : 0;
	} catch (...) {
		return 0;
	}
}

// The context's settings, as MAKO Renderer derives them from a profile: flow (Flow Scale 0.25-1), perf (the LSFG
// Performance model). Returns the applied Flow Scale through *applied_flow.
// encoding: 0 SDR 8-bit (R8G8B8A8), 1 HDR10 PQ packed (A2B10G10R10), 2 HDR10 PQ (R16G16B16A16 float).
// profile: GPU timestamps for klsfg_profile.
KL_API int klsfg_open(void* h, int src0, int src1, int dst, int sync, uint32_t w, uint32_t hgt, int encoding, float flow, int perf,
                      int profile, float* applied_flow, char* err, int errlen) {
	auto* k = static_cast<KLsfg*>(h);
	try {
		auto& c                  = k->conf;
		c.frame_generation_model = ls::FrameGenerationModel::LosslessScaling;
		c.flow_scale             = flow;
		c.performance_mode       = perf != 0;
		const float applied      = ls::appliedFlowScale(c, w, hgt);
		const int   period       = ls::makoFgMotionPeriod(ls::effectiveMakoFgMode(c));
		const auto  enc          = encoding == 1   ? mako::backend::FrameEncoding::Hdr10PqPacked
		                           : encoding == 2 ? mako::backend::FrameEncoding::Hdr10Pq
		                                           : mako::backend::FrameEncoding::Sdr8;
		if (applied_flow != nullptr) *applied_flow = applied;
		k->context   = &k->instance->openContext({src0, src1}, {dst}, sync, w, hgt, enc, 1.0F / applied,
		                                         ls::effectivePerformanceMode(c), false, period);
		k->profiling = profile != 0;
		if (k->profiling) k->instance->enableFrameProfiling(*k->context);
		return 1;
	} catch (const std::exception& e) {
		k->context = nullptr;
		SetError(err, errlen, e.what());
		return 0;
	}
}

// One generated frame halfway between the previous and the current source; interval_ns: the time between them.
KL_API int klsfg_schedule(void* h, int64_t interval_ns, char* err, int errlen) {
	auto* k = static_cast<KLsfg*>(h);
	if (k->context == nullptr) return 0;
	try {
		const float ts[1] = {0.5F};
		k->instance->scheduleFrames(*k->context, std::span<const float>(ts, 1), std::chrono::nanoseconds(interval_ns));
		return 1;
	} catch (const std::exception& e) {
		SetError(err, errlen, e.what());
		return 0;
	}
}

// The first frame of a history: the backend's temporal state only, no output; interval_ns as klsfg_schedule.
KL_API int klsfg_history(void* h, int64_t interval_ns, char* err, int errlen) {
	auto* k = static_cast<KLsfg*>(h);
	if (k->context == nullptr) return 0;
	try {
		k->instance->scheduleFrameHistory(*k->context, std::chrono::nanoseconds(interval_ns));
		return 1;
	} catch (const std::exception& e) {
		SetError(err, errlen, e.what());
		return 0;
	}
}

// After the caller saw the batch complete: its GPU times (microseconds). 0 when not profiling or unreadable.
KL_API int klsfg_profile(void* h, double* span_us, double* prepass_us) {
	auto* k = static_cast<KLsfg*>(h);
	if (k->context == nullptr || !k->profiling) return 0;
	try {
		const auto p = k->instance->readFrameProfile(*k->context);
		if (span_us) *span_us = p.gpuSpanUs;
		if (prepass_us) *prepass_us = p.gpuPrepassUs;
		return 1;
	} catch (...) {
		return 0;
	}
}

KL_API int klsfg_lost(void* h) {
	auto* k = static_cast<KLsfg*>(h);
	try {
		return k->context != nullptr && k->instance->contextLost(*k->context) ? 1 : 0;
	} catch (...) {
		return 1;
	}
}

KL_API void klsfg_close(void* h) {
	auto* k = static_cast<KLsfg*>(h);
	if (k->context != nullptr) {
		try {
			k->instance->closeContext(*k->context);
		} catch (...) {
		}
		k->context = nullptr;
	}
}

KL_API void klsfg_destroy(void* h) {
	auto* k = static_cast<KLsfg*>(h);
	klsfg_close(k);
	delete k;
}

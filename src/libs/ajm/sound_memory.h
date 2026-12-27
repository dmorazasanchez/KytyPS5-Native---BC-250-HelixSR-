#pragma once

#include "common/liveFlags.h"
#include "common/soundStats.h"
#include "libs/ajm/ffmpeg_decoder_common.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <list>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace Libs::Audio::Ajm {

// What a decoder gives depends only on how it was opened and on the packets it took since its last reset.
// A title that plays the same recorded sound again sends the same packets again (in the city of PPSA38500, 73 % of the
// decodes, 75 % of their time): their PCM can come from a table. Everything the title does with a sound afterwards (level,
// position, mixing, reverb) is untouched.
//
// KYTY_SOUND_MEMORY=1 (live): Opus packets already decoded behind the same past are copied from the table
// (KYTY_SOUND_MEMORY_MB, default 96, least recently used first out). =2 (test): they are decoded as well, and compared.
//
// The past is a 128-bit running hash of the packets. A decoder that was not run for the packets it was spared is brought
// back before the next packet the table does not hold: by taking a decoder another instance left at exactly that past
// ("parked"), else by decoding what it skipped.
struct AjmPast {
	uint64_t a = 0, b = 0;
	bool     operator==(const AjmPast&) const = default;
};

class AjmSoundMemory {
public:
	struct Sound {
		std::vector<uint8_t> pcm;
		int                  samples = 0;
	};
	using SoundPtr = std::shared_ptr<const Sound>;

	static int Mode() {
		static const Common::Live::Int mode("KYTY_SOUND_MEMORY", 0);
		return std::clamp(mode.Get(), 0, 2);
	}

	static AjmPast Seed(uint32_t pool_key, uint32_t encoding) {
		return Extend({0x6a09e667f3bcc908ull, 0xbb67ae8584caa73bull}, &pool_key, sizeof(pool_key), encoding);
	}
	static AjmPast Extend(AjmPast past, const void* data, size_t size, uint64_t salt = 0) {
		const auto* p   = static_cast<const uint8_t*>(data);
		const auto  mix = [&past](uint64_t w) {
			past.a = (past.a ^ w) * 0x9e3779b97f4a7c15ull;
			past.a ^= past.a >> 32u;
			past.b = (past.b + w) * 0xc2b2ae3d27d4eb4full;
			past.b = ((past.b << 31u) | (past.b >> 33u)) ^ past.a;
		};
		mix(size + (salt << 32u));
		for (; size >= 8; size -= 8, p += 8) {
			uint64_t w;
			std::memcpy(&w, p, 8);
			mix(w);
		}
		if (size != 0) {
			uint64_t w = 0;
			std::memcpy(&w, p, size);
			mix(w);
		}
		return past;
	}

	static SoundPtr Find(const AjmPast& past) {
		auto&           t = Get();
		std::lock_guard lock(t.mutex);
		const auto      it = t.sounds.find(past);
		if (it == t.sounds.end()) {
			t.misses++;
			Report(t);
			return nullptr;
		}
		t.hits++;
		t.order.splice(t.order.end(), t.order, it->second.place);
		Report(t);
		return it->second.sound;
	}
	static void Add(const AjmPast& past, const uint8_t* pcm, size_t size, int samples) {
		auto sound     = std::make_shared<Sound>();
		sound->samples = samples;
		sound->pcm.assign(pcm, pcm + size);
		std::vector<SoundPtr> gone; // (freed without the lock)
		auto&                 t = Get();
		std::lock_guard       lock(t.mutex);
		if (t.sounds.contains(past)) {
			return;
		}
		t.order.push_back(past);
		t.sounds.emplace(past, Entry {std::move(sound), std::prev(t.order.end())});
		t.bytes += size;
		while (t.bytes > Limit() && !t.order.empty()) {
			const auto it = t.sounds.find(t.order.front());
			t.bytes -= it->second.sound->pcm.size();
			gone.push_back(std::move(it->second.sound));
			t.sounds.erase(it);
			t.order.pop_front();
		}
	}

	// Leaves a decoder standing at `past` for whoever resumes there. Clears *context.
	static void Park(const AjmPast& past, uint32_t pool_key, AVCodecContext** context) {
		Parked oldest;
		{
			auto&           t = Get();
			std::lock_guard lock(t.mutex);
			if (t.parked.size() >= MAX_PARKED) {
				oldest = t.parked.front();
				t.parked.pop_front();
			}
			t.parked.push_back({past, pool_key, *context});
		}
		*context = nullptr;
		AjmCodecPool::Put(oldest.pool_key, &oldest.context);
	}
	static AVCodecContext* Unpark(const AjmPast& past) {
		auto&           t = Get();
		std::lock_guard lock(t.mutex);
		for (auto it = t.parked.end(); it != t.parked.begin();) {
			--it;
			if (it->past == past) {
				auto* context = it->context;
				t.parked.erase(it);
				t.resumed++;
				return context;
			}
		}
		return nullptr;
	}
	static void Replayed(uint64_t packets, uint64_t ns) {
		auto&           t = Get();
		std::lock_guard lock(t.mutex);
		t.replays++;
		t.replayed += packets;
		t.replay_ns += ns;
		t.replay_max_ns = std::max(t.replay_max_ns, ns);
	}
	static void Differs() {
		auto&           t = Get();
		std::lock_guard lock(t.mutex);
		t.differ++;
	}
	static uint64_t DifferCount() {
		auto&           t = Get();
		std::lock_guard lock(t.mutex);
		return t.differ;
	}
	static uint64_t HitCount() {
		auto&           t = Get();
		std::lock_guard lock(t.mutex);
		return t.hits_total + t.hits;
	}

private:
	static constexpr size_t MAX_PARKED = 64;
	struct Hash {
		size_t operator()(const AjmPast& p) const { return p.a ^ (p.b * 3u); }
	};
	struct Entry {
		SoundPtr                     sound;
		std::list<AjmPast>::iterator place;
	};
	struct Parked {
		AjmPast         past;
		uint32_t        pool_key = 0;
		AVCodecContext* context  = nullptr;
	};
	struct Table {
		std::mutex                               mutex;
		std::unordered_map<AjmPast, Entry, Hash> sounds;
		std::list<AjmPast>                       order; // least recently used first
		std::list<Parked>                        parked;
		size_t                                   bytes = 0;
		uint64_t hits = 0, misses = 0, resumed = 0, replays = 0, replayed = 0, replay_ns = 0, replay_max_ns = 0, differ = 0, hits_total = 0;
		uint64_t report_ns = 0;
	};
	static size_t Limit() {
		static const size_t limit = [] {
			const char* v = std::getenv("KYTY_SOUND_MEMORY_MB");
			return static_cast<size_t>(v != nullptr ? std::clamp(std::atoi(v), 1, 2048) : 96) << 20u;
		}();
		return limit;
	}
	static Table& Get() {
		static auto* table = new Table; // (never destroyed: the workers may outlive the statics)
		return *table;
	}
	static void Report(Table& t) { // (under the lock)
		const auto now = Common::Sound::NowNs();
		if (t.report_ns == 0) {
			t.report_ns = now;
		}
		if (now - t.report_ns < 10000000000ull) {
			return;
		}
		std::fprintf(stderr, "[ajm] memory: %llu found, %llu decoded, resumed %llu, replayed %llu (%llu packets, %.1f ms, max %.2f ms), differ %llu; %zu sounds %.1f MiB\n",
		             (unsigned long long)t.hits, (unsigned long long)t.misses, (unsigned long long)t.resumed, (unsigned long long)t.replays,
		             (unsigned long long)t.replayed, t.replay_ns / 1e6, t.replay_max_ns / 1e6, (unsigned long long)t.differ, t.sounds.size(), t.bytes / 1048576.0);
		t.hits_total += t.hits;
		t.hits = t.misses = t.resumed = t.replays = t.replayed = t.replay_ns = t.replay_max_ns = 0;
		t.report_ns = now;
	}
};

} // namespace Libs::Audio::Ajm

#include "libs/acm.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <vector>

// The convolution reverb against a direct sum: a title's objects as libSceAcm takes them, blocks fed one at a time,
// each job run when its batch starts.

namespace {

namespace Acm = Libs::Audio::Acm;

void Check(bool value, const char* text) {
	if (!value) {
		std::fprintf(stderr, "AcmConvReverbTests: failed: %s\n", text);
		std::abort();
	}
}

struct ReverbBuffer {
	void*       samples;
	const void* block_metadata;
};
struct ReverbInput {
	uint32_t                   block_size;
	uint32_t                   block_count;
	uint32_t                   channel_count;
	uint32_t                   sample_format;
	uint32_t                   current_block;
	uint32_t                   available_blocks;
	const ReverbBuffer* const* history;
	const void* const*         input_channels;
};
struct ReverbFilter {
	uint32_t                   block_size;
	uint32_t                   block_count;
	uint32_t                   channel_count;
	uint32_t                   sample_format;
	const void*                block_metadata;
	const ReverbBuffer* const* channels;
};
struct ReverbOutput {
	uint32_t     block_size;
	uint32_t     channel_count;
	void* const* transform;
	void* const* samples;
};

float* Blocks(size_t samples) {
	auto* p = static_cast<float*>(std::aligned_alloc(128, samples * sizeof(float)));
	Check(p != nullptr, "allocation");
	std::memset(p, 0, samples * sizeof(float));
	return p;
}

// `filter_blocks` blocks of impulse response over a ring of `ring_blocks`, `steps` blocks of input; a job is recorded
// and its batch started for each. The output must be the convolution, block for block, times the gain. `reuse`: the
// title clears its descriptors' pointers once a job is recorded, before the batch starts, and sets them again after it.
void Convolves(uint32_t block, uint32_t ring_blocks, uint32_t filter_blocks, uint32_t steps, float gain, bool reuse = false, bool churn = false) {
	std::mt19937                          rng(block * 31u + filter_blocks);
	std::uniform_real_distribution<float> dist(-1.0f, 1.0f);
	std::vector<float>                    h(static_cast<size_t>(filter_blocks) * block), x(static_cast<size_t>(steps) * block);
	for (auto& v: h) v = dist(rng) * 0.1f;
	for (auto& v: x) v = dist(rng);
	for (uint32_t i = 3 * block; i < 5 * block && i < x.size(); i++) x[i] = 0.0f; // (a silent stretch)

	float* ring      = Blocks(static_cast<size_t>(ring_blocks) * block);
	float* taps      = Blocks(static_cast<size_t>(filter_blocks) * block);
	float* fresh     = Blocks(block);
	float* transform = Blocks(2 * static_cast<size_t>(block));
	float* played    = transform + block; // (as a title lays the two out: one buffer, the played block in its upper half)
	float* time_taps = Blocks(static_cast<size_t>(filter_blocks) * block);
	std::memcpy(time_taps, h.data(), h.size() * sizeof(float));

	// The impulse response goes through sceAcm_FFT block by block, as a title prepares it.
	// Independent output precedes the filter's first block in this FFT batch.
	float* unrelated = Blocks(block);
	std::vector<const void*> fft_in(filter_blocks + 1);
	std::vector<void*>       fft_out(filter_blocks + 1);
	fft_in[0] = time_taps;
	fft_out[0] = unrelated;
	for (uint32_t k = 0; k < filter_blocks; k++) {
		fft_in[k + 1]  = time_taps + static_cast<size_t>(k) * block;
		fft_out[k + 1] = taps + static_cast<size_t>(k) * block;
	}
	Check(Acm::AcmFft(nullptr, static_cast<int>(2 * block), static_cast<int>(filter_blocks + 1), 0, fft_in.data(), 1, fft_out.data(), 1) == 0,
	      "AcmFft");

    // The title can prepare many independent filters while an earlier one remains live.
    // These identities are not a disposable cache.
    std::vector<float> later;
    if (churn) {
        constexpr size_t slots = 1100;
        later.resize(slots * block);
        std::vector<const void*> inputs(slots, time_taps);
        std::vector<void*> outputs(slots);
        for (size_t i = 0; i < slots; ++i) outputs[i] = later.data() + i * block;
        Check(Acm::AcmFft(nullptr, static_cast<int>(2 * block), static_cast<int>(slots), 0,
                          inputs.data(), 1, outputs.data(), 1) == 0, "FFT identity churn");
    }

	ReverbBuffer        history {ring, nullptr};
	const ReverbBuffer* history_p = &history;
	const void*         fresh_p   = fresh;
	ReverbInput         input {block, ring_blocks, 1, 1, 0, 0, &history_p, &fresh_p};
	ReverbBuffer        tap_buffer {taps, nullptr};
	const ReverbBuffer* tap_p = &tap_buffer;
	ReverbFilter        filter {block, filter_blocks, 1, 1, nullptr, &tap_p};
	void*               transform_p = transform;
	void*               played_p    = played;
	ReverbOutput        output {block, 1, &transform_p, &played_p};
	const void*         filters[1] = {&filter};
	void*               outputs[1] = {&output};

	double worst = 0.0, peak = 0.0;
	for (uint32_t n = 0; n < steps; n++) {
		std::memcpy(fresh, x.data() + static_cast<size_t>(n) * block, block * sizeof(float));
		Check(Acm::AcmConvReverbSharedInput(nullptr, 1, &input, 1, filters, &gain, outputs) == 0, "AcmConvReverbSharedInput");
		if (reuse) {
			history.samples    = nullptr;
			tap_buffer.samples = nullptr;
			played_p           = nullptr;
			fresh_p            = nullptr;
		}
		// Nothing is computed before the batch starts: a title may still prepare its buffers.
		Acm::AcmBatchId batch = 0;
		Check(Acm::AcmBatchStartBuffers(1, 0, nullptr, nullptr, &batch) == 0, "AcmBatchStartBuffers");
		Check(Acm::AcmBatchWait(1, batch, 0) == 0, "AcmBatchWait");
		if (reuse) {
			history.samples    = ring;
			tap_buffer.samples = taps;
			played_p           = played;
			fresh_p            = fresh;
		}
		for (uint32_t i = 0; i < block; i++) {
			const size_t t      = static_cast<size_t>(n) * block + i;
			double       expect = 0.0;
			for (size_t m = 0; m < h.size() && m <= t; m++) expect += static_cast<double>(h[m]) * x[t - m];
			expect *= gain;
			worst = std::max(worst, std::fabs(expect - played[i]));
			peak  = std::max(peak, std::fabs(expect));
		}
	}
	std::printf("block %u, ring %u, filter %u blocks, %u steps: peak %.3f, worst error %.3g\n", block, ring_blocks, filter_blocks, steps, peak,
	            worst);
	Check(peak > 0.1, "the reference is not silent");
	Check(worst < 1e-4 * peak, "the output is the convolution");
	// The ring walks one block down a call, wrapping to the last, and holds at most its own length.
	Check(input.available_blocks == std::min(steps, ring_blocks), "available blocks");
	Check(input.current_block == (ring_blocks - (steps % ring_blocks)) % ring_blocks, "current block");

	std::free(ring);
	std::free(taps);
	std::free(fresh);
	std::free(transform);
	std::free(time_taps);
	std::free(unrelated);
}

uint16_t Half(double v) {
	if (v == 0.0) {
		return 0;
	}
	int          e    = 0;
	const double m    = std::frexp(std::fabs(v), &e); // [0.5, 1)
	int          exp  = e - 1 + 15;
	auto         mant = static_cast<uint32_t>(std::lround((m * 2.0 - 1.0) * 1024.0));
	if (mant == 1024) {
		mant = 0;
		exp++;
	}
	if (exp <= 0) {
		return 0;
	}
	Check(exp < 31, "half range");
	return static_cast<uint16_t>((v < 0.0 ? 0x8000u : 0u) | (static_cast<uint32_t>(exp) << 10u) | mant);
}
double FromHalf(uint16_t h) {
	const double v = std::ldexp(static_cast<double>((h & 1023u) | 1024u), static_cast<int>((h >> 10u) & 31u) - 25);
	return (h & 0x7fffu) == 0 ? 0.0 : (h & 0x8000u) != 0 ? -v : v;
}

// A filter the title made itself: packed blocks of half-float spectra, the last ones short (their length in the
// buffer's metadata), never through sceAcm_FFT. The output must be the convolution with the samples those spectra hold.
void ConvolvesTitleSpectra(uint32_t block, uint32_t ring_blocks, uint32_t filter_blocks, uint32_t steps, float gain, bool fft_first = false) {
	std::mt19937                          rng(block * 17u + filter_blocks);
	std::uniform_real_distribution<float> dist(-1.0f, 1.0f);
	std::vector<double>                   h(static_cast<size_t>(filter_blocks) * block);
	std::vector<float>                    x(static_cast<size_t>(steps) * block);
	for (auto& v: h) v = dist(rng) * 0.1;
	for (auto& v: x) v = dist(rng);
	const uint32_t n  = 2 * block;
	const double   pi = 3.14159265358979323846;

	std::vector<uint16_t> meta(static_cast<size_t>(filter_blocks) * 2);
	std::vector<uint16_t> packed;
	std::vector<double>   held(h.size(), 0.0); // (the samples the packed spectra hold)
	for (uint32_t k = 0; k < filter_blocks; k++) {
		const uint32_t bins = k + 2 >= filter_blocks ? block / (k + 1 == filter_blocks ? 4 : 2) : block;
		meta[2 * k] = meta[2 * k + 1] = static_cast<uint16_t>(bins * 4);
		std::vector<double> re(block, 0.0), im(block, 0.0);
		for (uint32_t bin = 0; bin < bins; bin++) {
			double sr = 0.0, si = 0.0;
			for (uint32_t i = 0; i < block; i++) {
				const double a = -2.0 * pi * bin * i / n;
				sr += h[static_cast<size_t>(k) * block + i] * std::cos(a);
				si += h[static_cast<size_t>(k) * block + i] * std::sin(a);
			}
			const uint16_t hr = Half(sr), hi = bin == 0 ? 0 : Half(si);
			packed.push_back(hr);
			packed.push_back(hi);
			re[bin] = FromHalf(hr);
			im[bin] = FromHalf(hi);
		}
		for (uint32_t i = 0; i < block; i++) {
			double v = re[0];
			for (uint32_t bin = 1; bin < block; bin++) {
				const double a = 2.0 * pi * bin * i / n;
				v += 2.0 * (re[bin] * std::cos(a) - im[bin] * std::sin(a));
			}
			held[static_cast<size_t>(k) * block + i] = v / n;
		}
	}
	// (noise behind the packed blocks, where blocks of a fixed size would be read)
	const size_t used = packed.size();
	packed.resize(static_cast<size_t>(filter_blocks) * block * 2 + 64, 0x7c00);
	for (size_t i = used; i < packed.size(); i++) packed[i] = static_cast<uint16_t>(0x5000u + (i * 7919u) % 0x2000u);

	if (fft_first) {
		// The memory held sceAcm_FFT output before (a buffer the title used for another filter, freed and given out again):
		// the title's own spectra written over it later are still the title's spectra, not samples.
		const std::vector<uint16_t> spectra = packed;
		std::vector<float>          earlier(static_cast<size_t>(filter_blocks) * block, 0.25f);
		std::vector<const void*>    fft_in(filter_blocks);
		std::vector<void*>          fft_out(filter_blocks);
		for (uint32_t k = 0; k < filter_blocks; k++) {
			fft_in[k]  = earlier.data() + static_cast<size_t>(k) * block;
			fft_out[k] = packed.data() + static_cast<size_t>(k) * block * 2;
		}
		Check(Acm::AcmFft(nullptr, static_cast<int>(2 * block), static_cast<int>(filter_blocks), 0, fft_in.data(), 1, fft_out.data(), 1) == 0,
		      "AcmFft before the title's spectra");
		packed = spectra; // (same storage: the vector keeps its buffer)
	}

	float* ring      = Blocks(static_cast<size_t>(ring_blocks) * block);
	float* fresh     = Blocks(block);
	float* transform = Blocks(2 * static_cast<size_t>(block));
	float* played    = transform + block;

	ReverbBuffer        history {ring, nullptr};
	const ReverbBuffer* history_p = &history;
	const void*         fresh_p   = fresh;
	ReverbInput         input {block, ring_blocks, 1, 1, 0, 0, &history_p, &fresh_p};
	ReverbBuffer        tap_buffer {packed.data(), meta.data()};
	const ReverbBuffer* tap_p = &tap_buffer;
	ReverbFilter        filter {block, filter_blocks, 1, 1, nullptr, &tap_p};
	void*               transform_p = transform;
	void*               played_p    = played;
	ReverbOutput        output {block, 1, &transform_p, &played_p};
	const void*         filters[1] = {&filter};
	void*               outputs[1] = {&output};

	double worst = 0.0, peak = 0.0;
	for (uint32_t s = 0; s < steps; s++) {
		std::memcpy(fresh, x.data() + static_cast<size_t>(s) * block, block * sizeof(float));
		Check(Acm::AcmConvReverbSharedInput(nullptr, 1, &input, 1, filters, &gain, outputs) == 0, "AcmConvReverbSharedInput");
		Acm::AcmBatchId batch = 0;
		Check(Acm::AcmBatchStartBuffers(1, 0, nullptr, nullptr, &batch) == 0, "AcmBatchStartBuffers");
		Check(Acm::AcmBatchWait(1, batch, 0) == 0, "AcmBatchWait");
		for (uint32_t i = 0; i < block; i++) {
			const size_t t      = static_cast<size_t>(s) * block + i;
			double       expect = 0.0;
			for (size_t m = 0; m < held.size() && m <= t; m++) expect += held[m] * x[t - m];
			expect *= gain;
			worst = std::max(worst, std::fabs(expect - played[i]));
			peak  = std::max(peak, std::fabs(expect));
		}
	}
	std::printf("title spectra: block %u, ring %u, filter %u blocks, %u steps: peak %.3f, worst error %.3g\n", block, ring_blocks,
	            filter_blocks, steps, peak, worst);
	Check(peak > 0.1 && peak < 100.0, "the reference is sound");
	Check(worst < 1e-3 * peak, "the output is the convolution with the spectra's samples");
	std::free(ring);
	std::free(fresh);
	std::free(transform);
}

} // namespace

int main() {
	Convolves(256, 8, 5, 40, 0.5f);   // (the ring longer than the filter)
	Convolves(256, 6, 6, 30, 1.0f);   // (as long)
	Convolves(128, 16, 3, 50, 0.25f); // (another block size)
	Convolves(512, 4, 4, 12, 1.0f);
	Convolves(256, 8, 5, 40, 0.5f, true); // (the descriptors cleared between the job and its batch)
	ConvolvesTitleSpectra(128, 12, 6, 30, 0.5f);
	ConvolvesTitleSpectra(256, 80, 70, 90, 1.0f); // (long enough for the two-level path)
	Convolves(256, 8, 5, 40, 0.5f, false, true); // live identity survives >1024 later outputs
	ConvolvesTitleSpectra(128, 12, 6, 30, 0.5f, true); // upstream reuse fixture
	std::printf("AcmConvReverbTests: ok\n");
	return 0;
}

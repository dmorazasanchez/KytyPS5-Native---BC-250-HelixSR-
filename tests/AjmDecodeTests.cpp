#include <sys/wait.h>
#include <unistd.h>
#include "libs/ajm.cpp"

#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <libatrac9.h>
#include <opus.h>
#include <utility>

#include "AjmAacFixtures.inc"
#include "AjmMp3Fixtures.inc"

using namespace Libs::Audio::Ajm;

namespace {

void Check(bool condition, const char* message) {
	if (!condition) {
		std::fprintf(stderr, "AjmDecodeTests: %s\n", message);
		std::abort();
	}
}

using Clock = std::chrono::steady_clock;

double Seconds(Clock::time_point start) {
	return std::chrono::duration<double>(Clock::now() - start).count();
}

constexpr uint32_t CODEC_MP3  = 0;
constexpr uint32_t CODEC_AT9  = 1;
constexpr uint32_t CODEC_OPUS = 24;

struct DecodeResult {
	AjmSidebandResult result;
	AjmSidebandStream stream;
	AjmSidebandMFrame frames;
};

struct Batch {
	std::vector<uint8_t> data = std::vector<uint8_t>(4096);
	AjmBatchInfo         info {};
	uint32_t             id = 0;

	Batch() { Reset(); }

	void Reset() { Check(AjmBatchInitialize(data.data(), data.size(), &info) == OK, "initialize batch"); }

	void Start() { Check(AjmBatchStart(1, &info, 60, nullptr, &id) == OK, "start batch"); }
	void Wait() const { Check(AjmBatchWait(1, id, 0xffffffffu, nullptr) == OK, "wait for batch"); }
	void Run() {
		Start();
		Wait();
	}
};

uint32_t CreateInstance(uint32_t codec, uint32_t channels, AjmSampleEncoding encoding) {
	uint32_t instance = 0;
	Check(AjmInstanceCreate(1, codec, channels | (uint64_t(encoding) << 7u), &instance) == OK,
	      "create instance");
	if (codec == CODEC_OPUS) {
		AjmDecOpusInitializeParameters params {channels, 48000, 0};
		AjmSidebandResult              result {};
		Batch                          batch;
		AjmBatchJobInitialize(&batch.info, instance, &params, sizeof(params), &result);
		batch.Run();
		Check(result.result == OK, "initialize Opus instance");
	}
	return instance;
}

// Opus packets as AJM takes them: a 16-bit little-endian size before each packet.
std::vector<uint8_t> EncodeOpus(uint32_t channels, int application, int bitrate, int frame_samples,
                                int packets, uint32_t seed) {
	int   error   = 0;
	auto* encoder = opus_encoder_create(48000, static_cast<int>(channels), application, &error);
	Check(encoder != nullptr && error == OPUS_OK, "create test encoder");
	opus_encoder_ctl(encoder, OPUS_SET_BITRATE(bitrate));
	std::vector<uint8_t> stream;
	std::vector<int16_t> pcm(static_cast<size_t>(frame_samples) * channels);
	std::vector<uint8_t> packet(4000);
	for (int p = 0; p < packets; ++p) {
		for (int i = 0; i < frame_samples; ++i) {
			const double t = (p * frame_samples + i) / 48000.0;
			for (uint32_t c = 0; c < channels; ++c) {
				seed = seed * 1664525u + 1013904223u;
				pcm[i * channels + c] =
				    static_cast<int16_t>(9000 * std::sin(t * 2 * M_PI * (180 + 70 * c + 40 * std::sin(t * 3))) +
				                         static_cast<int>((seed >> 16u) % 3000u) - 1500);
			}
		}
		const int size = opus_encode(encoder, pcm.data(), frame_samples, packet.data(),
		                             static_cast<opus_int32>(packet.size()));
		Check(size > 0, "encode test packet");
		stream.push_back(static_cast<uint8_t>(size));
		stream.push_back(static_cast<uint8_t>(size >> 8));
		stream.insert(stream.end(), packet.begin(), packet.begin() + size);
	}
	opus_encoder_destroy(encoder);
	return stream;
}

// The conversion as the decoders did it before they kept their converter: a sample converter set up
// for each frame.
AVFrame* ConvertPerFrame(const AVFrame* frame, AjmSampleEncoding encoding) {
	AVFrame* converted     = av_frame_alloc();
	converted->format      = AjmSampleEncodingToAvFormat(encoding);
	converted->sample_rate = frame->sample_rate;
	converted->nb_samples  = frame->nb_samples;
	Check(av_channel_layout_copy(&converted->ch_layout, &frame->ch_layout) >= 0 &&
	          av_frame_get_buffer(converted, 0) >= 0,
	      "reference frame");
	SwrContext* swr = nullptr;
	Check(swr_alloc_set_opts2(&swr, &converted->ch_layout,
	                          static_cast<AVSampleFormat>(converted->format), converted->sample_rate,
	                          &frame->ch_layout, static_cast<AVSampleFormat>(frame->format),
	                          frame->sample_rate, 0, nullptr) >= 0 &&
	          swr_init(swr) >= 0 && swr_convert_frame(swr, converted, frame) >= 0,
	      "reference conversion");
	swr_free(&swr);
	return converted;
}

void AppendFrame(std::vector<uint8_t>& pcm, const AVFrame* frame, AjmSampleEncoding encoding) {
	AVFrame*   converted = ConvertPerFrame(frame, encoding);
	const auto bytes     = static_cast<size_t>(converted->nb_samples) *
	                   converted->ch_layout.nb_channels * AjmBytesPerSample(encoding);
	pcm.insert(pcm.end(), converted->data[0], converted->data[0] + bytes);
	av_frame_free(&converted);
}

struct ReferenceOpus {
	AVCodecContext* context = nullptr;

	explicit ReferenceOpus(uint32_t channels) {
		const auto* codec = avcodec_find_decoder(AV_CODEC_ID_OPUS);
		context           = avcodec_alloc_context3(codec);
		av_channel_layout_default(&context->ch_layout, static_cast<int>(channels));
		context->sample_rate = 48000;
		Check(avcodec_open2(context, codec, nullptr) >= 0, "open reference Opus decoder");
	}
	~ReferenceOpus() { avcodec_free_context(&context); }

	void Decode(const std::vector<uint8_t>& stream, size_t begin, size_t end, AjmSampleEncoding encoding,
	            std::vector<uint8_t>& pcm) {
		while (begin < end) {
			const size_t size = stream[begin] | (size_t {stream[begin + 1]} << 8u);
			AVPacket*    packet = av_packet_alloc();
			AVFrame*     frame  = av_frame_alloc();
			Check(av_new_packet(packet, static_cast<int>(size)) >= 0, "reference packet");
			std::memcpy(packet->data, stream.data() + begin + 2, size);
			Check(avcodec_send_packet(context, packet) >= 0 && avcodec_receive_frame(context, frame) >= 0,
			      "reference Opus decode");
			av_channel_layout_default(&frame->ch_layout, frame->ch_layout.nb_channels);
			AppendFrame(pcm, frame, encoding);
			av_packet_free(&packet);
			av_frame_free(&frame);
			begin += size + 2;
		}
	}
};

// The offset just past the first `packets` packets from `begin`.
size_t SkipPackets(const std::vector<uint8_t>& stream, size_t begin, int packets) {
	for (int i = 0; i < packets && begin < stream.size(); ++i) {
		begin += 2 + (stream[begin] | (size_t {stream[begin + 1]} << 8u));
	}
	return begin;
}

// Decodes [begin, end) with jobs of `per_job` packets, appending the PCM.
void AjmDecodeOpus(uint32_t instance, const std::vector<uint8_t>& stream, size_t begin, size_t end,
                   int per_job, std::vector<uint8_t>& pcm) {
	std::vector<uint8_t> output(2880 * 8 * 4 * static_cast<size_t>(per_job));
	Batch                batch;
	while (begin < end) {
		const size_t job_end = std::min(end, SkipPackets(stream, begin, per_job));
		DecodeResult result {};
		batch.Reset();
		AjmBatchJobDecode(&batch.info, instance, stream.data() + begin, job_end - begin, output.data(),
		                  output.size(), &result);
		batch.Run();
		Check((result.result.result & ~AJM_RESULT_PARTIAL_INPUT) == 0 &&
		          result.stream.size_consumed == static_cast<int>(job_end - begin),
		      "AJM Opus decode");
		pcm.insert(pcm.end(), output.begin(), output.begin() + result.stream.size_produced);
		begin = job_end;
	}
}

void OpusMatchesPerFrameConversion(uint32_t channels, AjmSampleEncoding encoding, int application,
                                   int bitrate, int frame_samples) {
	const auto stream = EncodeOpus(channels, application, bitrate, frame_samples, 150, 7 + channels);
	const auto middle = SkipPackets(stream, 0, 70);

	std::vector<uint8_t> expected;
	ReferenceOpus        reference(channels);
	reference.Decode(stream, 0, middle, encoding, expected);
	avcodec_flush_buffers(reference.context);
	reference.Decode(stream, middle, stream.size(), encoding, expected);

	const auto           instance = CreateInstance(CODEC_OPUS, channels, encoding);
	std::vector<uint8_t> actual;
	AjmDecodeOpus(instance, stream, 0, middle, 3, actual);
	AjmSidebandResult cleared {};
	Batch             clear;
	AjmBatchJobClearContext(&clear.info, instance, &cleared);
	clear.Run();
	Check(cleared.result == OK, "clear context");
	AjmDecodeOpus(instance, stream, middle, stream.size(), 5, actual);
	AjmInstanceDestroy(1, instance);

	Check(!expected.empty() && actual == expected,
	      "Opus PCM matches per-frame conversion byte for byte, across a context reset");
}

std::vector<uint8_t> ReferenceMp3(const uint8_t* data, size_t size, AjmSampleEncoding encoding) {
	const auto* codec   = avcodec_find_decoder(AV_CODEC_ID_MP3);
	auto*       context = avcodec_alloc_context3(codec);
	auto*       parser  = av_parser_init(codec->id);
	Check(avcodec_open2(context, codec, nullptr) >= 0, "open reference MP3 decoder");
	std::vector<uint8_t> pcm;
	size_t               offset = 0;
	while (offset < size) {
		uint8_t*  packet_data = nullptr;
		int       packet_size = 0;
		const int consumed = av_parser_parse2(parser, context, &packet_data, &packet_size, data + offset,
		                                      static_cast<int>(size - offset), AV_NOPTS_VALUE,
		                                      AV_NOPTS_VALUE, 0);
		Check(consumed >= 0, "reference MP3 parse");
		offset += static_cast<size_t>(consumed);
		if (packet_size > 0) {
			AVPacket* packet = av_packet_alloc();
			Check(av_new_packet(packet, packet_size) >= 0, "reference packet");
			std::memcpy(packet->data, packet_data, static_cast<size_t>(packet_size));
			Check(avcodec_send_packet(context, packet) >= 0, "reference MP3 decode");
			av_packet_free(&packet);
			for (;;) {
				AVFrame* frame = av_frame_alloc();
				if (avcodec_receive_frame(context, frame) < 0) {
					av_frame_free(&frame);
					break;
				}
				AppendFrame(pcm, frame, encoding);
				av_frame_free(&frame);
			}
		}
		if (consumed == 0) {
			break;
		}
	}
	av_parser_close(parser);
	avcodec_free_context(&context);
	return pcm;
}

void Mp3MatchesPerFrameConversion(const uint8_t* data, size_t size, uint32_t channels,
                                  AjmSampleEncoding encoding) {
	const auto expected = ReferenceMp3(data, size, encoding);
	Check(expected.size() > 4096, "reference MP3 PCM");

	const auto           instance = CreateInstance(CODEC_MP3, channels, encoding);
	std::vector<uint8_t> actual(expected.size() + 4096, 0x5a);
	DecodeResult         result {};
	Batch                batch;
	AjmBatchJobDecode(&batch.info, instance, data, size, actual.data(), actual.size(), &result);
	batch.Run();
	Check(result.stream.size_produced == static_cast<int>(expected.size()) &&
	          std::equal(expected.begin(), expected.end(), actual.begin()),
	      "MP3 PCM matches per-frame conversion byte for byte");

	// Split buffers on a fresh decoder give the same PCM.
	AjmSidebandResult cleared {};
	Batch             clear;
	AjmBatchJobClearContext(&clear.info, instance, &cleared);
	clear.Run();
	std::vector<uint8_t> split(expected.size());
	const size_t         third = size / 3;
	AjmBuffer            inputs[] {{const_cast<uint8_t*>(data), third},
	                               {const_cast<uint8_t*>(data) + third, third},
	                               {const_cast<uint8_t*>(data) + 2 * third, size - 2 * third}};
	AjmBuffer            outputs[] {{split.data(), 1000}, {split.data() + 1000, split.size() - 1000}};
	DecodeResult         split_result {};
	Batch                split_batch;
	AjmBatchJobDecodeSplit(&split_batch.info, instance, inputs, 3, outputs, 2, &split_result);
	split_batch.Run();
	Check(split_result.stream.size_produced == static_cast<int>(expected.size()) && split == expected,
	      "split MP3 decode after a reset matches");
	AjmInstanceDestroy(1, instance);
}

// An instance made after others are gone takes over an opened decoder: it starts as a new one does, whatever the last
// stream was and however it ended.
void ReusedDecodersStartAnew() {
	const auto voice = EncodeOpus(1, OPUS_APPLICATION_VOIP, 16000, 960, 60, 21);
	const auto music = EncodeOpus(1, OPUS_APPLICATION_AUDIO, 96000, 960, 60, 22);
	for (const auto* stream: {&voice, &music, &music, &voice, &voice}) {
		std::vector<uint8_t> expected;
		ReferenceOpus        reference(1);
		reference.Decode(*stream, 0, stream->size(), AjmSampleEncoding::Float, expected);
		const auto           instance = CreateInstance(CODEC_OPUS, 1, AjmSampleEncoding::Float);
		std::vector<uint8_t> actual;
		AjmDecodeOpus(instance, *stream, 0, stream->size(), 4, actual);
		Check(actual == expected, "a reused Opus decoder decodes as a new one");
		// It goes after a broken packet.
		std::vector<uint8_t> broken(stream->begin(), stream->begin() + static_cast<std::ptrdiff_t>(SkipPackets(*stream, 0, 1)));
		for (size_t i = 3; i < broken.size(); i++) {
			broken[i] = static_cast<uint8_t>(i * 37);
		}
		std::vector<uint8_t> pcm(2880 * 8);
		DecodeResult         result {};
		Batch                batch;
		AjmBatchJobDecode(&batch.info, instance, broken.data(), broken.size(), pcm.data(), pcm.size(), &result);
		batch.Run();
		AjmInstanceDestroy(1, instance);
	}
	const struct {
		const uint8_t* data;
		size_t         size;
		uint32_t       channels;
	} mp3[] {{kAjmMp3Stereo48k, sizeof(kAjmMp3Stereo48k), 2}, {kAjmMp3Mono24k, sizeof(kAjmMp3Mono24k), 1}};
	for (const int which: {0, 1, 1, 0}) {
		const auto& stream = mp3[which];
		// An instance that goes halfway through a frame.
		const auto           cut = CreateInstance(CODEC_MP3, stream.channels, AjmSampleEncoding::S16);
		std::vector<uint8_t> pcm(stream.size * 64);
		DecodeResult         result {};
		Batch                batch;
		AjmBatchJobDecode(&batch.info, cut, stream.data, stream.size / 2 + 13, pcm.data(), pcm.size(), &result);
		batch.Run();
		AjmInstanceDestroy(1, cut);
		Mp3MatchesPerFrameConversion(stream.data, stream.size, stream.channels, AjmSampleEncoding::S16);
	}
}

void JobsRunWhenTheBatchStarts() {
	const auto   stream   = EncodeOpus(2, OPUS_APPLICATION_AUDIO, 64000, 960, 2, 3);
	const auto   instance = CreateInstance(CODEC_OPUS, 2, AjmSampleEncoding::S16);
	DecodeResult result;
	std::memset(&result, 0xa5, sizeof(result));
	std::vector<uint8_t> pcm(8192, 0x11);
	Batch                batch;
	AjmBatchJobDecode(&batch.info, instance, stream.data(), stream.size(), pcm.data(), pcm.size(), &result);
	Check(result.result.result == static_cast<int32_t>(0xa5a5a5a5u) && pcm[0] == 0x11,
	      "a built job writes nothing before its batch starts");
	batch.Run();
	Check((result.result.result & ~AJM_RESULT_PARTIAL_INPUT) == 0 &&
	          result.stream.size_produced == 2 * 960 * 4 &&
	          result.frames.num_frames == 2,
	      "the started batch decodes");
	AjmInstanceDestroy(1, instance);
}

struct Voice {
	uint32_t             codec;
	uint32_t             channels;
	AjmSampleEncoding    encoding;
	std::vector<uint8_t> stream;
	uint32_t             instance = 0;
	size_t               offset   = 0;
	std::vector<uint8_t> pcm;
};

std::vector<Voice> MakeVoices(int packets, bool mp3) {
	std::vector<Voice> voices;
	for (uint32_t i = 0; i < 6; ++i) {
		const uint32_t channels = 1 + i % 2;
		const auto     encoding = static_cast<AjmSampleEncoding>(i % 3);
		voices.push_back({CODEC_OPUS, channels, encoding,
		                  EncodeOpus(channels, i % 2 == 0 ? OPUS_APPLICATION_VOIP : OPUS_APPLICATION_AUDIO,
		                             24000 + 8000 * i, i == 4 ? 2880 : 960, packets, 100 + i)});
	}
	if (!mp3) {
		return voices;
	}
	voices.push_back({CODEC_MP3, 2, AjmSampleEncoding::S16,
	                  std::vector<uint8_t>(std::begin(kAjmMp3Stereo48k), std::end(kAjmMp3Stereo48k))});
	voices.push_back({CODEC_MP3, 1, AjmSampleEncoding::Float,
	                  std::vector<uint8_t>(std::begin(kAjmMp3Mono24k), std::end(kAjmMp3Mono24k))});
	return voices;
}

// Every batch has one decode job per voice; `in_flight` batches are started before the oldest is
// waited for, so an instance has jobs in several started batches at once.
std::vector<std::vector<uint8_t>> DecodeVoices(int workers, int in_flight, double* seconds,
                                               int packets = 60, bool mp3 = true) {
	AjmSetWorkerCount(workers);
	auto voices = MakeVoices(packets, mp3);
	for (auto& voice: voices) {
		voice.instance = CreateInstance(voice.codec, voice.channels, voice.encoding);
	}
	struct Job {
		size_t               voice;
		DecodeResult         result {};
		std::vector<uint8_t> output = std::vector<uint8_t>(6 * 2880 * 2 * 4);
	};
	struct Started {
		std::unique_ptr<Batch> batch;
		std::vector<Job>       jobs;
	};
	std::deque<Started> started;
	double              busy = 0; // in sceAjmBatchStart and sceAjmBatchWait
	const auto          finish = [&] {
        auto& oldest = started.front();
        const auto wait = Clock::now();
        oldest.batch->Wait();
        busy += Seconds(wait);
        for (auto& job: oldest.jobs) {
            Check((job.result.result.result & ~AJM_RESULT_PARTIAL_INPUT) == 0, "voice decode");
            auto& pcm = voices[job.voice].pcm;
            pcm.insert(pcm.end(), job.output.begin(), job.output.begin() + job.result.stream.size_produced);
        }
        started.pop_front();
	};
	for (bool more = true; more;) {
		more = false;
		Started next {std::make_unique<Batch>(), {}};
		next.jobs.reserve(voices.size());
		for (size_t v = 0; v < voices.size(); ++v) {
			auto& voice = voices[v];
			if (voice.offset >= voice.stream.size()) {
				continue;
			}
			// Opus: two packets a job; MP3: 600 bytes a job, whatever the frame boundaries.
			const size_t end = voice.codec == CODEC_OPUS ? SkipPackets(voice.stream, voice.offset, 2)
			                                             : std::min(voice.stream.size(), voice.offset + 600);
			auto& job = next.jobs.emplace_back();
			job.voice = v;
			AjmBatchJobDecode(&next.batch->info, voice.instance, voice.stream.data() + voice.offset,
			                  end - voice.offset, job.output.data(), job.output.size(), &job.result);
			voice.offset = end;
			more         = true;
		}
		if (!more) {
			break; // (a batch without a job is refused)
		}
		const auto start = Clock::now();
		next.batch->Start();
		busy += Seconds(start);
		started.push_back(std::move(next));
		if (static_cast<int>(started.size()) >= in_flight) {
			finish();
		}
	}
	while (!started.empty()) {
		finish();
	}
	if (seconds != nullptr) {
		*seconds = busy;
	}
	std::vector<std::vector<uint8_t>> pcm;
	for (auto& voice: voices) {
		AjmInstanceDestroy(1, voice.instance);
		pcm.push_back(std::move(voice.pcm));
	}
	return pcm;
}

void ParallelBatchesMatchSequential() {
	const auto expected = DecodeVoices(0, 1, nullptr);
	for (const auto& pcm: expected) {
		Check(pcm.size() > 1000, "every voice decodes");
	}
	for (int workers: {1, 4}) {
		for (int in_flight: {1, 3}) {
			Check(DecodeVoices(workers, in_flight, nullptr) == expected,
			      "parallel batches give the PCM of sequential decoding");
		}
	}
	AjmSetWorkerCount(0);
}

void InstanceIds() {
	const auto first = CreateInstance(CODEC_OPUS, 2, AjmSampleEncoding::S16);
	Check((first >> 14u) == CODEC_OPUS && (first & 0x3fffu) != 0, "instance id holds codec and index");
	uint32_t reused = 0;
	for (int i = 0; i < 20000; ++i) {
		uint32_t id = 0;
		Check(AjmInstanceCreate(1, CODEC_OPUS, 2, &id) == OK, "create instance");
		Check(id != first && (id & 0x3fffu) != 0, "a live instance's id is never handed out");
		Check(reused == 0 || id == reused, "a destroyed instance's index is reused");
		reused = id;
		AjmInstanceDestroy(1, id);
	}

	// The live instance still decodes after the index space has been cycled.
	const auto           stream = EncodeOpus(2, OPUS_APPLICATION_AUDIO, 64000, 960, 3, 5);
	std::vector<uint8_t> pcm;
	AjmDecodeOpus(first, stream, 0, stream.size(), 3, pcm);
	Check(pcm.size() == 3 * 960 * 4, "live instance decodes");

	std::vector<uint32_t> all;
	for (;;) {
		uint32_t   id     = 0;
		const auto result = AjmInstanceCreate(1, CODEC_OPUS, 2, &id);
		if (result != OK) {
			Check(result == AJM_ERROR_OUT_OF_RESOURCES && all.size() == 0x3fffu - 1,
			      "the index space holds 16383 instances");
			break;
		}
		all.push_back(id);
	}
	for (const auto id: all) {
		AjmInstanceDestroy(1, id);
	}
	AjmInstanceDestroy(1, first);
}

// Decode cost per Opus packet: per-frame conversion as before against the AJM path.
void BenchOpus(const char* name, int application, int bitrate) {
	const auto stream = EncodeOpus(2, application, bitrate, 960, 3000, 11);
	const auto encoding = AjmSampleEncoding::S16;
	double     reference_time = 1e9, ajm_time = 1e9;
	for (int round = 0; round < 3; ++round) {
		std::vector<uint8_t> pcm;
		auto                 start = Clock::now();
		ReferenceOpus        reference(2);
		reference.Decode(stream, 0, stream.size(), encoding, pcm);
		reference_time = std::min(reference_time, Seconds(start));

		std::vector<uint8_t> actual;
		const auto           instance = CreateInstance(CODEC_OPUS, 2, encoding);
		start                         = Clock::now();
		AjmDecodeOpus(instance, stream, 0, stream.size(), 4, actual);
		ajm_time = std::min(ajm_time, Seconds(start));
		AjmInstanceDestroy(1, instance);
		Check(actual == pcm, "bench PCM matches");
	}
	std::printf("AjmDecodeTests bench: %s stereo: per-frame conversion %.2f us/packet, AJM %.2f us/packet\n",
	            name, reference_time * 1e6 / 3000, ajm_time * 1e6 / 3000);
}

void BenchMp3() {
	const auto* data           = kAjmMp3Stereo48k;
	const auto  size           = sizeof(kAjmMp3Stereo48k);
	constexpr int rounds        = 300;
	auto        start          = Clock::now();
	size_t      bytes          = 0;
	for (int i = 0; i < rounds; ++i) {
		bytes += ReferenceMp3(data, size, AjmSampleEncoding::S16).size();
	}
	const double reference_time = Seconds(start);
	const auto   instance       = CreateInstance(CODEC_MP3, 2, AjmSampleEncoding::S16);
	std::vector<uint8_t> output(bytes / rounds + 4096);
	start = Clock::now();
	for (int i = 0; i < rounds; ++i) {
		AjmSidebandResult cleared {};
		DecodeResult      result {};
		Batch             batch;
		AjmBatchJobClearContext(&batch.info, instance, &cleared);
		AjmBatchJobDecode(&batch.info, instance, data, size, output.data(), output.size(), &result);
		batch.Run();
	}
	const double ajm_time = Seconds(start);
	AjmInstanceDestroy(1, instance);
	const double frames = static_cast<double>(bytes / rounds) / (1152 * 4) * rounds;
	std::printf("AjmDecodeTests bench: MP3 48 kHz stereo: per-frame conversion %.2f us/frame, AJM %.2f us/frame "
	            "(decoder setup included in both)\n",
	            reference_time * 1e6 / frames, ajm_time * 1e6 / frames);
}

void BenchParallel() {
	double parallel = 0;
	DecodeVoices(0, 1, &parallel, 300, false);
	const auto batches = 1500 / 2;
	// Workers once started keep running, so only the count of the largest run is measured.
	for (int workers: {0, 4}) {
		DecodeVoices(workers, 1, &parallel, 1500, false);
		std::printf("AjmDecodeTests bench: 6 Opus voices, a batch holds a 2-packet job per voice, started and "
		            "waited at once: workers %d, %.1f us/batch in start and wait\n",
		            workers, parallel * 1e6 / batches);
	}
	AjmSetWorkerCount(0);
}

// The same sounds again, cut short, resumed further than before, forked, and reset: byte for byte the reference, whether the
// PCM comes from the sound memory (KYTY_SOUND_MEMORY) or not.
void SoundMemoryMatches() {
	for (uint32_t channels: {1u, 2u}) {
		for (const int application: {OPUS_APPLICATION_VOIP, OPUS_APPLICATION_AUDIO}) {
			const auto encoding = AjmSampleEncoding::Float;
			const auto a        = EncodeOpus(channels, application, 48000, 960, 120, 100 + channels);
			auto       fork     = EncodeOpus(channels, application, 48000, 960, 120, 200 + channels);
			const auto half = SkipPackets(a, 0, 40);
			std::vector<uint8_t> b(a.begin(), a.begin() + static_cast<std::ptrdiff_t>(half)); // a's start, then another sound
			b.insert(b.end(), fork.begin(), fork.end());
			const auto run = [&](uint32_t instance, const std::vector<uint8_t>& stream, int first, int last, std::vector<uint8_t>& pcm) {
				AjmDecodeOpus(instance, stream, SkipPackets(stream, 0, first), SkipPackets(stream, 0, last), 1, pcm);
			};
			const auto expect = [&](const std::vector<uint8_t>& stream, int packets) {
				std::vector<uint8_t> pcm;
				ReferenceOpus        reference(channels);
				reference.Decode(stream, 0, SkipPackets(stream, 0, packets), encoding, pcm);
				return pcm;
			};
			const auto whole_a = expect(a, 120), whole_b = expect(b, 160);
			// played to 30; again to 70 (resumes the parked decoder); again to 120; two at once; the fork; a reset in the middle
			for (const int stop: {30, 70, 120, 55}) {
				const auto           instance = CreateInstance(CODEC_OPUS, channels, encoding);
				std::vector<uint8_t> pcm;
				run(instance, a, 0, stop, pcm);
				AjmInstanceDestroy(1, instance);
				Check(pcm == expect(a, stop), "sound memory: the same sound again");
			}
			const auto           one = CreateInstance(CODEC_OPUS, channels, encoding), two = CreateInstance(CODEC_OPUS, channels, encoding);
			std::vector<uint8_t> pcm_one, pcm_two;
			for (int i = 0; i < 120; i++) {
				run(one, a, i, i + 1, pcm_one);
				run(two, b, i, i + 1, pcm_two);
			}
			run(two, b, 120, 160, pcm_two);
			Check(pcm_one == whole_a && pcm_two == whole_b, "sound memory: two at once, one leaving the other's path");
			AjmSidebandResult cleared {};
			Batch             clear;
			AjmBatchJobClearContext(&clear.info, one, &cleared);
			clear.Run();
			std::vector<uint8_t> again;
			run(one, b, 0, 160, again);
			Check(again == whole_b, "sound memory: after a reset");
			AjmInstanceDestroy(1, one);
			AjmInstanceDestroy(1, two);
		}
	}
	std::printf("sound memory: mode %d, %llu found, %llu differ\n", AjmSoundMemory::Mode(),
	            static_cast<unsigned long long>(AjmSoundMemory::HitCount()), static_cast<unsigned long long>(AjmSoundMemory::DifferCount()));
	Check(AjmSoundMemory::DifferCount() == 0, "sound memory: nothing differs");
	Check(AjmSoundMemory::Mode() == 0 || AjmSoundMemory::HitCount() > 1000, "sound memory: used");
}

std::filesystem::path g_live; // the file with the live switches, a place of this test's own (main)

void SwitchSoundMemory(int mode) {
	{
		std::ofstream out(g_live);
		out << "KYTY_SOUND_MEMORY=" << mode << "\n";
	}
	const auto start = Clock::now();
	while (Common::Live::Generation() == 0 || AjmSoundMemory::Mode() != mode) {
		Check(Seconds(start) < 20, "the live switch arrives");
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}
}

// Switched off and on in the middle of sounds that come from the table, and of sounds that do not.
void SoundMemorySwitchedInTheMiddle() {
	constexpr uint32_t   channels = 2;
	constexpr auto       encoding = AjmSampleEncoding::S16;
	const auto           sound    = EncodeOpus(channels, OPUS_APPLICATION_AUDIO, 48000, 960, 120, 300);
	std::vector<uint8_t> whole;
	ReferenceOpus(channels).Decode(sound, 0, sound.size(), encoding, whole);
	const auto run = [&](uint32_t instance, int first, int last, std::vector<uint8_t>& pcm) {
		AjmDecodeOpus(instance, sound, SkipPackets(sound, 0, first), SkipPackets(sound, 0, last), 1, pcm);
	};
	const auto reset = [&](uint32_t instance) {
		AjmSidebandResult cleared {};
		Batch             clear;
		AjmBatchJobClearContext(&clear.info, instance, &cleared);
		clear.Run();
	};
	// The first 60 packets, then those from 90 on: another sound the table does not know from there on.
	std::vector<uint8_t> cut(sound.begin(), sound.begin() + static_cast<std::ptrdiff_t>(SkipPackets(sound, 0, 60)));
	cut.insert(cut.end(), sound.begin() + static_cast<std::ptrdiff_t>(SkipPackets(sound, 0, 90)), sound.end());
	std::vector<uint8_t> cut_whole;
	ReferenceOpus(channels).Decode(cut, 0, cut.size(), encoding, cut_whole);
	const auto run_cut = [&](uint32_t instance, int first, int last, std::vector<uint8_t>& pcm) {
		AjmDecodeOpus(instance, cut, SkipPackets(cut, 0, first), SkipPackets(cut, 0, last), 1, pcm);
	};
	auto found = [last = uint64_t {0}]() mutable { // since the last call
		const auto now = AjmSoundMemory::HitCount();
		return now - std::exchange(last, now);
	};

	SwitchSoundMemory(1);
	std::array<uint32_t, 4>             instances {};
	std::array<std::vector<uint8_t>, 4> pcm;
	for (auto& instance: instances) {
		instance = CreateInstance(CODEC_OPUS, channels, encoding);
	}
	run(instances[0], 0, 120, pcm[0]); // fills the table
	(void)found();
	run(instances[1], 0, 60, pcm[1]); // from the table: their decoders have been spared 60 packets
	run_cut(instances[2], 0, 60, pcm[2]);
	Check(found() == 120, "the sound comes from the table");
	SwitchSoundMemory(0);
	run(instances[1], 60, 90, pcm[1]);
	Check(found() == 30, "a sound that comes from the table goes on so");
	run_cut(instances[2], 60, 75, pcm[2]); // no longer in the table: the decoder takes what it was spared
	run(instances[3], 0, 30, pcm[3]);
	Check(found() == 0, "no other does");
	SwitchSoundMemory(1);
	run(instances[1], 90, 120, pcm[1]);
	Check(found() == 30, "on again: from the table");
	run_cut(instances[2], 75, 90, pcm[2]);
	run(instances[3], 30, 120, pcm[3]);
	Check(found() == 0, "sounds that were decoded in part stay out of the table");
	Check(pcm[0] == whole && pcm[1] == whole && pcm[3] == whole, "sound memory switched in the middle: the same sound");
	Check(pcm[2] == cut_whole, "sound memory switched in the middle: a sound that leaves the table");
	std::vector<uint8_t> again, cut_again, late_again, late_whole;
	reset(instances[3]);
	run(instances[3], 0, 120, again);
	Check(again == whole && found() == 120, "after a reset the table is used again");
	reset(instances[3]);
	run_cut(instances[3], 0, 90, cut_again);
	Check(cut_again == cut_whole && found() == 60, "what was decoded while it was off is not in it");
	// A sound of the packets instances[3] took after the table was back: it did not say what came before them.
	const std::vector<uint8_t> late(sound.begin() + static_cast<std::ptrdiff_t>(SkipPackets(sound, 0, 30)), sound.end());
	ReferenceOpus(channels).Decode(late, 0, late.size(), encoding, late_whole);
	reset(instances[3]);
	AjmDecodeOpus(instances[3], late, 0, late.size(), 1, late_again);
	Check(late_again == late_whole && found() == 0, "nothing in the table stands for another past");
	for (const auto instance: instances) {
		AjmInstanceDestroy(1, instance);
	}
	std::filesystem::remove(g_live); // (back to the environment's)
}

// patches/libatrac9-bounds.patch: a block whose numbers lead outside LibAtrac9's tables is an error, not a read or a
// write past them. A mono 48 kHz block's first fields, most significant bit first.
struct Atrac9Bits {
	std::array<uint8_t, 512> data {};
	uint32_t                 position = 0;

	Atrac9Bits& Put(uint32_t value, uint32_t bits) {
		while (bits-- != 0) {
			data[position / 8] |= ((value >> bits) & 1u) << (7 - position % 8);
			position++;
		}
		return *this;
	}
};

uint32_t DecodeAtrac9Mono(const Atrac9Bits& bits) {
	std::array<uint8_t, 4>   config {0xfe, 0x70, 0x1f, 0xe0}; // 48 kHz, mono, 256 bytes a frame
	std::array<int16_t, 256> pcm {};
	int                      used   = 0;
	void*                    handle = Atrac9GetHandle();
	Check(handle != nullptr && Atrac9InitDecoder(handle, config.data()) == 0, "ATRAC9 mono decoder");
	const auto status = static_cast<uint32_t>(Atrac9Decode(handle, bits.data.data(), pcm.data(), &used, 0));
	Atrac9ReleaseHandle(handle);
	return status;
}

void Atrac9BlocksOutsideTheTables() {
	constexpr uint32_t BAND_PARAMS_INVALID = 0x82000002, GRADIENT_END_OUTSIDE = 0x82100002;
	// Band extension: the coded band count (3 more than its field) gives 12, 13, 20 and 21 coded units; the table has
	// entries for 13 to 20.
	const auto extended = [](uint32_t band) {
		return DecodeAtrac9Mono(Atrac9Bits {}.Put(0, 2).Put(band, 4).Put(1, 1).Put(15, 4));
	};
	Check(extended(0) == BAND_PARAMS_INVALID, "band extension from 10 units is refused");
	Check(extended(1) == BAND_PARAMS_INVALID, "band extension from 12 units is refused");
	Check(extended(2) != BAND_PARAMS_INVALID, "band extension from 13 units is taken");
	Check(extended(7) != BAND_PARAMS_INVALID, "band extension from 20 units is taken");
	Check(extended(8) == BAND_PARAMS_INVALID, "band extension from 21 units is refused");
	// Gradient: the end unit is one more than its field, and there are 31 gradient values.
	const auto gradient = [](uint32_t end) {
		return DecodeAtrac9Mono(Atrac9Bits {}.Put(0, 2).Put(15, 4).Put(0, 1).Put(0, 2).Put(0, 6).Put(end, 6));
	};
	Check(gradient(30) != GRADIENT_END_OUTSIDE, "a gradient up to unit 31 is taken");
	Check(gradient(31) == GRADIENT_END_OUTSIDE, "a gradient up to unit 32 is refused");
	Check(gradient(46) == GRADIENT_END_OUTSIDE, "a gradient up to unit 47 is refused");
}

// A title's ATRAC9 job says what ran out; with KYTY_AJM_AT9_ENDS=0 (read once, so in a process of its own) as before.
void Atrac9JobsSayWhatRanOut() {
	const auto job = [] {
		constexpr std::array<uint8_t, 8> config {0xfe, 0x70, 0x1f, 0xe0}; // 48 kHz, mono, 256 bytes a frame
		const auto                       instance = CreateInstance(CODEC_AT9, 1, AjmSampleEncoding::S16);
		AjmSidebandResult                started {};
		Batch                            batch;
		AjmBatchJobInitialize(&batch.info, instance, config.data(), config.size(), &started);
		batch.Run();
		Check(started.result == OK, "initialize ATRAC9 instance");
		const std::array<uint8_t, 5> input {};
		std::array<uint8_t, 2>       output {};
		DecodeResult                 result {};
		batch.Reset();
		AjmBatchJobDecode(&batch.info, instance, input.data(), input.size(), output.data(), output.size(), &result);
		batch.Run();
		Check(result.stream.size_consumed == 5 && result.stream.size_produced == 0, "ATRAC9 job with part of a frame");
		Check(AjmInstanceDestroy(1, instance) == OK, "destroy ATRAC9 instance");
		return result.result.result;
	};
	const pid_t child = fork();
	if (child == 0) {
		setenv("KYTY_AJM_AT9_ENDS", "0", 1);
		_exit(job() == AJM_RESULT_PARTIAL_INPUT ? 0 : 1);
	}
	int status = -1;
	Check(child > 0 && waitpid(child, &status, 0) == child && status == 0, "ATRAC9 job results turned off");
	Check(job() == (AJM_RESULT_PARTIAL_INPUT | AJM_RESULT_NOT_ENOUGH_ROOM), "ATRAC9 job: input and room ran out");
}

// A raw AAC stream says its channels only in its packets: the decoder finds them whatever the title's limit is, also
// when the first packet starts with a fill element (FFmpeg's encoder writes its name there).
void RawAacLayoutIsTheStreams() {
	for (const auto& stream: kAjmRawAac) {
		for (const uint32_t limit: {stream.channels, 8u}) {
			AjmAacDecoder                         decoder(limit, 48000, AjmSampleEncoding::S16,
			                                              AJM_INSTANCE_FLAG_DEC_M4AAC_ENABLE_NONDELAY_OUTPUT);
			const AjmDecM4aacInitializeParameters params {AJM_DEC_M4AAC_CONFIG_NUMBER_RAW, 3};
			Check(decoder.Initialize(&params, sizeof(params)).result == OK, "initialize raw AAC");
			std::vector<int16_t> pcm(1024 * 8);
			size_t               at = 0;
			for (const size_t size: stream.sizes) {
				const auto result = decoder.Decode(stream.data + at, size, pcm.data(), pcm.size() * 2, false, nullptr);
				Check(result.result == OK && result.input_consumed == size, "decode raw AAC");
				Check(result.format.channel_num == stream.channels, "raw AAC channel count");
				Check(result.output_written == 1024u * stream.channels * 2u, "raw AAC output size");
				at += size;
			}
		}
	}
	// A packet nothing decodes does not settle the layout: the stream after it still plays.
	const auto&                           stream = kAjmRawAac[std::size(kAjmRawAac) - 1];
	AjmAacDecoder                         decoder(8, 48000, AjmSampleEncoding::S16,
	                                              AJM_INSTANCE_FLAG_DEC_M4AAC_ENABLE_NONDELAY_OUTPUT);
	const AjmDecM4aacInitializeParameters params {AJM_DEC_M4AAC_CONFIG_NUMBER_RAW, 3};
	decoder.Initialize(&params, sizeof(params));
	std::vector<int16_t> pcm(1024 * 8);
	const uint8_t        damaged[] = {0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
	Check((decoder.Decode(damaged, sizeof(damaged), pcm.data(), pcm.size() * 2, false, nullptr).result &
	       AJM_RESULT_CODEC_ERROR) != 0, "damaged raw AAC packet");
	Check(decoder.Decode(stream.data, stream.sizes[0], pcm.data(), pcm.size() * 2, false, nullptr).result == OK,
	      "raw AAC after a damaged packet");
}

} // namespace

// Codecs are registered in a context, and what a console answers about it (PS5 13.590.001, AnyPS5's libSceAjm notes).
void CodecsBelongToAContext() {
	constexpr int registered = static_cast<int>(0x80930009u), unregistered = static_cast<int>(0x8093000Au), in_use = static_cast<int>(0x8093000Du);
	uint32_t      a = 0, b = 0, id = 0;
	Check(AjmInitialize(0, &a) == OK && AjmInitialize(0, &b) == OK && a != b && a != 0 && b != 0, "two contexts");
	// An instance of a codec that is not registered is made, unlike on a console, also of one that cannot be registered.
	for (const uint32_t codec: {CODEC_OPUS, 5u, 7u, 19u, 31u}) {
		Check(AjmInstanceCreate(a, codec, 2, &id) == OK, "an instance of a codec that is not registered");
		AjmInstanceDestroy(a, id);
	}
	for (const uint32_t codec: {32u, 0xffffffffu}) Check(AjmInstanceCreate(a, codec, 2, &id) == unregistered, "an instance of an id that is none is refused");
	Check(AjmModuleRegister(a, CODEC_OPUS, 0) == OK && AjmModuleRegister(a, CODEC_OPUS, 0) == registered, "a codec is registered once");
	Check(AjmModuleUnregister(b, CODEC_OPUS) == unregistered, "a codec is registered in its context only");
	Check(AjmModuleRegister(b, CODEC_OPUS, 0) == OK, "and can be in another one");
	Check(AjmInstanceCreate(a, CODEC_OPUS, 2, &id) == OK, "an instance of a registered codec");
	Check(AjmModuleUnregister(a, CODEC_OPUS) == in_use && AjmModuleUnregister(b, CODEC_OPUS) == OK, "a live instance keeps its context's codec");
	AjmInstanceDestroy(a, id);
	Check(AjmModuleUnregister(a, CODEC_OPUS) == OK && AjmModuleUnregister(a, CODEC_OPUS) == unregistered, "a codec is unregistered once");
	for (uint32_t codec = 0; codec < 40; codec++) {
		const bool valid  = codec <= 4 || (codec >= 12 && codec <= 14) || (codec >= 22 && codec <= 24);
		const int  result = AjmModuleRegister(a, codec, 0);
		Check(valid ? result == OK || result == AJM_ERROR_CODEC_NOT_SUPPORTED : result == AJM_ERROR_INVALID_PARAMETER, "the codecs there are");
	}
	// One without a decoder here: the title gets its instance, and its jobs say that they failed.
	Check(AjmInstanceCreate(a, 22, 2, &id) == OK, "an instance without a decoder");
	AjmInstanceDestroy(a, id);
	AjmFinalize(b);
	Check(AjmModuleRegister(b, CODEC_OPUS, 0) == AJM_ERROR_INVALID_CONTEXT && AjmInstanceCreate(b, CODEC_OPUS, 2, &id) == AJM_ERROR_INVALID_CONTEXT &&
	          AjmModuleUnregister(b, CODEC_OPUS) == AJM_ERROR_INVALID_CONTEXT,
	      "a finalized context is none");
	AjmFinalize(a);
	// A batch has something in it; its priority is the title's business (FMOD passes 10).
	Batch    batch;
	uint32_t started = 77;
	Check(AjmBatchStart(1, &batch.info, 60, nullptr, &started) == AJM_ERROR_INVALID_PARAMETER && AjmBatchStart(1, &batch.info, 0, nullptr, &started) == AJM_ERROR_INVALID_PARAMETER,
	      "an empty batch is refused");
	Check(started == 77, "a refused start leaves the batch id alone");
	const auto           voice  = CreateInstance(CODEC_OPUS, 2, AjmSampleEncoding::S16);
	const auto           stream = EncodeOpus(2, OPUS_APPLICATION_AUDIO, 64000, 960, 1, 5);
	std::vector<uint8_t> pcm(960 * 4);
	for (const int priority: {10, 20, 60, 100, -1, 0, 19, 101, std::numeric_limits<int>::max(), std::numeric_limits<int>::min()}) {
		batch.Reset();
		DecodeResult result {};
		result.stream.size_produced = -1;
		Check(AjmBatchJobDecode(&batch.info, voice, stream.data(), stream.size(), pcm.data(), pcm.size(), &result) == OK, "a job");
		Check(AjmBatchStart(1, &batch.info, priority, nullptr, &started) == OK && AjmBatchWait(1, started, 0xffffffffu, nullptr) == OK, "a batch of any priority starts");
		Check((result.result.result & ~AJM_RESULT_PARTIAL_INPUT) == 0 && result.stream.size_produced == static_cast<int>(pcm.size()), "and decodes");
	}
	AjmInstanceDestroy(1, voice);
}

// Codec 23 without the resampler: the samples in the instance's encoding, what ran out, a trimmed stream, and what is refused.
void Pcm() {
	constexpr int refused = AJM_RESULT_INVALID_PARAMETER | AJM_RESULT_FATAL;
	const auto    start   = [](uint32_t instance, std::array<uint32_t, 3> words, size_t size = 12) {
		AjmSidebandResult result {};
		Batch             batch;
		AjmBatchJobInitialize(&batch.info, instance, size != 0 ? words.data() : nullptr, size, &result);
		batch.Run();
		return result.result;
	};
	const auto decode = [](uint32_t instance, const void* input, size_t input_size, void* output, size_t output_size) {
		DecodeResult result {};
		Batch        batch;
		AjmBatchJobDecode(&batch.info, instance, input, input_size, output, output_size, &result);
		batch.Run();
		return result;
	};
	constexpr int frames = 200;
	for (const uint32_t channels: {1u, 2u, 8u}) {
		std::vector<int16_t> in(frames * channels);
		for (size_t i = 0; i < in.size(); i++) in[i] = static_cast<int16_t>(i * 331 - 32768);
		in[1]               = 32767;
		const int  in_frame = static_cast<int>(channels * 2);
		for (const auto encoding: {AjmSampleEncoding::S16, AjmSampleEncoding::S32, AjmSampleEncoding::Float}) {
			const int            out_frame = static_cast<int>(channels * AjmBytesPerSample(encoding));
			const auto           instance  = CreateInstance(23, channels, encoding);
			std::vector<uint8_t> out(static_cast<size_t>((frames + 1) * out_frame), 0x5a);
			const auto           whole = [&](size_t at, size_t from, size_t samples) {
				for (size_t i = 0; i < samples; i++) {
					double got = 0;
					if (encoding == AjmSampleEncoding::S16) {
						int16_t v;
						std::memcpy(&v, out.data() + (at + i) * 2, 2);
						got = v;
					} else if (encoding == AjmSampleEncoding::S32) {
						int32_t v;
						std::memcpy(&v, out.data() + (at + i) * 4, 4);
						got = v / 65536.0;
					} else {
						float v;
						std::memcpy(&v, out.data() + (at + i) * 4, 4);
						got = v * 32768.0;
					}
					Check(got == in[from + i], "PCM sample");
				}
			};
			auto r = decode(instance, in.data(), in.size() * 2, out.data(), out.size());
			Check(r.result.result == AJM_RESULT_NOT_INITIALIZED && r.stream.size_consumed == 0 && r.stream.size_produced == 0, "PCM before an initialize");
			Check(start(instance, {0, channels, 44100}) == OK, "initialize PCM");
			struct {
				AjmSidebandResult result;
				AjmSidebandFormat format;
			} info {};
			Batch batch;
			AjmBatchJobGetInfo(&batch.info, instance, &info);
			batch.Run();
			Check(info.result.result == OK && info.format.channel_num == channels && info.format.channel_mask == AjmChannelMask(channels) && info.format.sampling_frequency == 44100 &&
			          info.format.sample_encoding == static_cast<uint32_t>(encoding),
			      "PCM instance info");

			r = decode(instance, in.data(), in.size() * 2, out.data(), out.size());
			Check(r.result.result == AJM_RESULT_PARTIAL_INPUT && r.stream.size_consumed == frames * in_frame && r.stream.size_produced == frames * out_frame &&
			          r.stream.total_decoded_samples == frames && r.frames.num_frames == 1,
			      "PCM job with room to spare");
			whole(0, 0, in.size());
			Check(std::all_of(out.end() - out_frame, out.end(), [](uint8_t v) { return v == 0x5a; }), "PCM wrote past its samples");
			r = decode(instance, in.data(), in.size() * 2, out.data(), static_cast<size_t>(frames * out_frame));
			Check(r.result.result == (AJM_RESULT_PARTIAL_INPUT | AJM_RESULT_NOT_ENOUGH_ROOM) && r.stream.total_decoded_samples == 2 * frames, "PCM job that fits exactly");
			// 50 frames and a byte of room, then the rest but for a byte: nothing lost, nothing taken twice.
			r = decode(instance, in.data(), in.size() * 2, out.data(), static_cast<size_t>(50 * out_frame + 1));
			Check(r.result.result == AJM_RESULT_NOT_ENOUGH_ROOM && r.stream.size_consumed == 50 * in_frame && r.stream.size_produced == 50 * out_frame, "PCM job with little room");
			r = decode(instance, in.data() + 50 * channels, in.size() * 2 - static_cast<size_t>(50 * in_frame) - 1, out.data(), out.size());
			Check(r.result.result == AJM_RESULT_PARTIAL_INPUT && r.stream.size_consumed == (frames - 51) * in_frame && r.stream.size_produced == (frames - 51) * out_frame,
			      "PCM input that ends inside a frame");
			whole(0, 50 * channels, (frames - 51) * channels);
			r = decode(instance, nullptr, 0, out.data(), out.size());
			Check(r.result.result == AJM_RESULT_PARTIAL_INPUT && r.stream.size_consumed == 0 && r.stream.size_produced == 0 && r.frames.num_frames == 0, "PCM job without input");

			// A job for a single frame takes no less.
			struct {
				AjmSidebandResult result;
				AjmSidebandStream stream;
			} single {};
			batch.Reset();
			AjmBatchJobDecodeSingle(&batch.info, instance, in.data(), in.size() * 2, out.data(), out.size(), &single);
			batch.Run();
			Check(single.stream.size_consumed == frames * in_frame, "PCM job for a single frame");

			// 10 samples skipped, 100 given, the rest taken without sound.
			const AjmSidebandGaplessDecode trim {100, 10, 0};
			AjmSidebandResult              set {};
			batch.Reset();
			AjmBatchJobSetGaplessDecode(&batch.info, instance, &trim, 1, &set);
			batch.Run();
			r = decode(instance, in.data(), in.size() * 2, out.data(), out.size());
			Check(set.result == OK && r.stream.size_consumed == frames * in_frame && r.stream.size_produced == 100 * out_frame && r.stream.total_decoded_samples == 100, "trimmed PCM");
			whole(0, 10 * channels, 100 * channels);
			r = decode(instance, in.data(), in.size() * 2, out.data(), out.size());
			Check(r.stream.size_consumed == frames * in_frame && r.stream.size_produced == 0, "PCM behind the end of a trimmed stream");

			// What is refused leaves the instance uninitialized.
			const std::array<uint32_t, 3> unknown[] {{1, channels, 48000}, {2, channels, 48000}, {0, 0, 48000}, {0, 9, 48000}, {0, channels, 0}};
			for (const auto& words: unknown) {
				Check(start(instance, words) == refused, "PCM parameters that are not known");
			}
			Check(start(instance, {0, channels, 48000}, 8) == refused && start(instance, {}, 0) == refused, "PCM parameters that are too short");
			if (channels != 8) Check(start(instance, {0, channels + 1, 48000}) == (AJM_RESULT_TOO_MANY_CHANNELS | AJM_RESULT_FATAL), "more PCM channels than the instance has");
			Check(decode(instance, in.data(), in.size() * 2, out.data(), out.size()).result.result == AJM_RESULT_NOT_INITIALIZED, "PCM after a refused initialize");
			AjmInstanceDestroy(1, instance);
		}
	}
	// An output encoding that is not known does not end the emulator: the jobs fail.
	uint32_t instance = 0;
	Check(AjmInstanceCreate(1, 23, 2 | (3u << 7u), &instance) == OK && start(instance, {0, 2, 48000}) == AJM_RESULT_INVALID_PARAMETER, "PCM in an unknown encoding");
	AjmInstanceDestroy(1, instance);
}

int main(int argc, char** argv) {
	const auto place = std::filesystem::temp_directory_path() / ("kyty-ajm-tests-" + std::to_string(::getpid()));
	std::filesystem::create_directories(place / "KytyPS5-Native" / "logs");
	g_live = place / "KytyPS5-Native" / "live";
	::setenv("XDG_CONFIG_HOME", place.c_str(), 1);
	::setenv("XDG_DATA_HOME", place.c_str(), 1);
	uint32_t context = 0;
	Check(AjmInitialize(0, &context) == OK && context == 1, "the first context"); // (the one the tests name)
	for (const uint32_t codec: {0u, 1u, 2u, 23u, CODEC_OPUS}) Check(AjmModuleRegister(context, codec, 0) == OK, "register a codec");
	AjmSetWorkerCount(0);
	Atrac9JobsSayWhatRanOut(); // first: before any thread and any other ATRAC9 instance
	for (uint32_t channels: {1u, 2u}) {
		for (auto encoding: {AjmSampleEncoding::S16, AjmSampleEncoding::S32, AjmSampleEncoding::Float}) {
			OpusMatchesPerFrameConversion(channels, encoding, OPUS_APPLICATION_VOIP, 16000, 960);
			OpusMatchesPerFrameConversion(channels, encoding, OPUS_APPLICATION_AUDIO, 96000, 960);
			OpusMatchesPerFrameConversion(channels, encoding, OPUS_APPLICATION_AUDIO, 48000, 2880);
			OpusMatchesPerFrameConversion(channels, encoding, OPUS_APPLICATION_RESTRICTED_LOWDELAY, 64000,
			                              240);
		}
	}
	for (auto encoding: {AjmSampleEncoding::S16, AjmSampleEncoding::S32, AjmSampleEncoding::Float}) {
		Mp3MatchesPerFrameConversion(kAjmMp3Stereo48k, sizeof(kAjmMp3Stereo48k), 2, encoding);
		Mp3MatchesPerFrameConversion(kAjmMp3Mono24k, sizeof(kAjmMp3Mono24k), 1, encoding);
	}
	ReusedDecodersStartAnew();
	SoundMemoryMatches();
	JobsRunWhenTheBatchStarts();
	ParallelBatchesMatchSequential();
	InstanceIds();
	CodecsBelongToAContext();
	Pcm();
	Atrac9BlocksOutsideTheTables();
	RawAacLayoutIsTheStreams();
	if (argc >= 2 && std::strcmp(argv[1], "--bench") == 0) {
		// Guest threads run at the top clock too.
		Common::Thread::RunAtTopClock("KYTY_UCLAMP");
		BenchOpus("Opus SILK 24 kbps", OPUS_APPLICATION_VOIP, 24000);
		BenchOpus("Opus CELT 64 kbps", OPUS_APPLICATION_AUDIO, 64000);
		BenchMp3();
		BenchParallel();
	}
	SoundMemorySwitchedInTheMiddle();
	std::filesystem::remove_all(place);
	std::puts("AjmDecodeTests: passed");
}

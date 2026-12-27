#pragma once

#include "common/soundStats.h"
#include "libs/ajm/decoder.h"
#include "libs/ajm/ffmpeg_decoder_common.h"
#include "libs/ajm/sound_memory.h"

#include <algorithm>
#include <cstring>

namespace Libs::Audio::Ajm {

struct AjmDecOpusInitializeParameters {
	uint32_t channel_num;
	uint32_t sample_rate;
	uint32_t mapping_family;
};

struct AjmSidebandDecOpusCodecInfo {
	uint32_t frames_per_packet;
};

static_assert(sizeof(AjmDecOpusInitializeParameters) == 12);
static_assert(sizeof(AjmSidebandDecOpusCodecInfo) == 4);

// Stream count, coupled stream count and channel mapping in output order (OpusHead bytes 19 on)
// for mapping family 1 with 1-8 channels.
inline constexpr uint8_t AJM_OPUS_SURROUND_LAYOUTS[8][10] {
    {1, 0, 0},
    {1, 1, 0, 1},
    {2, 1, 0, 2, 1},
    {2, 2, 0, 1, 2, 3},
    {3, 2, 0, 4, 1, 2, 3},
    {4, 2, 0, 4, 1, 2, 3, 5},
    {4, 3, 0, 4, 1, 2, 3, 5, 6},
    {5, 3, 0, 6, 1, 2, 3, 4, 5, 7},
};

class AjmOpusDecoder final: public AjmDecoder {
public:
	AjmOpusDecoder(uint32_t max_channels, AjmSampleEncoding encoding)
	    : AjmDecoder(0, 48000, encoding), m_max_channels(max_channels) {}

	~AjmOpusDecoder() override {
		LeaveContext();
		av_frame_free(&m_shell);
		av_packet_free(&m_packet);
		av_frame_free(&m_frame);
	}

	AjmDecodeResult Initialize(const void* parameters, size_t parameters_size) override {
		LeaveContext();
		Reset();
		auto result = MakeResult();
		if (parameters == nullptr || parameters_size < sizeof(AjmDecOpusInitializeParameters)) {
			result.result = AJM_RESULT_INVALID_PARAMETER | AJM_RESULT_FATAL;
			return result;
		}
		const auto& params = *static_cast<const AjmDecOpusInitializeParameters*>(parameters);
		const uint32_t channels_max = params.mapping_family == 1 ? 8 : 2;
		if (params.channel_num == 0 || params.channel_num > channels_max ||
		    params.sample_rate != 48000 ||
		    (params.mapping_family > 1 && params.mapping_family != 255)) {
			result.result = AJM_RESULT_INVALID_PARAMETER | AJM_RESULT_FATAL;
			return result;
		}
		if (params.channel_num > m_max_channels) {
			result.result = AJM_RESULT_TOO_MANY_CHANNELS | AJM_RESULT_FATAL;
			return result;
		}

		m_pool_key = 0x10000u | (params.mapping_family << 8u) | params.channel_num;
		m_context  = AjmCodecPool::Take(m_pool_key);
		if (m_context != nullptr) {
			SetFormat(params.channel_num, params.sample_rate, m_sample_encoding);
			StartPast();
			return MakeResult();
		}

		const auto* codec = avcodec_find_decoder(AV_CODEC_ID_OPUS);
		m_context         = codec != nullptr ? avcodec_alloc_context3(codec) : nullptr;
		if (m_context != nullptr) {
			av_channel_layout_default(&m_context->ch_layout, static_cast<int>(params.channel_num));
			m_context->sample_rate = static_cast<int>(params.sample_rate);

			bool ready = true;
			if (params.mapping_family != 0) {
				ready = SetStreams(m_context, params.channel_num, params.mapping_family == 1);
			}
			if (ready) {
				ready = avcodec_open2(m_context, codec, nullptr) >= 0;
			}
			if (!ready) {
				avcodec_free_context(&m_context);
			}
		}
		if (m_context == nullptr) {
			result.result = AJM_RESULT_CODEC_ERROR | AJM_RESULT_FATAL;
			return result;
		}
		SetFormat(params.channel_num, params.sample_rate, m_sample_encoding);
		StartPast();
		return MakeResult();
	}

	void Reset() override {
		if (m_context != nullptr) {
			AVCodecContext* fresh = Parkable() ? AjmCodecPool::Take(m_pool_key) : nullptr;
			if (fresh != nullptr) {
				LeaveContext();
				m_context = fresh;
			} else {
				avcodec_flush_buffers(m_context);
			}
			StartPast();
		}
		m_total_decoded_samples = 0;
		m_frames_per_packet     = 0;
	}

	AjmDecodeResult Decode(const void* input, size_t input_size, void* output, size_t output_size,
	                       bool multiple_frames, AjmGaplessState* gapless) override {
		auto result = MakeResult();
		if (m_context == nullptr) {
			result.result = AJM_RESULT_NOT_INITIALIZED;
			return result;
		}
		if (input == nullptr || input_size == 0) {
			result.result = AJM_RESULT_PARTIAL_INPUT;
			return result;
		}

		while (gapless == nullptr || !gapless->IsEnd()) {
			const auto* data      = static_cast<const uint8_t*>(input) + result.input_consumed;
			const auto  remaining = input_size - result.input_consumed;
			if (remaining < 2) {
				result.result = AJM_RESULT_PARTIAL_INPUT;
				break;
			}
			const auto packet_size = static_cast<uint32_t>(data[0]) | (uint32_t {data[1]} << 8u);
			if (packet_size > remaining - 2) {
				result.result = AJM_RESULT_PARTIAL_INPUT;
				break;
			}
			data += 2;
			if (packet_size == 0 || ((data[0] & 3u) == 3 && packet_size < 2)) {
				result.result          = AJM_RESULT_CODEC_ERROR | AJM_RESULT_INVALID_DATA;
				result.internal_result = 0x1043;
				break;
			}
			const uint32_t config        = data[0] >> 3u;
			const uint32_t frames        = (data[0] & 3u) == 0   ? 1
			                               : (data[0] & 3u) == 3 ? data[1] & 0x3fu
			                                                     : 2;
			const uint32_t frame_samples = config >= 16         ? 120u << (config & 3u)
			                               : config >= 12       ? 480u << (config & 1u)
			                               : (config & 3u) == 3 ? 2880u
			                                                    : 480u << (config & 3u);
			const uint32_t samples       = frame_samples * frames;
			if (frames == 0 || frames > 6 || frame_samples > 960) {
				result.result          = AJM_RESULT_CODEC_ERROR | AJM_RESULT_INVALID_DATA;
				result.internal_result = static_cast<int32_t>(0xffff8800u);
				break;
			}
			const auto skip  = gapless != nullptr
			                       ? std::min(samples, uint32_t {gapless->current.skip_samples})
			                       : 0;
			const auto write = gapless != nullptr && gapless->HasSampleLimit()
			                       ? std::min(samples - skip, gapless->current.total_samples)
			                       : samples - skip;
			const auto sample_bytes = m_channels * AjmBytesPerSample(m_sample_encoding);
			const auto output_bytes = write * sample_bytes;
			if (output_bytes > output_size - result.output_written ||
			    (output_bytes != 0 && output == nullptr)) {
				result.result = AJM_RESULT_NOT_ENOUGH_ROOM;
				break;
			}

			const bool     silent = Common::Sound::Bypass(); // everything the title reads is worked out from the packet's head
			const AVFrame* frame  = silent ? nullptr : DecodePacket(data, packet_size, &result);
			if (!silent && frame == nullptr) {
				break;
			}
			if (!silent && (frame->nb_samples != static_cast<int>(samples) ||
			                frame->ch_layout.nb_channels != static_cast<int>(m_channels))) {
				result.result          = AJM_RESULT_CODEC_ERROR | AJM_RESULT_INVALID_DATA;
				result.internal_result = 0x1043;
				break;
			}
			if (output_bytes != 0 && silent) {
				std::memset(static_cast<uint8_t*>(output) + result.output_written, 0, output_bytes);
			} else if (output_bytes != 0) {
				std::memcpy(static_cast<uint8_t*>(output) + result.output_written,
				            frame->data[0] + skip * sample_bytes, output_bytes);
			}
			if (gapless != nullptr) {
				gapless->current.skip_samples -= static_cast<uint16_t>(skip);
				gapless->current.skipped_samples = static_cast<uint16_t>(
				    std::min<uint32_t>(std::numeric_limits<uint16_t>::max(),
				                       gapless->current.skipped_samples + samples - write));
				if (gapless->HasSampleLimit()) {
					gapless->current.total_samples -= write;
				}
			}
			result.input_consumed += packet_size + 2;
			result.output_written += output_bytes;
			result.frames += frames;
			m_frames_per_packet = frames;
			m_total_decoded_samples += write;
			if (!multiple_frames) {
				break;
			}
		}
		result.frames_per_packet     = m_frames_per_packet;
		result.total_decoded_samples = m_total_decoded_samples;
		return result;
	}

	void WriteCodecInfo(void* output, size_t size, const AjmDecodeResult&) const override {
		if (output != nullptr && size >= sizeof(AjmSidebandDecOpusCodecInfo)) {
			static_cast<AjmSidebandDecOpusCodecInfo*>(output)->frames_per_packet =
			    m_frames_per_packet;
		}
	}

	[[nodiscard]] size_t CodecInfoSize() const override {
		return sizeof(AjmSidebandDecOpusCodecInfo);
	}

private:
	// Family 1 streams follow the surround layout; family 255 codes one uncoupled mono stream per
	// channel. Marking the head family 255 keeps the decoded channels in output order.
	static bool SetStreams(AVCodecContext* context, uint32_t channels, bool surround) {
		const auto size = 21 + channels;
		auto*      head = static_cast<uint8_t*>(av_mallocz(size + AV_INPUT_BUFFER_PADDING_SIZE));
		if (head == nullptr) {
			return false;
		}
		const uint8_t independent[] {static_cast<uint8_t>(channels), 0, 0, 1};
		std::memcpy(head, "OpusHead", 8);
		head[8]  = 1;
		head[9]  = static_cast<uint8_t>(channels);
		head[18] = 255;
		std::memcpy(head + 19, surround ? AJM_OPUS_SURROUND_LAYOUTS[channels - 1] : independent,
		            2 + channels);
		context->extradata      = head;
		context->extradata_size = static_cast<int>(size);
		return true;
	}

	// The packet, the decoded frame and the converter are kept from packet to packet.
	const AVFrame* DecodePacketNow(const uint8_t* data, uint32_t size, AjmDecodeResult* result) {
		if (m_packet == nullptr) {
			m_packet = av_packet_alloc();
		}
		if (m_frame == nullptr) {
			m_frame = av_frame_alloc();
		}
		if (m_packet == nullptr || m_frame == nullptr ||
		    av_new_packet(m_packet, static_cast<int>(size)) < 0) {
			result->result = AJM_RESULT_CODEC_ERROR | AJM_RESULT_FATAL;
			return nullptr;
		}
		std::memcpy(m_packet->data, data, size);
		int rc = avcodec_send_packet(m_context, m_packet);
		av_packet_unref(m_packet);
		if (rc >= 0) {
			rc = avcodec_receive_frame(m_context, m_frame);
		}
		if (rc < 0) {
			av_frame_unref(m_frame);
			result->result          = AJM_RESULT_CODEC_ERROR | AJM_RESULT_INVALID_DATA;
			result->internal_result = 0x1043;
			return nullptr;
		}
		// A family 255 head leaves the layout unspecified, which sample conversion rejects.
		av_channel_layout_default(&m_frame->ch_layout, m_frame->ch_layout.nb_channels);
		const AVFrame* converted = m_converter.Convert(m_frame, m_sample_encoding, result);
		av_frame_unref(m_frame);
		return converted;
	}

	// The sound memory (AjmSoundMemory). m_past: the packets the title sent since the reset; m_stands: those m_context took;
	// m_skipped: the ones between, each behind its size.
	void StartPast() {
		m_past = m_stands = AjmSoundMemory::Seed(m_pool_key, static_cast<uint32_t>(m_sample_encoding));
		m_start           = m_past;
		m_skipped.clear();
		m_lost = false;
	}
	[[nodiscard]] bool Parkable() const {
		return AjmSoundMemory::Mode() != 0 && m_context != nullptr && !m_lost && !(m_stands == m_start);
	}
	void LeaveContext() {
		if (Parkable()) {
			AjmSoundMemory::Park(m_stands, m_pool_key, &m_context);
		} else {
			AjmCodecPool::Put(m_pool_key, &m_context);
		}
	}
	bool CatchUp(AjmDecodeResult* result) {
		if (m_skipped.empty()) {
			return true;
		}
		if (auto* context = AjmSoundMemory::Unpark(m_past); context != nullptr) {
			LeaveContext();
			m_context = context;
		} else {
			const auto t0      = Common::Sound::NowNs();
			uint64_t   packets = 0;
			for (size_t at = 0; at < m_skipped.size(); packets++) {
				uint32_t size = 0;
				std::memcpy(&size, m_skipped.data() + at, sizeof(size));
				if (DecodePacketNow(m_skipped.data() + at + sizeof(size), size, result) == nullptr) {
					return false;
				}
				at += sizeof(size) + size;
			}
			AjmSoundMemory::Replayed(packets, Common::Sound::NowNs() - t0);
		}
		m_skipped.clear();
		m_stands = m_past;
		return true;
	}
	const AVFrame* DecodePacket(const uint8_t* data, uint32_t size, AjmDecodeResult* result) {
		const int mode = AjmSoundMemory::Mode();
		if (m_lost || (mode == 0 && m_skipped.empty())) {
			m_lost = true; // its past is not followed from here on: no table until the next reset, whatever the switch says then
			return DecodePacketNow(data, size, result);
		}
		// (Switched off while its sound comes from the table: that sound goes on so as long as the table holds it. All decoders
		// taking at once what they were spared would be heard.)
		const auto next  = AjmSoundMemory::Extend(m_past, data, size);
		auto       known = AjmSoundMemory::Find(next);
		if (known != nullptr && mode != 2) {
			const auto at = m_skipped.size();
			m_skipped.resize(at + sizeof(size) + size);
			std::memcpy(m_skipped.data() + at, &size, sizeof(size));
			std::memcpy(m_skipped.data() + at + sizeof(size), data, size);
			m_past = next;
			if (m_shell == nullptr) {
				m_shell = av_frame_alloc();
			}
			if (m_shell != nullptr) {
				m_known             = std::move(known);
				m_shell->data[0]    = const_cast<uint8_t*>(m_known->pcm.data()); // (only read)
				m_shell->nb_samples = m_known->samples;
				av_channel_layout_default(&m_shell->ch_layout, static_cast<int>(m_channels));
				return m_shell;
			}
			m_lost = true;
			return nullptr;
		}
		const AVFrame* frame = CatchUp(result) ? DecodePacketNow(data, size, result) : nullptr;
		if (frame == nullptr || frame->ch_layout.nb_channels != static_cast<int>(m_channels)) {
			m_lost = true; // what the decoder now holds is not worked out: no table until the next reset
			return frame;
		}
		m_past = m_stands = next;
		const size_t bytes = static_cast<size_t>(frame->nb_samples) * m_channels * AjmBytesPerSample(m_sample_encoding);
		if (known == nullptr) {
			if (mode != 0) {
				AjmSoundMemory::Add(next, frame->data[0], bytes, frame->nb_samples);
			}
		} else if (known->samples != frame->nb_samples || known->pcm.size() != bytes ||
		           std::memcmp(known->pcm.data(), frame->data[0], bytes) != 0) {
			AjmSoundMemory::Differs();
		}
		return frame;
	}

	AjmPast                  m_past, m_stands, m_start;
	std::vector<uint8_t>     m_skipped;
	bool                     m_lost  = false;
	AjmSoundMemory::SoundPtr m_known;           // holds what m_shell shows
	AVFrame*                 m_shell = nullptr; // (its data belongs to m_known)

	AVCodecContext*    m_context = nullptr;
	AVPacket*          m_packet  = nullptr;
	AVFrame*           m_frame   = nullptr;
	AjmFfmpegConverter m_converter;
	const uint32_t     m_max_channels;
	uint32_t           m_pool_key          = 0;
	uint32_t           m_frames_per_packet = 0;
};

}

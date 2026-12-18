// Kyty's own MAKO FG runtime (KYTY_FRAMEGEN=mako, opt-in; Etisare dev, imported 2026-12-18). See makoRuntime.h for what comes from MAKO FG and what from
// Kyty. Per real frame, in the presenter's submissions on Kyty's queue:
//  RecordInput:  copy the real frame into history image B (A is the previous one); turn this frame's guides (motion
//                vectors, depth) into the flow tensor (makoFlow.comp).
//  RecordOutput: MAKO FG's compositor (transport.spv, mode 2) writes the frame at t = 0.5 straight into the presenter
//                frame, from A, B, the flow, the 211 weights, a zero mask and a zero camera-motion block.
// Bounds: two history images at the output size, one flow tensor at the largest guide size, one mask buffer at the
// output size (1.25 bytes a pixel), all replaced on a size or format change and freed with the generator; at most
// kRing descriptor sets and three guide sets held.
//
// KYTY_MAKO_FG_HUD_MASK (on by default within this opt-in backend, as upstream; 0 turns it off. Upstream reports no measurable
// fps cost on GTA VI, n=3: not measured here. Needs a title profile with a HUD-less frame, e.g. GTA VI): the mask is made
// from the difference between the real frame and the title's HUD-less frame (makoHud.comp), and the flow's planes 0..3
// hold zero motion, so the compositor keeps the HUD in place and does not drag it into the moving scene. Thresholds on
// the per-channel difference (encoded values): KYTY_MAKO_FG_HUD_DIFF=<lo>,<hi>,<bit> (default 0.02,0.10,0.03). Two
// state buffers at the frame size (1.1 bytes a pixel each), with the other targets.
//
// KYTY_MAKO_FG_DUMP=<dir> (diagnostic, off by default): at the seconds in KYTY_MAKO_FG_DUMP_AT (default 90; comma list)
// the next KYTY_MAKO_FG_DUMP_FRAMES (default 3, at most 12) generations are written as raw files: frame A, frame B and
// the generated frame (4 bytes a pixel, the frame's format), the flow tensor (8 planes of fp32) and the mask, with a .txt of
// sizes and format. One host-visible buffer while a dump is due (3 frames + 1 tensor), freed after the last.
// KYTY_MAKO_FG_DUMP_TRIGGER=<file> (with KYTY_MAKO_FG_DUMP): a dump is due when that file exists (it is deleted), in
// place of the seconds of KYTY_MAKO_FG_DUMP_AT; looked for once a real frame. For lining dumps up with scripted input.
// KYTY_MAKO_FG_HOLDOUT=1 (with KYTY_MAKO_FG_DUMP; diagnostic, off by default): each dump is a held-out frame, to
// measure the generated frame against a real one. Of three real frames N, N+1, N+2, N+1 is copied to the dump and
// kept out of the history; MAKO FG then generates the frame between N and N+2 at t = 0.5 with the flow from N+2's
// guides at twice their motion scale (the motion over N..N+2 taken as twice N+1..N+2's: constant motion assumed).
// Written: a (N), b (N+2), gen (the estimate of N+1) and ref (the real N+1); no flow or mask. N+1 gets no generated
// frame and the estimate is shown in its place: a visible step per sample, for measuring only.
#include "graphics/presentation/window/makoRuntime.h"

#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/commandScheduler.h"
#include "graphics/native_gpu/nativeUpscaler.h"
#include "graphics/presentation/window/makoCopy.spv.h"
#include "graphics/presentation/window/makoFlow.spv.h"
#include "graphics/presentation/window/makoHud.spv.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <string>
#include <vector>

#if defined(__linux__)
#include <unistd.h>
#endif

namespace Libs::Graphics::MakoFrameGen {

#if defined(__linux__)

namespace {

const char* EnvL(const char* name) {
	const char* v = std::getenv(name);
	return v != nullptr && v[0] != '\0' ? v : nullptr;
}

bool ReadFile(const std::string& path, std::vector<uint8_t>* out) {
	FILE* f = std::fopen(path.c_str(), "rb");
	if (f == nullptr) return false;
	std::fseek(f, 0, SEEK_END);
	const long n = std::ftell(f);
	std::fseek(f, 0, SEEK_SET);
	if (n <= 0 || n > (16L << 20)) {
		std::fclose(f);
		return false;
	}
	out->resize(static_cast<size_t>(n));
	const bool ok = std::fread(out->data(), 1, out->size(), f) == out->size();
	std::fclose(f);
	return ok;
}

uint32_t Fnv(const std::vector<uint8_t>& b) {
	uint32_t h = 2166136261u;
	for (uint8_t c: b) h = (h ^ c) * 16777619u;
	return h;
}

// weights.bin: "MFGTVQ", u16, u32 count, then per tensor: u32 name length, name, 4 u32 fields, f0*f1 weights, f1
// biases. MAKO FG V1.33 has mixture.0 (22, 8) and mixture.2 (8, 3): 211 floats, which the shaders read in file order.
struct HudCfg {
	bool  on = false;
	float lo = 0.02f, hi = 0.10f, bit = 0.03f;
};
const HudCfg& Hud() {
	static const HudCfg c = [] {
		HudCfg h;
		const char* v = EnvL("KYTY_MAKO_FG_HUD_MASK"); // on by default since 2026-12-18; 0 turns it off
		h.on          = v == nullptr || *v == '\0' || v[0] == '1';
		if (const char* d = EnvL("KYTY_MAKO_FG_HUD_DIFF")) {
			float a = 0, b = 0, c2 = 0;
			if (std::sscanf(d, "%f,%f,%f", &a, &b, &c2) == 3 && a >= 0 && b > a && c2 > 0) {
				h.lo  = a;
				h.hi  = b;
				h.bit = c2;
			}
		}
		return h;
	}();
	return c;
}

bool ParseWeights(const std::vector<uint8_t>& b, std::vector<float>* out, std::string* why) {
	auto u32 = [&](size_t o) {
		uint32_t v = 0;
		std::memcpy(&v, b.data() + o, 4);
		return v;
	};
	if (b.size() < 12 || std::memcmp(b.data(), "MFGTVQ", 6) != 0) {
		*why = "not a MAKO FG weights file";
		return false;
	}
	const uint32_t count = u32(8);
	size_t         o     = 12;
	out->clear();
	const std::array<std::pair<const char*, std::pair<uint32_t, uint32_t>>, 2> expect {
	    {{"mixture.0", {22, 8}}, {"mixture.2", {8, 3}}}};
	if (count != expect.size()) {
		*why = "unexpected tensor count " + std::to_string(count);
		return false;
	}
	for (const auto& e: expect) {
		if (o + 4 > b.size()) break;
		const uint32_t len = u32(o);
		o += 4;
		if (o + len + 16 > b.size() || std::string(reinterpret_cast<const char*>(b.data() + o), len) != e.first) {
			*why = std::string("expected tensor ") + e.first;
			return false;
		}
		o += len;
		const uint32_t f0 = u32(o), f1 = u32(o + 4);
		o += 16;
		if (f0 != e.second.first || f1 != e.second.second) {
			*why = std::string("unexpected shape of ") + e.first;
			return false;
		}
		const size_t n = static_cast<size_t>(f0) * f1 + f1;
		if (o + n * 4 > b.size()) {
			*why = "file too short";
			return false;
		}
		const size_t at = out->size();
		out->resize(at + n);
		std::memcpy(out->data() + at, b.data() + o, n * 4);
		o += n * 4;
	}
	if (out->size() != 211 || o != b.size()) {
		*why = "unexpected size";
		return false;
	}
	return true;
}

// The storage image transport.spv writes (binding 0) is declared rgba8; for HDR10 frames the format word becomes rgb10a2.
// Returns the number of image types changed (1 for V1.33).
int PatchStorageFormat(std::vector<uint32_t>* words, uint32_t format) {
	constexpr uint32_t kOpTypeImage = 25, kRgba8 = 4;
	int                n            = 0;
	for (size_t i = 5; i < words->size();) {
		const uint32_t w   = (*words)[i];
		const uint32_t op  = w & 0xffffu;
		const uint32_t len = w >> 16u;
		if (len == 0 || i + len > words->size()) break;
		if (op == kOpTypeImage && len >= 9 && (*words)[i + 7] == 2 && (*words)[i + 8] == kRgba8) {
			(*words)[i + 8] = format;
			n++;
		}
		i += len;
	}
	return n;
}

constexpr uint32_t kRing = 8;

struct Buffer {
	vk::Buffer    buffer     = nullptr;
	VmaAllocation allocation = nullptr;
	void*         mapped     = nullptr;
	vk::DeviceSize size      = 0;
};

struct History {
	VulkanImage   image;
	vk::ImageView view = nullptr;
};

} // namespace

class Local {
public:
	Local(GraphicContext& g, CommandScheduler& s): m_g(g), m_s(s) { Init(); }
	~Local() { Destroy(); }

	bool failed = false;

	void Reset() {
		m_prev_valid  = false;
		m_state_valid = false;
	}

	bool RecordInput(vk::CommandBuffer cmd, const FrameRef& real, SubmitInfo* /*submit*/) {
		m_flow_ok = false;
		if (failed) return false;
		if (!EnsureTargets(real)) return false;
		DumpWrite(false);
		ReleaseGuides(false);
		if (!m_layout_set) {
			std::array<vk::ImageMemoryBarrier, 2> ib {};
			for (uint32_t i = 0; i < 2; i++) {
				ib[i].srcAccessMask       = {};
				ib[i].dstAccessMask       = vk::AccessFlagBits::eShaderWrite | vk::AccessFlagBits::eShaderRead;
				ib[i].oldLayout           = vk::ImageLayout::eUndefined;
				ib[i].newLayout           = vk::ImageLayout::eGeneral;
				ib[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				ib[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				ib[i].image               = m_hist[i].image.image;
				ib[i].subresourceRange    = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
			}
			cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTopOfPipe, vk::PipelineStageFlagBits::eComputeShader, {}, {}, {}, ib);
			m_layout_set = true;
		}
		Barrier(cmd);
		if (m_need_clear) {
			cmd.fillBuffer(m_mask.buffer, 0, VK_WHOLE_SIZE, 0);
			cmd.fillBuffer(m_params.buffer, 0, VK_WHOLE_SIZE, 0);
			Barrier(cmd);
			m_need_clear = false;
		}
		const uint32_t b    = m_cur ^ 1u; // this frame goes to the other image; m_cur keeps the previous (A)
		auto&          slot = Slot();
		// Held-out frame (KYTY_MAKO_FG_HOLDOUT): 1 = this frame is N+1 (to the dump, not into the history), 2 = N+2.
		DumpInit();
		int ho = 0;
		if (m_dump.holdout && m_dump.on && !m_dump.pending) {
			if (m_dump.ho_stage == 1) ho = 2;
			else if (m_prev_valid && DumpDue()) ho = 1;
		}
		m_dump.ho_stage = ho;
		// The real frame into history image b.
		{
			vk::DescriptorImageInfo src {m_sampler, real.view, vk::ImageLayout::eShaderReadOnlyOptimal};
			vk::DescriptorImageInfo dst {nullptr, m_hist[b].view, vk::ImageLayout::eGeneral};
			std::array<vk::WriteDescriptorSet, 2> w {};
			w[0].dstSet          = slot.copy;
			w[0].dstBinding      = 0;
			w[0].descriptorCount = 1;
			w[0].descriptorType  = vk::DescriptorType::eCombinedImageSampler;
			w[0].pImageInfo      = &src;
			w[1].dstSet          = slot.copy;
			w[1].dstBinding      = 1;
			w[1].descriptorCount = 1;
			w[1].descriptorType  = vk::DescriptorType::eStorageImage;
			w[1].pImageInfo      = &dst;
			m_g.device.updateDescriptorSets(w, {});
			cmd.bindPipeline(vk::PipelineBindPoint::eCompute, m_copy_pipeline);
			cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, m_copy_layout, 0, 1, &slot.copy, 0, nullptr);
			const std::array<int32_t, 3> pc {static_cast<int32_t>(m_extent.width), static_cast<int32_t>(m_extent.height), 0};
			cmd.pushConstants(m_copy_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(pc), pc.data());
			cmd.dispatch((m_extent.width + 7) / 8, (m_extent.height + 7) / 8, 1);
		}
		if (ho == 1) {
			if (DumpAlloc()) {
				Barrier(cmd);
				vk::BufferImageCopy c {};
				c.imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1};
				c.imageExtent      = vk::Extent3D {m_dump.w, m_dump.h, 1};
				c.bufferOffset     = m_dump.off[5];
				cmd.copyImageToBuffer(m_hist[b].image.image, vk::ImageLayout::eGeneral, m_dump.buf.buffer, c);
			} else {
				ho = m_dump.ho_stage = 0;
			}
		}
		// This frame's guides into the flow tensor.
		NativeUpscaler::FgFrame f {};
		if (NativeUpscaler::FgTake(m_last_seq, &f, real.guides)) {
			m_last_seq = f.seq;
			const bool usable = f.motion.width == f.depth.width && f.motion.height == f.depth.height && f.motion.width >= 8 &&
			                    f.motion.height >= 8 && EnsureGuideBuffer(f) && EnsureFlow(f.motion.width, f.motion.height);
			const bool hud_now = usable && Hud().on && m_state[0].buffer != nullptr && f.hudless_ok && f.hudless.width == m_extent.width &&
			                     f.hudless.height == m_extent.height;
			if (usable && Hud().on && !hud_now) m_hud_missed++;
			if (usable) {
				vk::BufferMemoryBarrier bb {};
				bb.srcAccessMask       = vk::AccessFlagBits::eMemoryWrite;
				bb.dstAccessMask       = vk::AccessFlagBits::eShaderRead;
				bb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				bb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				bb.buffer              = m_guides;
				bb.offset              = 0;
				bb.size                = VK_WHOLE_SIZE;
				cmd.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands, vk::PipelineStageFlagBits::eComputeShader, {}, {}, bb, {});
				vk::DescriptorBufferInfo gi {m_guides, 0, VK_WHOLE_SIZE};
				vk::DescriptorBufferInfo fi {m_flow.buffer, 0, VK_WHOLE_SIZE};
				std::array<vk::WriteDescriptorSet, 2> w {};
				w[0].dstSet          = slot.flow;
				w[0].dstBinding      = 0;
				w[0].descriptorCount = 1;
				w[0].descriptorType  = vk::DescriptorType::eStorageBuffer;
				w[0].pBufferInfo     = &gi;
				w[1]                 = w[0];
				w[1].dstBinding      = 1;
				w[1].pBufferInfo     = &fi;
				m_g.device.updateDescriptorSets(w, {});
				struct {
					uint32_t mv_offset, mv_pitch, depth_offset, depth_pitch;
					int32_t  size[2];
					float    mv_scale[2];
					float    t;
					uint32_t inverted;
					uint32_t zero_static;
				} pc {static_cast<uint32_t>(f.motion.offset / 4), f.motion.pitch, static_cast<uint32_t>(f.depth.offset / 4), f.depth.pitch,
				      {static_cast<int32_t>(f.motion.width), static_cast<int32_t>(f.motion.height)},
				      {f.mv_scale[0] * (ho == 2 ? 2.0f : 1.0f), f.mv_scale[1] * (ho == 2 ? 2.0f : 1.0f)}, 0.5f,
				      (NativeUpscaler::FgDepthFlags() & 1u) != 0 ? 1u : 0u, hud_now ? 1u : 0u};
				cmd.bindPipeline(vk::PipelineBindPoint::eCompute, m_flow_pipeline);
				cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, m_flow_layout, 0, 1, &slot.flow, 0, nullptr);
				cmd.pushConstants(m_flow_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(pc), &pc);
				cmd.dispatch((f.motion.width + 7) / 8, (f.motion.height + 7) / 8, 1);
				m_flow_w  = f.motion.width;
				m_flow_h  = f.motion.height;
				m_flow_ok = true;
				if (Hud().on) RecordHud(cmd, real, f, hud_now, slot);
			}
			m_pending_set = f.set; // released once this submission is done
		} else {
			m_missed++;
		}
		if (ho == 2 && !m_flow_ok) m_dump.ho_stage = 0; // no guides for N+2: this sample is dropped (the buffer is reused)
		m_schedule   = m_prev_valid && m_flow_ok && ho != 1;
		m_prev_valid = true;
		if (ho != 1) m_cur = b; // (N+1 stays out of the history: N+2 goes into its image next)
		return true;
	}

	bool Schedule() {
		if (!m_schedule) return false;
		m_generated++;
		if (m_generated == 1 || m_generated % 3600 == 0) {
			std::fprintf(stderr,
			             "[MAKO FG] Kyty's runtime: %llu frames generated (flow %ux%u from the title's motion vectors; %llu real frames "
			             "without guides; HUD mask on %llu frames, %llu without the HUD-less frame)\n",
			             static_cast<unsigned long long>(m_generated), m_flow_w, m_flow_h, static_cast<unsigned long long>(m_missed),
			             static_cast<unsigned long long>(m_hud_frames), static_cast<unsigned long long>(m_hud_missed));
		}
		return true;
	}

	void RecordOutput(vk::CommandBuffer cmd, const FrameRef& output, SubmitInfo* /*submit*/) {
		if (failed) return;
		const vk::Pipeline pipeline = output.format == vk::Format::eA2B10G10R10UnormPack32 ? m_transport_hdr : m_transport_sdr;
		Barrier(cmd);
		auto&                    slot = Slot();
		vk::DescriptorImageInfo  out {nullptr, output.view, vk::ImageLayout::eGeneral};
		vk::DescriptorImageInfo  a {m_sampler, m_hist[m_cur ^ 1u].view, vk::ImageLayout::eGeneral};
		vk::DescriptorImageInfo  b {m_sampler, m_hist[m_cur].view, vk::ImageLayout::eGeneral};
		vk::DescriptorBufferInfo flow {m_flow.buffer, 0, VK_WHOLE_SIZE};
		vk::DescriptorBufferInfo weights {m_weights.buffer, 0, VK_WHOLE_SIZE};
		vk::DescriptorBufferInfo mask {m_mask.buffer, 0, VK_WHOLE_SIZE};
		vk::DescriptorBufferInfo params {m_params.buffer, 0, VK_WHOLE_SIZE};
		std::array<vk::WriteDescriptorSet, 7> w {};
		auto set = [&](int i, vk::DescriptorType t, const vk::DescriptorImageInfo* img, const vk::DescriptorBufferInfo* buf) {
			w[i].dstSet          = slot.transport;
			w[i].dstBinding      = static_cast<uint32_t>(i);
			w[i].descriptorCount = 1;
			w[i].descriptorType  = t;
			w[i].pImageInfo      = img;
			w[i].pBufferInfo     = buf;
		};
		set(0, vk::DescriptorType::eStorageImage, &out, nullptr);
		set(1, vk::DescriptorType::eStorageBuffer, nullptr, &flow);
		set(2, vk::DescriptorType::eCombinedImageSampler, &a, nullptr);
		set(3, vk::DescriptorType::eCombinedImageSampler, &b, nullptr);
		set(4, vk::DescriptorType::eStorageBuffer, nullptr, &weights);
		set(5, vk::DescriptorType::eStorageBuffer, nullptr, &mask);
		set(6, vk::DescriptorType::eStorageBuffer, nullptr, &params);
		m_g.device.updateDescriptorSets(w, {});
		// m0, m1 frame size; m2 the flow tensor's plane stride; m3 mode 2 (generate); m4, m5 flow size; m6, m7 the pixel
		// space the flows scale to (the frame); m8 t.
		struct {
			int32_t m[8];
			float   t;
		} pc {{static_cast<int32_t>(m_extent.width), static_cast<int32_t>(m_extent.height), static_cast<int32_t>(m_flow_w * m_flow_h), 2,
		       static_cast<int32_t>(m_flow_w), static_cast<int32_t>(m_flow_h), static_cast<int32_t>(m_extent.width),
		       static_cast<int32_t>(m_extent.height)},
		      0.5f};
		cmd.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline);
		cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, m_transport_layout, 0, 1, &slot.transport, 0, nullptr);
		cmd.pushConstants(m_transport_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(pc), &pc);
		cmd.dispatch((m_extent.width + 7) / 8, (m_extent.height + 7) / 8, 1);
		DumpRecord(cmd, output);
	}

	void Submitted(uint64_t tick) {
		m_last_tick = std::max(m_last_tick, tick);
		if (m_dump.pending && m_dump.tick == 0) m_dump.tick = tick;
		for (uint32_t i: m_used) m_slots[i].tick = tick;
		m_used.clear();
		if (m_pending_set >= 0) {
			m_held.push_back({m_pending_set, tick});
			m_pending_set = -1;
		}
	}

private:
	struct Slot_ {
		vk::DescriptorSet copy = nullptr, flow = nullptr, transport = nullptr, hud = nullptr;
		uint64_t          tick = 0;
	};

	struct Dump {
		bool                init = false, on = false, pending = false;
		std::string         dir;
		std::vector<double> at;
		size_t              next = 0;
		int                 frames = 3, left = 0, n = 0;
		Buffer              buf;
		uint64_t            tick = 0;
		uint32_t            w = 0, h = 0, fw = 0, fh = 0;
		vk::Format          format = vk::Format::eUndefined;
		vk::DeviceSize      off[6] {};
		vk::DeviceSize      mask_bytes = 0;
		std::string         trigger;          // KYTY_MAKO_FG_DUMP_TRIGGER
		bool                holdout  = false; // KYTY_MAKO_FG_HOLDOUT
		int                 ho_stage = 0;     // the held-out step of the last real frame (see RecordInput)
	} m_dump;
	std::chrono::steady_clock::time_point m_start = std::chrono::steady_clock::now();

	void DumpInit() {
		auto& d = m_dump;
		if (!d.init) {
			d.init = true;
			if (const char* v = EnvL("KYTY_MAKO_FG_DUMP")) {
				d.dir = v;
				d.on  = true;
			}
			if (const char* v = EnvL("KYTY_MAKO_FG_DUMP_TRIGGER")) d.trigger = v;
			if (const char* v = EnvL("KYTY_MAKO_FG_HOLDOUT")) d.holdout = v[0] == '1';
			if (const char* v = EnvL("KYTY_MAKO_FG_DUMP_AT")) {
				for (const char* p = v; *p != '\0';) {
					char*        end = nullptr;
					const double t   = std::strtod(p, &end);
					if (end == p) break;
					d.at.push_back(t);
					p = *end == ',' ? end + 1 : end;
				}
			}
			if (const char* v = EnvL("KYTY_MAKO_FG_DUMP_FRAMES")) d.frames = std::clamp(std::atoi(v), 1, 12);
			if (d.at.empty()) d.at.push_back(90.0);
			std::sort(d.at.begin(), d.at.end());
		}
	}

	// Whether a dump is due now (starts a run of d.frames): the trigger file, else the next of the seconds.
	bool DumpDue() {
		auto& d = m_dump;
		if (d.left > 0) return true;
		if (!d.trigger.empty()) {
			if (std::remove(d.trigger.c_str()) != 0) return false;
			d.left = d.frames;
			std::fprintf(stderr, "[MAKO FG] dump: triggered (%d %s)\n", d.frames, d.holdout ? "held-out frames" : "frames");
			return true;
		}
		const double now = std::chrono::duration<double>(std::chrono::steady_clock::now() - m_start).count();
		while (d.next < d.at.size() && now > d.at[d.next] + 30.0) d.next++;
		if (d.next >= d.at.size() || now < d.at[d.next]) return false;
		d.next++;
		d.left = d.frames;
		return true;
	}

	// The dump's layout at the current sizes and its host-visible buffer. Held out: ref (N+1) first, then a, b, gen;
	// no flow or mask.
	bool DumpAlloc() {
		auto& d  = m_dump;
		d.w      = m_extent.width;
		d.h      = m_extent.height;
		d.fw     = m_flow_w;
		d.fh     = m_flow_h;
		d.format = m_format;
		const vk::DeviceSize img = vk::DeviceSize(d.w) * d.h * 4, flow = d.holdout ? 0 : vk::DeviceSize(d.fw) * d.fh * 32;
		const vk::DeviceSize maskb = d.holdout ? 0 : m_mask.size;
		const vk::DeviceSize first = d.holdout ? img : 0;
		d.off[5]                   = 0;
		d.off[0]                   = first;
		d.off[1]                   = first + img;
		d.off[2]                   = first + 2 * img;
		d.off[3]                   = first + 3 * img;
		d.off[4]                   = first + 3 * img + flow;
		d.mask_bytes               = maskb;
		const vk::DeviceSize total = first + 3 * img + flow + maskb;
		if (d.buf.buffer && d.buf.size < total) FreeBuffer(d.buf);
		if (!d.buf.buffer && (!MakeBuffer(d.buf, total, vk::BufferUsageFlagBits::eTransferDst, true) || d.buf.mapped == nullptr)) {
			std::fprintf(stderr, "[MAKO FG] dump: no host-visible buffer of %llu MiB; dump off\n", static_cast<unsigned long long>(total >> 20u));
			FreeBuffer(d.buf);
			d.on = false;
			return false;
		}
		return true;
	}

	void DumpRecord(vk::CommandBuffer cmd, const FrameRef& output) {
		auto& d = m_dump;
		DumpInit();
		if (!d.on || d.pending || output.view == nullptr) return;
		if (d.holdout) {
			if (d.ho_stage != 2 || d.buf.buffer == nullptr) return; // (the buffer holds N+1 since the last real frame)
		} else if (!DumpDue() || !DumpAlloc()) {
			return;
		}
		const vk::DeviceSize flow = d.holdout ? 0 : vk::DeviceSize(d.fw) * d.fh * 32;
		Barrier(cmd);
		vk::BufferImageCopy c {};
		c.imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1};
		c.imageExtent      = vk::Extent3D {d.w, d.h, 1};
		c.bufferOffset     = d.off[0];
		cmd.copyImageToBuffer(m_hist[m_cur ^ 1u].image.image, vk::ImageLayout::eGeneral, d.buf.buffer, c);
		c.bufferOffset = d.off[1];
		cmd.copyImageToBuffer(m_hist[m_cur].image.image, vk::ImageLayout::eGeneral, d.buf.buffer, c);
		c.bufferOffset = d.off[2];
		cmd.copyImageToBuffer(output.image, vk::ImageLayout::eGeneral, d.buf.buffer, c);
		if (!d.holdout) {
			vk::BufferCopy bc {0, d.off[3], flow};
			cmd.copyBuffer(m_flow.buffer, d.buf.buffer, bc);
			vk::BufferCopy mc {0, d.off[4], d.mask_bytes};
			cmd.copyBuffer(m_mask.buffer, d.buf.buffer, mc);
		}
		vk::MemoryBarrier mb {};
		mb.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
		mb.dstAccessMask = vk::AccessFlagBits::eHostRead;
		cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eHost, {}, mb, {}, {});
		d.pending = true;
		d.tick    = 0;
	}

	// Writes a recorded dump once its submission is done (`wait`: wait for it).
	void DumpWrite(bool wait) {
		auto& d = m_dump;
		if (!d.pending || d.tick == 0) return;
		if (!m_s.IsFree(d.tick)) {
			if (!wait) return;
			m_s.Wait(d.tick);
		}
		d.pending = false;
		(void)vmaInvalidateAllocation(m_g.allocator, d.buf.allocation, 0, VK_WHOLE_SIZE);
		const auto*      base = static_cast<const uint8_t*>(d.buf.mapped);
		const char*      name[6] {"a", "b", "gen", "flow", "mask", "ref"};
		const vk::DeviceSize img = vk::DeviceSize(d.w) * d.h * 4;
		const vk::DeviceSize len[6] {img, img, img, vk::DeviceSize(d.fw) * d.fh * 32, d.mask_bytes, img};
		char             path[512];
		for (int i = 0; i < 6; i++) {
			if (d.holdout ? (i == 3 || i == 4) : i == 5) continue;
			std::snprintf(path, sizeof(path), "%s/mako-%03d-%s.raw", d.dir.c_str(), d.n, name[i]);
			if (FILE* f = std::fopen(path, "wb")) {
				std::fwrite(base + d.off[i], 1, len[i], f);
				std::fclose(f);
			}
		}
		std::snprintf(path, sizeof(path), "%s/mako-%03d.txt", d.dir.c_str(), d.n);
		if (FILE* f = std::fopen(path, "w")) {
			std::fprintf(f, "frame %u %u format %d flow %u %u t 0.5 hud %d holdout %d\n", d.w, d.h, static_cast<int>(d.format), d.fw,
			             d.fh, Hud().on ? 1 : 0, d.holdout ? 1 : 0);
			std::fclose(f);
		}
		std::fprintf(stderr, "[MAKO FG] dump %d written to %s\n", d.n, d.dir.c_str());
		d.n++;
		if (--d.left == 0) FreeBuffer(d.buf);
	}

	// The HUD mask for this frame (hud_now) or, without this frame's HUD-less frame, an empty one (no HUD handling).
	void RecordHud(vk::CommandBuffer cmd, const FrameRef& real, const NativeUpscaler::FgFrame& f, bool hud_now, Slot_& slot) {
		const uint32_t cur = m_state_cur ^ 1u;
		cmd.fillBuffer(m_mask.buffer, 0, VK_WHOLE_SIZE, 0);
		if (hud_now) cmd.fillBuffer(m_state[cur].buffer, 0, VK_WHOLE_SIZE, 0);
		Barrier(cmd);
		if (!hud_now) {
			m_state_valid = false;
			return;
		}
		vk::DescriptorImageInfo  fi {m_sampler, real.view, vk::ImageLayout::eShaderReadOnlyOptimal};
		vk::DescriptorBufferInfo gi {m_guides, 0, VK_WHOLE_SIZE};
		vk::DescriptorBufferInfo pi {m_state[m_state_cur].buffer, 0, VK_WHOLE_SIZE};
		vk::DescriptorBufferInfo ci {m_state[cur].buffer, 0, VK_WHOLE_SIZE};
		vk::DescriptorBufferInfo mi {m_mask.buffer, 0, VK_WHOLE_SIZE};
		std::array<vk::WriteDescriptorSet, 5> w {};
		for (uint32_t i = 0; i < 5; i++) {
			w[i].dstSet          = slot.hud;
			w[i].dstBinding      = i;
			w[i].descriptorCount = 1;
			w[i].descriptorType  = i == 0 ? vk::DescriptorType::eCombinedImageSampler : vk::DescriptorType::eStorageBuffer;
		}
		w[0].pImageInfo  = &fi;
		w[1].pBufferInfo = &gi;
		w[2].pBufferInfo = &pi;
		w[3].pBufferInfo = &ci;
		w[4].pBufferInfo = &mi;
		m_g.device.updateDescriptorSets(w, {});
		const uint32_t wq = (m_extent.width + 3) / 4, w32 = (m_extent.width + 31) / 32;
		struct {
			int32_t  size[2];
			uint32_t hl_offset, hl_pitch, wq, w32, packed10, have_prev;
			float    lo, hi, bit;
			uint32_t pad;
		} pc {{static_cast<int32_t>(m_extent.width), static_cast<int32_t>(m_extent.height)},
		      static_cast<uint32_t>(f.hudless.offset / 4),
		      f.hudless.pitch,
		      wq,
		      w32,
		      m_format == vk::Format::eA2B10G10R10UnormPack32 ? 1u : 0u,
		      m_state_valid ? 1u : 0u,
		      Hud().lo,
		      Hud().hi,
		      Hud().bit,
		      0u};
		cmd.bindPipeline(vk::PipelineBindPoint::eCompute, m_hud_pipeline);
		cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, m_hud_layout, 0, 1, &slot.hud, 0, nullptr);
		cmd.pushConstants(m_hud_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(pc), &pc);
		cmd.dispatch((wq + 15) / 16, (m_extent.height + 3) / 4, 1);
		m_state_cur   = cur;
		m_state_valid = true;
		if (m_hud_frames++ == 0) {
			std::fprintf(stderr,
			             "[MAKO FG] Kyty's runtime: HUD mask from the title's HUD-less frame (KYTY_MAKO_FG_HUD_MASK=1; difference "
			             "%.3f..%.3f, HUD pixels above %.3f)\n",
			             Hud().lo, Hud().hi, Hud().bit);
		}
	}

	void Fail(const char* why) {
		if (!failed) std::fprintf(stderr, "[MAKO FG] Kyty's runtime: %s; frame generation stays off\n", why);
		failed = true;
	}

	static void Barrier(vk::CommandBuffer cmd) {
		vk::MemoryBarrier mb {};
		mb.srcAccessMask = vk::AccessFlagBits::eShaderWrite | vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eTransferWrite;
		mb.dstAccessMask = vk::AccessFlagBits::eShaderWrite | vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eTransferWrite;
		cmd.pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eTransfer,
		                    vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eTransfer, {}, mb, {}, {});
	}

	Slot_& Slot() {
		const uint32_t i = m_next++ % kRing;
		auto&          s = m_slots[i];
		if (s.tick != 0 && !m_s.IsFree(s.tick)) m_s.Wait(s.tick);
		m_used.push_back(i);
		return s;
	}

	void ReleaseGuides(bool all) {
		while (!m_held.empty() && (all || m_held.size() > 3 || m_s.IsFree(m_held.front().second))) {
			if (!m_s.IsFree(m_held.front().second)) m_s.Wait(m_held.front().second);
			NativeUpscaler::FgRelease(m_held.front().first);
			m_held.pop_front();
		}
	}

	bool MakeBuffer(Buffer& b, vk::DeviceSize size, vk::BufferUsageFlags usage, bool host) {
		vk::BufferCreateInfo info {};
		info.size        = size;
		info.usage       = usage;
		info.sharingMode = vk::SharingMode::eExclusive;
		VmaAllocationCreateInfo a {};
		a.usage = host ? VMA_MEMORY_USAGE_AUTO_PREFER_HOST : VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
		if (host) a.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT;
		VmaAllocationInfo r {};
		VkBuffer          vb = VK_NULL_HANDLE;
		if (vmaCreateBuffer(m_g.allocator, reinterpret_cast<const VkBufferCreateInfo*>(&info), &a, &vb, &b.allocation, &r) != VK_SUCCESS) {
			return false;
		}
		b.buffer = vb;
		b.mapped = r.pMappedData;
		b.size   = size;
		return true;
	}
	void FreeBuffer(Buffer& b) {
		if (b.buffer) vmaDestroyBuffer(m_g.allocator, static_cast<VkBuffer>(b.buffer), b.allocation);
		b = {};
	}

	vk::Pipeline MakePipeline(const uint32_t* code, size_t bytes, vk::PipelineLayout layout) {
		vk::ShaderModuleCreateInfo mi {};
		mi.codeSize     = bytes;
		mi.pCode        = code;
		const auto mod  = m_g.device.createShaderModule(mi);
		if (mod.result != vk::Result::eSuccess) return nullptr;
		vk::ComputePipelineCreateInfo pi {};
		pi.stage.stage  = vk::ShaderStageFlagBits::eCompute;
		pi.stage.module = mod.value;
		pi.stage.pName  = "main";
		pi.layout       = layout;
		const auto p    = m_g.device.createComputePipeline(nullptr, pi);
		m_g.device.destroyShaderModule(mod.value);
		return p.result == vk::Result::eSuccess ? p.value : nullptr;
	}

	vk::PipelineLayout MakeLayout(std::initializer_list<vk::DescriptorType> types, uint32_t push, vk::DescriptorSetLayout* set_layout) {
		std::vector<vk::DescriptorSetLayoutBinding> b;
		uint32_t                                    i = 0;
		for (auto t: types) b.push_back({i++, t, 1, vk::ShaderStageFlagBits::eCompute, nullptr});
		vk::DescriptorSetLayoutCreateInfo si {};
		si.bindingCount = static_cast<uint32_t>(b.size());
		si.pBindings    = b.data();
		const auto sl   = m_g.device.createDescriptorSetLayout(si);
		if (sl.result != vk::Result::eSuccess) return nullptr;
		*set_layout = sl.value;
		vk::PushConstantRange pr {vk::ShaderStageFlagBits::eCompute, 0, push};
		vk::PipelineLayoutCreateInfo li {};
		li.setLayoutCount         = 1;
		li.pSetLayouts            = set_layout;
		li.pushConstantRangeCount = 1;
		li.pPushConstantRanges    = &pr;
		const auto l              = m_g.device.createPipelineLayout(li);
		return l.result == vk::Result::eSuccess ? l.value : nullptr;
	}

	void Init() {
		// The package: KYTY_MAKO_FG_PACKAGE, else the model directory beside mako-fg-host, else the folder the Decky
		// plugin downloads MAKO FG's model into when the user accepts its licence
		// ($XDG_DATA_HOME or ~/.local/share, then KytyPS5-Native/mako-fg/model). Kyty never downloads it itself.
		std::string dir;
		if (const char* p = EnvL("KYTY_MAKO_FG_PACKAGE")) {
			dir = p;
		} else if (const char* h = EnvL("KYTY_MAKO_FG_HOST")) {
			dir = h;
			dir = dir.substr(0, dir.find_last_of('/') + 1) + "model";
		} else if (const char* x = EnvL("XDG_DATA_HOME"); x != nullptr && x[0] == '/') {
			dir = std::string(x) + "/KytyPS5-Native/mako-fg/model";
		} else if (const char* home = EnvL("HOME"); home != nullptr && home[0] == '/') {
			dir = std::string(home) + "/.local/share/KytyPS5-Native/mako-fg/model";
		} else {
			Fail("KYTY_MAKO_FG_PACKAGE is not set (the directory with MAKO FG's transport.spv and weights.bin)");
			return;
		}
		std::vector<uint8_t> spv, wb;
		std::string          why;
		if (!ReadFile(dir + "/transport.spv", &spv) || spv.size() % 4 != 0 || !ReadFile(dir + "/weights.bin", &wb)) {
			Fail(("cannot read transport.spv and weights.bin in " + dir + " (set KYTY_MAKO_FG_PACKAGE, or download MAKO FG's model on the Decky plugin's Setup tab)").c_str());
			return;
		}
		std::vector<float> weights;
		if (!ParseWeights(wb, &weights, &why)) {
			Fail(("weights.bin: " + why).c_str());
			return;
		}
		std::vector<uint32_t> sdr(spv.size() / 4);
		std::memcpy(sdr.data(), spv.data(), spv.size());
		if (sdr.empty() || sdr[0] != 0x07230203u) {
			Fail("transport.spv is not SPIR-V");
			return;
		}
		std::vector<uint32_t> hdr = sdr;
		const int             patched = PatchStorageFormat(&hdr, 11 /* Rgb10A2 */);
		if (patched != 1) {
			Fail("transport.spv: not the storage image this runtime knows (MAKO FG V1.33)");
			return;
		}
		std::fprintf(stderr,
		             "[MAKO FG] Kyty's runtime (KYTY_MAKO_FG_RUNTIME=kyty): MAKO FG by Eugenio Segala, CC BY-NC 4.0 "
		             "(https://creativecommons.org/licenses/by-nc/4.0/); transport.spv (%zu bytes, fnv %08x) and weights.bin (211 "
		             "weights, fnv %08x) from %s. Changed: transport.spv's output image format for HDR10. Motion: the title's "
		             "motion vectors (Kyty); no HUD mask, no camera-motion model\n",
		             spv.size(), Fnv(spv), Fnv(wb), dir.c_str());

		// Objects that do not depend on the frame size.
		vk::SamplerCreateInfo si {};
		si.magFilter     = vk::Filter::eNearest;
		si.minFilter     = vk::Filter::eNearest;
		si.addressModeU  = vk::SamplerAddressMode::eClampToEdge;
		si.addressModeV  = vk::SamplerAddressMode::eClampToEdge;
		si.addressModeW  = vk::SamplerAddressMode::eClampToEdge;
		const auto smp   = m_g.device.createSampler(si);
		if (smp.result != vk::Result::eSuccess) return Fail("sampler");
		m_sampler = smp.value;
		using T   = vk::DescriptorType;
		m_copy_layout      = MakeLayout({T::eCombinedImageSampler, T::eStorageImage}, 12, &m_copy_set_layout);
		m_flow_layout      = MakeLayout({T::eStorageBuffer, T::eStorageBuffer}, 44, &m_flow_set_layout);
		m_transport_layout = MakeLayout({T::eStorageImage, T::eStorageBuffer, T::eCombinedImageSampler, T::eCombinedImageSampler,
		                                 T::eStorageBuffer, T::eStorageBuffer, T::eStorageBuffer},
		                                36, &m_transport_set_layout);
		m_hud_layout = MakeLayout({T::eCombinedImageSampler, T::eStorageBuffer, T::eStorageBuffer, T::eStorageBuffer, T::eStorageBuffer}, 48,
		                          &m_hud_set_layout);
		if (!m_copy_layout || !m_flow_layout || !m_transport_layout || !m_hud_layout) return Fail("pipeline layouts");
		m_copy_pipeline = MakePipeline(kMakoCopySpv, sizeof(kMakoCopySpv), m_copy_layout);
		m_flow_pipeline = MakePipeline(kMakoFlowSpv, sizeof(kMakoFlowSpv), m_flow_layout);
		m_hud_pipeline  = MakePipeline(kMakoHudSpv, sizeof(kMakoHudSpv), m_hud_layout);
		m_transport_sdr = MakePipeline(sdr.data(), sdr.size() * 4, m_transport_layout);
		m_transport_hdr = MakePipeline(hdr.data(), hdr.size() * 4, m_transport_layout);
		if (!m_copy_pipeline || !m_flow_pipeline || !m_transport_sdr || !m_transport_hdr || !m_hud_pipeline) return Fail("pipelines");

		std::array<vk::DescriptorPoolSize, 3> sizes {{{T::eCombinedImageSampler, kRing * 4},
		                                              {T::eStorageImage, kRing * 2},
		                                              {T::eStorageBuffer, kRing * 10}}};
		vk::DescriptorPoolCreateInfo pi {};
		pi.maxSets       = kRing * 4;
		pi.poolSizeCount = static_cast<uint32_t>(sizes.size());
		pi.pPoolSizes    = sizes.data();
		const auto pool  = m_g.device.createDescriptorPool(pi);
		if (pool.result != vk::Result::eSuccess) return Fail("descriptor pool");
		m_pool = pool.value;
		for (auto& s: m_slots) {
			std::array<vk::DescriptorSetLayout, 4> l {m_copy_set_layout, m_flow_set_layout, m_transport_set_layout, m_hud_set_layout};
			vk::DescriptorSetAllocateInfo          ai {};
			ai.descriptorPool     = m_pool;
			ai.descriptorSetCount = 4;
			ai.pSetLayouts        = l.data();
			auto sets             = m_g.device.allocateDescriptorSets(ai);
			if (sets.result != vk::Result::eSuccess) return Fail("descriptor sets");
			s.copy      = sets.value[0];
			s.flow      = sets.value[1];
			s.transport = sets.value[2];
			s.hud       = sets.value[3];
		}
		if (!MakeBuffer(m_weights, 212 * 4, vk::BufferUsageFlagBits::eStorageBuffer, true) || m_weights.mapped == nullptr) {
			return Fail("weights buffer");
		}
		std::memset(m_weights.mapped, 0, 212 * 4);
		std::memcpy(m_weights.mapped, weights.data(), 211 * 4);
		(void)vmaFlushAllocation(m_g.allocator, m_weights.allocation, 0, VK_WHOLE_SIZE);
		if (!MakeBuffer(m_params, 2048, vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eTransferDst, false)) {
			return Fail("parameter buffer");
		}
	}

	bool EnsureTargets(const FrameRef& real) {
		if (real.format != vk::Format::eR8G8B8A8Unorm && real.format != vk::Format::eA2B10G10R10UnormPack32) {
			Fail(("frames in Vulkan format " + std::to_string(static_cast<int>(real.format)) +
			      " (this runtime takes R8G8B8A8 and A2B10G10R10)")
			         .c_str());
			return false;
		}
		if (m_hist[0].view && real.extent == m_extent && real.format == m_format) return true;
		if (m_last_tick != 0) m_s.Wait(m_last_tick);
		FreeTargets();
		m_extent = real.extent;
		m_format = real.format;
		for (auto& h: m_hist) {
			vk::ImageCreateInfo ci {};
			ci.imageType     = vk::ImageType::e2D;
			ci.extent        = vk::Extent3D {m_extent.width, m_extent.height, 1};
			ci.mipLevels     = 1;
			ci.arrayLayers   = 1;
			ci.format        = m_format;
			ci.tiling        = vk::ImageTiling::eOptimal;
			ci.initialLayout = vk::ImageLayout::eUndefined;
			ci.usage         = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferSrc;
			ci.sharingMode   = vk::SharingMode::eExclusive;
			ci.samples       = vk::SampleCountFlagBits::e1;
			if (!m_g.CreateImage(ci, h.image)) {
				Fail("history images");
				return false;
			}
			vk::ImageViewCreateInfo vi {};
			vi.image            = h.image.image;
			vi.viewType         = vk::ImageViewType::e2D;
			vi.format           = m_format;
			vi.subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
			const auto v        = m_g.device.createImageView(vi);
			if (v.result != vk::Result::eSuccess) {
				Fail("history views");
				return false;
			}
			h.view = v.value;
		}
		// Mask: a byte plane and two bit planes at the frame size (all zero: no HUD handling).
		const vk::DeviceSize w4 = (m_extent.width + 3) / 4, w32 = (m_extent.width + 31) / 32;
		const vk::DeviceSize words = w4 * m_extent.height + 2 * m_extent.height * w32;
		if (!MakeBuffer(m_mask, words * 4, vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eTransferDst, false)) {
			Fail("mask buffer");
			return false;
		}
		// The HUD mask's state (two planes of the frame size, about 9 MiB each at 4K): only for a title whose profile names a
		// HUD-less frame (NativeUpscaler::FgHasHudless); without one the mask could never be made (RecordHud keeps it
		// empty with hud_now false, and hud_now needs m_state[0]).
		if (Hud().on && NativeUpscaler::FgHasHudless()) {
			const vk::DeviceSize state_words = w4 * m_extent.height + m_extent.height * w32;
			for (auto& b: m_state) {
				if (!MakeBuffer(b, state_words * 4, vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eTransferDst, false)) {
					Fail("HUD mask state buffers");
					return false;
				}
			}
		}
		m_state_valid = false;
		m_need_clear = true;
		m_prev_valid = false;
		m_layout_set = false;
		std::fprintf(stderr, "[MAKO FG] Kyty's runtime: frames %ux%u (%s), history and mask %.1f MiB\n", m_extent.width, m_extent.height,
		             m_format == vk::Format::eA2B10G10R10UnormPack32 ? "HDR10" : "SDR",
		             static_cast<double>(2 * m_extent.width * m_extent.height * 4 + words * 4) / 1048576.0);
		return true;
	}

	bool EnsureFlow(uint32_t w, uint32_t h) {
		const vk::DeviceSize need = vk::DeviceSize(w) * h * 8 * 4;
		if (m_flow.buffer && m_flow.size >= need) return true;
		if (m_last_tick != 0) m_s.Wait(m_last_tick);
		FreeBuffer(m_flow);
		if (!MakeBuffer(m_flow, need, vk::BufferUsageFlagBits::eStorageBuffer, false)) {
			Fail("flow buffer");
			return false;
		}
		return true;
	}

	bool EnsureGuideBuffer(const NativeUpscaler::FgFrame& frame) {
		uint64_t size = 0;
		const uint64_t gen = frame.buffer_generation;
		const int fd = NativeUpscaler::FgBufferFd(frame, &size);
		if (fd < 0) return false;
		if (m_guides && gen == m_guides_gen) {
#if defined(__linux__)
			::close(fd);
#endif
			return true;
		}
		if (!m_g.dma_buf_import_enabled) {
#if defined(__linux__)
			::close(fd);
#endif
			Fail("the Vulkan device cannot import the guide buffer (DMA-BUF)");
			return false;
		}
		if (m_last_tick != 0) m_s.Wait(m_last_tick);
		FreeGuides();
		vk::ExternalMemoryBufferCreateInfo ext {};
		ext.handleTypes = vk::ExternalMemoryHandleTypeFlagBits::eDmaBufEXT;
		vk::BufferCreateInfo info {};
		info.pNext       = &ext;
		info.size        = size;
		info.usage       = vk::BufferUsageFlagBits::eStorageBuffer;
		info.sharingMode = vk::SharingMode::eExclusive;
		const auto b     = m_g.device.createBuffer(info);
		bool       ok    = b.result == vk::Result::eSuccess;
		vk::MemoryRequirements req {};
		uint32_t               types = 0;
		if (ok) {
			req              = m_g.device.getBufferMemoryRequirements(b.value);
			const auto props = m_g.device.getMemoryFdPropertiesKHR(vk::ExternalMemoryHandleTypeFlagBits::eDmaBufEXT, fd);
			types            = props.result == vk::Result::eSuccess ? props.value.memoryTypeBits & req.memoryTypeBits : 0u;
			ok               = types != 0;
		}
		if (!ok) {
#if defined(__linux__)
			::close(fd);
#endif
			if (b.result == vk::Result::eSuccess) m_g.device.destroyBuffer(b.value);
			Fail("guide buffer import");
			return false;
		}
		vk::ImportMemoryFdInfoKHR imp {};
		imp.handleType = vk::ExternalMemoryHandleTypeFlagBits::eDmaBufEXT;
		imp.fd         = fd; // owned by the import from here
		vk::MemoryAllocateInfo ai {};
		ai.pNext           = &imp;
		ai.allocationSize  = req.size;
		ai.memoryTypeIndex = static_cast<uint32_t>(std::countr_zero(types));
		const auto mem     = m_g.device.allocateMemory(ai);
		if (mem.result != vk::Result::eSuccess) {
#if defined(__linux__)
			::close(fd);
#endif
			m_g.device.destroyBuffer(b.value);
			Fail("guide buffer memory");
			return false;
		}
		if (m_g.device.bindBufferMemory(b.value, mem.value, 0) != vk::Result::eSuccess) {
			m_g.device.freeMemory(mem.value);
			m_g.device.destroyBuffer(b.value);
			Fail("guide buffer bind");
			return false;
		}
		m_guides       = b.value;
		m_guides_mem   = mem.value;
		m_guides_gen   = gen;
		std::fprintf(stderr, "[MAKO FG] Kyty's runtime: guide buffer imported (%llu MiB)\n", static_cast<unsigned long long>(size >> 20u));
		return true;
	}

	void FreeGuides() {
		if (m_guides) m_g.device.destroyBuffer(m_guides);
		if (m_guides_mem) m_g.device.freeMemory(m_guides_mem);
		m_guides     = nullptr;
		m_guides_mem = nullptr;
	}

	void FreeTargets() {
		for (auto& h: m_hist) {
			if (h.view) m_g.device.destroyImageView(h.view);
			h.view = nullptr;
			if (h.image.image) m_g.DeleteImage(h.image);
		}
		FreeBuffer(m_mask);
		for (auto& b: m_state) FreeBuffer(b);
	}

	void Destroy() {
		if (m_last_tick != 0) m_s.Wait(m_last_tick);
		DumpWrite(true);
		FreeBuffer(m_dump.buf);
		ReleaseGuides(true);
		if (m_pending_set >= 0) NativeUpscaler::FgRelease(m_pending_set);
		FreeTargets();
		FreeBuffer(m_flow);
		FreeBuffer(m_weights);
		FreeBuffer(m_params);
		FreeGuides();
		for (auto p: {m_copy_pipeline, m_flow_pipeline, m_transport_sdr, m_transport_hdr, m_hud_pipeline}) {
			if (p) m_g.device.destroyPipeline(p);
		}
		for (auto l: {m_copy_layout, m_flow_layout, m_transport_layout, m_hud_layout}) {
			if (l) m_g.device.destroyPipelineLayout(l);
		}
		for (auto l: {m_copy_set_layout, m_flow_set_layout, m_transport_set_layout, m_hud_set_layout}) {
			if (l) m_g.device.destroyDescriptorSetLayout(l);
		}
		if (m_pool) m_g.device.destroyDescriptorPool(m_pool);
		if (m_sampler) m_g.device.destroySampler(m_sampler);
	}

	GraphicContext&   m_g;
	CommandScheduler& m_s;

	vk::Sampler             m_sampler = nullptr;
	vk::DescriptorSetLayout m_copy_set_layout = nullptr, m_flow_set_layout = nullptr, m_transport_set_layout = nullptr;
	vk::PipelineLayout      m_copy_layout = nullptr, m_flow_layout = nullptr, m_transport_layout = nullptr;
	vk::Pipeline            m_copy_pipeline = nullptr, m_flow_pipeline = nullptr, m_transport_sdr = nullptr, m_transport_hdr = nullptr;
	vk::DescriptorSetLayout m_hud_set_layout = nullptr;
	vk::PipelineLayout      m_hud_layout     = nullptr;
	vk::Pipeline            m_hud_pipeline   = nullptr;
	std::array<Buffer, 2>   m_state {};
	uint32_t                m_state_cur   = 0;
	bool                    m_state_valid = false;
	uint64_t                m_hud_frames = 0, m_hud_missed = 0;
	vk::DescriptorPool      m_pool = nullptr;
	std::array<Slot_, kRing> m_slots {};
	uint32_t                m_next = 0;
	std::vector<uint32_t>   m_used;

	std::array<History, 2> m_hist {};
	vk::Extent2D           m_extent {};
	vk::Format             m_format = vk::Format::eUndefined;
	uint32_t               m_cur    = 0;
	bool                   m_prev_valid = false, m_schedule = false, m_flow_ok = false, m_need_clear = false, m_layout_set = false;

	Buffer   m_weights, m_params, m_mask, m_flow;
	uint32_t m_flow_w = 0, m_flow_h = 0;

	vk::Buffer       m_guides     = nullptr;
	vk::DeviceMemory m_guides_mem = nullptr;
	uint64_t         m_guides_gen = 0;
	uint64_t         m_last_seq   = 0;
	int              m_pending_set = -1;
	std::deque<std::pair<int, uint64_t>> m_held;

	uint64_t m_last_tick = 0, m_generated = 0, m_missed = 0;
};

void LocalDeleter::operator()(Local* p) const {
	delete p;
}
LocalPtr MakeLocal(GraphicContext& graphics, CommandScheduler& scheduler) {
	return LocalPtr(new Local(graphics, scheduler));
}
bool LocalFailed(const Local& l) {
	return l.failed;
}
void LocalReset(Local& l) {
	l.Reset();
}
bool LocalRecordInput(Local& l, vk::CommandBuffer command, const FrameRef& real, SubmitInfo* submit) {
	return l.RecordInput(command, real, submit);
}
bool LocalSchedule(Local& l) {
	return l.Schedule();
}
void LocalRecordOutput(Local& l, vk::CommandBuffer command, const FrameRef& output, SubmitInfo* submit) {
	l.RecordOutput(command, output, submit);
}
void LocalSubmitted(Local& l, uint64_t tick) {
	l.Submitted(tick);
}

#else // the guide buffer is a DMA-BUF: Linux only

LocalPtr MakeLocal(GraphicContext& /*graphics*/, CommandScheduler& /*scheduler*/) {
	return nullptr;
}
bool LocalFailed(const Local& /*l*/) {
	return true;
}
void LocalReset(Local& /*l*/) {}
bool LocalRecordInput(Local& /*l*/, vk::CommandBuffer /*command*/, const FrameRef& /*real*/, SubmitInfo* /*submit*/) {
	return false;
}
bool LocalSchedule(Local& /*l*/) {
	return false;
}
void LocalRecordOutput(Local& /*l*/, vk::CommandBuffer /*command*/, const FrameRef& /*output*/, SubmitInfo* /*submit*/) {}
void LocalSubmitted(Local& /*l*/, uint64_t /*tick*/) {}

#endif

} // namespace Libs::Graphics::MakoFrameGen

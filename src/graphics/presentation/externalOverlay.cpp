#include "graphics/presentation/externalOverlay.h"

#include "gpu_blit_shaders/gpu_blit_fs_triangle_spv.h"
#include "gpu_blit_shaders/gpu_video_out_external_spv.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/commandScheduler.h"
#include "graphics/host_gpu/renderer/masterSemaphore.h"
#include "graphics/presentation/externalOverlayLayout.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <mutex>
#include <pthread.h>
#include <thread>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace Libs::Graphics {

namespace {

using namespace ExternalOverlayLayout;

constexpr size_t kFileBytes = static_cast<size_t>(kHeaderBytes) + kPictureBytes;

const char* ShmPath() {
	static const char* const path = [] {
		const char* v = std::getenv("KYTY_EXTERNAL_OVERLAY_SHM");
		return v != nullptr && v[0] == '/' ? v : nullptr;
	}();
	return path;
}

double NowSec() {
	return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// One mapping of the writer's file. The writer makes a new file for each run (Vice Suite's loader removes one a
// killed game left behind), so a newer file replaces it; whoever still copies from the old one keeps it mapped.
struct MappedFile {
	const uint8_t* base = nullptr;
	dev_t          dev  = 0;
	ino_t          ino  = 0;
	~MappedFile() {
		if (base != nullptr) munmap(const_cast<uint8_t*>(base), kFileBytes);
	}
	[[nodiscard]] const Header& header() const { return *reinterpret_cast<const Header*>(base); }
	[[nodiscard]] const uint8_t* picture() const { return base + kHeaderBytes; }
};

struct Mapping {
	std::mutex                        mutex;
	std::shared_ptr<const MappedFile> file;
	double                            next_check = 0.0;
	uint64_t                          beat       = 0;
	double                            beat_at    = -1e9; // alive once the writer's clock moves after mapping
};

Mapping& TheMapping() {
	static Mapping m;
	return m;
}

// Under m.mutex. Once a second: maps the file if it is there and not the one mapped already.
void CheckFile(Mapping& m, double now) {
	if (now < m.next_check) return;
	m.next_check = now + 1.0;
	struct stat st {};
	if (stat(ShmPath(), &st) != 0 || st.st_size < static_cast<off_t>(kFileBytes)) return;
	if (m.file != nullptr && st.st_dev == m.file->dev && st.st_ino == m.file->ino) return;
	const int fd = open(ShmPath(), O_RDONLY | O_CLOEXEC);
	if (fd < 0) return;
	void* p = mmap(nullptr, kFileBytes, PROT_READ, MAP_SHARED, fd, 0);
	close(fd);
	if (p == MAP_FAILED) return;
	auto file  = std::make_shared<MappedFile>();
	file->base = static_cast<const uint8_t*>(p);
	file->dev  = st.st_dev;
	file->ino  = st.st_ino;
	m.file     = std::move(file);
	m.beat     = m.file->header().beat_ms;
	m.beat_at  = -1e9;
	std::fprintf(stderr, "external overlay: %s mapped (shown by the presenter)\n", ShmPath());
}

struct State {
	std::shared_ptr<const MappedFile> file;
	ExternalOverlayVisual             visual {};
};

State Poll() {
	State s;
	if (ShmPath() == nullptr) return s;
	auto&                       m   = TheMapping();
	const double                now = NowSec();
	std::lock_guard<std::mutex> lock(m.mutex);
	if (m.file == nullptr) CheckFile(m, now);
	if (m.file == nullptr) return s;
	// Holds the mapping while its header is read: CheckFile below may replace m.file (a run killed earlier leaves a
	// file that Vice Suite's loader replaces), and the old file would be unmapped under h.
	const std::shared_ptr<const MappedFile> held = m.file;
	const Header&                           h    = held->header();
	if (h.magic != kMagic || h.width != kWidth || h.height != kHeight || h.picture_offset != kHeaderBytes) {
		CheckFile(m, now);
		return s;
	}
	const uint64_t beat = h.beat_ms;
	if (beat != m.beat) {
		m.beat    = beat;
		m.beat_at = now;
	}
	// The writer polls with the game's frames: three seconds without, it is gone (or a new run has a new file).
	const bool alive = now - m.beat_at < 3.0;
	if (!alive) CheckFile(m, now);
	const uint32_t elements = alive ? (h.live & kAllElements) : 0u;
	s.file   = m.file;
	s.visual = {elements != 0u, h.seq, elements};
	return s;
}

struct Push {
	float    scale_x;
	float    scale_y;
	uint32_t hdr;
	uint32_t pad;
};

} // namespace

ExternalOverlayVisual GetExternalOverlayVisual() noexcept {
	return Poll().visual;
}

struct ExternalOverlay::Impl {
	explicit Impl(GraphicContext& g): graphics(g) {}

	GraphicContext& graphics;
	// Two buffers the GPU reads in turn (Snapshot), host-visible.
	struct Buffer {
		vk::Buffer       buffer   = nullptr;
		vk::DeviceMemory memory   = nullptr;
		uint8_t*         map      = nullptr;
		bool             coherent = true;
		uint64_t         tick     = 0; // the last submission that reads it (under mutex)
	};
	std::array<Buffer, 2> buffers {};
	bool                  buffers_failed = false;

	// Between the worker, which takes pictures (about a millisecond of hashing for the menu, at every one of its
	// frames while it is open), and the present thread, which only picks the newest one up.
	std::mutex                        mutex;
	int                               current        = -1; // the newest picture's buffer
	uint32_t                          published_live = 0;  // its elements
	std::shared_ptr<const MappedFile> published_file;      // the mapping it came from (its rectangles)
	int                               reading        = -1; // picked up for a present whose tick is not known yet
	const MasterSemaphore*            master         = nullptr;

	// Worker only.
	Snapshot          snapshot;
	std::thread       worker;
	std::atomic<bool> stop {false};

	// Present thread only.
	bool                              draw        = false;
	int                               draw_buffer = -1;
	uint32_t                          elements    = 0;
	std::shared_ptr<const MappedFile> file;

	vk::DescriptorSetLayout set_layout      = nullptr;
	vk::PipelineLayout      layout          = nullptr;
	vk::Pipeline            pipeline        = nullptr;
	vk::Format              pipeline_format = vk::Format::eUndefined;

	void Work() {
		pthread_setname_np(pthread_self(), "kyty-ext-overlay");
		uint64_t pictures = 0, tiles = 0, waits = 0, shown = 0;
		double   cpu = 0.0, report_at = NowSec() + 30.0;
		while (!stop.load(std::memory_order_acquire)) {
			const State s = Poll();
			if (!s.visual.live || s.file == nullptr) {
				std::this_thread::sleep_for(std::chrono::milliseconds(20));
				continue;
			}
			bool free[2];
			{
				std::lock_guard<std::mutex> lock(mutex);
				const uint64_t              known = master->KnownGpuTick();
				for (int b = 0; b < 2; b++) free[b] = reading != b && buffers[b].tick <= known;
			}
			const int      target = snapshot.Current() < 0 ? 0 : 1 - snapshot.Current(); // where Update() writes
			uint8_t* const dst[2] = {buffers[0].map, buffers[1].map};
			const double   t0     = NowSec();
			const auto     result = snapshot.Update(s.file->header(), s.file->picture(), dst, free);
			if (result.hashed != 0) cpu += NowSec() - t0;
			if (!free[target]) waits++;
			if (result.copied != 0 && !buffers[target].coherent) {
				vk::MappedMemoryRange range {};
				range.memory = buffers[target].memory;
				range.size   = VK_WHOLE_SIZE;
				(void)graphics.device.flushMappedMemoryRanges(1, &range);
			}
			if (result.published) {
				{
					std::lock_guard<std::mutex> lock(mutex);
					current        = snapshot.Current();
					published_live = snapshot.Live();
					published_file = s.file;
				}
				pictures++;
				tiles += result.copied;
				if (shown++ == 0) {
					std::fprintf(stderr, "external overlay: first picture taken (%u tiles looked at, %u copied, %.2f ms)\n",
					             result.hashed, result.copied, (NowSec() - t0) * 1e3);
				}
			}
			if (NowSec() >= report_at) {
				if (pictures != 0) {
					std::fprintf(stderr,
					             "external overlay: last 30 s: %llu pictures, %llu tiles copied, %.2f ms CPU each (worker thread), "
					             "%llu waits for the GPU\n",
					             static_cast<unsigned long long>(pictures), static_cast<unsigned long long>(tiles),
					             cpu * 1e3 / static_cast<double>(pictures), static_cast<unsigned long long>(waits));
				}
				pictures = tiles = waits = 0;
				cpu       = 0.0;
				report_at = NowSec() + 30.0;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}
	}

	void EnsureWorker(const MasterSemaphore& semaphore) {
		if (worker.joinable()) return;
		master = &semaphore;
		worker = std::thread([this] { Work(); });
	}

	void StopWorker() {
		stop.store(true, std::memory_order_release);
		if (worker.joinable()) worker.join();
	}

	bool MakeBuffer(Buffer& b) {
		auto&                device = graphics.device;
		vk::BufferCreateInfo info {};
		info.size        = kPictureBytes;
		info.usage       = vk::BufferUsageFlagBits::eStorageBuffer;
		info.sharingMode = vk::SharingMode::eExclusive;
		const auto created = device.createBuffer(info);
		if (created.result != vk::Result::eSuccess) return false;
		b.buffer           = created.value;
		const auto  req    = device.getBufferMemoryRequirements(b.buffer);
		const auto& mp     = graphics.physical_device_memory_properties;
		// Written by the CPU, read by the GPU: write-combined system memory first (no snooping on the GPU's reads),
		// then anything host-visible and coherent, then anything host-visible.
		using F                     = vk::MemoryPropertyFlagBits;
		const vk::MemoryPropertyFlags want[3] = {F::eHostVisible | F::eHostCoherent, F::eHostVisible | F::eHostCoherent,
		                                         F::eHostVisible};
		const vk::MemoryPropertyFlags avoid[3] = {F::eHostCached | F::eDeviceLocal, {}, {}};
		uint32_t                      type    = UINT32_MAX;
		for (int pass = 0; pass < 3 && type == UINT32_MAX; pass++) {
			for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
				const auto flags = mp.memoryTypes[i].propertyFlags;
				if ((req.memoryTypeBits & (1u << i)) != 0 && (flags & want[pass]) == want[pass] && !(flags & avoid[pass])) {
					type = i;
					break;
				}
			}
		}
		if (type == UINT32_MAX) return false;
		vk::MemoryAllocateInfo allocate {};
		allocate.allocationSize  = req.size;
		allocate.memoryTypeIndex = type;
		const auto allocated     = device.allocateMemory(allocate);
		if (allocated.result != vk::Result::eSuccess) return false;
		b.memory   = allocated.value;
		b.coherent = static_cast<bool>(mp.memoryTypes[type].propertyFlags & F::eHostCoherent);
		if (device.bindBufferMemory(b.buffer, b.memory, 0) != vk::Result::eSuccess) return false;
		const auto mapped = device.mapMemory(b.memory, 0, VK_WHOLE_SIZE);
		if (mapped.result != vk::Result::eSuccess) return false;
		b.map = static_cast<uint8_t*>(mapped.value);
		return true;
	}

	void FreeBuffer(Buffer& b) {
		auto& device = graphics.device;
		if (b.map != nullptr) device.unmapMemory(b.memory);
		if (b.buffer) device.destroyBuffer(b.buffer);
		if (b.memory) device.freeMemory(b.memory);
		b = {};
	}

	bool EnsureBuffers() {
		if (buffers[0].map != nullptr) return true;
		if (buffers_failed) return false;
		if (!MakeBuffer(buffers[0]) || !MakeBuffer(buffers[1])) {
			FreeBuffer(buffers[0]);
			FreeBuffer(buffers[1]);
			buffers_failed = true;
			std::fprintf(stderr, "external overlay: no host-visible memory for the two %u MiB pictures; not shown\n",
			             kPictureBytes >> 20u);
			return false;
		}
		std::fprintf(stderr, "external overlay: two %u MiB picture buffers ready\n", kPictureBytes >> 20u);
		return true;
	}

	void EnsurePipeline(vk::Format format) {
		auto& device = graphics.device;
		if (pipeline && pipeline_format == format) return;
		if (pipeline) {
			device.destroyPipeline(pipeline, nullptr);
			pipeline = nullptr;
		}
		if (!layout) {
			vk::DescriptorSetLayoutBinding binding {0, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eFragment};
			vk::DescriptorSetLayoutCreateInfo set {};
			set.flags        = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR;
			set.bindingCount = 1;
			set.pBindings    = &binding;
			RequireVulkanSuccess(device.createDescriptorSetLayout(&set, nullptr, &set_layout), "create external overlay descriptor layout");
			const vk::PushConstantRange push {vk::ShaderStageFlagBits::eFragment, 0, sizeof(Push)};
			vk::PipelineLayoutCreateInfo info {};
			info.setLayoutCount         = 1;
			info.pSetLayouts            = &set_layout;
			info.pushConstantRangeCount = 1;
			info.pPushConstantRanges    = &push;
			RequireVulkanSuccess(device.createPipelineLayout(&info, nullptr, &layout), "create external overlay pipeline layout");
		}
		const auto vertex   = CompileSPV(GPU_BLIT_FS_TRIANGLE_SPV, device);
		const auto fragment = CompileSPV(GPU_VIDEO_OUT_EXTERNAL_SPV, device);
		std::array<vk::PipelineShaderStageCreateInfo, 2> stages {};
		stages[0].stage  = vk::ShaderStageFlagBits::eVertex;
		stages[0].module = vertex;
		stages[0].pName  = "main";
		stages[1].stage  = vk::ShaderStageFlagBits::eFragment;
		stages[1].module = fragment;
		stages[1].pName  = "main";
		vk::PipelineVertexInputStateCreateInfo   vertex_input {};
		vk::PipelineInputAssemblyStateCreateInfo assembly {};
		assembly.topology = vk::PrimitiveTopology::eTriangleList;
		vk::PipelineViewportStateCreateInfo viewport {};
		viewport.viewportCount = 1;
		viewport.scissorCount  = 1;
		vk::PipelineRasterizationStateCreateInfo rasterization {};
		rasterization.lineWidth = 1.0f;
		vk::PipelineMultisampleStateCreateInfo multisample {};
		multisample.rasterizationSamples = vk::SampleCountFlagBits::e1;
		vk::PipelineColorBlendAttachmentState attachment {};
		attachment.blendEnable         = VK_TRUE; // premultiplied "over"
		attachment.srcColorBlendFactor = vk::BlendFactor::eOne;
		attachment.dstColorBlendFactor = vk::BlendFactor::eOneMinusSrcAlpha;
		attachment.srcAlphaBlendFactor = vk::BlendFactor::eOne;
		attachment.dstAlphaBlendFactor = vk::BlendFactor::eOneMinusSrcAlpha;
		attachment.colorWriteMask      = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
		                            vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA;
		vk::PipelineColorBlendStateCreateInfo blend {};
		blend.attachmentCount = 1;
		blend.pAttachments    = &attachment;
		const std::array dynamic_states {vk::DynamicState::eViewport, vk::DynamicState::eScissor};
		vk::PipelineDynamicStateCreateInfo dynamic {};
		dynamic.dynamicStateCount = static_cast<uint32_t>(dynamic_states.size());
		dynamic.pDynamicStates    = dynamic_states.data();
		vk::PipelineRenderingCreateInfo rendering {};
		rendering.colorAttachmentCount    = 1;
		rendering.pColorAttachmentFormats = &format;
		vk::GraphicsPipelineCreateInfo create {};
		create.pNext               = &rendering;
		create.stageCount          = static_cast<uint32_t>(stages.size());
		create.pStages             = stages.data();
		create.pVertexInputState   = &vertex_input;
		create.pInputAssemblyState = &assembly;
		create.pViewportState      = &viewport;
		create.pRasterizationState = &rasterization;
		create.pMultisampleState   = &multisample;
		create.pColorBlendState    = &blend;
		create.pDynamicState       = &dynamic;
		create.layout              = layout;
		RequireVulkanSuccess(device.createGraphicsPipelines(nullptr, 1, &create, nullptr, &pipeline), "create external overlay pipeline");
		device.destroyShaderModule(fragment, nullptr);
		device.destroyShaderModule(vertex, nullptr);
		pipeline_format = format;
	}

	void ReleasePipeline() {
		auto& device = graphics.device;
		if (pipeline) device.destroyPipeline(pipeline, nullptr);
		if (layout) device.destroyPipelineLayout(layout, nullptr);
		if (set_layout) device.destroyDescriptorSetLayout(set_layout, nullptr);
		pipeline   = nullptr;
		layout     = nullptr;
		set_layout = nullptr;
	}
};

ExternalOverlay::ExternalOverlay(GraphicContext& graphics): m_impl(std::make_unique<Impl>(graphics)) {}

ExternalOverlay::~ExternalOverlay() {
	m_impl->StopWorker();
	m_impl->ReleasePipeline();
	m_impl->FreeBuffer(m_impl->buffers[0]);
	m_impl->FreeBuffer(m_impl->buffers[1]);
}

bool ExternalOverlay::Configured() noexcept {
	return ShmPath() != nullptr;
}

bool ExternalOverlay::Prepare(CommandScheduler& scheduler) {
	auto& i = *m_impl;
	i.draw  = false;
	const State s = Poll();
	if (!s.visual.live || s.file == nullptr || !i.EnsureBuffers()) return false;
	i.EnsureWorker(scheduler.GetMasterSemaphore());
	std::lock_guard<std::mutex> lock(i.mutex);
	for (const auto& b: i.buffers) {
		if (b.tick != 0) (void)scheduler.IsFree(b.tick); // keeps the GPU tick the worker reads up to date
	}
	// What shows now and what the newest picture holds: an element that has just appeared waits for its picture.
	i.elements = i.current >= 0 ? (i.published_live & s.visual.elements) : 0u;
	if (i.elements == 0u) {
		i.reading = -1;
		return false;
	}
	i.reading     = i.current;
	i.draw_buffer = i.current;
	i.file        = i.published_file;
	i.draw        = true;
	return true;
}

void ExternalOverlay::Record(vk::CommandBuffer command, vk::ImageView target, vk::Extent2D extent, vk::Format format,
                             bool hdr) {
	auto& i = *m_impl;
	if (!i.draw || extent.width == 0 || extent.height == 0) return;
	i.EnsurePipeline(format);
	const vk::DescriptorBufferInfo info {i.buffers[i.draw_buffer].buffer, 0, kPictureBytes};
	vk::WriteDescriptorSet         write {};
	write.dstBinding      = 0;
	write.descriptorCount = 1;
	write.descriptorType  = vk::DescriptorType::eStorageBuffer;
	write.pBufferInfo     = &info;
	command.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, i.layout, 0, 1, &write);
	const bool native = extent.width == kWidth && extent.height == kHeight;
	const Push push {native ? 1.0f : static_cast<float>(kWidth) / static_cast<float>(extent.width),
	                 native ? 1.0f : static_cast<float>(kHeight) / static_cast<float>(extent.height), hdr ? 1u : 0u, 0u};
	command.pushConstants(i.layout, vk::ShaderStageFlagBits::eFragment, 0, sizeof(push), &push);
	command.bindPipeline(vk::PipelineBindPoint::eGraphics, i.pipeline);
	vk::RenderingAttachmentInfo attachment {};
	attachment.imageView   = target;
	attachment.imageLayout = vk::ImageLayout::eColorAttachmentOptimal;
	attachment.loadOp      = vk::AttachmentLoadOp::eLoad;
	attachment.storeOp     = vk::AttachmentStoreOp::eStore;
	vk::RenderingInfo rendering {};
	rendering.renderArea.extent    = extent;
	rendering.layerCount           = 1;
	rendering.colorAttachmentCount = 1;
	rendering.pColorAttachments    = &attachment;
	command.beginRendering(&rendering);
	const vk::Viewport viewport {0.0f, 0.0f, static_cast<float>(extent.width), static_cast<float>(extent.height), 0.0f, 1.0f};
	command.setViewport(0, 1, &viewport);
	if (i.file != nullptr) {
		const double sx = static_cast<double>(extent.width) / kWidth, sy = static_cast<double>(extent.height) / kHeight;
		for (uint32_t e = 0; e < kElements; e++) {
			if ((i.elements & (1u << e)) == 0u) continue;
			const Rect r = Clip(i.file->header().rect[e]);
			if (r.w == 0 || r.h == 0) continue;
			const auto x0 = static_cast<int32_t>(std::floor(r.x * sx)), y0 = static_cast<int32_t>(std::floor(r.y * sy));
			const auto x1 = std::min<int32_t>(static_cast<int32_t>(std::ceil((r.x + r.w) * sx)), static_cast<int32_t>(extent.width));
			const auto y1 = std::min<int32_t>(static_cast<int32_t>(std::ceil((r.y + r.h) * sy)), static_cast<int32_t>(extent.height));
			if (x1 <= x0 || y1 <= y0) continue;
			const vk::Rect2D scissor {{x0, y0}, {static_cast<uint32_t>(x1 - x0), static_cast<uint32_t>(y1 - y0)}};
			command.setScissor(0, 1, &scissor);
			command.draw(3, 1, 0, 0);
		}
	}
	command.endRendering();
}

void ExternalOverlay::Submitted(uint64_t tick) {
	auto&                       i = *m_impl;
	std::lock_guard<std::mutex> lock(i.mutex);
	if (i.reading >= 0) {
		i.buffers[i.reading].tick = tick;
		i.reading                 = -1;
	}
}

void ExternalOverlay::ReleaseVulkan() {
	m_impl->ReleasePipeline();
}

} // namespace Libs::Graphics

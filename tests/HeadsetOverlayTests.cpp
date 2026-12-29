// Kyty's menu on its way to a headset app (graphics/presentation/headsetOverlay.cpp), as it is, with a made-up GPU that can be late and an app that keeps what
// it is sent.
#include "graphics/presentation/headsetOverlay.cpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <vector>

VULKAN_HPP_DEFAULT_DISPATCH_LOADER_DYNAMIC_STORAGE

namespace {

#define CHECK(x)                                                                                                       \
	do {                                                                                                               \
		if (!(x)) {                                                                                                    \
			std::printf("HeadsetOverlayTests.cpp:%d: failed: %s\n", __LINE__, #x);                                     \
			std::fflush(stdout);                                                                                       \
			std::_Exit(1);                                                                                             \
		}                                                                                                              \
	} while (false)

std::atomic<uint64_t> g_gpu_done {0}; // the tick the GPU has come to
std::atomic<int>      g_objects {0};  // images, views and buffers that exist
std::atomic_bool      g_menu {false}; // the menu is open

bool Within(int ms, const std::function<bool()>& test) {
	for (const auto end = Libs::Vr::NowUs() + int64_t {ms} * 1000; Libs::Vr::NowUs() < end;) {
		if (test()) {
			return true;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	return test();
}

} // namespace

namespace Libs::Graphics {
MasterSemaphore::MasterSemaphore(GraphicContext& graphics, bool): m_graphics(graphics), m_shared(false) {}
MasterSemaphore::~MasterSemaphore() = default;
void MasterSemaphore::Refresh() { m_gpu_tick = g_gpu_done.load(); }
bool GraphicContext::CreateImage(const vk::ImageCreateInfo& info, VulkanImage& image) {
	image.image  = vk::Image(reinterpret_cast<VkImage>(uintptr_t {1}));
	image.extent = info.extent;
	g_objects++;
	return true;
}
void GraphicContext::DeleteImage(VulkanImage& image) {
	image.image = nullptr;
	g_objects--;
}
SystemOverlayVisualState GetSystemOverlayVisualState() noexcept { return {g_menu, 0}; }
bool                     PerformanceOverlayEnabled() noexcept { return false; }
} // namespace Libs::Graphics

namespace Libs::Vr {
bool OpenXrSwitchedOn() { return true; }
} // namespace Libs::Vr

VMA_CALL_PRE VkResult VMA_CALL_POST vmaCreateBuffer(VmaAllocator, const VkBufferCreateInfo* info, const VmaAllocationCreateInfo*, VkBuffer* buffer, VmaAllocation*, VmaAllocationInfo* mapped) {
	mapped->pMappedData = std::calloc(1, info->size);
	*buffer             = reinterpret_cast<VkBuffer>(mapped->pMappedData);
	g_objects++;
	return VK_SUCCESS;
}
VMA_CALL_PRE void VMA_CALL_POST vmaDestroyBuffer(VmaAllocator, VkBuffer buffer, VmaAllocation) {
	std::free(reinterpret_cast<void*>(buffer));
	g_objects--;
}
VMA_CALL_PRE VkResult VMA_CALL_POST vmaInvalidateAllocation(VmaAllocator, VmaAllocation, VkDeviceSize, VkDeviceSize) { return VK_SUCCESS; }

namespace {

using namespace Libs::Vr;

// The app: what it shows.
class App: public Link::Host {
public:
	bool Accept(Link::Hello&, const std::atomic_bool&) override { return false; }
	bool MakeImages(uint32_t, uint32_t, Libs::Graphics::VulkanImage* const (&)[SLOTS]) override { return false; }
	void Listen(const std::function<void(const Link::State&)>&) override {}
	bool WaitReceived(uint64_t) override { return false; }
	bool Send(int, Link::Picture&, std::span<const uint16_t>, uint32_t) override { return false; }
	bool SendVibrate(const Link::Vibrate&) override { return false; }
	bool SendSound(uint32_t, std::span<const int16_t>) override { return false; }
	void Hang() override {}
	void Close(Libs::Graphics::VulkanImage* const (&)[SLOTS]) override {}
	bool SendOverlay(const Link::Overlay& o, std::span<const uint8_t> code) override {
		std::lock_guard lock(m_mutex);
		CHECK(o.number == ++m_number);
		if (o.width == 0) {
			CHECK(m_width != 0 && code.empty()); // (said once)
			m_width = 0;
			return true;
		}
		if (o.width != m_width) {
			CHECK(o.part_width == o.width && o.part_height == o.height); // the first is the whole
			m_width = o.width;
			m_pixels.assign(size_t {o.width} * o.height * 4, 0);
		}
		CHECK(Link::DecodeOverlay(code, o.part_width, o.part_height, m_pixels.data() + (size_t {o.y} * o.width + o.x) * 4, size_t {o.width} * 4));
		return true;
	}
	bool Shows(uint8_t what) { // every pixel
		std::lock_guard lock(m_mutex);
		return m_width != 0 && std::all_of(m_pixels.begin(), m_pixels.end(), [what](uint8_t v) { return v == what; });
	}
	bool ShowsNothing() {
		std::lock_guard lock(m_mutex);
		return m_width == 0;
	}
	uint64_t Messages() {
		std::lock_guard lock(m_mutex);
		return m_number;
	}

private:
	std::mutex           m_mutex;
	uint32_t             m_width  = 0;
	uint64_t             m_number = 0;
	std::vector<uint8_t> m_pixels;
};

struct Bench {
	Libs::Graphics::GraphicContext  graphics;
	Libs::Graphics::MasterSemaphore semaphore {graphics};
	App                             app;
	HeadsetOverlay                  overlay {graphics, app};
	uint64_t                        tick = g_gpu_done;

	// The present thread's turn with a menu that is filled with `what`. False: no picture was drawn.
	bool Present(uint8_t what) {
		const auto target = overlay.Begin({64, 32});
		if (!target || !overlay.Fresh(what, true)) {
			return false;
		}
		std::memset(reinterpret_cast<void*>(static_cast<VkBuffer>(target->buffer)), what, 64 * 32 * 4);
		overlay.Submitted(semaphore, ++tick);
		return true;
	}
	bool Draws(uint8_t what) {
		return Within(1000, [&] { return Present(what); });
	}
};

// The GPU is on time: the menu is shown, stays while it does not change, and goes when it closes, with its memory.
void OnTime() {
	Bench b;
	g_menu = true;
	CHECK(b.Draws(10));
	g_gpu_done = b.tick;
	CHECK(Within(1000, [&] { return b.app.Shows(10); }));
	CHECK(!Within(200, [&] { return b.Present(10); })); // (nothing new)
	CHECK(b.Draws(11));
	g_gpu_done = b.tick;
	CHECK(Within(1000, [&] { return b.app.Shows(11); }) && g_objects == 3);
	g_menu = false;
	b.overlay.Nothing();
	CHECK(Within(1000, [&] { return b.app.ShowsNothing() && g_objects == 0; }));
	b.overlay.Stop();
}

// It is late by more than 2 s: what the app shows is taken away and does not stand there, and all goes on when the GPU is back.
void Late() {
	Bench b;
	g_menu = true;
	CHECK(b.Draws(20));
	g_gpu_done = b.tick;
	CHECK(Within(1000, [&] { return b.app.Shows(20); }));
	CHECK(b.Draws(21));
	CHECK(!Within(1500, [&] { return b.app.ShowsNothing(); })); // (a slow moment is no reason)
	CHECK(Within(1500, [&] { return b.app.ShowsNothing(); }) && g_objects == 3);
	CHECK(!b.Present(22)); // the GPU still has the only picture
	g_gpu_done = b.tick;
	CHECK(b.Draws(21)); // the menu has not changed since: it is shown again nevertheless
	g_gpu_done = b.tick;
	CHECK(Within(1000, [&] { return b.app.Shows(21); }));
	// Late again, and the menu closes meanwhile: nothing comes back.
	CHECK(b.Draws(23));
	CHECK(Within(3000, [&] { return b.app.ShowsNothing(); }));
	g_menu = false;
	b.overlay.Nothing();
	const auto messages = b.app.Messages();
	g_gpu_done          = b.tick;
	CHECK(Within(1000, [&] { return g_objects == 0; }) && b.app.ShowsNothing() && b.app.Messages() == messages);
	b.overlay.Stop();
}

// It never comes back: the connection can end all the same, and the memory it may still write to stays.
void Hung() {
	auto b = std::make_unique<Bench>();
	g_menu = true;
	CHECK(b->Draws(30));
	std::this_thread::sleep_for(std::chrono::milliseconds(2300));
	const auto start = NowUs();
	b->overlay.Stop();
	CHECK(NowUs() - start < 3000000 && g_objects == 3);
}

} // namespace

int main() {
	VULKAN_HPP_DEFAULT_DISPATCHER.vkCreateImageView = [](VkDevice, const VkImageViewCreateInfo*, const VkAllocationCallbacks*, VkImageView* view) -> VkResult {
		*view = reinterpret_cast<VkImageView>(uintptr_t {1});
		g_objects++;
		return VK_SUCCESS;
	};
	VULKAN_HPP_DEFAULT_DISPATCHER.vkDestroyImageView = [](VkDevice, VkImageView, const VkAllocationCallbacks*) { g_objects--; };
	OnTime();
	Late();
	Hung();
	std::printf("headset overlay tests passed\n");
	std::fflush(stdout);
	std::_Exit(0);
}

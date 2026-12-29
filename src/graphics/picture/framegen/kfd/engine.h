#pragma once
#include "graphics/picture/framegen/guideFrame.h"
#include <array>
#include <cstdint>
#include <memory>
#include <optional>

namespace Picture::FrameGen::Kfd {

struct Surface {
	uint64_t                va             = 0;
	uint32_t                width          = 0;
	uint32_t                height         = 0;
	bool                    tiled          = false;
	bool                    has_descriptor = false;
	std::array<uint32_t, 8> descriptor {};
};

class SurfaceCache {
public:
	SurfaceCache();
	~SurfaceCache();
	SurfaceCache(const SurfaceCache&)            = delete;
	SurfaceCache& operator=(const SurfaceCache&) = delete;

	std::optional<Surface> Find(uint64_t key, uint32_t width, uint32_t height, bool wait_writer, bool wait_rw);
	std::optional<Surface> Add(uint64_t key, int dmabuf_fd, uint64_t offset, uint32_t width, uint32_t height,
	                           bool wait_writer, bool wait_rw);
	void Clear();

private:
	struct State;
	std::unique_ptr<State> state;
};

class Engine {
public:
	Engine();
	~Engine();
	static bool Available();
	bool Start(uint32_t w, uint32_t h, uint32_t gw, uint32_t gh, uint32_t flags, std::array<float, 3> local);
	bool Run(Surface input, Surface output, const GuideFrame& guides, uint64_t base, bool reset, bool linear);

private:
	struct State;
	std::unique_ptr<State> state;
};

} // namespace Picture::FrameGen::Kfd

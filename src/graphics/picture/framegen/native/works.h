// What the generator has for one kind of frames: its two pipelines and its images. Made as an errand of the stage's thread (madeAside.h), for that compiles
// the shaders; used on PRESENT.
#pragma once
#include "graphics/picture/framegen/fsr3/images.h"
#include "graphics/picture/framegen/fsr3/report.h"

#include <array>
#include <cstdint>
#include <memory>

namespace Picture::FrameGen::NativeMotion {

using Fsr3::GraphicContext;
using Fsr3::OwnedImage;

struct Numbers { // the shaders' push constants
	int32_t size[2] {};
	int32_t guide[2] {};
	float   scale[2] {};
	float   hud_threshold = 0;
	int32_t linear        = 0;
	float   jitter[2] {}, old_jitter[2] {};
	int32_t pitch    = 0;
	int32_t inverted = 0;
	float   light    = 0;
};

class Works {
public:
	struct Wanted {
		vk::Extent2D frame, guides; // the guides': the largest there will be
		vk::Format   format = vk::Format::eUndefined;
	};
	Works(GraphicContext& graphics, std::shared_ptr<Fsr3::Health> health): g_(graphics), health_(std::move(health)) {}
	~Works(); // the GPU is done with it
	Works(const Works&)            = delete;
	Works& operator=(const Works&) = delete;

	[[nodiscard]] bool Make(const Wanted& wanted); // false: Health has the cause
	[[nodiscard]] bool Serves(const Wanted& wanted) const;

	// The pass from both frames into `output`. `turn`: which of the pair is the newer one.
	void Record(vk::CommandBuffer command, unsigned turn, vk::ImageView real, vk::ImageView output, vk::DescriptorBufferInfo motion, const Numbers& numbers) const;

	OwnedImage scene[2], depth[2]; // in turn

private:
	bool MakePipeline(const uint32_t* code, size_t bytes, vk::Pipeline* out);
	bool MakePipelines();
	bool MakeImages();

	GraphicContext&                     g_;
	const std::shared_ptr<Fsr3::Health> health_; // the generator's: that may have gone while this was made
	Wanted                              for_;
	OwnedImage                          cut_;
	vk::ImageView                       scene_view_[2] {}, depth_view_[2] {}, cut_view_ {};
	vk::Sampler                         linear_ {}, nearest_ {};
	vk::DescriptorSetLayout             set_layout_ {};
	vk::PipelineLayout                  layout_ {};
	vk::Pipeline                        classify_ {}, interpolate_ {};
};

} // namespace Picture::FrameGen::NativeMotion

#include "graphics/picture/framegen/native/works.h"

#include "graphics/picture/framegen/native/nativeMotion.spv.h"

namespace Picture::FrameGen::NativeMotion {
namespace {

using L = vk::ImageLayout;

// The shaders' bindings: this frame's scene, the one before, the real frame, the motion in the guide buffer, this depth, the one before; the cut's verdict and
// the output are written.
constexpr uint32_t kBindings = 8;
constexpr uint32_t kMotion   = 3;
constexpr uint32_t kWritten  = 6; // from here on

vk::DescriptorType BindingType(uint32_t binding) {
	if (binding == kMotion) return vk::DescriptorType::eStorageBuffer;
	return binding < kWritten ? vk::DescriptorType::eCombinedImageSampler : vk::DescriptorType::eStorageImage;
}

} // namespace

Works::~Works() {
	auto& d = g_.device;
	for (auto view: {scene_view_[0], scene_view_[1], depth_view_[0], depth_view_[1], cut_view_}) {
		if (view) d.destroyImageView(view);
	}
	for (auto* i: {&scene[0], &scene[1], &depth[0], &depth[1], &cut_}) FreeImage(g_, *i);
	if (classify_) d.destroyPipeline(classify_);
	if (interpolate_) d.destroyPipeline(interpolate_);
	if (layout_) d.destroyPipelineLayout(layout_);
	if (set_layout_) d.destroyDescriptorSetLayout(set_layout_);
	if (linear_) d.destroySampler(linear_);
	if (nearest_) d.destroySampler(nearest_);
}

bool Works::Serves(const Wanted& w) const {
	return for_.frame == w.frame && for_.guides == w.guides && for_.format == w.format;
}

bool Works::Make(const Wanted& wanted) {
	for_ = wanted;
	if (g_.max_push_descriptors < kBindings) {
		health_->Fail("native motion: the Vulkan device has too few push descriptors");
		return false;
	}
	if (!MakePipelines()) {
		health_->Fail("native motion: its pipelines could not be made");
		return false;
	}
	if (!MakeImages()) {
		health_->Fail("native motion: no memory for its images");
		return false;
	}
	return true;
}

bool Works::MakePipeline(const uint32_t* code, size_t bytes, vk::Pipeline* out) {
	vk::ShaderModuleCreateInfo mi {};
	mi.codeSize       = bytes;
	mi.pCode          = code;
	const auto module = g_.device.createShaderModule(mi);
	if (module.result != vk::Result::eSuccess) return false;
	vk::ComputePipelineCreateInfo ci {};
	ci.stage.stage  = vk::ShaderStageFlagBits::eCompute;
	ci.stage.module = module.value;
	ci.stage.pName  = "main";
	ci.layout       = layout_;
	const auto made = g_.device.createComputePipelines(nullptr, 1, &ci, nullptr, out);
	g_.device.destroyShaderModule(module.value);
	return made == vk::Result::eSuccess;
}

bool Works::MakePipelines() {
	const auto sampler = [&](vk::Filter filter, vk::Sampler* out) {
		vk::SamplerCreateInfo si {};
		si.magFilter = si.minFilter = filter;
		si.addressModeU = si.addressModeV = si.addressModeW = vk::SamplerAddressMode::eClampToEdge;
		const auto made = g_.device.createSampler(si);
		if (made.result == vk::Result::eSuccess) *out = made.value;
		return made.result == vk::Result::eSuccess;
	};
	if (!sampler(vk::Filter::eLinear, &linear_) || !sampler(vk::Filter::eNearest, &nearest_)) return false;

	std::array<vk::DescriptorSetLayoutBinding, kBindings> bindings {};
	for (uint32_t n = 0; n < kBindings; n++) bindings[n] = vk::DescriptorSetLayoutBinding {n, BindingType(n), 1, vk::ShaderStageFlagBits::eCompute};
	vk::DescriptorSetLayoutCreateInfo li {};
	li.flags        = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR;
	li.bindingCount = kBindings;
	li.pBindings    = bindings.data();
	const auto set  = g_.device.createDescriptorSetLayout(li);
	if (set.result != vk::Result::eSuccess) return false;
	set_layout_ = set.value;

	const vk::PushConstantRange  range {vk::ShaderStageFlagBits::eCompute, 0, sizeof(Numbers)};
	vk::PipelineLayoutCreateInfo pi {};
	pi.setLayoutCount         = 1;
	pi.pSetLayouts            = &set_layout_;
	pi.pushConstantRangeCount = 1;
	pi.pPushConstantRanges    = &range;
	const auto layout         = g_.device.createPipelineLayout(pi);
	if (layout.result != vk::Result::eSuccess) return false;
	layout_ = layout.value;
	return MakePipeline(kNativeCutSpv, sizeof(kNativeCutSpv), &classify_) && MakePipeline(kNativeMotionSpv, sizeof(kNativeMotionSpv), &interpolate_);
}

bool Works::MakeImages() {
	const auto read = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst;
	for (int i = 0; i < 2; i++) {
		if (!MakeImage(g_, scene[i], for_.format, for_.frame, read) || !MakeImage(g_, depth[i], vk::Format::eR32Sfloat, for_.guides, read)) return false;
		scene_view_[i] = MakeView(g_, scene[i]);
		depth_view_[i] = MakeView(g_, depth[i]);
		if (!scene_view_[i] || !depth_view_[i]) return false;
	}
	if (!MakeImage(g_, cut_, vk::Format::eR32Uint, {1, 1}, vk::ImageUsageFlagBits::eStorage)) return false;
	cut_view_ = MakeView(g_, cut_);
	return static_cast<bool>(cut_view_);
}

void Works::Record(vk::CommandBuffer command, unsigned turn, vk::ImageView real, vk::ImageView output, vk::DescriptorBufferInfo motion,
                   const Numbers& numbers) const {
	constexpr auto                                kRead = L::eShaderReadOnlyOptimal;
	const unsigned                                last = turn ^ 1u;
	const std::array<vk::DescriptorImageInfo, kBindings> images {
	    vk::DescriptorImageInfo {linear_, scene_view_[turn], kRead},  vk::DescriptorImageInfo {linear_, scene_view_[last], kRead},
	    vk::DescriptorImageInfo {linear_, real, kRead},               vk::DescriptorImageInfo {},
	    vk::DescriptorImageInfo {nearest_, depth_view_[turn], kRead}, vk::DescriptorImageInfo {nearest_, depth_view_[last], kRead},
	    vk::DescriptorImageInfo {nullptr, cut_view_, L::eGeneral},    vk::DescriptorImageInfo {nullptr, output, L::eGeneral}};
	std::array<vk::WriteDescriptorSet, kBindings> writes {};
	for (uint32_t n = 0; n < kBindings; n++) {
		writes[n].dstBinding      = n;
		writes[n].descriptorCount = 1;
		writes[n].descriptorType  = BindingType(n);
		if (n == kMotion) writes[n].pBufferInfo = &motion;
		else writes[n].pImageInfo = &images[n];
	}
	Barrier(command, cut_.Get(), L::eUndefined, L::eGeneral, Fsr3::kShaderReadWrite, Fsr3::kShaderWrite);
	command.bindPipeline(vk::PipelineBindPoint::eCompute, classify_);
	command.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, layout_, 0, kBindings, writes.data());
	command.pushConstants(layout_, vk::ShaderStageFlagBits::eCompute, 0, sizeof(numbers), &numbers);
	command.dispatch(1, 1, 1);
	Barrier(command, cut_.Get(), L::eGeneral, L::eGeneral, Fsr3::kShaderWrite, Fsr3::kShaderRead);
	command.bindPipeline(vk::PipelineBindPoint::eCompute, interpolate_);
	command.dispatch((static_cast<uint32_t>(numbers.size[0]) + 7) / 8, (static_cast<uint32_t>(numbers.size[1]) + 7) / 8, 1);
}

} // namespace Picture::FrameGen::NativeMotion

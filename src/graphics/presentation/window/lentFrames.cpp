#include "graphics/presentation/window/lentFrames.h"

#include "graphics/host_gpu/renderer/commandScheduler.h"
#include "graphics/native_gpu/nativeShadow.h"

#include <algorithm>
#include <cstdio>
#include <utility>

namespace Libs::Graphics {

LentFrames::~LentFrames() {
	m_scheduler.Wait(m_scheduler.CurrentTick() - 1);
	for (auto& lent: m_lent) {
		Free(*lent);
	}
}

bool LentFrames::Import(Lent& lent, const Loan& loan) {
	std::vector<NativeGpu::NativeDmabufPiece> pieces;
	const bool   whole = NativeGpu::ShadowDmabufPieces(loan.address, loan.size, pieces) && pieces.size() == 1 && pieces[0].len >= loan.size;
	ScanOutError error {"its memory is not one buffer of the GPU", 0};
	constexpr auto usage = vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eSampled;
	if (whole && ImportScanOutImage(m_graphics, pieces[0].fd, pieces[0].bo_offset, pieces[0].bo_size, loan.extent, loan.format, usage, &lent.frame.scan_out, &error)) {
		auto& frame        = lent.frame;
		frame.lender       = this;
		frame.loan_address = loan.address;
		frame.loan_size    = loan.size;
		frame.display      = loan.buffer;
		frame.image.image  = frame.scan_out.image;
		frame.image.format = loan.format;
		frame.image.extent = vk::Extent3D {loan.extent.width, loan.extent.height, 1};
		frame.image.usage  = usage;
		frame.image.state  = {};
		lent.buffer        = loan.buffer;
		return true;
	}
	if (whole) { // (else it may be one the next time)
		m_failed.store(true, std::memory_order_relaxed);
	}
	if (!std::exchange(m_told, true)) {
		std::fprintf(stderr, "direct present: frame generation cannot read the title's %ux%u buffer where it is (%s, %d), so it is copied\n", loan.extent.width,
		             loan.extent.height, error.what, error.code);
	}
	return false;
}

void LentFrames::Free(Lent& lent) {
	lent.frame.display      = 0; // (the display's buffer is the title's)
	lent.frame.loan_address = 0;
	lent.frame.loan_size    = 0;
	lent.frame.FreeImage(m_graphics);
	lent.buffer = 0;
	lent.gone   = false;
}

Presenter::Frame* LentFrames::Lend(const Loan& loan) {
	Common::LockGuard lock(m_mutex);
	auto              it = std::ranges::find_if(m_lent, [&](const auto& l) { return l->buffer == loan.buffer; });
	if (it != m_lent.end() && ((*it)->flip != 0 || (*it)->gone)) {
		return nullptr;
	}
	if (it == m_lent.end()) {
		it = std::ranges::find_if(m_lent, [](const auto& l) { return l->buffer == 0; });
		if (it == m_lent.end()) {
			it = m_lent.insert(it, std::make_unique<Lent>());
		}
		if (!Import(**it, loan)) {
			return nullptr;
		}
	}
	(*it)->flip  = loan.flip;
	auto& frame  = (*it)->frame;
	frame.busy   = true;
	frame.serial = ++m_serial;
	// The title's GPU work wrote the pixels, not this device's: the first barrier makes them seen. The layout is still the last one that was used.
	frame.image.state.pl_stage    = vk::PipelineStageFlagBits2::eAllCommands;
	frame.image.state.access_mask = vk::AccessFlagBits2::eMemoryWrite;
	return &frame;
}

void LentFrames::SetBack(std::function<void(uint64_t flip)> back) {
	Common::LockGuard lock(m_back_mutex);
	m_back = std::move(back);
}

void LentFrames::Forget(uint32_t buffer) {
	Common::LockGuard lock(m_mutex);
	for (auto& lent: m_lent) {
		if (lent->buffer != buffer || buffer == 0) {
			continue;
		}
		if (lent->flip == 0) {
			Free(*lent);
		} else {
			lent->gone = true;
		}
	}
}

void LentFrames::Over(Presenter::Frame& frame) {
	{
		Common::LockGuard lock(m_mutex);
		std::ranges::find_if(m_lent, [&](const auto& l) { return &l->frame == &frame; })->get()->over = true;
	}
	Settle();
}

void LentFrames::Settle() {
	std::vector<uint64_t> flips;
	{
		Common::LockGuard lock(m_mutex);
		bool              reading = false;
		for (auto& lent: m_lent) {
			if (!lent->over) {
				continue;
			}
			if (!m_scheduler.IsFree(lent->frame.present_tick)) {
				reading = true;
				continue;
			}
			lent->over = false;
			flips.push_back(std::exchange(lent->flip, 0));
			if (lent->gone) {
				Free(*lent);
			}
		}
		m_reading.store(reading, std::memory_order_relaxed);
	}
	for (const uint64_t flip: flips) {
		Common::LockGuard lock(m_back_mutex);
		if (m_back) {
			m_back(flip);
		}
	}
}

} // namespace Libs::Graphics

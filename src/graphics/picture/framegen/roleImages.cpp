#include "graphics/picture/framegen/roleImages.h"

#if defined(__linux__)
#include <algorithm>
#include <cstdio>

namespace Picture::FrameGen {

int GuideSets::Reserve(uint64_t seq) {
	int      got = -1, complete = 0;
	uint64_t recycled = 0;
	{
		std::lock_guard lock(mutex_);
		for (int i = 0; i < kSets && got < 0; i++) {
			if (sets_[i].state == State::Free) got = i;
		}
		if (got >= 0) {
			sets_[got].state = State::Queued;
			return got;
		}
		for (int i = 0; i < kSets; i++) {
			if (sets_[i].state != State::Complete) continue;
			complete++;
			if (got < 0 || sets_[i].frame.seq < sets_[got].frame.seq) got = i;
		}
		if (complete < 2) got = -1;
		if (got >= 0) sets_[got].state = State::Queued;
		recycled = ++recycled_;
	}
	if (recycled <= 3 || recycled % 300 == 0) {
		LogJson("{\"event\":\"framegen_guides\",\"recycled\":%llu,\"invocation\":%llu,\"got\":%d}", static_cast<unsigned long long>(recycled),
		        static_cast<unsigned long long>(seq), got >= 0 ? 1 : 0);
	}
	return got;
}

void GuideSets::Record(const GuideFrame& frame, const LuminancePlanes& luminance) {
	{
		std::lock_guard lock(mutex_);
		Set&            s = sets_[static_cast<size_t>(frame.set)];
		s.frame           = frame;
		s.luminance       = luminance;
	}
	newest_.store(frame.seq, std::memory_order_release);
}

void GuideSets::Move(int set, State from, State to) {
	if (set < 0 || set >= kSets) return;
	std::lock_guard lock(mutex_);
	State&          state = sets_[static_cast<size_t>(set)].state;
	if (state == from) {
		state = to;
	} else if (state == State::Aside && from == State::Queued) {
		state = State::Free;
	}
}
void GuideSets::Complete(int set) {
	Move(set, State::Queued, State::Complete);
}
void GuideSets::Drop(int set) {
	Move(set, State::Queued, State::Free);
}
void GuideSets::Lost(int set) {
	if (set < 0 || set >= kSets) return;
	std::lock_guard lock(mutex_);
	State&          state = sets_[static_cast<size_t>(set)].state;
	if (state == State::Queued) lost_.store(true);
	if (state == State::Aside) aside_lost_.store(true); // (it says nothing of the present buffer)
	if (state == State::Queued || state == State::Aside) state = State::Free;
}
void GuideSets::Release(int set) {
	Move(set, State::Held, State::Free);
}

bool GuideSets::Take(uint64_t after, uint64_t want, GuideFrame* out) {
	if (want == kNoGuides) return false;
	std::lock_guard lock(mutex_);
	Set*            best = nullptr;
	for (Set& s: sets_) {
		if (s.state != State::Complete || s.frame.seq <= after) continue;
		if (want != 0 ? s.frame.seq == want : best == nullptr || s.frame.seq > best->frame.seq) best = &s;
	}
	const uint64_t oldest_kept = want != 0 ? want : best != nullptr ? best->frame.seq : after + 1;
	for (Set& s: sets_) {
		if (s.state == State::Complete && s.frame.seq < oldest_kept) s.state = State::Free;
	}
	if (best == nullptr) return false;
	best->state = State::Held;
	*out        = best->frame;
	return true;
}

bool GuideSets::Idle() {
	std::lock_guard lock(mutex_);
	bool            all_free = true;
	for (Set& s: sets_) {
		if (s.state == State::Complete) s.state = State::Free;
		all_free = all_free && (s.state == State::Free || s.state == State::Aside);
	}
	return all_free && !HasLost();
}
void GuideSets::Forget() {
	newest_.store(0, std::memory_order_release);
}

void GuideSets::SetAside() {
	{
		std::lock_guard lock(mutex_);
		for (Set& s: sets_) {
			if (s.state == State::Queued) s.state = State::Aside;
		}
		aside_lost_.store(lost_.exchange(false));
	}
	Forget();
}
bool GuideSets::AsideIdle() const {
	std::lock_guard lock(mutex_);
	return !AsideLost() && std::none_of(sets_.begin(), sets_.end(), [](const Set& s) { return s.state == State::Aside; });
}

GuideSets::Set GuideSets::At(int set) const {
	std::lock_guard lock(mutex_);
	return sets_[static_cast<size_t>(set)];
}

std::string GuideSets::Describe() const {
	std::lock_guard lock(mutex_);
	std::string     out;
	for (const Set& s: sets_) {
		char one[48];
		std::snprintf(one, sizeof(one), "%s[%d,%llu]", out.empty() ? "" : ",", static_cast<int>(s.state), static_cast<unsigned long long>(s.frame.seq));
		out += one;
	}
	return out;
}

uint64_t HudPictures::Last() const {
	std::lock_guard lock(mutex_);
	return last_;
}
int HudPictures::Begin() {
	std::lock_guard lock(mutex_);
	const unsigned  index = next_++ % kSets;
	places_[index].frame  = 0;
	return static_cast<int>(index);
}
void HudPictures::End(int index, uint64_t frame, Size size) {
	std::lock_guard lock(mutex_);
	places_[static_cast<size_t>(index)] = {frame, size};
	last_                               = frame;
}
void HudPictures::Withdraw(uint64_t frame) {
	std::lock_guard lock(mutex_);
	for (Place& p: places_) {
		if (p.frame == frame) p.frame = 0;
	}
	if (last_ == frame) last_ = 0;
}
void HudPictures::Forget() {
	std::lock_guard lock(mutex_);
	places_ = {};
	last_   = 0;
}
std::optional<HudPictures::Found> HudPictures::Of(uint64_t frame) const {
	std::lock_guard lock(mutex_);
	for (int i = 0; i < kSets; i++) {
		if (const Place& p = places_[static_cast<size_t>(i)]; p.frame != 0 && p.frame == frame) return Found {i, p.size};
	}
	return std::nullopt;
}

bool RoleImages::Make(const GuideAsk& ask) {
	const auto was = State();
	if (was != Gpu::LateBuffer::Phase::None && was != Gpu::LateBuffer::Phase::Failed) return Ready();
	layout_ = LayOutGuides(ask);
	has_pictures_.store(layout_.hud_bytes != 0);
	without_picture_.store(0);
	if (!buffer_.Make(layout_.total)) {
		LogJson("{\"event\":\"error\",\"what\":\"frame generation guide buffer\"}");
		return false;
	}
	LogJson("{\"event\":\"framegen_guides\",\"sets\":%d,\"capacity\":[%u,%u],\"lines\":%u,\"planes\":%u,\"bytes\":%llu,\"va\":\"0x%llx\"}", kSets,
	        layout_.plane.w, layout_.plane.h, ask.lines, layout_.planes, static_cast<unsigned long long>(Buffer().Size()),
	        static_cast<unsigned long long>(Buffer().Va()));
	return true;
}

Gpu::OwnedBuffer RoleImages::SetAside() {
	auto buffer = buffer_.SetAside();
	sets.SetAside();
	pictures.Forget();
	return buffer;
}

void RoleImages::Free() {
	buffer_.Free();
	sets.Forget();
	pictures.Forget();
}

int RoleImages::File(uint64_t* bytes, uint64_t* number) const {
	const auto use = Enter();
	if (!use) return -1;
	*bytes  = Buffer().Size();
	*number = buffer_.Number();
	return Buffer().DupFd();
}

uint64_t RoleImages::Va(uint64_t* number) const {
	const auto use = Enter();
	if (!use) return 0;
	if (number != nullptr) *number = buffer_.Number();
	return Buffer().Va();
}

bool RoleImages::Take(uint64_t after, uint64_t want, GuideFrame* out) {
	if (!sets.Take(after, want, out)) return false;
	const auto picture = pictures.Of(out->seq);
	out->hudless_ok    = picture.has_value();
	if (picture) out->hudless = {layout_.PictureAt(picture->index), picture->size.w, picture->size.h, picture->size.w};
	if (picture || !HasPictures()) {
		without_picture_.store(0, std::memory_order_relaxed);
	} else {
		without_picture_.fetch_add(1, std::memory_order_relaxed);
	}
	return true;
}

} // namespace Picture::FrameGen
#endif

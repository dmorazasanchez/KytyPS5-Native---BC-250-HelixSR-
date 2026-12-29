#include "graphics/picture/upscale/sharedImages.h"

#if defined(__linux__)
#include <algorithm>
#include <chrono>
#include <thread>
#include <utility>

#include "graphics/picture/base/base.h"

namespace Picture::Upscale {
namespace {
// Frame ids as the GPU writes them have 32 bits, and wrap.
bool Reached(uint32_t written, uint64_t id) {
	return static_cast<int32_t>(written - static_cast<uint32_t>(id)) >= 0;
}
} // namespace

// The place for the next set. Nothing: every one is kept.
std::optional<size_t> SharedImages::TakePlace() {
	const double began = MonoSec();
	for (;;) {
		Reap();
		{
			std::lock_guard lock(sets_mutex_);
			const auto is     = [this](State state) { return std::find_if(sets_.begin(), sets_.end(), [state](const Set& s) { return s.state == state; }); };
			const bool leaves = is(State::Left) != sets_.end() || is(State::Freeing) != sets_.end();
			if (Full()) return std::nullopt;
			if (const auto free = is(State::Free); free != sets_.end() && (!leaves || MonoSec() - began >= kImportWaitSec)) {
				const auto place = static_cast<size_t>(free - sets_.begin());
				for (auto* ids: {&frames_[place].noted, &frames_[place].former, &frames_[place].overtaken}) { // (no frame has seen the images that come)
					for (auto& work: *ids) {
						for (auto& id: work) id.store(0);
					}
				}
				free->state = State::Mapped;
				mapped_.store(place);
				return place;
			}
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(5)); // (each one that is left is freed, or counts as kept, after a while)
	}
}

std::optional<SharedImages::Textures> SharedImages::Import(ImageFiles&& files, const ImageLayout& layout, bool keep_output, bool marks) {
	const auto place = TakePlace();
	if (!place) return std::nullopt;
	if (marks) marks_.store(true);
	const uint64_t        first = kBase + uint64_t {*place} * Wire::kRegions * Gpu::kImportRoom;
	Textures              out {};
	std::vector<uint64_t> handles;
	uint64_t              bytes = 0;
	for (size_t i = 0; i < out.size(); i++) {
		const Gpu::LinearPlane& p     = layout.plane[i];
		const auto              image = ops_.import(files.file[i].Get(), first + i * Gpu::kImportRoom, files.bytes[i], p.format, p.w, p.h);
		if (!image) break;
		handles.push_back(image->handle);
		bytes += files.bytes[i];
		out[i] = image->texture;
	}
	const bool all = handles.size() == out.size();
	if (!all && !handles.empty()) ops_.free(handles);
	std::lock_guard lock(sets_mutex_);
	Set&            set = sets_[*place];
	if (!all) {
		set.state = State::Free;
		return std::nullopt;
	}
	set.handles = std::move(handles);
	set.bytes   = bytes;
	output_     = keep_output ? std::move(files.file[Wire::kOutput]) : OwnedFd();
	return out; // (the other files are closed: the mapping holds the memory)
}

bool SharedImages::TrackInline(uint64_t bytes, std::function<void()> on_free) {
	const auto place = TakePlace();
	if (!place) return false;
	marks_.store(true);
	std::lock_guard lock(sets_mutex_);
	Set&            set = sets_[*place];
	set.handles.clear();
	set.on_free = std::move(on_free);
	set.bytes   = bytes;
	return true;
}

// Its handles are this thread's while its state is Freeing.
void SharedImages::Free(Set& set) {
	if (!set.handles.empty()) ops_.free(set.handles);
	auto release = std::move(set.on_free);
	if (release) release();
	std::lock_guard lock(sets_mutex_);
	set = {};
}

bool SharedImages::Drop() {
	output_.Reset();
	Set&   set     = sets_[mapped_];
	size_t pending = 0;
	{
		std::lock_guard lock(sets_mutex_);
		if (set.state != State::Mapped) return true; // there are none
		pending   = prove_ ? Pending(mapped_) : 0;
		set.state = pending == 0 ? State::Freeing : State::Left;
		set.since = MonoSec();
	}
	if (pending != 0) {
		LogJson("{\"event\":\"hlx_deferred\",\"handles\":%zu,\"frames\":%zu}", size_t {Wire::kRegions}, pending);
		return false;
	}
	Free(set);
	if (prove_) LogJson("{\"event\":\"hlx_deferred_free\",\"ms\":0}");
	return true;
}

void SharedImages::Keep() {
	output_.Reset();
	uint64_t bytes = 0;
	{
		std::lock_guard lock(sets_mutex_);
		Set&            set = sets_[mapped_];
		if (set.state != State::Mapped) return;
		set.state = State::Kept;
		bytes     = set.bytes;
	}
	Memory::LogKept("the upscaler's images", "a lost end mark", bytes, ++kept_);
}

void SharedImages::Reap() {
	if (!prove_) return;
	for (size_t place = 0; place < kSets; place++) {
		Set&     set   = sets_[place];
		State    was   = State::Free;
		double   ms    = 0;
		bool     late  = false;
		uint64_t bytes = 0;
		{
			std::lock_guard lock(sets_mutex_);
			if (set.state != State::Left && set.state != State::Late) continue;
			was   = set.state;
			ms    = (MonoSec() - set.since) * 1e3;
			bytes = set.bytes;
			if (Pending(place) == 0) {
				set.state = State::Freeing;
			} else if (was == State::Left && ms > Memory::kMarkSec * 1e3) {
				set.state = State::Late;
				late      = true;
			} else {
				continue;
			}
		}
		if (late) {
			Memory::LogKept("the upscaler's images", "a lost end mark", bytes, ++kept_);
			continue;
		}
		Free(set);
		if (was == State::Late) kept_--;
		LogJson("{\"event\":\"hlx_deferred_free\",\"ms\":%.0f}", ms);
	}
}

void SharedImages::Note(ImageWork work, uint64_t id) {
	if (!marks_.load()) return;
	const size_t   w = static_cast<size_t>(work), slot = id % Gpu::kSlots, set = mapped_;
	Frames&        frames = frames_[set];
	const uint64_t before = frames.noted[w][slot].exchange(id);
	if (before == id) return;
	frames.former[w][slot].store(before);
	uint64_t none = 0;
	if (!Passed(set, w, before)) (void)frames.overtaken[w][slot].compare_exchange_strong(none, before);
}
void SharedImages::TakeBack(ImageWork work, uint64_t id) {
	const size_t w = static_cast<size_t>(work), slot = id % Gpu::kSlots;
	if (id == 0) return;
	for (Frames& frames: frames_) { // (of the images there are, or of some that were dropped since)
		uint64_t noted = id, former = frames.former[w][slot].load();
		if (!frames.noted[w][slot].compare_exchange_strong(noted, former)) continue;
		if (former != 0) (void)frames.overtaken[w][slot].compare_exchange_strong(former, 0); // (its word is its own again)
		return;
	}
}

// In the words of the set that the frame was noted for: by the time its commands are written that can be one of a stopped server.
uint64_t SharedImages::DoneAt(ImageWork work, uint64_t id) const {
	if (!marks_.load() || id == 0 || !page_.Ready()) return 0;
	const size_t w    = static_cast<size_t>(work), slot = id % Gpu::kSlots, mapped = mapped_;
	const auto   uses = [&](const Frames& frames) { return frames.noted[w][slot].load() == id; };
	const auto   it   = uses(frames_[mapped]) ? frames_.end() : std::find_if(frames_.begin(), frames_.end(), uses);
	return page_.TableVa(Gpu::SetId::ImagesDone, WordOf(it == frames_.end() ? mapped : static_cast<size_t>(it - frames_.begin()), w, id));
}

bool SharedImages::Idle() const {
	return Pending(mapped_) == 0;
}

bool SharedImages::Passed(size_t set, size_t work, uint64_t id) const { // (without the page nothing has gone into the game's commands)
	return id == 0 || !page_.Ready() || Reached(__atomic_load_n(DoneWord(set, work, id), __ATOMIC_ACQUIRE), id); // (the GPU writes it, whole)
}
size_t SharedImages::Pending(size_t set) const {
	size_t        n      = 0;
	const Frames& frames = frames_[set];
	for (size_t w = 0; w < kWorks; w++) {
		for (size_t slot = 0; slot < Gpu::kSlots; slot++) {
			n += (Passed(set, w, frames.noted[w][slot].load()) ? 0 : 1) + (frames.overtaken[w][slot].load() != 0 ? 1 : 0);
		}
	}
	return n;
}

} // namespace Picture::Upscale

#endif

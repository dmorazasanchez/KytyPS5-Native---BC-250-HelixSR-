#include "graphics/guest_gpu/graphicsRun.h"

#include "common/assert.h"
#include "common/debugCounters.h"
#include "common/emulatorConfig.h"
#include "common/logging/log.h"
#include "common/profiler.h"
#include "common/stringUtils.h"
#include "common/threads.h"
#include "graphics/guest_gpu/command_processor/commandProcessor.h"
#include "graphics/guest_gpu/command_processor/pm4Dispatch.h"
#include "graphics/guest_gpu/pm4.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/host_gpu/renderer/sync.h"
#include "graphics/native_gpu/nativeShadow.h"
#include "graphics/presentation/videoOut.h"
#include "graphics/presentation/window.h"
#include "kernel/memory.h"
#include "libs/errno.h"
#include "loader/timer.h"

#include <algorithm>
#include <cstdlib>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <semaphore>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

namespace Libs::Graphics {

static thread_local Pm4Execution* g_current_execution = nullptr;
static thread_local GuestGpu*     g_gpu_state         = nullptr;

GuestGpu::GuestGpu(RenderContext& renderer): m_renderer(renderer) {
	EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());
	m_gfx_cp = std::make_unique<CommandProcessor>(renderer, 0);
	m_thread = std::jthread(ThreadRun, this);
}

GuestGpu::~GuestGpu() {
	Shutdown();
}

void GuestGpu::Shutdown() {
	std::lock_guard shutdown_lock(m_shutdown_mutex);
	if (m_shutdown_complete) {
		return;
	}
	{
		Common::LockGuard lock(m_queue_mutex);
		m_accepting = false;
		m_stopping  = true;
		m_work_available.SignalAll();
	}
	if (m_thread.joinable()) {
		m_thread.join();
	}
	m_shutdown_complete = true;
}

bool GuestGpu::IsStopping() {
	Common::LockGuard lock(m_queue_mutex);
	return m_stopping;
}

void GuestGpu::SendCommand(Common::UniqueFunction<void>&& command) {
	EXIT_IF(!command);
	if (IsGpuThread()) {
		command();
		return;
	}
	Common::LockGuard lock(m_queue_mutex);
	EXIT_IF(!m_accepting);
	m_commands.push_back(std::move(command));
	m_pending_commands.fetch_add(1, std::memory_order_release);
	m_work_available.Signal();
}

void GuestGpu::Wake() {
	Common::LockGuard lock(m_queue_mutex);
	m_wake_pending = true;
	m_work_available.Signal();
}

void GuestGpu::ProcessCommands() {
	while (m_pending_commands.load(std::memory_order_acquire) != 0) {
		Common::UniqueFunction<void> command;
		{
			Common::LockGuard lock(m_queue_mutex);
			EXIT_IF(m_commands.empty());
			command = std::move(m_commands.front());
			m_commands.pop_front();
			EXIT_IF(m_pending_commands.fetch_sub(1, std::memory_order_acq_rel) == 0);
		}
		command();
	}
}

void GuestGpu::SendCommandSync(Common::UniqueFunction<void>&& command) {
	EXIT_IF(!command);
	if (IsGpuThread()) {
		command();
		return;
	}
	// On the heap, not the caller's stack: the caller is often a guest thread, whose stack is guest
	// memory, and libstdc++ before GCC 15 waits with a futex on the semaphore itself. On the native
	// backend's guest memory that futex fails with EFAULT and acquire() throws (the release built on
	// Ubuntu aborted in Gran Turismo 7's audio thread).
	auto done = std::make_shared<std::binary_semaphore>(0);
	SendCommand([operation = std::move(command), done]() mutable {
		operation();
		done->release();
	});
	done->acquire();
}

void GuestGpu::Submit(std::span<const uint32_t> commands, uint64_t flip_watermark) {
	if (commands.empty()) {
		return;
	}
	Submission submission;
	submission.type     = SubmissionType::Commands;
	submission.queue_id = 0;
	submission.commands = commands;
	submission.flip_watermark =
	    flip_watermark != UINT64_MAX ? flip_watermark : m_renderer.GetVideoOut().NextFlipRequestId();
	Enqueue(std::move(submission));
}

void GuestGpu::SubmitCompute(uint32_t queue, std::span<const uint32_t> commands) {
	EXIT_IF(commands.empty());

	EXIT_NOT_IMPLEMENTED(!IsGuestComputeQueue(queue));

	const auto compute_queue = queue - ComputeQueueBase;
	Submission submission;
	submission.type     = SubmissionType::Commands;
	submission.queue_id = 1 + compute_queue;
	submission.commands = commands;
	Enqueue(std::move(submission));
}

void GuestGpu::SubmitEopFlip(int handle, int index, int flip_mode, int64_t flip_arg) {
	// Ahead of everything queued (a continuation still running there is pushed back in front of it
	// only if it does not finish), outside any command buffer's processing.
	Submission submission;
	submission.type         = SubmissionType::EopFlip;
	submission.queue_id     = 0;
	submission.eop_flip[0]  = handle;
	submission.eop_flip[1]  = index;
	submission.eop_flip[2]  = flip_mode;
	submission.eop_flip_arg = flip_arg;
	Common::LockGuard lock(m_queue_mutex);
	EXIT_IF(!m_accepting);
	InsertAfterEopFlips(m_queues[0], std::move(submission));
	m_submission_count++;
	m_work_available.Signal();
}

bool GuestGpu::SubmitEopFlipRequest(uint64_t request_id) {
	EXIT_IF(request_id == 0);
	// Ahead of everything queued, as SubmitEopFlip.
	Submission submission;
	submission.type            = SubmissionType::EopFlip;
	submission.queue_id        = 0;
	submission.flip_request_id = request_id;
	Common::LockGuard lock(m_queue_mutex);
	if (m_drained) {
		// A release that ran after the GPU thread stopped: the flip is never shown. One that runs while the
		// thread still drains what was queued is shown, so a WaitUntilSafeForRendering behind it can end.
		return false;
	}
	InsertAfterEopFlips(m_queues[0], std::move(submission));
	m_submission_count++;
	m_work_available.Signal();
	return true;
}

bool GuestGpu::SubmitEopFlipAhead(uint32_t ctx) {
	if (IsGpuThread()) {
		return false; // the pipeline runs on this thread: nothing is queued behind the flip's buffer yet anyway
	}
	// In arrival order with the end-of-pipe flips, ahead of everything else queued.
	Submission submission;
	submission.type            = SubmissionType::EopFlip;
	submission.queue_id        = 0;
	submission.flip_ahead_ctx  = ctx;
	submission.flip_ahead_done = std::make_shared<std::binary_semaphore>(0);
	const auto done            = submission.flip_ahead_done;
	{
		Common::LockGuard lock(m_queue_mutex);
		if (!m_accepting || m_drained) {
			return false;
		}
		InsertAfterEopFlips(m_queues[0], std::move(submission));
		m_submission_count++;
		m_work_available.Signal();
	}
	// The GPU thread takes it within its current slice. A wait without end could hang the pipeline's worker on a
	// GPU thread that waits for the pipeline.
	return done->try_acquire_for(std::chrono::milliseconds(8));
}

void GuestGpu::InsertAfterEopFlips(std::deque<Submission>& queue, Submission&& submission) {
	const auto position = std::find_if(queue.begin(), queue.end(),
	                                   [](const Submission& s) { return s.type != SubmissionType::EopFlip; });
	queue.insert(position, std::move(submission));
}

void GuestGpu::SubmitFlipPreparation(uint64_t request_id) {
	Submission submission;
	submission.type            = SubmissionType::FlipPreparation;
	submission.queue_id        = 0;
	submission.flip_request_id = request_id;
	Enqueue(std::move(submission));
}

bool GuestGpu::SubmitHostTask(std::function<void*(CommandBuffer&)> record, std::function<void(void*)> after) {
	// Like a CPU flip's preparation it records only Kyty's own presentation work, so it does not
	// queue behind the command buffers the native pipeline still runs (Enqueue's gate).
	Submission submission;
	submission.type        = SubmissionType::HostTask;
	submission.queue_id    = 0;
	submission.host_record = std::move(record);
	submission.host_after  = std::move(after);
	Common::LockGuard lock(m_queue_mutex);
	if (!m_accepting || m_drained) {
		return false;
	}
	m_queues[0].push_back(std::move(submission));
	m_submission_count++;
	m_work_available.Signal();
	return true;
}

std::ptrdiff_t GuestGpu::SuspendPointsAhead() {
	const char* primary = std::getenv("KYTY_NATIVE_GPU_PRIMARY");
	const char* ahead   = std::getenv("KYTY_NATIVE_GPU_FRAMES_AHEAD");
	if (primary == nullptr || primary[0] == '\0' || primary[0] == '0' || ahead == nullptr) {
		return 1;
	}
	return std::clamp<std::ptrdiff_t>(std::strtol(ahead, nullptr, 10), 1, 8);
}

void GuestGpu::SuspendPoint() {
	EXIT_IF(IsGpuThread() || CommandScheduler::InDeferredOperation());
	// Do not hold a queue lock while waiting: asynchronous work may be needed to
	// finish the preceding graphics frame. The first point returns immediately.
	m_suspend_point_ready->acquire();
	Submission submission;
	submission.type = SubmissionType::SuspendPoint;
	Enqueue(std::move(submission));
	m_done_num++;
}

int GuestGpu::GetFrameNum() const {
	return m_done_num;
}

CommandProcessor& GuestGpu::GetProcessor(uint32_t queue_id) {
	if (queue_id == 0) {
		return *m_gfx_cp;
	}
	auto& processor = m_compute_cp[queue_id - 1];
	if (processor == nullptr) {
		processor = std::make_unique<CommandProcessor>(m_renderer, ComputeQueueBase + queue_id - 1);
	}
	return *processor;
}

static bool graphics_debug_dump_enabled() {
	return Config::GraphicsDebugDumpEnabled() && Config::GetPrintfDirection() != Config::LogDirection::Silent;
}

void CommandProcessor::Reset() {
	m_predicate_skip = false;
}

void CommandProcessor::BufferInit() {
	GetScheduler().Begin();
}

void CommandProcessor::BufferFlush() {
	GetScheduler().Flush();
}

void CommandProcessor::BufferWait() {
	BufferInit();
	GetScheduler().Finish();
}

void CommandProcessor::WaitForRewind(bool valid) {
	if (!valid) {
		SuspendPm4();
	}
}

bool TestWaitRegMemValue(uint64_t value, uint64_t ref, uint64_t mask, uint32_t func) {
	switch (func) {
		case 0: return true;
		case 1: return (value & mask) < ref;
		case 2: return (value & mask) <= ref;
		case 3: return (value & mask) == ref;
		case 4: return (value & mask) != ref;
		case 5: return (value & mask) >= ref;
		case 6: return (value & mask) > ref;
		default: EXIT("unknown wait compare function: %" PRIu32 "\n", func);
	}

	return false;
}

template <typename T>
void CommandProcessor::WaitRegMem(uint32_t func, const T* addr, T ref, T mask, uint32_t wait_op) {
	EXIT_IF(addr == nullptr);
	if ((wait_op & ~1u) != 0) {
		EXIT("unsupported wait_reg_mem operation: 0x%08" PRIx32 "\n", wait_op);
	}

	if (!TestWaitRegMemValue(*addr, ref, mask, func)) {
		SuspendPm4();
	}
}

template void CommandProcessor::WaitRegMem<uint32_t>(uint32_t, const uint32_t*, uint32_t, uint32_t,
                                                     uint32_t);
template void CommandProcessor::WaitRegMem<uint64_t>(uint32_t, const uint64_t*, uint64_t, uint64_t,
                                                     uint32_t);

void CommandProcessor::MemSemaphore(uint64_t* counter, bool signal, bool write) {
	if (signal) {
		*counter = write ? 1u : *counter + 1u;
	} else if (*counter == 0) {
		SuspendPm4();
	} else {
		(*counter)--;
	}
}

void CommandProcessor::WriteData(uint32_t* dst, const uint32_t* src, uint32_t dw_num,
                                 uint32_t write_control) {
	const uint32_t dst_sel = ((write_control >> 30u) & 0x1u) | ((write_control >> 7u) & 0x1eu);
	const bool     write_one_address = ((write_control >> 16u) & 0x1u) != 0;

	switch (dst_sel) {
		case 0:
		case 2:
		case 4:
		case 5:
		case 6: break;
		default: EXIT("unsupported writeData destination selector 0x%02" PRIx32 "\n", dst_sel);
	}
	if (dw_num == 0) {
		return;
	}

	// Completion labels can be reused immediately; memcpy may write a destination twice.
	auto* output = static_cast<volatile uint32_t*>(dst);
	for (uint32_t i = 0; i < dw_num; i++) {
		*output = src[i];
		output += !write_one_address;
	}
}

void CommandProcessor::WriteReferenceClock(uint64_t dst_address, uint32_t num_bytes) {
	if (dst_address == 0 || (num_bytes != sizeof(uint32_t) && num_bytes != sizeof(uint64_t)) ||
	    (dst_address & (num_bytes - 1u)) != 0) {
		EXIT("invalid reference-clock copy, dst=0x%016" PRIx64 " size=%u\n", dst_address,
		     num_bytes);
	}
	const auto value = Sync::ReadReferenceClock();
	std::memcpy(reinterpret_cast<void*>(dst_address), &value, num_bytes);
	static std::atomic<uint32_t> clock_log_count {0};
	if (clock_log_count.fetch_add(1) < 64) {
		LOGF("\t copy_data reference clock: dst=0x%016" PRIx64 " value=0x%016" PRIx64
		     " size=%u\n",
		     dst_address, value, num_bytes);
	}
}

void GuestGpu::Enqueue(Submission submission) {
	EXIT_IF(submission.queue_id >= QueueCount);
	// BC-250 native pipeline: whatever reaches Kyty's queues (suspend points) stays in guest order
	// behind the command buffers still being run natively. A CPU flip does not: on the PS5
	// sceVideoOutSubmitFlip goes to the video out, which shows the buffer at the next vblank whatever
	// the GPU is doing, so it does not wait for command buffers the title submitted before it.
	if (NativeGpu::ShadowThreaded() && !NativeGpu::ShadowOnPipelineThread() && submission.type != SubmissionType::FlipPreparation) {
		auto held = std::make_shared<Submission>(std::move(submission));
		NativeGpu::ShadowEnqueue(nullptr, 0, 0, [this, held](std::span<const uint32_t>) { Enqueue(std::move(*held)); });
		return;
	}
	Common::LockGuard lock(m_queue_mutex);
	EXIT_IF(!m_accepting);
	m_queues[submission.queue_id].push_back(std::move(submission));
	m_submission_count++;
	m_work_available.Signal();
}

void GuestGpu::WaitForIdle() {
	EXIT_IF(IsGpuThread() || CommandScheduler::InDeferredOperation());
	Common::LockGuard lock(m_queue_mutex);
	while (m_processing || !m_commands.empty() || m_submission_count != 0) {
		m_idle.Wait(&m_queue_mutex);
	}
}

void GuestGpu::ThreadRun(void* data) {
	auto* gpu = static_cast<GuestGpu*>(data);
	EXIT_IF(gpu == nullptr);
	KYTY_PROFILER_THREAD("Thread_Gpu");
	g_gpu_state = gpu;

	for (;;) {
		Submission                   submission;
		Common::UniqueFunction<void> command;
		bool                         has_submission = false;
		bool                         should_stop    = false;
		{
			Common::LockGuard lock(gpu->m_queue_mutex);
			while (gpu->m_commands.empty() && gpu->m_submission_count == 0 && !gpu->m_stopping) {
				gpu->m_processing = false;
				gpu->m_idle.Signal();
				gpu->m_work_available.Wait(&gpu->m_queue_mutex);
			}
			if (gpu->m_stopping && gpu->m_commands.empty() && gpu->m_submission_count == 0) {
				gpu->m_processing = false;
				gpu->m_idle.SignalAll();
				gpu->m_drained = true;
				should_stop    = true;
			} else if (!gpu->m_commands.empty()) {
				command = std::move(gpu->m_commands.front());
				gpu->m_commands.pop_front();
				EXIT_IF(gpu->m_pending_commands.fetch_sub(1, std::memory_order_acq_rel) == 0);
				gpu->m_processing = true;
			} else {
				int selected_queue = -1;
				for (uint32_t offset = 0; offset < QueueCount; offset++) {
					const auto id = (gpu->m_next_queue + offset) % QueueCount;
					if (!gpu->m_queues[id].empty() && !gpu->m_queues[id].front().blocked) {
						selected_queue = static_cast<int>(id);
						break;
					}
				}
				// A CPU flip waits behind a blocked gfx submission only in Kyty's own queue: on the PS5 the video
				// out engine flips at a vblank whatever the GPU is doing. With native rendering the blocked
				// submission is a frame's CPU tail (its GPU work is done), and its wait for a buffer to stop
				// being displayed (AgcDcbWaitUntilSafeForRendering) can only end once a later flip is shown:
				// the flip goes first. My First GT's quality mode stopped here for good.
				if (selected_queue < 0 && NativeGpu::PrimaryRendering() && gpu->m_queues[0].size() > 1 &&
				    gpu->m_queues[0].front().blocked) {
					auto& gfx  = gpu->m_queues[0];
					// The overlay's redraw of a directly shown buffer (HostTask) is presentation work too.
					auto  flip = std::find_if(gfx.begin() + 1, gfx.end(), [](const Submission& s) {
						return s.type == SubmissionType::FlipPreparation || s.type == SubmissionType::HostTask;
					});
					if (flip != gfx.end()) {
						submission = std::move(*flip);
						gfx.erase(flip);
						gpu->m_submission_count--;
						gpu->m_processing = true;
						has_submission    = true;
						selected_queue    = 0;
					}
				}
				if (selected_queue < 0) {
					gpu->m_processing = false;
					// A wake that came before this wait must not be lost.
					if (!std::exchange(gpu->m_wake_pending, false)) {
						gpu->m_work_available.WaitFor(&gpu->m_queue_mutex, 100);
					}
					for (auto& queue: gpu->m_queues) {
						if (!queue.empty()) {
							queue.front().blocked = false;
						}
					}
					continue;
				}
				if (!has_submission) {
					auto& queue = gpu->m_queues[static_cast<uint32_t>(selected_queue)];
					submission  = std::move(queue.front());
					queue.pop_front();
					gpu->m_submission_count--;
					gpu->m_next_queue = (static_cast<uint32_t>(selected_queue) + 1) % QueueCount;
					gpu->m_processing = true;
					has_submission    = true;
				}
			}
		}
		if (should_stop) {
			gpu->m_gfx_cp->BufferWait();
			g_gpu_state = nullptr;
			return;
		}

		if (command) {
			{
				Common::DebugCounters::ScopedTimer busy(
				    Common::DebugCounters::Counter::GpuThreadBusyNs);
				command();
			}

			Common::LockGuard lock(gpu->m_queue_mutex);
			gpu->m_processing = false;
			if (gpu->m_commands.empty() && gpu->m_submission_count == 0) {
				gpu->m_idle.SignalAll();
			}
			continue;
		}

		const bool complete = [&] {
			Common::DebugCounters::ScopedTimer busy(
			    Common::DebugCounters::Counter::GpuThreadBusyNs);
			return gpu->Process(submission);
		}();

		Common::LockGuard lock(gpu->m_queue_mutex);
		if (!complete) {
			// A submission that stays unfinished for seconds is a stuck wait: say which packet it waits at.
			const auto now_ms = static_cast<uint64_t>(Loader::Timer::GetTimeMs());
			if (submission.blocked_since_ms == 0) {
				submission.blocked_since_ms = now_ms;
			} else if (!submission.blocked_logged && now_ms - submission.blocked_since_ms > 2000) {
				submission.blocked_logged = true;
				const auto at = submission.execution.Cursor();
				std::fprintf(stderr, "guest gpu: queue %u submission (type %d) blocked for %llu ms at", submission.queue_id,
				             static_cast<int>(submission.type), static_cast<unsigned long long>(now_ms - submission.blocked_since_ms));
				for (size_t i = 0; i < at.size() && i < 10; i++) {
					std::fprintf(stderr, " 0x%08x", at[i]);
				}
				std::fprintf(stderr, " (%zu dwords left)\n", at.size());
			}
			submission.blocked = true;
			// Behind the end-of-pipe flips queued while it ran: the wait that stopped it
			// (WaitUntilSafeForRendering) may end only once such a flip is prepared and shown.
			InsertAfterEopFlips(gpu->m_queues[submission.queue_id], std::move(submission));
			gpu->m_submission_count++;
		} else {
			for (auto& queue: gpu->m_queues) {
				if (!queue.empty()) {
					queue.front().blocked = false;
				}
			}
		}
		gpu->m_processing = false;
		if (gpu->m_commands.empty() && gpu->m_submission_count == 0) {
			gpu->m_idle.SignalAll();
		}
	}
}

bool GuestGpu::Process(Submission& submission) {
	const bool first_slice = !submission.started;
	auto&      cp          = GetProcessor(submission.queue_id);

	// An end-of-pipe flip can go in front of a continuation that has started: it leaves the
	// processor's state alone.
	if (first_slice && submission.type != SubmissionType::EopFlip) {
		submission.started = true;
		cp.SetFlipWatermark(submission.flip_watermark);
	}

	cp.BufferInit();
	bool complete = true;
	// What waits to be freed behind the GPU is looked at with every flip and frame end, so also in a film or a long load.
	if (submission.type != SubmissionType::Commands) {
		m_renderer.GetCommandScheduler().PopPendingOperations();
	}

	switch (submission.type) {
		case SubmissionType::Commands:
			complete =
			    cp.Process(submission.execution, submission.commands) == Pm4ProcessResult::Complete;
			if (submission.execution.MadeProgress()) {
				cp.BufferFlush();
			}
			break;
		case SubmissionType::FlipPreparation:
			cp.PrepareCpuFlip(submission.flip_request_id);
			break;
		case SubmissionType::HostTask: {
			// As PrepareCpuFlip: record into the current command buffer outside any guest command
			// buffer's processing, then hand the result over once that buffer has completed.
			auto&       scheduler = m_renderer.GetCommandScheduler();
			void* const result    = submission.host_record ? submission.host_record(scheduler.Current()) : nullptr;
			if (submission.host_after) {
				scheduler.DeferPriorityOperation(
				    [after = std::move(submission.host_after), result] { after(result); });
			}
			scheduler.Flush();
			break;
		}
		case SubmissionType::EopFlip: {
			if (submission.flip_ahead_ctx != 0) {
				cp.EopFlipAhead(submission.flip_ahead_ctx);
				submission.flip_ahead_done->release();
			} else if (submission.flip_request_id != 0) {
				cp.EopFlipRequest(submission.flip_request_id);
			} else {
				cp.EopFlip(submission.eop_flip[0], submission.eop_flip[1], submission.eop_flip[2],
				           submission.eop_flip_arg);
			}
			break;
		}
		case SubmissionType::SuspendPoint:
			// The native pipeline handed this point over only after the frame's GPU work had completed, and Kyty's own
			// queue holds nothing to wait for.
			m_suspend_point_ready->release();
			cp.BufferFlush();
			cp.Reset();
			break;
	}

	return complete;
}

Pm4ProcessResult CommandProcessor::Process(Pm4Execution&             execution,
                                           std::span<const uint32_t> commands) {
	KYTY_PROFILER_BLOCK("CommandProcessor::Process");
	EXIT_IF(g_current_execution != nullptr);
	EXIT_IF(commands.size() > UINT32_MAX);
	if (execution.m_buffer_stack.empty() && !commands.empty()) {
		execution.m_buffer_stack.push_back({commands});
	}
	execution.m_suspended     = false;
	execution.m_made_progress = false;

	struct ExecutionScope {
		explicit ExecutionScope(Pm4Execution& execution) { g_current_execution = &execution; }
		~ExecutionScope() { g_current_execution = nullptr; }
	} execution_scope(execution);

	ProcessPm4(execution);
	return execution.m_buffer_stack.empty() ? Pm4ProcessResult::Complete
	                                        : Pm4ProcessResult::Blocked;
}

void CommandProcessor::ProcessIndirectBuffer(std::span<const uint32_t> commands, bool chain) {
	EXIT_IF(g_current_execution == nullptr);
	EXIT_IF(!g_current_execution->m_next_buffer.empty());
	g_current_execution->m_next_buffer = commands;
	g_current_execution->m_chain       = chain;
}

void CommandProcessor::SuspendPm4() {
	EXIT_IF(g_current_execution == nullptr);
	g_current_execution->m_suspended = true;
}

void CommandProcessor::ProcessPm4(Pm4Execution& execution) {
	const bool debug_dump = graphics_debug_dump_enabled();
	while (!execution.m_buffer_stack.empty()) {
		if (g_gpu_state != nullptr) {
			g_gpu_state->ProcessCommands();
		}
		auto& cursor = execution.m_buffer_stack.back();
		if (cursor.offset_dw == cursor.commands.size()) {
			execution.m_buffer_stack.pop_back();
			continue;
		}

		const auto* const packet        = cursor.commands.data() + cursor.offset_dw;
		const auto        total_dw      = static_cast<uint32_t>(cursor.commands.size());
		const auto        remaining_dw  = total_dw - cursor.offset_dw;
		const auto        packet_header = packet[0];
		const auto        opcode        = (packet_header >> 8u) & 0xffu;

		if (packet_header == 0x80000000u || Pm4::PacketSizeDw(packet_header) == 1u) {
			cursor.offset_dw++;
			execution.m_made_progress = true;
			continue;
		}

		EXIT_NOT_IMPLEMENTED(remaining_dw < 2);

		if (debug_dump) {
			LOGF("CP packet: offset=0x%05" PRIx32 " cmd_id=0x%08" PRIx32 " op=0x%02" PRIx32
			     " len=%" PRIu32 "\n",
			     cursor.offset_dw, packet_header, opcode, KYTY_PM4_LEN(packet_header));
		}

		if ((packet_header & 1u) != 0 && ShouldSkipPredicatedPackets()) {
			auto packet_dw = KYTY_PM4_LEN(packet_header);
			EXIT_NOT_IMPLEMENTED(packet_dw > remaining_dw);
			cursor.offset_dw += packet_dw;
			execution.m_made_progress = true;
			continue;
		}

		auto handler = g_cp_op_func[opcode];

		if (handler == nullptr) {
			const auto offset = cursor.offset_dw;
			LOGF("unknown PM4 packet: data=0x%016" PRIx64 ", num_dw=%" PRIu32
			     ", offset=0x%05" PRIx32 ", current=0x%016" PRIx64 "\n",
			     reinterpret_cast<uint64_t>(packet - offset), total_dw, offset,
			     reinterpret_cast<uint64_t>(packet));
			const auto  dump_begin = (offset > 8 ? offset - 8 : 0);
			const auto  dump_end   = std::min<uint32_t>(total_dw, offset + 16);
			auto* const base       = packet - offset;
			for (uint32_t i = dump_begin; i < dump_end; i++) {
				LOGF("\t%05" PRIx32 "%s %08" PRIx32 "\n", i, (i == offset ? ":" : " "), base[i]);
			}
			EXIT("unknown op\n\t%05" PRIx32 ":\n\tcmd_id = %08" PRIx32 "\n", offset, packet_header);
		}

		const auto packet_dw =
		    handler(*this, packet_header & ~1u, packet + 1, remaining_dw, total_dw) + 1;
		EXIT_IF(packet_dw > remaining_dw);
		if (execution.m_suspended) {
			// KYTY_LOG_CP_SUSPEND=1: each packet a queue stops on (once per position), so a stalled
			// queue names the wait that holds it.
			static const bool log_suspend = [] {
				const char* v = std::getenv("KYTY_LOG_CP_SUSPEND");
				return v != nullptr && v[0] == '1';
			}();
			static thread_local const uint32_t* last_suspend = nullptr;
			if (log_suspend && packet != last_suspend) {
				last_suspend = packet;
				LOGF("CP suspended: queue 0x%x op=0x%02" PRIx32 " r=0x%02" PRIx32 " at 0x%016" PRIx64
				     " dw %" PRIu32 "/%" PRIu32 ": %08" PRIx32 " %08" PRIx32 " %08" PRIx32 " %08" PRIx32
				     " %08" PRIx32 "\n",
				     static_cast<unsigned>(m_interrupt_event_id), opcode, KYTY_PM4_R(packet_header), reinterpret_cast<uint64_t>(packet),
				     total_dw - remaining_dw, total_dw, packet[1], remaining_dw > 2 ? packet[2] : 0u,
				     remaining_dw > 3 ? packet[3] : 0u, remaining_dw > 4 ? packet[4] : 0u,
				     remaining_dw > 5 ? packet[5] : 0u);
			}
			return;
		}
		cursor.offset_dw += packet_dw;
		execution.m_made_progress = true;
		if (!execution.m_next_buffer.empty()) {
			// Chains and taken branches reuse the fetcher; only calls retain a return cursor.
			if (execution.m_chain) {
				cursor = {execution.m_next_buffer};
			} else {
				execution.m_buffer_stack.push_back({execution.m_next_buffer});
			}
			execution.m_next_buffer = {};
		}
	}
}

void CommandProcessor::SetPredication(uint32_t condition, uint32_t op, uint32_t wait_op,
                                      const volatile void* address) {
	uint64_t value = 0;

	switch (op) {
		case 0x00:
			m_predicate_skip = false;
			return;
		case 0x01: {
			EXIT_NOT_IMPLEMENTED(address == nullptr);
			// One begin/end pair per DB; bit 63 marks each counter ready.
			constexpr uint64_t ready_bit = 1ull << 63u;
			const auto* results = reinterpret_cast<const volatile uint64_t*>(address);
			for (uint32_t db = 0; db < 16u; db++) {
				const auto begin = results[db * 2u];
				const auto end   = results[db * 2u + 1u];
				if ((begin & end & ready_bit) == 0) {
					if (wait_op == 0) {
						SuspendPm4();
					} else {
						m_predicate_skip = false;
					}
					return;
				}
				value += end - begin;
			}
		} break;
		case 0x03:
			// The wait selector applies only to Z-pass query readiness.
			EXIT_NOT_IMPLEMENTED(address == nullptr);
			value = *reinterpret_cast<const volatile uint64_t*>(address);
			break;
		default: EXIT("unknown predication op: 0x%08" PRIx32 "\n", op);
	}
	switch (condition) {
		case 0x00: m_predicate_skip = (value != 0); break;
		case 0x01: m_predicate_skip = (value == 0); break;
		default: EXIT("unknown predication condition: 0x%08" PRIx32 "\n", condition);
	}
}

// The label and the interrupt of an end-of-pipe event. The native path ran the buffer to completion before this
// processor came to it, so both go out at once. GDS data (DATA_SEL 5) it wrote itself, from the partition its jobs own.
void CommandProcessor::ReleaseMem(uint32_t data_sel, uint32_t interrupt_selector, void* address,
                                  uint64_t data, uint32_t interrupt_context_id) {
	if (graphics_debug_dump_enabled()) {
		LOGF("CommandProcessor::ReleaseMem()\n"
		     "\t data_sel           = %" PRIu32 "\n"
		     "\t interrupt_selector = %" PRIu32 "\n"
		     "\t address            = 0x%016" PRIx64 "\n"
		     "\t data               = 0x%016" PRIx64 "\n"
		     "\t interrupt_context  = 0x%08" PRIx32 "\n",
		     data_sel, interrupt_selector, reinterpret_cast<uint64_t>(address), data,
		     interrupt_context_id);
	}

	// QueuedInterrupt: kNone, kOnly, kAfterWriteConfirm, kDataAfterWriteConfirm, kSendIntCtx.
	EXIT_NOT_IMPLEMENTED(interrupt_selector > 4);
	const bool interrupt = (interrupt_selector != 0 && interrupt_selector != 3);
	// kSendIntCtx has no label, and kOnly writes none on graphics queues.
	if (address == nullptr || interrupt_selector == 4 ||
	    (interrupt_selector == 1 && !IsAsyncComputeQueue())) {
		data_sel = 0;
	}
	// EndOfPipeData: kNone, kImmediate32b, kImmediate64b, kRefClk; 5 reads GDS.
	switch (data_sel) {
		case 0:
		case 5: break;
		case 1: {
			const auto value = static_cast<uint32_t>(data);
			std::memcpy(address, &value, sizeof(value));
			break;
		}
		case 3: data = Sync::ReadReferenceClock(); [[fallthrough]];
		case 2: std::memcpy(address, &data, sizeof(data)); break;
		default: EXIT("unknown release_mem data selector: %" PRIu32 "\n", data_sel);
	}
	// A kernel context (bit 27) is an EOP flip's: the flip takes its place in VideoOut's order of flip releases here.
	if (interrupt) {
		m_renderer.TriggerInterrupt(m_interrupt_event_id, interrupt_context_id);
	}
}

void CommandProcessor::Flip(int handle, int index, int flip_mode, int64_t flip_arg) {
	if (graphics_debug_dump_enabled()) {
		LOGF("CommandProcessor::Flip()\n");
	}
	auto& command = CurrentBuffer();
	auto  request = Sync::PrepareVideoOutFlip(command, handle, index, flip_mode, flip_arg);
	GetScheduler().DeferPresentationCompletion(
	    [&renderer = m_renderer, request] { renderer.GetVideoOut().CompleteFlip(request); });
	GetScheduler().Flush();
}

void CommandProcessor::EopFlip(int handle, int index, int flip_mode, int64_t flip_arg) {
	Flip(handle, index, flip_mode, flip_arg);
}

void CommandProcessor::EopFlipRequest(uint64_t request_id) {
	auto& command = CurrentBuffer();
	if (!m_renderer.GetVideoOut().PrepareFlip(request_id, command)) {
		// Its frame was copied ahead (EopFlipAhead): a submission now would only queue behind the next frame.
		m_renderer.GetVideoOut().CompleteFlip(request_id);
		return;
	}
	GetScheduler().DeferPresentationCompletion(
	    [&renderer = m_renderer, request_id] { renderer.GetVideoOut().CompleteFlip(request_id); });
	GetScheduler().Flush();
}

// KYTY_FLIP_AHEAD_FENCE (nativeShadow.h): the title's job fence as a semaphore the flip's passes wait on. GPU thread
// only. A semaphore is destroyed once the submission that waited on it has run; at most 16 are kept (the oldest is
// waited for).
namespace {
struct FlipFenceWaits {
	struct Used {
		vk::Semaphore semaphore;
		uint64_t      tick;
	};
	std::deque<Used> used;
	uint64_t         missing = 0;
};
FlipFenceWaits g_flip_fence_waits;

vk::Semaphore ImportFlipFence(GraphicContext& graphics, int fd, const char** why) {
	if (fd < 0) {
		*why = "the title's job has no fence";
		return nullptr;
	}
	static const auto import_fd = reinterpret_cast<PFN_vkImportSemaphoreFdKHR>(
	    graphics.external_semaphore_fd_enabled ? VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr(static_cast<VkDevice>(graphics.device), "vkImportSemaphoreFdKHR") : nullptr);
	if (import_fd == nullptr) {
		::close(fd);
		*why = "the device has no VK_KHR_external_semaphore_fd";
		return nullptr;
	}
	vk::SemaphoreCreateInfo create_info {};
	vk::Semaphore           semaphore = nullptr;
	if (graphics.device.createSemaphore(&create_info, nullptr, &semaphore) != vk::Result::eSuccess) {
		::close(fd);
		*why = "no semaphore";
		return nullptr;
	}
	VkImportSemaphoreFdInfoKHR info {};
	info.sType      = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR;
	info.semaphore  = static_cast<VkSemaphore>(semaphore);
	info.flags      = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT;
	info.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
	info.fd         = fd;
	if (import_fd(static_cast<VkDevice>(graphics.device), &info) != VK_SUCCESS) { // (the fd stays ours on failure)
		::close(fd);
		graphics.device.destroySemaphore(semaphore, nullptr);
		*why = "the fence could not be imported";
		return nullptr;
	}
	return semaphore;
}
} // namespace

void CommandProcessor::EopFlipAhead(uint32_t ctx) {
	auto& video_out = m_renderer.GetVideoOut();
	if (!NativeGpu::FlipAheadFenceOn()) {
		if (video_out.PrepareFlipAhead(ctx, CurrentBuffer())) {
			GetScheduler().Flush();
			video_out.DrawFlipAhead();
		}
		return;
	}
	auto& graphics = m_renderer.GetGraphics();
	auto& waits    = g_flip_fence_waits;
	while (!waits.used.empty() && (waits.used.size() >= 16 || GetScheduler().IsFree(waits.used.front().tick))) {
		GetScheduler().Wait(waits.used.front().tick);
		graphics.device.destroySemaphore(waits.used.front().semaphore, nullptr);
		waits.used.pop_front();
	}
	const char*         why       = "";
	const vk::Semaphore semaphore = ImportFlipFence(graphics, NativeGpu::ShadowTakeFlipFence(ctx), &why);
	if (semaphore == nullptr) {
		// Not queued ahead: the flip's frame is taken at its interrupt, as with KYTY_FLIP_AHEAD=0.
		if (waits.missing++ == 0 || waits.missing % 10000 == 0) {
			std::fprintf(stderr, "flip ahead: %s: the flip's frame is taken at its interrupt (%llu so far)\n", why,
			             static_cast<unsigned long long>(waits.missing));
		}
		return;
	}
	if (!video_out.PrepareFlipAhead(ctx, CurrentBuffer())) {
		graphics.device.destroySemaphore(semaphore, nullptr);
		return;
	}
	// The copy's submission waits for the title's job; the swapchain image's pass follows it on the same queue.
	SubmitInfo submit;
	submit.AddWait(semaphore, 0);
	const uint64_t tick = GetScheduler().CurrentTick();
	GetScheduler().Flush(submit);
	waits.used.push_back({semaphore, tick});
	video_out.DrawFlipAhead();
}

void CommandProcessor::PrepareCpuFlip(uint64_t request_id) {
	auto& command = CurrentBuffer();
	if (!m_renderer.GetVideoOut().PrepareFlip(request_id, command)) { // (as EopFlipRequest)
		m_renderer.GetVideoOut().CompleteFlip(request_id);
		return;
	}
	GetScheduler().DeferPresentationCompletion(
	    [this, request_id] { m_renderer.GetVideoOut().CompleteFlip(request_id); });
	GetScheduler().Flush();
}

bool GuestGpu::IsGpuThread() noexcept {
	return g_gpu_state != nullptr;
}

bool GuestGpu::DrainInSubmitWait() {
	static const bool enabled = [] {
		const char* v = std::getenv("KYTY_GPU_DRAIN_IN_SUBMIT_WAIT");
		return v != nullptr && v[0] == '1' && v[1] == '\0';
	}();
	return enabled;
}

bool GuestGpu::HasPendingCommands() const {
	return m_pending_commands.load(std::memory_order_acquire) != 0;
}

void GuestGpu::RunPendingCommands() {
	EXIT_IF(!IsGpuThread());
	ProcessCommands();
}

} // namespace Libs::Graphics

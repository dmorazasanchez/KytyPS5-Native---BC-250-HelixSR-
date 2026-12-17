// Observe-only log of the GPU timestamps a title writes (RELEASE_MEM / COPY_DATA with the GPU clock, 100 MHz), to see
// which stretch of a frame a game's own GPU timer measures. Diagnostic: off unless KYTY_NATIVE_GPU_TS_LOG is set.
//
// KYTY_NATIVE_GPU_TS_LOG=<file> turns it on. From KYTY_NATIVE_GPU_TS_LOG_START seconds after the first timestamp
// (default 50) for KYTY_NATIVE_GPU_TS_LOG_FLIPS displayed flips (default 600, at most 6000):
// - each guest buffer the label pipeline queues gets an id (NewBuffer); while it is translated (SetCurrent) the
//   translator notes each timestamp it emits for the title (address, ring, order in the buffer);
// - when the tracker finishes that buffer (BufferDone: the GPU has passed its end), its timestamps are read and written,
//   one CSV line each, with the flip at translation and at completion. Timestamps of a buffer without an id are counted
//   only.
// At most 300000 notes and 4096 open buffers are kept (the oldest open buffer is dropped past that); nothing is written
// to guest memory, the command stream or the GPU.
// Output: `T,<flip_noted>,<flip_done>,<buffer>,<seq>,<ring>,<addr>,<done_us>,<value>,<prev>` (prev: the value at the
// address when the translator emitted the write) and `F,<flip>,<host_us>`; ring 0 gfx, 1 compute.
#pragma once
#include <cstdint>
namespace NativeTimestampLog {
// Cheap: true while the log is on and not finished.
bool Active();
// A new guest buffer (0 when off).
uint64_t NewBuffer();
// The buffer the calling thread translates now (0: none).
void SetCurrent(uint64_t buffer);
// A timestamp the translator emits for the title (GPU clock written to `addr`).
void Note(uint64_t addr, bool compute_ring);
// The tracker has finished the buffer.
void BufferDone(uint64_t buffer);
// Every displayed flip.
void NoteFlip();
} // namespace NativeTimestampLog

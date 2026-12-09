#ifndef EMULATOR_INCLUDE_EMULATOR_KERNEL_MEMORYBUDGET_H_
#define EMULATOR_INCLUDE_EMULATOR_KERNEL_MEMORYBUDGET_H_

#include <cstdint>

namespace Libs::LibKernel::Memory {

// How the guest's physical memory is carved up. The console gives a title 12,800 MiB (12.5 GiB) of
// game-visible memory in base mode, 1,216 MiB more in PS5 Pro/Trinity mode; a 64 MiB cache reserve
// and the table overhead come off the top, and the title's flexible memory is carved out of what is
// left, because FlexibleMemory starts at PhysicalMemory::Size(). sceKernelGetDirectMemorySize()
// reports the result, and titles size their pools from it.
//
// A title can plan for more direct memory than a console of this mode would give: PPSA38500 asks for
// 6,181 MiB of live allocations plus one 6,228 MiB request, all sizes hardcoded in the eboot, which
// is 12,409 MiB against the 12,288 MiB a base console reports (121 MiB short). KYTY_DIRECT_MEMORY_MB
// raises the arena to an absolute direct-memory size in MiB without touching anything else; when it
// is unset the plan is exactly the console's.
struct GuestMemoryPlan {
	uint64_t guest_memory = 0; // physical arena: direct + flexible
	uint64_t direct       = 0; // what sceKernelAllocateDirectMemory can hand out
	bool     valid        = false;
};

// The override only ever grows the arena: a smaller value than the console's own is ignored.
inline GuestMemoryPlan PlanGuestMemory(uint64_t budget, uint64_t cache_size, uint64_t table_overhead,
                                       uint64_t flexible, uint64_t direct_mib_override) {
	GuestMemoryPlan plan;
	if (budget <= cache_size + table_overhead + flexible) {
		return plan; // the budget cannot even hold the reservations
	}
	plan.guest_memory = budget - cache_size - table_overhead;
	plan.direct       = plan.guest_memory - flexible;
	if (direct_mib_override != 0) {
		const uint64_t wanted = direct_mib_override * 1024ull * 1024ull;
		if (wanted > plan.direct) {
			plan.direct       = wanted;
			plan.guest_memory = wanted + flexible;
		}
	}
	plan.valid = true;
	return plan;
}

// "12480" -> 12480 MiB. Missing, empty or non-numeric input, and anything above 1 TiB, means "unset".
inline uint64_t ParseDirectMemoryMiB(const char* text) {
	if (text == nullptr || text[0] == '\0') {
		return 0;
	}
	uint64_t value = 0;
	for (const char* p = text; *p != '\0'; p++) {
		if (*p < '0' || *p > '9') {
			return 0;
		}
		value = value * 10ull + static_cast<uint64_t>(*p - '0');
		if (value > (1ull << 20u)) {
			return 0;
		}
	}
	return value;
}

} // namespace Libs::LibKernel::Memory

#endif /* EMULATOR_INCLUDE_EMULATOR_KERNEL_MEMORYBUDGET_H_ */

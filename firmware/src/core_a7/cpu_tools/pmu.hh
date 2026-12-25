#pragma once
#include <array>
#include <cstdint>

namespace MetaModule
{

// Cortex-A7 Performance Monitoring Unit. Each core has its own.
struct Pmu {
	enum Event : uint32_t {
		L1IRefill = 0x01,
		L1DRefill = 0x03,
		L1DAccess = 0x04,
		InstrRetired = 0x08,
		BranchMispredict = 0x10,
		MemAccess = 0x13,
		L2Access = 0x16,
		L2Refill = 0x17,
	};

	static constexpr unsigned NumCounters = 4;
	using Counts = std::array<uint32_t, NumCounters>;

	// Starts the cycle counter of the calling core. After this, any code
	// (including plugins) can read it with cycles()
	static void enable_cycle_counter() {
		uint32_t pmcr;
		asm volatile("mrc p15, 0, %0, c9, c12, 0" : "=r"(pmcr));
		pmcr |= 1;			  // E: enable
		pmcr &= ~(1u << 3);	  // D: count every cycle, not every 64th
		pmcr &= ~(1u << 5);	  // DP: count even when events are prohibited
		asm volatile("mcr p15, 0, %0, c9, c12, 0" ::"r"(pmcr));
		asm volatile("mcr p15, 0, %0, c9, c12, 1" ::"r"(1u << 31)); // PMCNTENSET
		asm volatile("isb");
	}

	static void select_events(std::array<Event, NumCounters> const &events) {
		for (uint32_t i = 0; i < NumCounters; i++) {
			asm volatile("mcr p15, 0, %0, c9, c12, 5" ::"r"(i)); // PMSELR
			asm volatile("isb");
			asm volatile("mcr p15, 0, %0, c9, c13, 1" ::"r"((uint32_t)events[i])); // PMXEVTYPER
		}
		asm volatile("mcr p15, 0, %0, c9, c12, 1" ::"r"((1u << NumCounters) - 1)); // PMCNTENSET
		asm volatile("isb");
	}

	static uint32_t cycles() {
		uint32_t c;
		asm volatile("isb");
		asm volatile("mrc p15, 0, %0, c9, c13, 0" : "=r"(c));
		return c;
	}

	static Counts read_events() {
		Counts counts;
		for (uint32_t i = 0; i < NumCounters; i++) {
			asm volatile("mcr p15, 0, %0, c9, c12, 5" ::"r"(i));
			asm volatile("isb");
			asm volatile("mrc p15, 0, %0, c9, c13, 2" : "=r"(counts[i]));
		}
		return counts;
	}
};

} // namespace MetaModule

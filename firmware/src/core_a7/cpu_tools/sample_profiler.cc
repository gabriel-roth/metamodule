#include "core_a7/cpu_tools/sample_profiler.hh"
#include "drivers/interrupt.hh"
#include "drivers/stm32xx.h"

extern "C" {
// In startup_ca7.s: a vector table whose IRQ entry stores the interrupted
// PC and LR, and the GIC's running priority, in mm_prof_irq_frame, and then does the same as the normal one.
extern uint32_t mm_prof_vectors[];
extern volatile uint32_t mm_prof_irq_frame[3];
extern uint32_t mm_prof_irq_stack_end[];
}

namespace MetaModule
{

namespace
{
// The generic timer runs at 24MHz: 2400 ticks => 10kHz
constexpr uint32_t BaseIntervalTicks = 2048;
constexpr uint32_t JitterMask = 0x2FF;

// What GICC_RPR reads when no interrupt is active is 0xFF. Only the top 5 bits are implemented
constexpr uint32_t IdlePriority = 0xF8;

uint32_t get_vbar() {
	uint32_t vbar;
	asm volatile("mrc p15, 0, %0, c12, c0, 0" : "=r"(vbar));
	return vbar;
}

void set_vbar(uint32_t vbar) {
	asm volatile("mcr p15, 0, %0, c12, c0, 0" ::"r"(vbar));
	__ISB();
}

// The normal IRQ entry doesn't use the IRQ-mode stack, so the aux core has none
void set_irq_mode_stack(uint32_t *stack) {
	// Must not be sp or lr, which are different registers in IRQ mode
	register uint32_t *sp_irq asm("r0") = stack;
	asm volatile("cps #0x12 \n"
				 "mov sp, r0 \n"
				 "cps #0x1F \n"
				 :
				 : "r"(sp_irq)
				 : "memory");
}
} // namespace

SampleProfiler::SampleProfiler()
	: samples_(MaxSamples) {
}

SampleProfiler::~SampleProfiler() {
	stop();
}

void SampleProfiler::start() {
	if (running_)
		return;

	num_samples_ = 0;

	auto isr = [this] {
		take_sample();
	};

	// Which one fires depends on whether the bootloader left us in the secure state
	// Highest priority, so it can't be delayed until some other interrupt has finished
	mdrivlib::InterruptManager::register_and_start_isr(SecurePhysicalTimer_IRQn, 0, 0, isr);
	mdrivlib::InterruptManager::register_and_start_isr(NonSecurePhysicalTimer_IRQn, 0, 0, isr);

	__disable_irq();
	set_irq_mode_stack(mm_prof_irq_stack_end);
	saved_vbar_ = get_vbar();
	set_vbar(reinterpret_cast<uint32_t>(mm_prof_vectors));
	arm_timer();
	PL1_SetControl(1);
	__ISB();
	running_ = true;
	__enable_irq();
}

void SampleProfiler::stop() {
	if (!running_)
		return;

	__disable_irq();
	PL1_SetControl(0);
	__ISB();
	set_vbar(saved_vbar_);
	mdrivlib::InterruptControl::disable_irq(SecurePhysicalTimer_IRQn);
	mdrivlib::InterruptControl::disable_irq(NonSecurePhysicalTimer_IRQn);
	running_ = false;
	__enable_irq();
}

// Irregular, so sampling can't lock on to a module that does something every N frames
void SampleProfiler::arm_timer() {
	jitter_ = jitter_ * 1664525 + 1013904223;
	PL1_SetLoadValue(BaseIntervalTicks + ((jitter_ >> 16) & JitterMask));
	__ISB();
}

void SampleProfiler::take_sample() {
	if (!running_) {
		// Already pending when stop() was called
		return;
	}

	// Don't blame the module for time spent in another interrupt
	const bool was_in_isr = mm_prof_irq_frame[2] < IdlePriority;

	auto idx = num_samples_.load(std::memory_order_relaxed);
	if (active_.load(std::memory_order_relaxed) && !was_in_isr && idx < samples_.size()) {
		samples_[idx] = {mm_prof_irq_frame[0], mm_prof_irq_frame[1]};
		num_samples_.store(idx + 1, std::memory_order_relaxed);
	}

	arm_timer(); // also clears the interrupt
}

} // namespace MetaModule

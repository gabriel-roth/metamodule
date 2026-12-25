#pragma once
#include <atomic>
#include <cstdint>
#include <span>
#include <vector>

namespace MetaModule
{

// Statistical profiler for code running in the main context of the calling
// core: a timer interrupts it at slightly irregular intervals, and the address
// it was executing is recorded.
class SampleProfiler {
public:
	struct Sample {
		uint32_t pc;
		uint32_t lr; // the caller, if pc is in a function that doesn't call others
	};

	static constexpr unsigned MaxSamples = 32768;

	SampleProfiler();
	~SampleProfiler();

	SampleProfiler(SampleProfiler const &) = delete;
	SampleProfiler &operator=(SampleProfiler const &) = delete;

	// Must be called on the same core
	void start();
	void stop();

	// Samples are only kept while active
	void set_active(bool active) {
		active_.store(active, std::memory_order_relaxed);
	}

	std::span<Sample> samples() {
		return {samples_.data(), num_samples_.load()};
	}

	bool is_full() const {
		return num_samples_.load(std::memory_order_relaxed) >= MaxSamples;
	}

private:
	void take_sample();
	void arm_timer();

	std::vector<Sample> samples_;
	std::atomic<unsigned> num_samples_ = 0;
	std::atomic<bool> active_ = false;
	uint32_t saved_vbar_ = 0;
	uint32_t jitter_ = 1;
	bool running_ = false;
};

} // namespace MetaModule

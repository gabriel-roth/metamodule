#pragma once
#include "CoreModules/elements/element_counter.hh"
#include "CoreModules/moduleFactory.hh"
#include "core_a7/cpu_tools/bench_args.hh"
#include "drivers/stm32xx.h"
#include "load_test/tester.hh"
#include "patch_play/modules_helpers.hh"
#include "patch_play/plugin_module.hh"
#include "system/abort_rescue.hh"
#include <bit>
#include <csetjmp>
#include <cstdio>
#include <memory>
#include <random.hpp>
#include <vector>

namespace MetaModule
{

// Runs one module by itself in the main context of the aux core, outside of any
// patch. Everything it's fed is the same from run to run, so that two builds of
// a module can be compared.
class ModuleRunner {
public:
	using BenchArgs = CpuToolArgs::BenchArgs;
	using Signal = CpuToolArgs::Signal;

	// Calls fn, which can call the module.
	// Returns false if the module threw an exception or crashed.
	template<typename Fn>
	__attribute__((noinline)) bool guarded(Fn fn) {
		AbortRescue rescue;
		if (setjmp(rescue.jb) != 0) {
			__enable_irq(); // step() might have had them masked
			printf("error: module crashed (see [abort] and [rescue] messages)\n");
			(void)module.release(); // Leak it: its destructor can't be trusted
			return false;
		}
		rescue.arm();

		try {
			fn();
			return true;
		} catch (std::exception &e) {
			printf("error: module threw an exception: %s\n", e.what());
		} catch (...) {
			printf("error: module threw an exception\n");
		}
		__enable_irq();
		return false;
	}

	// Call from guarded(). state is from CoreProcessor::save_state(), or empty.
	// values are param values, indexed by param id: may be empty.
	bool create(BenchArgs const &args_, float sample_rate, std::string_view state, std::span<const float> values) {
		args = args_;

		auto const &info = ModuleFactory::getModuleInfo(args.slug);
		counts = ElementCount::count(info.elements);

		// Modules using rack::random get the same numbers each time
		rack::random::local().seed(0x4d4d, 0x4350);

		module = ModuleFactory::create(args.slug);
		if (!module)
			return false;

		module->mark_all_inputs_unpatched();
		module->mark_all_outputs_unpatched();
		module->set_samplerate(sample_rate);

		for (auto i = 0u; i < counts.num_inputs; i++) {
			if (args.is_in_patched(i))
				module->mark_input_patched(i);
		}
		for (auto i = 0u; i < counts.num_outputs; i++) {
			if (args.is_out_patched(i))
				module->mark_output_patched(i);
		}

		if (state.size())
			module->load_state(state);

		plugin_module_init(module);

		set_params(info, values);
		connect_inputs();
		connect_outputs();
		return true;
	}

	// Call from guarded()
	void destroy() {
		if (module) {
			plugin_module_deinit(module);
			module.reset();
		}
	}

	bool is_running() const {
		return module != nullptr;
	}

	// Put the next frame of signals on the input jacks
	void feed() {
		for (auto &in : inputs) {
			if (in.poly.voltages) {
				for (auto ch = 0u; ch < NumChans; ch++)
					in.poly.voltages[ch] = next_volts(in.first_osc + ch);
				*in.poly.channels = NumChans;
			} else {
				module->set_input(in.jack, next_volts(in.first_osc));
			}
		}
	}

	void update() {
		module->update();
	}

	size_t num_output_values() const {
		return outputs.size();
	}

	// Outputs jack 0 chan 0, jack 0 chan 1, ... with one chan per jack unless in=poly
	float output(size_t idx) const {
		auto const &out = outputs[idx];
		if (out.poly.voltages)
			return out.chan < *out.poly.channels ? out.poly.voltages[out.chan] : 0.f;
		return out.chan == 0 ? module->get_output(out.jack) : 0.f;
	}

	unsigned output_jack(size_t idx) const {
		return outputs[idx].jack;
	}

	unsigned output_chan(size_t idx) const {
		return outputs[idx].chan;
	}

private:
	static constexpr unsigned NumChans = CoreProcessor::MaxPolyChannels;

	void set_params(ModuleInfoView const &info, std::span<const float> values) {
		if (values.size()) {
			for (auto i = 0u; i < values.size(); i++)
				module->set_param(i, values[i]);
		} else {
			// Same as when adding the module to a patch
			for (unsigned i = 0; auto const &element : info.elements) {
				if (auto def_val = get_normalized_default_value(element))
					module->set_param(info.indices[i].param_idx, *def_val);
				i++;
			}
		}

		if (args.all_params) {
			for (auto i = 0u; i < counts.num_params; i++)
				module->set_param(i, *args.all_params);
		}

		for (auto [id, val] : args.params) {
			if (id < counts.num_params)
				module->set_param(id, val);
			else
				printf("warning: no param %u\n", id);
		}
	}

	void connect_inputs() {
		inputs.clear();
		oscs.clear();

		if (args.signal == Signal::Zero) {
			for (auto i = 0u; i < counts.num_inputs; i++) {
				if (args.is_in_patched(i))
					module->set_input(i, 0.f);
			}
		}
		if (args.signal == Signal::None || args.signal == Signal::Zero)
			return;

		// The same oscillators for a jack no matter which others are patched
		oscs = args.signal == Signal::Lfo ? ModuleLoadTester::make_oscs<2, 10>(counts.num_inputs * NumChans) :
											ModuleLoadTester::make_oscs<400, 6000>(counts.num_inputs * NumChans);

		for (auto i = 0u; i < counts.num_inputs; i++) {
			if (!args.is_in_patched(i))
				continue;

			Input in{.jack = i, .first_osc = i * NumChans};
			if (args.signal == Signal::Poly) {
				in.poly = plugin_module_get_poly_input_buffer(module, i);
				if (!in.poly.channels)
					in.poly = {};
			}
			inputs.push_back(in);
		}
	}

	void connect_outputs() {
		outputs.clear();
		auto chans = args.signal == Signal::Poly ? NumChans : 1;
		for (auto i = 0u; i < counts.num_outputs; i++) {
			if (!args.is_out_patched(i))
				continue;
			auto poly = plugin_module_get_poly_output_buffer(module, i);
			if (args.signal != Signal::Poly || !poly.channels)
				poly = {};
			for (auto ch = 0u; ch < (poly.voltages ? chans : 1); ch++)
				outputs.push_back({.jack = i, .chan = ch, .poly = poly});
		}
	}

	float next_volts(unsigned osc) {
		return oscs[osc].process_float() * 10.f - 5.f;
	}

	struct Input {
		unsigned jack{};
		unsigned first_osc{};
		CoreProcessor::PolyPortBuffer poly{};
	};

	struct Output {
		unsigned jack{};
		unsigned chan{};
		CoreProcessor::PolyPortBuffer poly{};
	};

	BenchArgs args;
	ElementCount::Counts counts;
	std::unique_ptr<CoreProcessor> module;
	std::vector<Input> inputs;
	std::vector<Output> outputs;
	std::vector<TriangleOscillator<48000>> oscs;
};

} // namespace MetaModule

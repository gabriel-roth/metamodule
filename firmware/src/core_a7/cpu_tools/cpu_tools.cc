#include "core_a7/cpu_tools/cpu_tools.hh"
#include "core_a7/cpu_tools/module_runner.hh"
#include "core_a7/cpu_tools/pmu.hh"
#include "core_a7/cpu_tools/sample_profiler.hh"
#include "coreproc_plugin/async_thread_control.hh"
#include "git_version.h"
#include "lvgl.h"
#include "memory/plugin_arena.hh"
#include "patch_play/modules_helpers.hh"
#include "usb/device_cdc/cpu_tool_names.hh"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <malloc.h>
#include <optional>

namespace MetaModule
{

namespace
{
constexpr float TimerHz = 24'000'000.f; // of CycleCounter and PL1_GetCurrentPhysicalValue()

// While an interrupt is masked the audio core might be waiting for us, so only
// mask them for the duration of one frame
struct MaskIrqs {
	uint32_t cpsr = __get_CPSR();
	MaskIrqs() {
		__disable_irq();
	}
	~MaskIrqs() {
		if (!(cpsr & CPSR_I_Msk))
			__enable_irq();
	}
};

void hash_float(uint32_t &hash, float val) {
	auto bits = std::bit_cast<uint32_t>(val);
	for (auto i = 0; i < 4; i++) {
		hash = (hash ^ (bits & 0xFF)) * 16777619u; // FNV-1a
		bits >>= 8;
	}
}

float cpu_mhz() {
	auto t0 = (uint32_t)PL1_GetCurrentPhysicalValue();
	auto c0 = Pmu::cycles();
	while ((uint32_t)PL1_GetCurrentPhysicalValue() - t0 < 24000)
		;
	auto cycles = Pmu::cycles() - c0;
	auto ticks = (uint32_t)PL1_GetCurrentPhysicalValue() - t0;
	return (float)cycles / (float)ticks * (TimerHz / 1e6f);
}

// If the chip refuses, bench still works but can't count events
__attribute__((noinline)) void permit_event_counting() {
	AbortRescue rescue;
	if (setjmp(rescue.jb) != 0) {
		__enable_irq();
		printf("warning: not allowed to count events\n");
		return;
	}
	rescue.arm();
	Pmu::permit_event_counting();
}

const char *signal_name(CpuToolArgs::Signal signal) {
	using enum CpuToolArgs::Signal;
	return signal == None ? "none" : signal == Zero ? "zero" : signal == Lfo ? "lfo" : signal == Audio ? "audio" : "poly";
}

} // namespace

void CpuTools::run(std::string_view line) {
	auto words = CpuToolArgs::split(line);
	if (words.empty()) {
		done(false);
		return;
	}

	auto cmd = words[0];
	words.erase(words.begin());

	auto is = [cmd](std::string_view name) {
		return CpuToolNames::equals(cmd, name);
	};

	// Everything below touches the modules, which the loader is about to replace
	if (loader.is_loading_patch() && !is("tools") && !is("info")) {
		printf("error: busy loading a patch, try again\n");
		done(false);
		return;
	}

	bool ok = true;

	if (is("tools"))
		printf("Commands, see docs/cpu-tools.md:\n"
			   "  info                        firmware version, clocks, audio settings\n"
			   "  cpu [secs]                  measure the playing patch and each of its modules\n"
			   "  bench Brand:Module [opts]   measure one module on its own\n"
			   "  prof Brand:Module [opts]    find which code of a module takes the time\n"
			   "  render Brand:Module [opts]  print a module's output samples\n"
			   "     opts: in=none|zero|lfo|audio|poly n=FRAMES warm=FRAMES sr=HZ secs=N\n"
			   "           ins=0,2 outs=1 pall=0.5 p3=0.25\n"
			   "     use #ID instead of Brand:Module to copy a module of the playing patch\n"
			   "  params Brand:Module|#ID     list params and jacks\n"
			   "  set ID PARAM VALUE          set a param (0-1) of the playing patch\n"
			   "  balance [auto|0,1,...]      which core runs each module\n"
			   "  audio [HZ BLOCKSIZE]        sample rate and block size, until restarted\n"
			   "  play, stop                  start or stop the patch\n"
			   "  list [Brand]                list brands or modules\n"
			   "  plugins                     loaded plugins and their addresses\n"
			   "  mem                         memory usage\n");
	else if (is("info"))
		ok = info();
	else if (is("cpu"))
		ok = start_live_measurement(words);
	else if (is("bench") || is("prof") || is("render"))
		ok = run_module(is("bench") ? "bench" : is("prof") ? "prof" : "render", words);
	else if (is("params"))
		ok = params(words);
	else if (is("set"))
		ok = set(words);
	else if (is("list"))
		ok = list(words);
	else if (is("audio"))
		ok = audio(words);
	else if (is("mem"))
		ok = mem();
	else if (is("plugins"))
		ok = plugins();
	else if (is("balance"))
		ok = balance(words);
	else if (is("play") || is("stop")) {
		ok = loader.get_player().is_loaded;
		if (!ok)
			printf("error: no patch is loaded\n");
		else if (is("play"))
			loader.resume_audio();
		else
			loader.stop_audio();
	} else
		ok = false;

	if (!live.active)
		done(ok);
}

void CpuTools::done(bool ok) {
	printf("#done %s\n", ok ? "ok" : "error");
}

std::optional<unsigned> CpuTools::find_module(std::string_view id) {
	if (id.starts_with('#'))
		id.remove_prefix(1);

	auto &player = loader.get_player();
	auto num = CpuToolArgs::parse_num<unsigned>(id);
	if (!num || !player.is_loaded || *num == 0 || *num >= player.num_modules) {
		printf("error: no module %.*s in the playing patch\n", (int)id.size(), id.data());
		return std::nullopt;
	}
	return num;
}

bool CpuTools::info() {
	auto settings = loader.get_audio_settings();
	printf("info cpu_tools=1 version=%.*s hash=%.*s sr=%u block=%u cpu_mhz=%.1f\n",
		   (int)GIT_FIRMWARE_VERSION_TAG.size(),
		   GIT_FIRMWARE_VERSION_TAG.data(),
		   (int)GIT_HASH.size(),
		   GIT_HASH.data(),
		   (unsigned)settings.sample_rate,
		   (unsigned)settings.block_size,
		   cpu_mhz());
	return true;
}

//
// cpu
//

bool CpuTools::start_live_measurement(Words const &args) {
	uint32_t secs = 2;
	if (args.size()) {
		auto val = CpuToolArgs::parse_num<uint32_t>(args[0]);
		if (!val || *val < 1 || *val > 60) {
			printf("error: seconds must be 1-60\n");
			return false;
		}
		secs = *val;
	}

	auto &player = loader.get_player();
	if (!player.is_loaded) {
		printf("error: no patch is loaded\n");
		return false;
	}
	if (!loader.is_playing()) {
		printf("error: patch is not playing%s\n", loader.did_stop_from_overrun() ? ": it overloaded the CPU" : "");
		return false;
	}

	live.active = true;
	live.settling = true;
	live.was_detailed = player.live_load.detailed();
	live.start_ms = HAL_GetTick();
	live.duration_ms = secs * 1000;
	player.live_load.set_detailed(true);
	return true;
}

void CpuTools::process() {
	if (!live.active)
		return;

	auto &player = loader.get_player();
	console.note_progress();

	auto elapsed = HAL_GetTick() - live.start_ms;

	auto stop = [&](bool ok) {
		player.live_load.set_detailed(live.was_detailed);
		live.active = false;
		done(ok);
	};

	if (loader.is_loading_patch() || !player.is_loaded) {
		printf("error: the patch changed\n");
		stop(false);

	} else if (!loader.is_playing()) {
		printf("error: patch stopped playing%s\n", loader.did_stop_from_overrun() ? ": it overloaded the CPU" : "");
		stop(false);

	} else if (live.settling) {
		if (elapsed < 200)
			return;
		live.settling = false;
		live.start_ms = HAL_GetTick();
		live.totals = player.live_load.block_totals();
		live.modules.resize(player.num_modules);
		for (auto i = 0u; i < live.modules.size(); i++)
			live.modules[i] = player.live_load.module_total(i);
		player.live_load.take_max_block_ticks();

	} else if (elapsed >= live.duration_ms) {
		finish_live_measurement();
		stop(true);
	}
}

void CpuTools::finish_live_measurement() {
	auto &player = loader.get_player();
	auto totals = player.live_load.block_totals();
	auto max_ticks = player.live_load.take_max_block_ticks();

	auto settings = loader.get_audio_settings();
	auto blocks = totals.blocks - live.totals.blocks;
	if (blocks == 0 || live.modules.size() != player.num_modules) {
		printf("error: no audio was processed\n");
		return;
	}

	auto period = TimerHz * (float)settings.block_size / (float)settings.sample_rate;
	auto total_ticks = period * (float)blocks;
	auto loads = player.live_load.get();

	printf("patch load=%.2f load_max=%.2f overruns=%u blocks=%u sr=%u block=%u modules=%u\n",
		   100.f * (float)(totals.ticks - live.totals.ticks) / total_ticks,
		   100.f * (float)max_ticks / period,
		   (unsigned)(totals.overruns - live.totals.overruns),
		   (unsigned)blocks,
		   (unsigned)settings.sample_rate,
		   (unsigned)settings.block_size,
		   player.num_modules - 1);

	printf("parts core0_modules=%.1f core1_modules=%.1f cables=%.1f core1_cables=%.1f mappings=%.1f midi=%.1f "
		   "wait=%.1f overhead=%.1f\n",
		   loads.core_modules[0] / 10.f,
		   loads.core_modules[1] / 10.f,
		   loads.cables / 10.f,
		   loads.core2_cables / 10.f,
		   loads.mappings / 10.f,
		   loads.midi / 10.f,
		   (loads.sync + loads.sync2) / 10.f,
		   loads.overhead / 10.f);

	auto const &cores = player.get_module_cores();
	auto frames = (float)blocks * (float)settings.block_size;
	for (auto i = 1u; i < player.num_modules; i++) {
		auto ticks = (float)(player.live_load.module_total(i) - live.modules[i]);
		auto slug = player.get_module_slug(i);
		printf("module id=%u load=%.2f us=%.3f core=%u slug=%.*s\n",
			   i,
			   100.f * ticks / total_ticks,
			   ticks / frames / (TimerHz / 1e6f),
			   i < cores.size() ? cores[i] : 0u,
			   (int)slug.size(),
			   slug.data());
	}
}

//
// bench, prof, render
//

bool CpuTools::run_module(std::string_view cmd, Words const &words) {
	auto args = BenchArgs::parse(words);
	if (args.error.size()) {
		printf("error: %s\n", args.error.c_str());
		return false;
	}

	auto &player = loader.get_player();

	std::optional<unsigned> source;
	if (args.from_module) {
		source = find_module(words[0]);
		if (!source)
			return false;
		args.slug = player.get_module_slug(*source);
	}

	if (!ModuleFactory::isValidSlug(args.slug)) {
		printf("error: no module %s\n", args.slug.c_str());
		return false;
	}

	// Leaves both cores idle, and the module threads paused
	std::optional<PatchPlayLoader::AudioPause> pause;
	if (player.is_loaded)
		pause.emplace(loader);

	pause_module_threads();
	while (is_any_thread_executing())
		;

	std::string state;
	std::vector<float> values;

	ModuleRunner runner;
	bool ok = false;

	auto sample_rate = args.sample_rate ? args.sample_rate : loader.get_audio_settings().sample_rate;

	bool created = runner.guarded([&] {
		if (source) {
			state = player.modules[*source]->save_state();
			auto counts = ElementCount::count(ModuleFactory::getModuleInfo(args.slug).elements);
			for (auto i = 0u; i < counts.num_params; i++)
				values.push_back(player.get_param(*source, i));
		}
		ok = runner.create(args, sample_rate, state, values);
	});

	if (created && !ok)
		printf("error: could not create %s\n", args.slug.c_str());

	if (created && ok) {
		// Some modules load or calculate things in a thread
		resume_module_threads();

		ok = runner.guarded([&] {
			for (auto i = 0u; i < args.warmup; i++) {
				runner.feed();
				runner.update();
				if (i % 256 == 0)
					console.note_progress();
			}
		});

		if (ok) {
			ok = cmd == "bench" ? bench(runner, args, sample_rate) :
				 cmd == "prof"	? profile(runner, args) :
								  render(runner, args);
		}

		pause_module_threads();
		while (is_any_thread_executing())
			;
	}

	runner.guarded([&] { runner.destroy(); });

	return ok && created;
}

bool CpuTools::bench(ModuleRunner &runner, BenchArgs const &args, uint32_t sample_rate) {
	using enum Pmu::Event;
	// The A7 can count four things at a time, so do half of the frames with each set
	static constexpr std::array<Pmu::Event, 4> event_sets[2] = {
		{InstrRetired, L1DRefill, L1IRefill, BranchMispredict},
		{L2Refill, L2Access, L1DAccess, MemAccess},
	};

	Pmu::enable_cycle_counter();
	permit_event_counting();

	// What measuring nothing costs
	uint32_t overhead_cycles = 0xFFFFFFFF;
	Pmu::Counts overhead_events[2];
	for (auto set = 0u; set < 2; set++) {
		Pmu::select_events(event_sets[set]);
		overhead_events[set].fill(0xFFFFFFFF);
		for (auto i = 0; i < 64; i++) {
			MaskIrqs mask;
			auto e0 = Pmu::read_events();
			auto c0 = Pmu::cycles();
			asm volatile("" ::: "memory");
			auto c1 = Pmu::cycles();
			auto e1 = Pmu::read_events();
			overhead_cycles = std::min(overhead_cycles, c1 - c0);
			for (auto ev = 0u; ev < Pmu::NumCounters; ev++)
				overhead_events[set][ev] = std::min(overhead_events[set][ev], e1[ev] - e0[ev]);
		}
	}

	std::vector<uint32_t> cycles(args.frames);
	std::array<uint64_t, 4> event_totals[2]{};
	uint32_t hash = 2166136261u;
	uint32_t num_bad = 0;

	struct OutputStats {
		double sum_sq = 0;
		float min = INFINITY;
		float max = -INFINITY;
	};
	std::vector<OutputStats> out_stats(runner.num_output_values());

	const auto half = args.frames / 2;

	bool ok = runner.guarded([&] {
		for (auto set = 0u; set < 2; set++) {
			Pmu::select_events(event_sets[set]);

			for (auto i = set * half; i < (set == 0 ? half : args.frames); i++) {
				runner.feed();

				Pmu::Counts e0, e1;
				uint32_t c0, c1;
				{
					MaskIrqs mask;
					e0 = Pmu::read_events();
					c0 = Pmu::cycles();
					runner.update();
					c1 = Pmu::cycles();
					e1 = Pmu::read_events();
				}
				cycles[i] = c1 - c0 > overhead_cycles ? c1 - c0 - overhead_cycles : 0;
				for (auto ev = 0u; ev < Pmu::NumCounters; ev++) {
					auto count = e1[ev] - e0[ev];
					event_totals[set][ev] += count > overhead_events[set][ev] ? count - overhead_events[set][ev] : 0;
				}

				for (auto o = 0u; o < out_stats.size(); o++) {
					auto val = runner.output(o);
					hash_float(hash, val);
					if (!std::isfinite(val)) {
						num_bad++;
						continue;
					}
					out_stats[o].sum_sq += (double)val * val;
					out_stats[o].min = std::min(out_stats[o].min, val);
					out_stats[o].max = std::max(out_stats[o].max, val);
				}

				if (i % 256 == 0)
					console.note_progress();
			}
		}
	});
	if (!ok)
		return false;

	auto stats = CpuToolArgs::CycleStats::calc(cycles);
	auto mhz = cpu_mhz();
	auto to_load = [&](float cyc) {
		return 100.f * cyc / (mhz * 1e6f) * (float)sample_rate;
	};

	printf("bench slug=%s in=%s frames=%u sr=%u cpu_mhz=%.1f\n",
		   args.slug.c_str(),
		   signal_name(args.signal),
		   (unsigned)args.frames,
		   (unsigned)sample_rate,
		   mhz);
	printf("cycles avg=%.1f min=%u p50=%u p99=%u max=%u\n",
		   stats.avg,
		   (unsigned)stats.min,
		   (unsigned)stats.p50,
		   (unsigned)stats.p99,
		   (unsigned)stats.max);
	printf("load avg=%.3f worst_block=%.3f us=%.4f\n",
		   to_load(stats.avg),
		   to_load(stats.worst_block_avg),
		   stats.avg / mhz);

	auto per_frame = [&](unsigned set, unsigned ev) {
		auto frames = set == 0 ? half : args.frames - half;
		return (float)event_totals[set][ev] / (float)frames;
	};
	if (event_totals[0][0] == 0) {
		printf("events unavailable\n");
	} else {
		printf("events instr=%.1f l1d_miss=%.3f l1i_miss=%.3f branch_miss=%.3f l2_miss=%.3f l2_access=%.3f "
			   "l1d_access=%.1f mem_access=%.1f\n",
			   per_frame(0, 0),
			   per_frame(0, 1),
			   per_frame(0, 2),
			   per_frame(0, 3),
			   per_frame(1, 0),
			   per_frame(1, 1),
			   per_frame(1, 2),
			   per_frame(1, 3));
	}

	printf("output hash=%08x nonfinite=%u\n", (unsigned)hash, (unsigned)num_bad);
	for (auto o = 0u; o < out_stats.size(); o++) {
		auto const &out = out_stats[o];
		bool any = out.min <= out.max;
		printf("out jack=%u chan=%u rms=%.5f min=%.5f max=%.5f\n",
			   runner.output_jack(o),
			   runner.output_chan(o),
			   std::sqrt(out.sum_sq / args.frames),
			   any ? out.min : 0.f,
			   any ? out.max : 0.f);
	}
	return true;
}

bool CpuTools::profile(ModuleRunner &runner, BenchArgs const &args) {
	SampleProfiler profiler;
	uint32_t frames = 0;
	auto start = HAL_GetTick();

	profiler.start();
	bool ok = runner.guarded([&] {
		while (HAL_GetTick() - start < args.seconds * 1000 && !profiler.is_full()) {
			runner.feed();
			profiler.set_active(true);
			runner.update();
			profiler.set_active(false);
			if (frames++ % 256 == 0)
				console.note_progress();
		}
	});
	profiler.set_active(false);
	profiler.stop();
	if (!ok)
		return false;

	auto samples = profiler.samples();
	printf("prof slug=%s in=%s frames=%u samples=%u\n",
		   args.slug.c_str(),
		   signal_name(args.signal),
		   (unsigned)frames,
		   (unsigned)samples.size());
	if (samples.empty()) {
		printf("error: the profiling timer did not fire during the module's update()\n");
		return false;
	}

	plugins();

	std::ranges::sort(samples, [](auto const &a, auto const &b) { return a.pc != b.pc ? a.pc < b.pc : a.lr < b.lr; });

	// One line for each distinct pc and lr
	unsigned lines = 0;
	for (size_t i = 0; i < samples.size();) {
		auto end = i + 1;
		while (end < samples.size() && samples[end].pc == samples[i].pc && samples[end].lr == samples[i].lr)
			end++;
		printf("s %08x %08x %u\n", (unsigned)samples[i].pc, (unsigned)samples[i].lr, (unsigned)(end - i));
		i = end;
		if (lines++ % 64 == 0)
			console.note_progress();
	}
	return true;
}

bool CpuTools::render(ModuleRunner &runner, BenchArgs const &args) {
	const auto num = runner.num_output_values();
	printf("render slug=%s in=%s frames=%u columns=", args.slug.c_str(), signal_name(args.signal), (unsigned)args.frames);
	for (auto o = 0u; o < num; o++)
		printf("%s%u.%u", o ? "," : "", runner.output_jack(o), runner.output_chan(o));
	printf("\n");

	return runner.guarded([&] {
		std::string line;
		for (auto i = 0u; i < args.frames; i++) {
			runner.feed();
			runner.update();

			line = "r";
			for (auto o = 0u; o < num; o++) {
				char hex[12];
				snprintf(hex, sizeof hex, " %08x", (unsigned)std::bit_cast<uint32_t>(runner.output(o)));
				line += hex;
			}
			puts(line.c_str());

			if (i % 64 == 0)
				console.note_progress();
		}
	});
}

//
// Others
//

bool CpuTools::params(Words const &args) {
	if (args.empty()) {
		printf("error: which module?\n");
		return false;
	}

	auto &player = loader.get_player();
	std::string slug{args[0]};
	std::optional<unsigned> module_id;
	if (slug.starts_with('#')) {
		module_id = find_module(args[0]);
		if (!module_id)
			return false;
		slug = player.get_module_slug(*module_id);
	}

	if (!ModuleFactory::isValidSlug(slug)) {
		printf("error: no module %s\n", slug.c_str());
		return false;
	}

	auto const &info = ModuleFactory::getModuleInfo(slug);
	printf("params slug=%s\n", slug.c_str());
	for (unsigned i = 0; auto const &element : info.elements) {
		auto idx = info.indices[i++];
		auto count = ElementCount::count(element);
		auto name = base_element(element).short_name;

		if (count.num_params) {
			printf("param id=%u", idx.param_idx);
			if (auto def = get_normalized_default_value(element))
				printf(" default=%.4f", *def);
			if (module_id)
				printf(" value=%.4f", player.get_param(*module_id, idx.param_idx));
			printf(" name=%.*s\n", (int)name.size(), name.data());
		}
		if (count.num_inputs)
			printf("in jack=%u name=%.*s\n", idx.input_idx, (int)name.size(), name.data());
		if (count.num_outputs)
			printf("out jack=%u name=%.*s\n", idx.output_idx, (int)name.size(), name.data());
	}
	return true;
}

bool CpuTools::set(Words const &args) {
	if (args.size() != 3) {
		printf("error: usage: set ID PARAM VALUE\n");
		return false;
	}

	auto module_id = find_module(args[0]);
	if (!module_id)
		return false;

	auto param = CpuToolArgs::parse_num<unsigned>(args[1]);
	auto val = CpuToolArgs::parse_num<float>(args[2]);
	auto slug = loader.get_player().get_module_slug(*module_id);
	auto counts = ElementCount::count(ModuleFactory::getModuleInfo(slug).elements);
	if (!param || *param >= counts.num_params || !val) {
		printf("error: bad param or value\n");
		return false;
	}

	if (!loader.is_playing()) {
		printf("error: patch is not playing\n");
		return false;
	}

	patch_mod_queue.put(SetStaticParam{
		.param = {.module_id = (uint16_t)*module_id, .param_id = (uint16_t)*param, .value = *val}});
	return true;
}

bool CpuTools::list(Words const &args) {
	if (args.empty()) {
		for (auto brand : ModuleFactory::getAllBrands())
			printf("brand %.*s\n", (int)brand.size(), brand.data());
		return true;
	}

	if (!ModuleFactory::isRegisteredBrand(args[0])) {
		printf("error: no brand %.*s\n", (int)args[0].size(), args[0].data());
		return false;
	}
	for (auto slug : ModuleFactory::getAllModuleSlugs(args[0]))
		printf("slug %.*s:%.*s\n", (int)args[0].size(), args[0].data(), (int)slug.size(), slug.data());
	return true;
}

bool CpuTools::audio(Words const &args) {
	auto settings = loader.get_audio_settings();

	if (args.size() == 2) {
		auto sr = CpuToolArgs::parse_num<uint32_t>(args[0]);
		auto block = CpuToolArgs::parse_num<uint32_t>(args[1]);
		if (!sr || !block || std::ranges::find(AudioSettings::ValidSampleRates, *sr) == AudioSettings::ValidSampleRates.end() ||
			std::ranges::find(AudioSettings::ValidBlockSizes, *block) == AudioSettings::ValidBlockSizes.end())
		{
			printf("error: sample rate can be 24000 32000 48000 96000, block size 16 32 64 128 256 512\n");
			return false;
		}
		loader.request_new_audio_settings(*sr, *block, settings.max_overrun_retries);
		settings = loader.get_audio_settings();

	} else if (args.size()) {
		printf("error: usage: audio HZ BLOCKSIZE\n");
		return false;
	}

	printf("audio sr=%u block=%u\n", (unsigned)settings.sample_rate, (unsigned)settings.block_size);
	return true;
}

bool CpuTools::mem() {
	auto mi = mallinfo();
	printf("mem firmware_used=%u plugins_used=%u plugins_peak=%u plugins_claimed=%u\n",
		   (unsigned)mi.uordblks,
		   (unsigned)PluginArena::used_bytes(),
		   (unsigned)PluginArena::peak_bytes(),
		   (unsigned)PluginArena::claimed_bytes());
	return true;
}

// An address in the plugin's .so file is the address in memory, minus base
bool CpuTools::plugins() {
	for (auto const &plugin : plugin_manager.loaded_plugins()) {
		printf("plugin base=%08x size=%u name=%s\n",
			   (unsigned)reinterpret_cast<uintptr_t>(plugin.code.data()),
			   (unsigned)plugin.code.size(),
			   plugin.fileinfo.plugin_name.c_str());
	}
	return true;
}

bool CpuTools::balance(Words const &args) {
	auto &player = loader.get_player();
	if (!player.is_loaded) {
		printf("error: no patch is loaded\n");
		return false;
	}

	if (args.size()) {
		if (loader.rebalance_trials_active()) {
			printf("error: already re-balancing\n");
			return false;
		}

		if (args[0] == "auto") {
			// Continues in the background: takes a few seconds
			loader.start_rebalance_trials(lv_tick_get());
			printf("balance started\n");
			return true;
		}

		std::vector<uint16_t> cores{0}; // the first is the panel
		for (auto word : CpuToolArgs::split(args[0], ',')) {
			auto core = CpuToolArgs::parse_num<uint16_t>(word);
			if (!core || *core > 1) {
				printf("error: cores are 0 or 1\n");
				return false;
			}
			cores.push_back(*core);
		}
		if (cores.size() != player.num_modules) {
			printf("error: the patch has %u modules\n", player.num_modules - 1);
			return false;
		}
		auto loads = player.get_module_loads();
		loads.resize(cores.size());
		loader.apply_load_balance(cores, loads);
	}

	printf("balance active=%u cores=", loader.rebalance_trials_active());
	auto const &cores = player.get_module_cores();
	for (auto i = 1u; i < cores.size(); i++)
		printf("%s%u", i > 1 ? "," : "", cores[i]);
	printf("\n");
	return true;
}

} // namespace MetaModule

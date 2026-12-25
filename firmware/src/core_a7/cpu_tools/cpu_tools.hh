#pragma once
#include "core_a7/cpu_tools/bench_args.hh"
#include "dynload/plugin_manager.hh"
#include "patch_play/live_load.hh"
#include "patch_play/patch_mod_queue.hh"
#include "patch_play/patch_playloader.hh"
#include "usb/dev_drive_block.hh"
#include <string_view>
#include <vector>

namespace MetaModule
{

// Console commands for measuring and reducing the CPU load of modules, made to
// be used by scripts: see docs/cpu-tools.md.
//
// Results are lines of key=value pairs. The last line of every command is
// "#done ok" or "#done error".
//
// Runs in the GUI context of the aux core.
class CpuTools {
public:
	CpuTools(PatchPlayLoader &play_loader,
			 PluginManager &plugin_manager,
			 PatchModQueue &patch_mod_queue,
			 DevDriveBlock &console)
		: loader{play_loader}
		, plugin_manager{plugin_manager}
		, patch_mod_queue{patch_mod_queue}
		, console{console} {
	}

	// Most commands return when they're finished. If is_busy() is true
	// afterwards, then call process() until it's not.
	void run(std::string_view line);
	void process();

	bool is_busy() const {
		return live.active;
	}

private:
	using Words = std::vector<std::string_view>;
	using BenchArgs = CpuToolArgs::BenchArgs;

	bool info();
	bool start_live_measurement(Words const &args);
	void finish_live_measurement();
	bool run_module(std::string_view cmd, Words const &args);
	bool params(Words const &args);
	bool set(Words const &args);
	bool list(Words const &args);
	bool audio(Words const &args);
	bool mem();
	bool plugins();
	bool balance(Words const &args);

	bool bench(class ModuleRunner &runner, BenchArgs const &args, uint32_t sample_rate);
	bool profile(class ModuleRunner &runner, BenchArgs const &args);
	bool render(class ModuleRunner &runner, BenchArgs const &args);

	// Module of the playing patch, from an ID such as "3" or "#3"
	std::optional<unsigned> find_module(std::string_view id);

	void done(bool ok);

	struct LiveMeasurement {
		bool active = false;
		bool settling = false;
		bool was_detailed = false;
		uint32_t start_ms = 0;
		uint32_t duration_ms = 0;
		LiveLoadMeter::BlockTotals totals{};
		std::vector<uint32_t> modules;
	};
	LiveMeasurement live;

	PatchPlayLoader &loader;
	PluginManager &plugin_manager;
	PatchModQueue &patch_mod_queue;
	DevDriveBlock &console;
};

} // namespace MetaModule

#pragma once
#include <algorithm>
#include <charconv>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace MetaModule::CpuToolArgs
{

inline std::vector<std::string_view> split(std::string_view line, char sep = ' ') {
	std::vector<std::string_view> words;
	while (true) {
		auto end = line.find(sep);
		if (auto word = line.substr(0, end); !word.empty())
			words.push_back(word);
		if (end == std::string_view::npos)
			return words;
		line.remove_prefix(end + 1);
	}
}

template<typename T>
std::optional<T> parse_num(std::string_view s) {
	T val{};
	auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), val);
	if (ec != std::errc{} || ptr != s.data() + s.size())
		return std::nullopt;
	return val;
}

// What the module's input jacks are fed with
enum class Signal {
	None,  // nothing patched
	Zero,  // patched, 0V
	Lfo,   // patched, 2-10Hz triangles
	Audio, // patched, 400-6000Hz triangles
	Poly,  // Audio, on every channel of each poly jack
};

// A module to run on its own, and how to set it up.
struct BenchArgs {
	std::string slug;
	std::optional<unsigned> from_module; // copy the params and state of this module of the playing patch
	Signal signal = Signal::Audio;
	uint32_t frames = 8192;
	uint32_t warmup = 12000;
	uint32_t sample_rate = 0; // 0: whatever the MetaModule is running at
	uint32_t seconds = 2;	  // prof only
	std::optional<float> all_params;
	std::vector<std::pair<unsigned, float>> params;
	std::optional<std::vector<unsigned>> ins;  // jacks to patch: all if not given
	std::optional<std::vector<unsigned>> outs; // jacks to patch: all if not given

	std::string error;

	static constexpr uint32_t MaxFrames = 65536;
	static constexpr uint32_t MaxWarmup = 960000;
	static constexpr uint32_t MaxSeconds = 20;

	bool is_in_patched(unsigned jack) const {
		return signal != Signal::None && is_listed(ins, jack);
	}

	bool is_out_patched(unsigned jack) const {
		return is_listed(outs, jack);
	}

	// The words after the command: Brand:Module or #ID, then key=value options
	static BenchArgs parse(std::vector<std::string_view> const &words) {
		BenchArgs args;

		if (words.empty()) {
			args.error = "no module given";
			return args;
		}

		if (words[0].starts_with('#')) {
			args.from_module = parse_num<unsigned>(words[0].substr(1));
			if (!args.from_module)
				args.error = "bad module id: " + std::string(words[0]);
		} else {
			args.slug = words[0];
		}

		for (auto i = 1u; i < words.size(); i++) {
			if (args.error.empty() && !args.parse_option(words[i]))
				args.error = "bad option: " + std::string(words[i]);
		}
		return args;
	}

private:
	static bool is_listed(std::optional<std::vector<unsigned>> const &list, unsigned jack) {
		return !list || std::ranges::find(*list, jack) != list->end();
	}

	static bool parse_uint(std::string_view s, uint32_t min, uint32_t max, uint32_t &out) {
		auto val = parse_num<uint32_t>(s);
		if (!val || *val < min || *val > max)
			return false;
		out = *val;
		return true;
	}

	static bool parse_list(std::string_view s, std::optional<std::vector<unsigned>> &out) {
		out.emplace();
		if (s == "none")
			return true;
		for (auto word : split(s, ',')) {
			auto val = parse_num<unsigned>(word);
			if (!val)
				return false;
			out->push_back(*val);
		}
		return !out->empty();
	}

	bool parse_option(std::string_view word) {
		auto eq = word.find('=');
		if (eq == std::string_view::npos)
			return false;
		auto key = word.substr(0, eq);
		auto val = word.substr(eq + 1);

		if (key == "in") {
			using enum Signal;
			constexpr std::pair<std::string_view, Signal> names[] = {
				{"none", None}, {"zero", Zero}, {"lfo", Lfo}, {"audio", Audio}, {"poly", Poly}};
			for (auto [name, sig] : names) {
				if (val == name) {
					signal = sig;
					return true;
				}
			}
			return false;
		}
		if (key == "n")
			return parse_uint(val, 16, MaxFrames, frames);
		if (key == "warm")
			return parse_uint(val, 0, MaxWarmup, warmup);
		if (key == "sr")
			return parse_uint(val, 8000, 192000, sample_rate);
		if (key == "secs")
			return parse_uint(val, 1, MaxSeconds, seconds);
		if (key == "ins")
			return parse_list(val, ins);
		if (key == "outs")
			return parse_list(val, outs);
		if (key == "pall") {
			all_params = parse_num<float>(val);
			return all_params.has_value();
		}
		if (key.size() > 1 && key[0] == 'p') {
			auto id = parse_num<unsigned>(key.substr(1));
			auto v = parse_num<float>(val);
			if (!id || !v)
				return false;
			params.emplace_back(*id, *v);
			return true;
		}
		return false;
	}
};

struct CycleStats {
	float avg = 0;
	uint32_t min = 0;
	uint32_t p50 = 0;
	uint32_t p99 = 0;
	uint32_t max = 0;
	float worst_block_avg = 0; // average of the slowest run of BlockSize frames

	static constexpr size_t BlockSize = 64;

	// Sorts the samples
	static CycleStats calc(std::vector<uint32_t> &samples) {
		CycleStats s;
		if (samples.empty())
			return s;

		uint64_t total = 0;
		uint64_t block = 0;
		uint64_t worst_block = 0;
		for (size_t i = 0; i < samples.size(); i++) {
			total += samples[i];
			block += samples[i];
			if (i % BlockSize == BlockSize - 1) {
				worst_block = std::max(worst_block, block);
				block = 0;
			}
		}
		s.avg = (float)((double)total / (double)samples.size());
		s.worst_block_avg = samples.size() < BlockSize ? s.avg : (float)worst_block / (float)BlockSize;

		std::ranges::sort(samples);
		s.min = samples.front();
		s.p50 = samples[samples.size() / 2];
		s.p99 = samples[samples.size() * 99 / 100];
		s.max = samples.back();
		return s;
	}
};

} // namespace MetaModule::CpuToolArgs

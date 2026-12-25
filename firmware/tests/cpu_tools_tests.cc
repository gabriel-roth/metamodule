#include "core_a7/cpu_tools/bench_args.hh"
#include "doctest.h"
#include "usb/device_cdc/cpu_tool_names.hh"

using namespace MetaModule;
using namespace MetaModule::CpuToolArgs;

TEST_CASE("bench args: defaults") {
	auto args = BenchArgs::parse(split("Brand:Module"));
	CHECK(args.error == "");
	CHECK(args.slug == "Brand:Module");
	CHECK_FALSE(args.from_module);
	CHECK(args.signal == Signal::Audio);
	CHECK(args.is_in_patched(0));
	CHECK(args.is_out_patched(99));
}

TEST_CASE("bench args: all options") {
	auto args = BenchArgs::parse(split("#3 in=lfo  n=1024 warm=0 sr=96000 secs=5 ins=0,2 outs=none pall=0.5 p12=0.25 p0=1"));
	CHECK(args.error == "");
	CHECK(args.slug == "");
	CHECK(args.from_module == 3u);
	CHECK(args.signal == Signal::Lfo);
	CHECK(args.frames == 1024);
	CHECK(args.warmup == 0);
	CHECK(args.sample_rate == 96000);
	CHECK(args.seconds == 5);
	CHECK(args.is_in_patched(0));
	CHECK_FALSE(args.is_in_patched(1));
	CHECK(args.is_in_patched(2));
	CHECK_FALSE(args.is_out_patched(0));
	CHECK(args.all_params == 0.5f);
	REQUIRE(args.params.size() == 2);
	CHECK(args.params[0] == std::pair{12u, 0.25f});
	CHECK(args.params[1] == std::pair{0u, 1.f});
}

TEST_CASE("bench args: in=none patches no inputs") {
	auto args = BenchArgs::parse(split("A:B in=none ins=1"));
	CHECK_FALSE(args.is_in_patched(1));
}

TEST_CASE("bench args: errors") {
	for (auto line : {"",
					  "#x",
					  "#",
					  "A:B n",
					  "A:B n=",
					  "A:B n=0",
					  "A:B n=99999999",
					  "A:B n=-1",
					  "A:B in=noise",
					  "A:B ins=1,x",
					  "A:B ins=",
					  "A:B p=1",
					  "A:B px=1",
					  "A:B p1=0.5x",
					  "A:B secs=0",
					  "A:B secs=1000",
					  "A:B bogus=1"})
	{
		CAPTURE(line);
		CHECK(BenchArgs::parse(split(line)).error != "");
	}
}

TEST_CASE("cycle stats") {
	std::vector<uint32_t> empty;
	CHECK(CycleStats::calc(empty).max == 0);

	// 64 frames at 10, then 64 at 30, then one spike in a partial block
	std::vector<uint32_t> samples(64, 10);
	samples.insert(samples.end(), 64, 30);
	samples.push_back(1000);

	auto stats = CycleStats::calc(samples);
	CHECK(stats.min == 10);
	CHECK(stats.p50 == 30);
	CHECK(stats.p99 == 30);
	CHECK(stats.max == 1000);
	CHECK(stats.avg == doctest::Approx(3560.f / 129.f));
	CHECK(stats.worst_block_avg == doctest::Approx(30.f));
}

TEST_CASE("cpu tool names") {
	CHECK(CpuToolNames::is_cpu_tool("bench"));
	CHECK(CpuToolNames::is_cpu_tool("BENCH"));
	CHECK_FALSE(CpuToolNames::is_cpu_tool("benc"));
	CHECK_FALSE(CpuToolNames::is_cpu_tool(""));
	// Handled on the M4
	CHECK_FALSE(CpuToolNames::is_cpu_tool("reboot"));
	CHECK_FALSE(CpuToolNames::is_cpu_tool("install"));
}

#include "doctest.h"
#include "usb/device_cdc/console_commands.hh"
#include <memory>
#include <string>

using namespace MetaModule;

static std::string console_output;

void UartLog::write_stdout(const char *ptr, size_t len) {
	console_output.append(ptr, len);
}

namespace
{
struct TestConsole {
	std::unique_ptr<ConcurrentBuffer> buffers[3]{std::make_unique<ConcurrentBuffer>(),
												 std::make_unique<ConcurrentBuffer>(),
												 std::make_unique<ConcurrentBuffer>()};
	ConsoleBufferReader reader{{buffers[0].get(), buffers[1].get(), buffers[2].get()}};
	DevDriveBlock block;
	ConsoleCommands commands{reader, block, ConsoleCommands::Console::Usb};

	TestConsole() {
		console_output.clear();
	}

	void type(std::string_view text) {
		for (auto c : text)
			commands.put(c);
	}

	bool shows(std::string_view text) {
		return console_output.find(text) != std::string::npos;
	}
};
} // namespace

TEST_CASE("CPU tool commands are passed on with their arguments") {
	TestConsole con;

	std::string line = "bench Brand:Module in=lfo";
	for (auto i = 0; i < 30; i++)
		line += " p" + std::to_string(i) + "=0.25";
	REQUIRE(line.size() > 128);

	con.type(line + "\r\n");
	con.commands.process(0);
	CHECK(con.block.command_count == 1);
	CHECK(con.block.command == (uint32_t)DevDriveCommand::CpuTool);
	CHECK(con.block.argument() == line);
}

TEST_CASE("The console waits for a long command as long as it makes progress") {
	TestConsole con;
	con.type("cpu 60\r");
	con.commands.process(0);

	uint32_t now = 0;
	for (auto i = 0; i < 10; i++) {
		now += 9000;
		con.block.note_progress();
		con.commands.process(now);
	}
	CHECK_FALSE(con.shows("Timed out"));

	SUBCASE("Finishes") {
		con.block.finish_command(1);
		con.commands.process(now + 1);
		con.commands.process(now + 2);
		CHECK_FALSE(con.shows("Timed out"));
		CHECK(con.shows("> "));
	}

	SUBCASE("Hangs") {
		con.commands.process(now + 9999);
		CHECK_FALSE(con.shows("Timed out"));
		con.commands.process(now + 10001);
		CHECK(con.shows("Timed out"));
	}
}

TEST_CASE("Commands are refused while another runs, except reboot") {
	TestConsole con;
	con.type("cpu\r");
	con.commands.process(0);

	con.type("info\r");
	CHECK(con.shows("Busy"));

	console_output.clear();
	con.type("REBOOT\r");
	CHECK_FALSE(con.shows("Busy"));
	CHECK(con.commands.is_reboot_requested());
	CHECK(con.block.command_count == 1);
}

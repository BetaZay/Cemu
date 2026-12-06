#include "api/app_hook_linux_nfc.h"

#include <future>
#include <iostream>
#include <stdexcept>
#include <string_view>

using namespace barista::api::linux_nfc;

static void Check(bool condition, const char* message)
{
	if (!condition)
		throw std::runtime_error(message);
}

static void Test(std::string_view scenario)
{
	std::vector<uint8_t> pages;
	std::string error;
	Check(!HasSession(), "unexpected initial owner");
	Check(!ScanAmiibo({}, pages, error), "scan accepted without session");
	if (scenario == "start-cancel")
	{
		std::stop_source cancel;
		auto start = std::async(std::launch::async, [&] { return StartSession("wlan-test", cancel.get_token()); });
		Check(std::cin.get() == '\n', "no start acknowledgement from peer");
		cancel.request_stop();
		Check(!start.get().empty() && !HasSession(), "cancelled start retained ownership");
		return;
	}
	const auto startError = StartSession("wlan-test", {});
	if (scenario == "foreign")
	{
		Check(!startError.empty() && !HasSession(), "another client's session was taken over");
		return;
	}
	Check(startError.empty() && HasSession(), "failed to start an owned session");
	if (scenario == "repeat")
	{
		for (unsigned tag = 1; tag <= 2; ++tag)
		{
			Check(ScanAmiibo({}, pages, error) && error.empty(), "scan failed");
			Check(pages.size() == 540, "wrong page count");
			for (unsigned i = 0; i < pages.size(); ++i)
				Check(pages[i] == static_cast<uint8_t>(tag + i), "stale or corrupt page data");
		}
	}
	else if (scenario.starts_with("write"))
	{
		uint32_t generation{};
		std::string session;
		Check(ScanAmiibo({}, pages, error, nullptr, &generation, &session), "could not read before saving");
		Check(generation == 0 && !session.empty(), "missing scan receipt");
		auto desired = pages;
		desired[160] ^= 0x55;
		Check(!WriteAmiibo({}, session + "/stale", generation, pages, desired, error), "accepted a different session");
		const bool saved = WriteAmiibo({}, session, generation, pages, desired, error);
		Check(saved == (scenario == "write") && (saved == error.empty()), "unexpected save result");
		if (saved)
		{
			Check(!WriteAmiibo({}, session, generation, pages, desired, error), "accepted a stale scan");
			Check(WriteAmiibo({}, session, generation + 1, desired, pages, error), "second verified save failed");
		}
	}
	else if (scenario == "cancel" || scenario == "cancel-before-reply" || scenario == "release")
	{
		std::stop_source cancel;
		auto scan = std::async(std::launch::async, [&] {
			return ScanAmiibo(cancel.get_token(), pages, error);
		});
		// The mock signals the test when the request reaches the chosen cancellation point.
		Check(std::cin.get() == '\n', "no scan acknowledgement from peer");
		if (scenario == "release")
			ReleaseSession();
		else
			cancel.request_stop();
		Check(!scan.get() && !error.empty() && pages.empty(), "cancelled scan produced tag data");
		Check(HasSession() == (scenario != "release"), "incorrect ownership after cancellation");
	}
	else
	{
		pages.assign(540, 42);
		Check(!ScanAmiibo({}, pages, error) && !error.empty() && pages.empty(),
			"invalid or unowned scan produced tag data");
		Check(HasSession() == (scenario != "lost"), "incorrect ownership after failed scan");
		if (scenario == "reject")
			Check(error.find("Scanner is busy") != std::string::npos, "scan rejection was hidden");
	}
	ReleaseSession();
	Check(!HasSession(), "session still owned after release");
}

int main(int argc, char** argv)
{
	if (argc != 2)
		return 2;
	try
	{
		Test(argv[1]);
		return 0;
	}
	catch (const std::exception& error)
	{
		std::cerr << argv[1] << ": " << error.what() << '\n';
		return 1;
	}
}

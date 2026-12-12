#include "Common/BaristaAppHook.h"
#include "Cafe/OS/libs/swkbd/BaristaKeyboard.h"
#include "Cemu/Logging/CemuLogging.h"
#include "input/motion/MotionSample.h"
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <poll.h>
#include <stdexcept>
#include <sys/socket.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>

// Keep transport diagnostics visible without linking the emulator GUI and its logger.
uint64 s_loggingFlagMask = cemuLog_getFlag(LogType::Force);
bool cemuLog_log(LogType, std::string_view text)
{
	std::cerr << text << '\n';
	return true;
}

// Debug builds emit PPCState.h's unused register helper via the common PCH.
uint32 memory_readU32(uint32)
{
	throw std::logic_error("AppHook input unexpectedly accessed emulated memory");
}

namespace
{
using namespace std::chrono_literals;
using Report = std::array<uint8, 128>;
using Axes = std::array<float, 3>;

void Check(bool condition, const char* message)
{
	if (!condition) throw std::runtime_error(message);
}

template<typename Predicate>
void WaitFor(Predicate ready, const char* message)
{
	const auto deadline = std::chrono::steady_clock::now() + 3s;
	while (!ready())
	{
		Check(std::chrono::steady_clock::now() < deadline, message);
		std::this_thread::sleep_for(1ms);
	}
}

void PutLE(uint8* bytes, uint32 value, size_t count)
{
	for (size_t i = 0; i < count; ++i) bytes[i] = static_cast<uint8>(value >> (8 * i));
}

uint32 GetLE(const uint8* bytes)
{
	return uint32(bytes[0]) | uint32(bytes[1]) << 8 | uint32(bytes[2]) << 16 | uint32(bytes[3]) << 24;
}

// Independent physical-report fixture, including non-neutral buttons and stick data.
Report MakeReport(uint16 sequence)
{
	Report report{};
	report[0] = sequence >> 8;
	report[1] = sequence & 0xff;
	report[2] = 0x80;
	PutLE(report.data() + 6, 2700, 2);
	PutLE(report.data() + 19, uint32(-7845), 2); // 1 g upwards
	PutLE(report.data() + 21, 23100, 3);          // SDL Z +180 deg/s
	PutLE(report.data() + 24, uint32(-11550), 3); // SDL X -90 deg/s
	PutLE(report.data() + 27, uint32(-5775), 3);  // SDL Y -45 deg/s
	return report;
}

class LocalServer
{
public:
	void Start()
	{
		char name[] = "/tmp/cemu-motion-XXXXXX";
		Check(mkdtemp(name) != nullptr, "mkdtemp failed");
		directory = name;
		path = directory + "/gamepad.sock";
		listener = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
		sockaddr_un address{};
		address.sun_family = AF_UNIX;
		path.copy(address.sun_path, sizeof(address.sun_path) - 1);
		Check(listener >= 0 && bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0 &&
			listen(listener, 1) == 0, "failed to listen on private AppHook socket");
		BaristaAppHook::Initialize({}, 0, 0, path, true);
		Accept();
	}

	~LocalServer()
	{
		BaristaAppHook::Shutdown();
		if (client >= 0) close(client);
		if (listener >= 0) close(listener);
		if (!path.empty()) unlink(path.c_str());
		if (!directory.empty()) rmdir(directory.c_str());
	}

	void Reconnect()
	{
		close(client);
		client = -1;
		Accept();
	}

	void Send(const Report& raw, bool calibrated)
	{
		std::array<uint8, 168> packet{};
		PutLE(packet.data(), 0x3147554d, 4);
		PutLE(packet.data() + 4, 5, 4); // MUG1 Input
		std::copy(raw.begin(), raw.end(), packet.begin() + 16);
		if (calibrated)
		{
			constexpr std::array<float, 6> sensor{0.25f, 1.f, -0.5f, -90.f, 180.f, -45.f};
			for (size_t i = 0; i < sensor.size(); ++i)
				PutLE(packet.data() + 144 + i * 4, std::bit_cast<uint32>(sensor[i]), 4);
		}
		const size_t bytes = calibrated ? packet.size() : 144;
		const auto received = BaristaAppHook::GetStatus().inputReportsReceived;
		Check(send(client, packet.data(), bytes, MSG_NOSIGNAL) == static_cast<ssize_t>(bytes), "send input failed");
		WaitFor([&] { return BaristaAppHook::GetStatus().inputReportsReceived > received; }, "Cemu did not receive report");
	}

	void AdvertiseNfc(uint32 flags)
	{
		std::array<uint8, 20> packet{};
		PutLE(packet.data(), 0x3147554d, 4);
		PutLE(packet.data() + 4, 11, 4);
		PutLE(packet.data() + 16, flags, 4);
		Check(send(client, packet.data(), packet.size(), MSG_NOSIGNAL) == ssize_t(packet.size()), "failed to send NFC capabilities");
	}

	uint32 ReceiveCommand(uint32 type, std::vector<uint8>& body)
	{
		auto until = std::chrono::steady_clock::now() + 3s;
		while (std::chrono::steady_clock::now() < until)
		{
			pollfd incoming{client, POLLIN, 0};
			if (poll(&incoming, 1, 50) != 1) continue;
			std::array<uint8, 16 + 16384> packet{};
			auto n = recv(client, packet.data(), packet.size(), MSG_TRUNC);
			Check(n >= 16 && n <= ssize_t(packet.size()) && GetLE(packet.data()) == 0x3147554d, "invalid client packet");
			if (GetLE(packet.data() + 4) == 3) continue; // Active heartbeat
			Check(GetLE(packet.data() + 4) == type && GetLE(packet.data() + 12) == 0, "incorrect AppHook command");
			Check(GetLE(packet.data() + 8) != 0, "missing AppHook request ID");
			body.assign(packet.begin() + 16, packet.begin() + n);
			return GetLE(packet.data() + 8);
		}
		throw std::runtime_error("timed out waiting for AppHook command");
	}

	void ReplyKeyboard(uint32 id, uint32 outcome, std::string_view text = {})
	{
		std::vector<uint8> packet(20 + text.size());
		PutLE(packet.data(), 0x3147554d, 4);
		PutLE(packet.data() + 4, 10, 4);
		PutLE(packet.data() + 8, id, 4);
		PutLE(packet.data() + 16, outcome, 4);
		std::copy(text.begin(), text.end(), packet.begin() + 20);
		Check(send(client, packet.data(), packet.size(), MSG_NOSIGNAL) == ssize_t(packet.size()), "failed to send keyboard result");
	}

	void ExpectDisconnect()
	{
		pollfd incoming{client, 0, 0};
		Check(poll(&incoming, 1, 3000) == 1 && (incoming.revents & POLLHUP),
			"client did not disconnect after an invalid keyboard reply");
		Reconnect();
	}

	void ReplyNfc(uint32 id, uint32 outcome, uint32 generation, std::span<const uint8> pages = {})
	{
		std::vector<uint8> packet(24 + pages.size());
		PutLE(packet.data(), 0x3147554d, 4);
		PutLE(packet.data() + 4, 15, 4);
		PutLE(packet.data() + 8, id, 4);
		PutLE(packet.data() + 16, outcome, 4);
		PutLE(packet.data() + 20, generation, 4);
		std::copy(pages.begin(), pages.end(), packet.begin() + 24);
		Check(send(client, packet.data(), packet.size(), MSG_NOSIGNAL) == ssize_t(packet.size()), "failed to send NFC result");
	}

private:
	void Accept()
	{
		pollfd pending{listener, POLLIN, 0};
		Check(poll(&pending, 1, 3000) == 1, "timeout connecting to Cemu");
		client = accept(listener, nullptr, nullptr);
		Check(client >= 0, "accept failed");
		// Before sending extended input, verify negotiation from the real client.
		pollfd incoming{client, POLLIN, 0};
		std::array<uint8, 17> active{};
		Check(poll(&incoming, 1, 3000) == 1 &&
			recv(client, active.data(), active.size(), MSG_TRUNC) == ssize_t(active.size()), "missing Active record");
		Check(std::memcmp(active.data(), "MUG1", 4) == 0 && active[4] == 3 &&
			std::memcmp(active.data() + 8, "IMU1NFC1", 8) == 0, "missing motion or NFC negotiation");
	}

	std::string directory, path;
	int listener = -1, client = -1;
};

void CheckKeyboard(LocalServer& server)
{
	using namespace BaristaAppHook;
	SetGameActive(true);
	KeyboardResult result;
	std::vector<uint8> body;
	auto expect = [&](uint32 id, KeyboardOutcome outcome, std::string_view text = {}) {
		WaitFor([&] { return ReadKeyboardResult(result); }, "missing keyboard result");
		Check(result.id == id && result.outcome == outcome && result.text == text, "wrong keyboard result");
		Check(!ReadKeyboardResult(result), "duplicate keyboard result");
	};
	Check(!RequestKeyboard(0, "", "", 1, false) && !RequestKeyboard(1, "", "", 1025, false) &&
		!RequestKeyboard(1, "", "ab", 1, false) && !RequestKeyboard(1, "", "\xc0\x80", 2, false),
		"invalid keyboard request accepted");

	// The title length counts bytes. The input limit counts Unicode scalars.
	const std::string title = "Caf\xc3\xa9";
	const std::string name = "A\xf0\x9f\x8c\xb1";
	constexpr uint32 prompt = 0x10203040;
	Check(RequestKeyboard(prompt, title, name, 2, true), "valid keyboard request rejected");
	Check(server.ReceiveCommand(8, body) == prompt && body.size() == 12 + title.size() + name.size() &&
		GetLE(body.data()) == 2 && GetLE(body.data() + 4) == 1 && GetLE(body.data() + 8) == title.size() &&
		std::string(body.begin() + 12, body.end()) == title + name, "invalid keyboard request payload");
	server.ReplyKeyboard(prompt, 0, "\xc3\xa9X");
	expect(prompt, KeyboardOutcome::Submitted, "\xc3\xa9X");

	auto open = [&](uint32 id) {
		Check(RequestKeyboard(id, "Name", "", 16, false), "keyboard request rejected");
		Check(server.ReceiveCommand(8, body) == id && body.size() == 16 && GetLE(body.data() + 4) == 0,
			"missing plain keyboard request");
	};
	open(2);
	server.ReplyKeyboard(2, 1);
	expect(2, KeyboardOutcome::Cancelled);
	open(3);
	server.ReplyKeyboard(3, 2);
	expect(3, KeyboardOutcome::Busy);

	open(4);
	CancelKeyboard(4);
	Check(RequestKeyboard(5, "", "", 16, false), "replacement keyboard rejected");
	Check(server.ReceiveCommand(9, body) == 4 && body.empty(), "missing keyboard cancellation");
	Check(server.ReceiveCommand(8, body) == 5, "replacement sent out of order");
	server.ReplyKeyboard(5, 0);
	expect(5, KeyboardOutcome::Submitted);

	open(6);
	server.ReplyKeyboard(6, 0, "unused");
	server.Send(MakeReport(4), true); // Processing this later packet proves the unread reply was queued.
	server.Reconnect();
	Check(!ReadKeyboardResult(result), "old keyboard reply survived reconnect");
	open(7);
	server.ReplyKeyboard(7, 0, "\xc0\x80");
	server.ExpectDisconnect();
	Check(!ReadKeyboardResult(result), "malformed text reached the game");
	open(8);
	server.ReplyKeyboard(8, 0, "Link");
	expect(8, KeyboardOutcome::Submitted, "Link");
}

void CheckGameForms(LocalServer& server)
{
	// SwkbdAppearKeyboard may specify a smaller fixed limit or defer its
	// receiver until SwkbdSetReceiver. Leave room for the UTF-16 terminator.
	static_assert(swkbd::ReceiverLimit(0, -1, 4096) == 0);
	static_assert(swkbd::ReceiverLimit(1, 20, 4096) == 0);
	static_assert(swkbd::ReceiverLimit(5, -1, 4096) == 4);
	static_assert(swkbd::ReceiverLimit(5, 3, 4096) == 3);
	static_assert(swkbd::ReceiverLimit(5, 10, 4096) == 4);
	static_assert(swkbd::ReceiverLimit(8192, 0, 4096) == 4095);
	swkbd::BaristaKeyboard form;
	BaristaAppHook::SetGameActive(false);
	form.Open(u"", 4);
	Check(!form.Pending(), "inactive game opened a keyboard");
	BaristaAppHook::SetGameActive(true);
	std::vector<uint8> body;
	auto poll = [&] {
		std::optional<std::u16string> value;
		WaitFor([&] {
			value = form.Poll();
			return !form.Pending();
		}, "keyboard form did not finish");
		return value;
	};

	form.Open(u"long", 3);
	Check(!form.Pending(), "oversized initial text was sent");
	form.Open(std::u16string(1, 0xd800), 2);
	Check(!form.Pending(), "unpaired surrogate was replaced silently");

	form.Open(u"Old", 3);
	const uint32 old = server.ReceiveCommand(8, body);
	form.Open(u"A\U0001f331", 3);
	Check(server.ReceiveCommand(9, body) == old, "old keyboard remained open");
	const uint32 current = server.ReceiveCommand(8, body);
	Check(current != old && body.size() >= 12 && GetLE(body.data()) == 3 &&
		GetLE(body.data() + 8) + 12u + 5u == body.size() &&
		std::string(body.end() - 5, body.end()) == "A\xf0\x9f\x8c\xb1", "UTF-16 prompt changed");
	server.ReplyKeyboard(old, 0, "Bad");
	server.ReplyKeyboard(current, 0, "\xf0\x9f\x8c\xb1X");
	Check(poll() == u"\U0001f331X" && !form.Poll(), "stale, corrupt or duplicate keyboard submission");

	form.Open(u"", 1);
	server.ReplyKeyboard(server.ReceiveCommand(8, body), 0, "\xf0\x9f\x8c\xb1");
	Check(!poll(), "supplementary scalar overflowed a one-unit UTF-16 form");
	form.Open(u"", 10);
	server.ReplyKeyboard(server.ReceiveCommand(8, body), 2);
	Check(!poll(), "busy keyboard produced text");
	form.Open(u"Link", 10);
	server.ReplyKeyboard(server.ReceiveCommand(8, body), 1);
	Check(!poll(), "user cancellation submitted an empty string");
	form.Open(u"Link", 10);
	server.ReplyKeyboard(server.ReceiveCommand(8, body), 0);
	Check(poll() == u"", "empty submission treated as cancellation");
	form.Open(u"Link", 10);
	const uint32 cancelled = server.ReceiveCommand(8, body);
	form.Cancel();
	Check(!form.Pending() && server.ReceiveCommand(9, body) == cancelled, "form dismissal failed");

	form.Open(u"Link", 10);
	server.ReceiveCommand(8, body);
	server.Reconnect();
	Check(!form.Poll() && !form.Pending(), "reconnected socket inherited the old form");
}

void CheckNfc(LocalServer& server)
{
	using namespace BaristaAppHook;
	SetGameActive(true);
	const auto session = CaptureSession();
	Check(session.first && !CanScanLinuxAmiibo(), "NFC available before capability negotiation");
	server.AdvertiseNfc(3);
	WaitFor(CanScanLinuxAmiibo, "NFC capabilities were not accepted");
	std::vector<uint8> tag(540);
	for (size_t i = 0; i < tag.size(); ++i) tag[i] = static_cast<uint8>(i);
	std::vector<uint8> desired = tag;
	desired[160] ^= 0xaa;
	std::vector<uint8> body;
	auto scan = std::async(std::launch::async, ScanAmiibo, std::stop_token{}, session);
	auto id = server.ReceiveCommand(12, body);
	Check(body.size() == 4 && GetLE(body.data()) == 15000, "wrong scan timeout");
	server.ReplyNfc(id + 1, 0, 17, desired);
	server.ReplyNfc(id, 0, UINT32_MAX, tag);
	const auto found = scan.get();
	Check(found.error.empty() && found.canWrite && !found.serviceSession.empty() && found.generation == UINT32_MAX && found.pages == tag,
		"incorrect or stale NFC scan result");

	auto write = [&] { return std::async(std::launch::async, [&] {
		return WriteAmiibo({}, session, found.serviceSession, found.generation, tag, desired);
	}); };
	auto save = write();
	auto saveId = server.ReceiveCommand(13, body);
	Check(saveId != id && body.size() == 1084 && GetLE(body.data()) == UINT32_MAX &&
		std::equal(tag.begin(), tag.end(), body.begin() + 4) && std::equal(desired.begin(), desired.end(), body.begin() + 544),
		"write did not bind the expected generation and original image");
	server.ReplyNfc(saveId, 1, 0, tag);
	Check(!save.get().error.empty(), "wrong read-back bytes accepted");
	save = write();
	saveId = server.ReceiveCommand(13, body);
	server.ReplyNfc(saveId, 1, 1, desired);
	Check(!save.get().error.empty(), "wrong write generation accepted");
	save = write();
	saveId = server.ReceiveCommand(13, body);
	server.ReplyNfc(saveId, 1, 0, desired);
	auto saved = save.get();
	Check(saved.error.empty() && saved.generation == 0, "verified write with generation rollover failed");

	// A held figure remains available after the original emulated tap would expire.
	auto probe = std::async(std::launch::async, CheckAmiiboPresence, std::stop_token{}, session, found.serviceSession);
	id = server.ReceiveCommand(12, body);
	Check(body.size() == 4 && GetLE(body.data()) == 1000, "presence check used the full discovery window");
	server.ReplyNfc(id, 0, 1, desired);
	auto present = probe.get();
	Check(present.pages == desired && present.generation == 1 && present.serviceSession == found.serviceSession,
		"presence check lost the mounted figure or its updated generation");

	std::stop_source stop;
	scan = std::async(std::launch::async, ScanAmiibo, stop.get_token(), session);
	id = server.ReceiveCommand(12, body);
	auto busy = ScanAmiibo({}, session);
	Check(!busy.error.empty() && busy.retryAfter.count() > 0, "second operation admitted during in-flight scan");
	stop.request_stop();
	Check(!scan.get().error.empty(), "cancelled request succeeded");
	Check(server.ReceiveCommand(14, body) == id && body.empty(), "missing same-request cancellation");
	scan = std::async(std::launch::async, ScanAmiibo, std::stop_token{}, session);
	id = server.ReceiveCommand(12, body);
	server.ReplyNfc(id, 2, 13);
	auto noTag = scan.get();
	Check(noTag.noTag && !noTag.error.empty() && noTag.retryAfter.count() > 0 && noTag.pages.empty(), "timeout returned stale tag data");
	save = write();
	server.ReceiveCommand(13, body);
	server.Reconnect();
	Check(!save.get().error.empty() && !CanScanLinuxAmiibo(), "reconnect retained an in-flight write or reader capability");
	Check(!WriteAmiibo({}, CaptureSession(), found.serviceSession, found.generation, tag, desired).error.empty(),
		"old scan authorized a new socket connection to write");
}

Axes Orientation()
{
	Axes orientation{};
	BaristaAppHook::ReadMotion().getVPADOrientation(orientation.data());
	return orientation;
}

void CheckAxes(const Axes& actual, const Axes& expected, const char* message)
{
	for (size_t i = 0; i < actual.size(); ++i)
		Check(std::fabs(actual[i] - expected[i]) < 0.001f, message);
}

void CheckMotion(const Axes& expectedAccel, const Axes& expectedGyro)
{
	auto sample = BaristaAppHook::ReadMotion();
	Axes accel{}, gyro{};
	sample.getVPADAccelerometer(accel.data());
	sample.getVPADGyroChange(gyro.data());
	CheckAxes(accel, expectedAccel, "VPAD acceleration differed");
	CheckAxes(gyro, expectedGyro, "VPAD angular velocity differed");
}
}

int main() try
{
	LocalServer server;
	server.Start();
	Report received{};
	const auto first = MakeReport(65534);
	server.Send(first, true);
	Check(BaristaAppHook::ReadInput(received) && received == first, "raw input changed in extended report");
	CheckMotion({0.25f, -1.f, -0.5f}, {.25f, .5f, .125f});
	const auto initial = Orientation();
	for (uint16 sequence : {65535, 0, 1, 2})
	{
		std::this_thread::sleep_for(8ms);
		server.Send(MakeReport(sequence), true);
	}
	const auto rotated = Orientation();
	Check(std::fabs(initial[0] - rotated[0]) + std::fabs(initial[1] - rotated[1]) +
		std::fabs(initial[2] - rotated[2]) > 0.001f, "successive samples did not rotate VPAD");
	server.Send(MakeReport(2), true);
	for (int i = 0; i < 8; ++i)
		Check(Orientation() == rotated, "duplicate report or poll integrated rotation twice");

	server.Reconnect();
	Check(!BaristaAppHook::ReadInput(received), "fresh connection inherited stale buttons");
	CheckMotion({}, {});
	const auto legacy = MakeReport(2);
	server.Send(legacy, false);
	Check(BaristaAppHook::ReadInput(received) && received == legacy, "legacy raw input lost");
	CheckMotion({0.f, -1.f, 0.f}, {.25f, -.125f, -.5f});
	WaitFor([&] { return !BaristaAppHook::ReadInput(received); }, "stale input still readable");
	Axes gyro{};
	BaristaAppHook::ReadMotion().getVPADGyroChange(gyro.data());
	CheckAxes(gyro, {}, "stale gyro remained active");
	server.Send(legacy, false);
	CheckMotion({}, {});
	server.Send(MakeReport(3), false);
	CheckMotion({0.f, -1.f, 0.f}, {.25f, -.125f, -.5f});
	CheckKeyboard(server);
	CheckGameForms(server);
	CheckNfc(server);
	std::cout << "AppHook motion, keyboard, NFC negotiation, read, write verification, cancellation and reconnect passed\n";
}
catch (const std::exception& e)
{
	std::cerr << e.what() << '\n';
	return 1;
}

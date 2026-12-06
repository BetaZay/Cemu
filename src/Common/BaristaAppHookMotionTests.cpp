#include "Common/BaristaAppHook.h"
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
			std::memcmp(active.data() + 8, "IMU1", 4) == 0, "client did not advertise calibrated input");
	}

	std::string directory, path;
	int listener = -1, client = -1;
};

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
	std::cout << "AppHook motion negotiation, legacy input, VPAD motion, sequence wrap, expiry and reconnect passed\n";
}
catch (const std::exception& e)
{
	std::cerr << e.what() << '\n';
	return 1;
}

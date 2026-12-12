#include "Common/BaristaAppHook.h"
#include "input/motion/MotionSample.h"
#include "Cemu/Logging/CemuLogging.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>

#if BOOST_OS_LINUX || BOOST_OS_WINDOWS
#include "Common/BaristaMotion.h"
#include "api/app_hook_wire.h"
namespace { std::atomic<uint64> nextCaptureClientId{}; }
#endif

#if BOOST_OS_LINUX
#include "api/app_hook_linux_nfc.h"
#include <condition_variable>
#include <csignal>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace {
using Clock = std::chrono::steady_clock;
constexpr size_t chunk = 16384, max_audio = 9600, frame_bytes = 864 * 480 * 3 / 2;
enum Type : uint32 { Video = 1, Idle = 2, Active = 3, Pcm = 4, Input = 5, Reject = 6,
	KeyboardOpen = barista::api::mug::KeyboardOpen, KeyboardCancel = barista::api::mug::KeyboardCancel,
	KeyboardReply = barista::api::mug::KeyboardReply,
	NfcCaps = 11, NfcScan = 12, NfcWrite = 13, NfcCancel = 14, NfcResult = 15 };
constexpr uint32 nfcCapability = 0x3143464e; // NFC1, in the Active record's offset
constexpr uint32 canScan = 1, canWrite = 2;
constexpr size_t nfcImageBytes = 540;
enum class NfcOutcome : uint32 { Found, Written, NoTag, Busy, Failed, Cancelled };

struct LockInfo
{
	bool locked = false;
	uint32 pid = 0;
	std::string app;
	uint64 lastSeen = 0;
};

LockInfo ReadLockFile(const std::string& lockPath)
{
	LockInfo info;
	FILE* f = fopen(lockPath.c_str(), "re");
	if (!f) return info;
	char line[256];
	while (fgets(line, sizeof(line), f))
	{
		std::string_view sv(line);
		while (!sv.empty() && (sv.back() == '\r' || sv.back() == '\n' || sv.back() == ' '))
			sv.remove_suffix(1);
		auto eq = sv.find('=');
		if (eq == std::string_view::npos) continue;
		auto key = sv.substr(0, eq);
		auto val = sv.substr(eq + 1);
		if (key == "pid")
		{
			char* end = nullptr;
			info.pid = static_cast<uint32>(strtoul(std::string(val).c_str(), &end, 10));
		}
		else if (key == "app" || key == "name")
		{
			info.app = std::string(val);
		}
		else if (key == "last_seen")
		{
			char* end = nullptr;
			info.lastSeen = strtoull(std::string(val).c_str(), &end, 10);
		}
	}
	fclose(f);
	if (info.pid > 0)
	{
		if (kill(static_cast<pid_t>(info.pid), 0) == 0 || errno == EPERM)
			info.locked = true;
	}
	return info;
}
void put(uint8* p, uint32 v) { for (unsigned i = 0; i < 4; i++) p[i] = v >> (8 * i); }
uint32 get(const uint8* p) { return uint32(p[0]) | uint32(p[1]) << 8 | uint32(p[2]) << 16 | uint32(p[3]) << 24; }
struct Rgb { std::vector<uint8> b; unsigned w = 0, h = 0; };
std::vector<uint8> i420(const Rgb& f)
{
	if (!f.w || !f.h || f.b.size() != size_t(f.w) * f.h * 3) return {};
	std::vector<uint8> o(frame_bytes, 128);
	for (size_t y = 0; y < 480; y += 2)
		for (size_t x = 0; x < 864; x += 2)
		{
			int rs = 0, gs = 0, bs = 0;
			for (size_t dy = 0; dy < 2; dy++)
				for (size_t dx = 0; dx < 2; dx++)
				{
					auto s = (((y + dy) * f.h / 480) * f.w + (x + dx) * f.w / 864) * 3;
					int r = f.b[s], g = f.b[s + 1], b = f.b[s + 2];
					o[(y + dy) * 864 + x + dx] = std::clamp(((66 * r + 129 * g + 25 * b + 128) >> 8) + 16, 16, 235);
					rs += r; gs += g; bs += b;
				}
			int r = rs / 4, g = gs / 4, b = bs / 4;
			auto c = (y / 2) * 432 + x / 2;
			o[864 * 480 + c] = std::clamp(((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128, 16, 240);
			o[864 * 480 * 5 / 4 + c] = std::clamp(((112 * r - 94 * g - 18 * b + 128) >> 8) + 128, 16, 240);
		}
	return o;
}

class Client {
	struct NfcTransaction
	{
		Type type;
		uint32 id;
		std::vector<uint8> payload;
		std::stop_token stop;
		Clock::time_point deadline;
		bool sent = false;
		bool cancel = false;
		bool done = false;
		BaristaAppHook::AmiiboScanResult result;
	};
public:
	const uint64 captureId = ++nextCaptureClientId;
	uint64 connectionRevision() const { return connectionCount.load(); }
	~Client() { stop(); }
	bool start(std::string p, std::string& e)
	{
		if (p.empty() || p.size() >= sizeof(sockaddr_un::sun_path))
		{
			e = "invalid Barista socket path";
			return false;
		}
		path = std::move(p);
		worker = std::jthread([this] { run(); });
		return true;
	}
	void stop()
	{
		stopping = true;
		if (worker.joinable()) worker.join();
	}
	bool connected() const { return linked; }
	MotionSample motion() const { return linked ? motionTracker.Read(connectionRevision()) : MotionSample{}; }
	void active(bool a)
	{
		std::lock_guard l(m);
		on = a;
		if (!a) { audio.clear(); pending = {}; }
	}
	void rgb(std::vector<uint8> b, unsigned w, unsigned h, bool idle = false)
	{
		if (!w || !h || b.size() != size_t(w) * h * 3) return;
		if (idle)
		{
			std::lock_guard l(m);
			logo = {std::move(b), w, h};
			logo_rev++;
			return;
		}
		std::unique_lock l(m, std::try_to_lock);
		if (!l) return;
		pending = {std::move(b), w, h};
	}
	void pcm(std::span<const sint16> s)
	{
		std::unique_lock l(m, std::try_to_lock);
		if (!l || !on || !linked) return;
		audio.insert(audio.end(), s.begin(), s.end());
		while (audio.size() > max_audio) audio.pop_front();
	}
	bool input(std::array<uint8, 128>& r) const
	{
		std::lock_guard l(m);
		if (!linked || Clock::now() - input_time > std::chrono::milliseconds(500)) return false;
		r = in;
		return true;
	}
	bool requestKeyboard(const barista::api::KeyboardRequest& request)
	{
		if (!barista::api::mug::ValidKeyboard(request)) return false;
		std::lock_guard lock(m);
		// Reserve one slot to dismiss the current prompt even during rapid replacements.
		if (!linked || stopping || keyboardCommands.size() >= 15) return false;
		keyboardCommands.push_back({request, false});
		return true;
	}
	void cancelKeyboard(uint32 id)
	{
		std::lock_guard lock(m);
		if (!id || !linked || stopping || keyboardCommands.size() >= 16) return;
		barista::api::KeyboardCommand command;
		command.request.id = id;
		command.cancel = true;
		keyboardCommands.push_back(std::move(command));
	}
	bool readKeyboardResult(barista::api::KeyboardResult& result)
	{
		std::lock_guard lock(m);
		if (keyboardResults.empty()) return false;
		result = std::move(keyboardResults.front());
		keyboardResults.pop_front();
		return true;
	}

	uint64 get_frames_sent() const { return frames_sent.load(); }
	uint64 get_audio_chunks_sent() const { return audio_chunks_sent.load(); }
	uint64 get_input_reports_received() const { return input_reports_received.load(); }
	sint64 get_last_input_ms() const
	{
		std::lock_guard l(m);
		if (input_time == Clock::time_point{}) return -1;
		return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - input_time).count();
	}
	std::string get_rejection_reason() const
	{
		std::lock_guard l(m);
		return rejection_reason;
	}
	const std::string& get_path() const { return path; }
	bool supportsNfc(uint32 capability) const { return (nfcFlags.load() & capability) != 0; }

	BaristaAppHook::AmiiboScanResult exchangeNfc(Type type, uint64 revision, std::vector<uint8> payload, std::stop_token stop)
	{
		using namespace std::chrono_literals;
		BaristaAppHook::AmiiboScanResult result;
		std::unique_lock lock(nfcMutex);
		if (!linked || stopping || connectionRevision() != revision || !supportsNfc(type == NfcScan ? canScan : canWrite))
		{
			result.error = "The GamePad connection changed or does not support the requested NFC operation.";
			return result;
		}
		if (stop.stop_requested())
		{
			result.error = "Barista NFC request cancelled.";
			return result;
		}
		if (nfcRequest)
		{
			result.error = "The GamePad reader is busy.";
			result.retryAfter = 1s;
			return result;
		}
		if (++nextNfcId == 0) ++nextNfcId;
		auto deadline = Clock::now() + (type == NfcScan ? std::chrono::milliseconds(get(payload.data())) + 10s : 65s);
		auto request = std::make_shared<NfcTransaction>(NfcTransaction{type, nextNfcId, std::move(payload), stop, deadline});
		nfcRequest = request;
		nfcChanged.wait_until(lock, stop, deadline, [&] { return request->done || nfcRequest != request; });
		if (request->done && !stop.stop_requested())
			return std::move(request->result);
		if (nfcRequest == request)
		{
			if (request->sent)
				request->cancel = true; // the socket worker sends Cancel before accepting another operation
			else
				nfcRequest.reset();
		}
		result.error = stop.stop_requested() ? "Barista NFC request cancelled." :
			!linked || connectionRevision() != revision ? "The GamePad disconnected during the NFC operation." :
			"The GamePad NFC operation timed out.";
		return result;
	}

private:
	bool sendKeyboard(int fd, std::span<const barista::api::KeyboardCommand> commands)
	{
		for (const auto& command : commands)
		{
			auto body = command.cancel ? std::vector<uint8>{} : barista::api::mug::EncodeKeyboard(command.request);
			if (!sendp(fd, command.cancel ? KeyboardCancel : KeyboardOpen, command.request.id, 0, body))
				return false;
		}
		return true;
	}

	bool sendNfc(int fd)
	{
		std::lock_guard lock(nfcMutex);
		if (!nfcRequest)
			return true;
		if (!nfcRequest->sent && (nfcRequest->stop.stop_requested() || Clock::now() >= nfcRequest->deadline))
		{
			nfcRequest.reset();
			nfcChanged.notify_all();
			return true;
		}
		if (nfcRequest->cancel)
		{
			bool ok = sendp(fd, NfcCancel, nfcRequest->id, 0, {});
			nfcRequest.reset();
			return ok;
		}
		if (nfcRequest->sent)
			return true;
		nfcRequest->sent = sendp(fd, nfcRequest->type, nfcRequest->id, 0, nfcRequest->payload);
		return nfcRequest->sent;
	}

	void receiveNfc(uint32 id, uint32 offset, std::span<const uint8> body)
	{
		std::lock_guard lock(nfcMutex);
		if (!nfcRequest || !nfcRequest->sent || nfcRequest->id != id || nfcRequest->cancel)
			return;
		auto request = std::move(nfcRequest);
		auto& result = request->result;
		result.error = "Barista returned an invalid NFC response.";
		if (!offset && body.size() >= 8)
		{
			const auto outcome = static_cast<NfcOutcome>(get(body.data()));
			const bool found = outcome == NfcOutcome::Found && request->type == NfcScan;
			const bool written = outcome == NfcOutcome::Written && request->type == NfcWrite;
			if ((found || written) && body.size() == 8 + nfcImageBytes)
			{
				result.pages.assign(body.begin() + 8, body.end());
				result.generation = get(body.data() + 4);
				result.error.clear();
			}
			else if (body.size() == 8)
			{
				switch (outcome)
				{
				case NfcOutcome::NoTag:
					result.error = "No amiibo was found.";
					result.noTag = true;
					result.retryAfter = std::chrono::milliseconds(100);
					break;
				case NfcOutcome::Busy:
					result.error = "The GamePad reader is busy.";
					result.retryAfter = std::chrono::seconds(1);
					break;
				case NfcOutcome::Failed: result.error = "The GamePad NFC operation failed."; break;
				case NfcOutcome::Cancelled: result.error = "The GamePad NFC operation was cancelled."; break;
				default: break;
				}
			}
		}
		request->done = true;
		nfcChanged.notify_all();
	}

	bool sendp(int fd, Type t, uint32 id, uint32 off, std::span<const uint8> d)
	{
		if (d.size() > chunk) return false;
		std::array<uint8, 16 + chunk> p{};
		put(p.data(), 0x3147554d);
		put(p.data() + 4, t);
		put(p.data() + 8, id);
		put(p.data() + 12, off);
		std::copy(d.begin(), d.end(), p.begin() + 16);
		const auto deadline = Clock::now() + std::chrono::milliseconds(100);
		do
		{
			const auto n = send(fd, p.data(), d.size() + 16, MSG_DONTWAIT | MSG_NOSIGNAL);
			if (n == ssize_t(d.size() + 16)) return true;
			if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) return false;
			pollfd q{fd, POLLOUT, 0};
			poll(&q, 1, 2);
		} while (!stopping && Clock::now() < deadline);
		return false;
	}
	bool sendf(int fd, Type t, uint32 id, const std::vector<uint8>& f)
	{
		for (size_t o = 0; o < f.size(); o += chunk)
			if (!sendp(fd, t, id, o, std::span(f).subspan(o, std::min(chunk, f.size() - o)))) return false;
		return true;
	}
	void session(int fd)
	{
		{
			std::lock_guard z(m);
			rejection_reason.clear();
		}
		++connectionCount;
		linked = true;
		uint32 id = 0;
		uint64 sent_logo = 0;
		auto beat = Clock::time_point{};
		while (!stopping)
		{
			Rgb f, l;
			std::vector<uint8> p;
			std::vector<barista::api::KeyboardCommand> commands;
			bool a;
			{
				std::lock_guard z(m);
				commands.swap(keyboardCommands);
				f = std::move(pending);
				pending = {};
				if (sent_logo != logo_rev) { l = logo; sent_logo = logo_rev; }
				a = on;
				while (!audio.empty() && p.size() + 2 <= chunk)
				{
					auto v = uint16(audio.front());
					audio.pop_front();
					p.push_back(v);
					p.push_back(v >> 8);
				}
			}
			if (Clock::now() >= beat)
			{
				std::array<uint8, 1> q{uint8(a)};
				if (!sendp(fd, Active, barista::api::mug::MotionCapability, nfcCapability, q)) break;
				beat = Clock::now() + std::chrono::milliseconds(100);
			}
			if (!sendKeyboard(fd, commands) || !sendNfc(fd)) break;
			if (!l.b.empty() && !sendf(fd, Idle, ++id, i420(l))) break;
			if (!f.b.empty())
			{
				if (!sendf(fd, Video, ++id, i420(f))) break;
				frames_sent++;
			}
			if (!p.empty())
			{
				if (!sendp(fd, Pcm, 0, 0, p)) break;
				audio_chunks_sent++;
			}
			pollfd q{fd, POLLIN, 0};
			poll(&q, 1, 2);
			if (q.revents & (POLLERR | POLLNVAL)) break;
			if (q.revents & (POLLIN | POLLHUP))
			{
				std::array<uint8, 16 + chunk> b;
				auto n = recv(fd, b.data(), b.size(), MSG_DONTWAIT | MSG_TRUNC);
				if (n >= 16 && n <= static_cast<ssize_t>(b.size()) && get(b.data()) == 0x3147554d)
				{
					const auto type = get(b.data() + 4);
					if (type == KeyboardReply)
					{
						barista::api::KeyboardResult result;
						if (!barista::api::mug::DecodeKeyboardResult(get(b.data() + 8), get(b.data() + 12),
							std::span(b).subspan(16, static_cast<size_t>(n) - 16), result)) break;
						std::lock_guard lock(m);
						if (keyboardResults.size() >= 16) break;
						keyboardResults.push_back(std::move(result));
					}
					if (type == NfcCaps && n == 20 && !get(b.data() + 8) && !get(b.data() + 12))
						nfcFlags.store(get(b.data() + 16));
					if (type == NfcResult)
						receiveNfc(get(b.data() + 8), get(b.data() + 12), std::span(b).subspan(16, static_cast<size_t>(n) - 16));
					if (type == Reject)
					{
						std::string reason(reinterpret_cast<const char*>(b.data() + 16), n - 16);
						std::lock_guard z(m);
						rejection_reason = reason;
						cemuLog_log(LogType::Force, "Barista AppHook connection rejected: {}", reason);
						break;
					}
					if (type == Input)
					{
						barista::GamePadMotion sample;
						const auto payload = std::span(b).subspan(16, static_cast<size_t>(n) - 16);
						if (get(b.data() + 12) || !barista::api::mug::DecodeInput(payload, sample)) break;
						std::lock_guard z(m);
						std::copy_n(b.data() + 16, 128, in.begin());
						input_time = Clock::now();
						motionTracker.Update(sample, input_time, connectionRevision());
						input_reports_received++;
					}
				}
				else if (n <= 0 && (q.revents & POLLHUP))
				{
					break;
				}
			}
		}
		{
			std::lock_guard lock(m);
			linked = false;
			input_time = {};
			keyboardCommands.clear();
			keyboardResults.clear();
		}
		{
			std::lock_guard lock(nfcMutex);
			nfcFlags = 0;
			nfcRequest.reset();
			nfcChanged.notify_all();
		}
		close(fd);
	}
	void run()
	{
		while (!stopping)
		{
			const auto lock = ReadLockFile(path + ".lock");
			if (lock.locked && lock.pid != static_cast<uint32>(getpid()))
			{
				std::lock_guard l(m);
				rejection_reason = "Busy: already connected to " + (lock.app.empty() ? "another app" : lock.app) + " (PID " + std::to_string(lock.pid) + ")";
			}

			int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
			if (fd >= 0)
			{
				int buf_size = 2 * 1024 * 1024;
				setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buf_size, sizeof(buf_size));
				setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buf_size, sizeof(buf_size));
			}
			sockaddr_un a{};
			a.sun_family = AF_UNIX;
			std::memcpy(a.sun_path, path.c_str(), path.size() + 1);
			if (fd >= 0 && connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0)
			{
				{
					std::lock_guard l(m);
					if (!logo.b.empty())
					{
						auto yuv = i420(logo);
						if (yuv.size() == frame_bytes)
						{
							std::string logo_path = path + ".idle.i420";
							FILE* f = fopen(logo_path.c_str(), "wb");
							if (f)
							{
								fwrite(yuv.data(), 1, yuv.size(), f);
								fclose(f);
							}
						}
					}
				}
				session(fd);
				continue;
			}
			if (fd >= 0) close(fd);
			std::this_thread::sleep_for(std::chrono::milliseconds(100));
		}
	}

	std::atomic_bool stopping = false, linked = false;
	std::atomic<uint64> connectionCount{};
	std::atomic<uint32> nfcFlags{};
	std::mutex nfcMutex;
	std::condition_variable_any nfcChanged;
	std::shared_ptr<NfcTransaction> nfcRequest;
	uint32 nextNfcId{};
	std::atomic<uint64> frames_sent = 0, audio_chunks_sent = 0, input_reports_received = 0;
	std::jthread worker;
	std::string path;
	std::string rejection_reason;
	mutable std::mutex m;
	Rgb pending, logo;
	std::deque<sint16> audio;
	std::vector<barista::api::KeyboardCommand> keyboardCommands;
	std::deque<barista::api::KeyboardResult> keyboardResults;
	std::array<uint8, 128> in{};
	Clock::time_point input_time{};
	BaristaAppHook::MotionTracker motionTracker;
	bool on = false;
	uint64 logo_rev = 0;
};

}
#elif BOOST_OS_WINDOWS
#include "api/app_hook.h"
#include "api/app_hook_windows_discovery.h"

namespace {
using Clock = std::chrono::steady_clock;
class Client {
public:
	const uint64 captureId = ++nextCaptureClientId;
	uint64 connectionRevision() const { return hook.connection_revision(); }
	bool start(const std::string& path, std::string& error) { return hook.start(path, error); }
	void stop() { hook.stop(); }
	bool connected() const { return hook.connected(); }
	MotionSample motion() const { return connected() ? motionTracker.Read(connectionRevision()) : MotionSample{}; }
	void active(bool active) { hook.set_active(active); }
	void rgb(std::vector<uint8> data, unsigned w, unsigned h, bool idle = false)
	{
		hook.submit_rgb(std::move(data), w, h, idle);
	}
	void pcm(std::span<const sint16> samples) { hook.submit_pcm(samples); }
	bool input(std::array<uint8, 128>& report) const { return hook.read_input(report); }
	bool requestKeyboard(const barista::api::KeyboardRequest& request) { return hook.request_keyboard(request); }
	void cancelKeyboard(uint32 id) { hook.cancel_keyboard(id); }
	bool readKeyboardResult(barista::api::KeyboardResult& result) { return hook.read_keyboard_result(result); }
	std::string get_rejection_reason() const { return hook.rejection_reason(); }
private:
	BaristaAppHook::MotionTracker motionTracker;
	barista::api::AppHook hook{false, [this](const barista::GamePadMotion& sample, Clock::time_point received, uint64 revision) {
		motionTracker.Update(sample, received, revision);
	}};
};
}
#endif

#if BOOST_OS_LINUX || BOOST_OS_WINDOWS
namespace {
std::atomic<std::shared_ptr<Client>> bridge;
std::atomic_bool game = false;
std::atomic_bool s_enabled = true;
std::mutex s_configMutex;
std::string s_configuredPath;
std::vector<uint8> s_idleCanvas;
unsigned s_idleWidth = 0, s_idleHeight = 0;

bool CaptureTimingEnabled()
{
	static const bool enabled = [] {
		const auto* value = std::getenv("CEMU_BARISTA_CAPTURE_TIMING");
		return value && std::strcmp(value, "1") == 0;
	}();
	return enabled;
}

void TraceCaptureOpportunity(const char* source, const Client* client, bool connected, bool limited, Clock::time_point now)
{
	// Source cadence continues across AppHook disconnects. The GPU and keyboard
	// producers may run on different threads.
	thread_local std::string_view previousSource;
	thread_local Clock::time_point previous{};
	thread_local std::pair<uint64, uint64> session{};
	thread_local bool wasConnected = false;
	thread_local std::array<int64_t, 120> gaps{};
	thread_local size_t count = 0, limitedCount = 0, disconnectedCount = 0;
	const std::pair<uint64, uint64> current{client ? client->captureId : 0, client ? client->connectionRevision() : 0};
	const bool changedSource = previousSource != source;
	if (changedSource || current != session || connected != wasConnected)
	{
		cemuLog_log(LogType::Force, "Barista {} source active: AppHook {}, client {}, connection revision {}", source,
			connected ? "connected" : (client ? "disconnected" : "unavailable"), current.first, current.second);
		session = current;
		wasConnected = connected;
	}
	if (changedSource)
	{
		previousSource = source;
		count = limitedCount = disconnectedCount = 0;
	}
	else
	{
		gaps[count++] = std::chrono::duration_cast<std::chrono::microseconds>(now - previous).count();
		limitedCount += limited;
		disconnectedCount += !connected;
		if (count == gaps.size())
		{
			std::sort(gaps.begin(), gaps.end());
			cemuLog_log(LogType::Force, "Barista {} source: 120 gaps, median {} us, p95 {} us, p99 {} us, max {} us, eligible {}, limited {}, disconnected {}",
				source, gaps[59], gaps[113], gaps[118], gaps.back(), count - limitedCount - disconnectedCount, limitedCount, disconnectedCount);
			count = limitedCount = disconnectedCount = 0;
		}
	}
	previous = now;
}

void TraceFrameSpacing(const Client& client)
{
	if (!CaptureTimingEnabled()) return;

	// The renderer and software keyboard can submit pictures on different threads.
	thread_local std::pair<uint64, uint64> session{};
	thread_local Clock::time_point previous{};
	thread_local std::array<int64_t, 120> gaps{};
	thread_local size_t count = 0;
	const auto current = std::pair{client.captureId, client.connectionRevision()};
	const auto now = Clock::now();
	if (current != session)
	{
		session = current;
		count = 0;
	}
	else
	{
		gaps[count++] = std::chrono::duration_cast<std::chrono::microseconds>(now - previous).count();
		if (count == gaps.size())
		{
			std::sort(gaps.begin(), gaps.end());
			cemuLog_log(LogType::Force, "Barista frame submissions: 120 gaps, median {} us, p95 {} us, p99 {} us, max {} us",
				gaps[59], gaps[113], gaps[118], gaps.back());
			count = 0;
		}
	}
	previous = now;
}

std::string ResolveSocketPath(const std::string& custom)
{
#if BOOST_OS_WINDOWS
	return "barista://local";
#else
	if (!custom.empty()) return custom;
	if (auto p = std::getenv("BARISTA_MUG_SOCKET"); p && *p) return p;
	return "/run/barista/media-" + std::to_string(static_cast<unsigned long>(geteuid())) + ".sock";
#endif
}
}
#endif

namespace BaristaAppHook {

std::string GetDefaultSocketPath()
{
#if BOOST_OS_WINDOWS
	return "barista://local";
#elif BOOST_OS_LINUX
	return "/run/barista/media-" + std::to_string(static_cast<unsigned long>(geteuid())) + ".sock";
#else
	return "";
#endif
}

std::string GetEffectiveSocketPath()
{
#if BOOST_OS_LINUX || BOOST_OS_WINDOWS
	std::lock_guard lock(s_configMutex);
	return ResolveSocketPath(s_configuredPath);
#else
	return "";
#endif
}

bool IsConnected()
{
#if BOOST_OS_LINUX || BOOST_OS_WINDOWS
	auto b = bridge.load();
	return b && b->connected();
#else
	return false;
#endif
}

Status GetStatus()
{
	Status s;
#if BOOST_OS_LINUX || BOOST_OS_WINDOWS
	std::lock_guard lock(s_configMutex);
	s.enabled = s_enabled.load();
	s.gameActive = game.load();
	s.configuredSocketPath = s_configuredPath;
	s.effectiveSocketPath = ResolveSocketPath(s_configuredPath);

#if BOOST_OS_LINUX
	if (!s.effectiveSocketPath.empty())
	{
		struct stat st{};
		if (stat(s.effectiveSocketPath.c_str(), &st) == 0)
			s.socketFileExists = true;

		const auto lockInfo = ReadLockFile(s.effectiveSocketPath + ".lock");
		if (lockInfo.locked && lockInfo.pid != static_cast<uint32>(getpid()))
		{
			s.lockHolder = "Locked by " + (lockInfo.app.empty() ? "another app" : lockInfo.app) + " (PID " + std::to_string(lockInfo.pid) + ")";
		}
	}

#endif
	if (auto b = bridge.load())
	{
		s.connected = b->connected();
#if BOOST_OS_LINUX
		s.framesSent = b->get_frames_sent();
		s.audioChunksSent = b->get_audio_chunks_sent();
		s.inputReportsReceived = b->get_input_reports_received();
		s.lastInputMsAgo = b->get_last_input_ms();
#else
		std::array<uint8, 128> report{};
		s.inputAvailable = b->input(report);
#endif
		s.rejectionReason = b->get_rejection_reason();
	}
#endif
	return s;
}

void Reconnect()
{
#if BOOST_OS_LINUX || BOOST_OS_WINDOWS
	std::lock_guard lock(s_configMutex);
	if (!s_enabled.load()) return;

	if (auto old = bridge.exchange({}))
		old->stop();

	const auto effectivePath = ResolveSocketPath(s_configuredPath);
	auto b = std::make_shared<Client>();
	if (!s_idleCanvas.empty())
		b->rgb(s_idleCanvas, s_idleWidth, s_idleHeight, true);
	std::string e;
	if (!b->start(effectivePath, e))
	{
		cemuLog_log(LogType::Force, "Barista AppHook client could not reconnect: {}", e);
		return;
	}
	b->active(game.load());
	bridge.store(b);
	cemuLog_log(LogType::Force, "Barista AppHook client reconnected: {}", effectivePath);
#endif
}

void Reconfigure(const std::string& customSocketPath, bool enabled)
{
#if BOOST_OS_LINUX || BOOST_OS_WINDOWS
	std::lock_guard lock(s_configMutex);
	const bool pathChanged = (s_configuredPath != customSocketPath);
	const bool enabledChanged = (s_enabled.load() != enabled);

	s_configuredPath = customSocketPath;
	s_enabled.store(enabled);

#if BOOST_OS_LINUX
	if (!enabled || ResolveSocketPath(customSocketPath) != GetDefaultSocketPath())
		ReleaseLinuxSession();
#endif
	if (!enabled)
	{
		if (auto b = bridge.exchange({}))
			b->stop();
		return;
	}

	if (pathChanged || enabledChanged || !bridge.load())
	{
		if (auto old = bridge.exchange({}))
			old->stop();

		const auto effectivePath = ResolveSocketPath(s_configuredPath);
		auto b = std::make_shared<Client>();
		if (!s_idleCanvas.empty())
			b->rgb(s_idleCanvas, s_idleWidth, s_idleHeight, true);
		std::string e;
		if (!b->start(effectivePath, e))
		{
			cemuLog_log(LogType::Force, "Barista AppHook client could not start: {}", e);
			return;
		}
		b->active(game.load());
		bridge.store(b);
		cemuLog_log(LogType::Force, "Barista AppHook client reconfigured: {}", effectivePath);
	}
#endif
}

void Initialize(std::vector<uint8> rgb, unsigned w, unsigned h, const std::string& customSocketPath, bool enabled)
{
#if BOOST_OS_LINUX || BOOST_OS_WINDOWS
	std::lock_guard lock(s_configMutex);
	s_idleCanvas = rgb;
	s_idleWidth = w;
	s_idleHeight = h;
	s_configuredPath = customSocketPath;
	s_enabled.store(enabled);

	if (!s_enabled.load()) return;

	const auto effectivePath = ResolveSocketPath(s_configuredPath);
	auto b = std::make_shared<Client>();
	b->rgb(std::move(rgb), w, h, true);
	std::string e;
	if (!b->start(effectivePath, e))
	{
		cemuLog_log(LogType::Force, "Barista AppHook client could not start: {}", e);
		return;
	}
	b->active(game.load());
	bridge.store(b);
	cemuLog_log(LogType::Force, "Barista AppHook client enabled: {}", effectivePath);
#endif
}

void Shutdown()
{
#if BOOST_OS_LINUX
	ReleaseLinuxSession();
#endif
#if BOOST_OS_LINUX || BOOST_OS_WINDOWS
	game = false;
	if (auto b = bridge.exchange({})) b->stop();
#endif
}

void SetGameActive(bool a)
{
#if BOOST_OS_LINUX || BOOST_OS_WINDOWS
	game = a;
	if (auto b = bridge.load()) b->active(a);
#endif
}

bool WantsFrame(const char* source)
{
#if BOOST_OS_LINUX || BOOST_OS_WINDOWS
	if (!s_enabled.load() || !game.load()) return false;
	auto b = bridge.load();
	const bool connected = b && b->connected();
	const bool trace = CaptureTimingEnabled();
	if (!connected && !trace) return false;
	static auto last = Clock::time_point{};
	const auto now = Clock::now();
	const bool limited = connected && now - last < std::chrono::milliseconds(14);
	if (connected && !limited) last = now;
	if (trace) TraceCaptureOpportunity(source, b.get(), connected, limited, now);
	return connected && !limited;
#else
	return false;
#endif
}

std::pair<uint64, uint64> CaptureSession()
{
#if BOOST_OS_LINUX || BOOST_OS_WINDOWS
	if (auto b = bridge.load(); game && s_enabled && b && b->connected())
		return {b->captureId, b->connectionRevision()};
#endif
	return {};
}

bool RequestKeyboard(uint32 id, const std::string& title, const std::string& initialText, uint32 maxCharacters, bool password)
{
#if BOOST_OS_LINUX || BOOST_OS_WINDOWS
	if (auto b = bridge.load(); game && s_enabled && b)
		return b->requestKeyboard({id, title, initialText, maxCharacters, password});
#endif
	return false;
}

void CancelKeyboard(uint32 id)
{
#if BOOST_OS_LINUX || BOOST_OS_WINDOWS
	if (auto b = bridge.load()) b->cancelKeyboard(id);
#endif
}

bool ReadKeyboardResult(KeyboardResult& result)
{
#if BOOST_OS_LINUX || BOOST_OS_WINDOWS
	barista::api::KeyboardResult reply;
	if (auto b = bridge.load(); b && b->readKeyboardResult(reply))
	{
		result = {reply.id, static_cast<KeyboardOutcome>(reply.outcome), std::move(reply.text)};
		return true;
	}
#endif
	return false;
}

#if BOOST_OS_LINUX
std::string StartLinuxSession(const std::string& interfaceName, std::stop_token stop)
{
	if (!s_enabled.load())
		return "Enable the Barista GamePad bridge before starting a session.";
	if (GetEffectiveSocketPath() != GetDefaultSocketPath())
		return "Select the default Barista socket before starting a session.";
	return barista::api::linux_nfc::StartSession(interfaceName, stop);
}

bool HasLinuxSession()
{
	return barista::api::linux_nfc::HasSession();
}

bool CanScanLinuxAmiibo()
{
	const auto b = bridge.load();
	return (b && b->connected() && b->supportsNfc(canScan)) || HasLinuxSession();
}

static std::string AppHookNfcSession(std::pair<uint64, uint64> session)
{
	return "apphook/" + std::to_string(session.first) + "/" + std::to_string(session.second);
}

void ReleaseLinuxSession()
{
	barista::api::linux_nfc::ReleaseSession();
}
#endif

#if BOOST_OS_LINUX || BOOST_OS_WINDOWS
static AmiiboScanResult ScanWithTimeout(std::stop_token stop, std::pair<uint64, uint64> session,
                                       const std::string& serviceSession, uint32 discoveryMs)
{
	AmiiboScanResult result;
	if (!session.first || CaptureSession() != session)
	{
		result.error = "Connect the GamePad through Barista AppHook before scanning.";
		return result;
	}
	barista::api::ScanRetry retry{};
#if BOOST_OS_LINUX
	if (auto b = bridge.load(); b && b->captureId == session.first && b->supportsNfc(canScan) &&
	    (serviceSession.empty() || serviceSession == AppHookNfcSession(session)))
	{
		std::vector<uint8> body(4);
		put(body.data(), discoveryMs);
		result = b->exchangeNfc(NfcScan, session.second, std::move(body), stop);
		if (result.error.empty())
		{
			if (session == CaptureSession())
			{
				result.serviceSession = AppHookNfcSession(session);
				result.canWrite = b->supportsNfc(canWrite);
			}
			else
			{
				result.pages.clear();
				result.error = "The GamePad connection changed during the scan.";
			}
		}
		return result;
	}
	if (serviceSession.starts_with("apphook/"))
	{
		result.error = "The GamePad NFC connection changed.";
		return result;
	}
	barista::api::linux_nfc::ScanAmiibo(stop, result.pages, result.error, &retry, &result.generation,
	                                    &result.serviceSession, &result.canWrite, discoveryMs);
#else
	barista::api::windows::ScanAmiibo(stop, result.pages, result.error, &retry, &result.generation,
	                                  &result.serviceSession, &result.canWrite, discoveryMs);
#endif
	if (retry == barista::api::ScanRetry::NoTag)
	{
		result.noTag = true;
		result.retryAfter = std::chrono::milliseconds(100);
	}
	else if (retry == barista::api::ScanRetry::WaitForReader)
		result.retryAfter = std::chrono::seconds(1);
	return result;
}

AmiiboScanResult ScanAmiibo(std::stop_token stop, std::pair<uint64, uint64> session)
{
	return ScanWithTimeout(stop, session, {}, 15000);
}

AmiiboScanResult CheckAmiiboPresence(std::stop_token stop, std::pair<uint64, uint64> session, const std::string& serviceSession)
{
	return ScanWithTimeout(stop, session, serviceSession, 1000);
}

AmiiboWriteResult WriteAmiibo(std::stop_token stop, std::pair<uint64, uint64> session,
	const std::string& serviceSession, uint32 generation, std::span<const uint8> expected,
	std::span<const uint8> replacement)
{
	AmiiboWriteResult result;
	if (!session.first || session != CaptureSession() || serviceSession.empty())
	{
		result.error = "The GamePad connection changed. Scan the figure again.";
		return result;
	}
#if BOOST_OS_LINUX
	if (serviceSession.starts_with("apphook/"))
	{
		auto b = bridge.load();
		if (!b || b->captureId != session.first || serviceSession != AppHookNfcSession(session) ||
		    expected.size() != nfcImageBytes || replacement.size() != nfcImageBytes)
		{
			result.error = "The physical NFC save does not match the scanned tag or GamePad session.";
			return result;
		}
		std::vector<uint8> body(4);
		put(body.data(), generation);
		body.insert(body.end(), expected.begin(), expected.end());
		body.insert(body.end(), replacement.begin(), replacement.end());
		auto reply = b->exchangeNfc(NfcWrite, session.second, std::move(body), stop);
		if (!reply.error.empty())
			result.error = std::move(reply.error);
		else if (session != CaptureSession() || reply.generation != generation + uint32{1} ||
		         !std::ranges::equal(reply.pages, replacement))
			result.error = "The physical amiibo save could not be confirmed. Scan the figure again.";
		else
			result.generation = reply.generation;
		return result;
	}
	const bool verified = barista::api::linux_nfc::WriteAmiibo(stop, serviceSession, generation, expected, replacement, result.error);
#else
	const bool verified = barista::api::windows::WriteAmiibo(stop, serviceSession, generation, expected, replacement, result.error);
#endif
	if (verified && CaptureSession() == session)
		result.generation = generation + uint32{1};
	else if (result.error.empty())
		result.error = "The physical amiibo save could not be confirmed. Scan the figure again.";
	return result;
}
#endif

void SubmitFrame(std::vector<uint8> r, unsigned w, unsigned h)
{
#if BOOST_OS_LINUX || BOOST_OS_WINDOWS
	if (!s_enabled.load()) return;
	if (auto b = bridge.load(); b && game)
	{
		b->rgb(std::move(r), w, h);
		TraceFrameSpacing(*b);
	}
#endif
}

void SubmitAudio(std::span<const sint16> s, unsigned c)
{
#if BOOST_OS_LINUX || BOOST_OS_WINDOWS
	if (!s_enabled.load()) return;
	auto b = bridge.load();
	if (!b || !game || !b->connected() || c < 1 || c > 6 || s.size() % c) return;
	if (c == 2)
	{
		b->pcm(s);
		return;
	}
	std::vector<sint16> o;
	o.reserve(s.size() / c * 2);
	for (size_t i = 0; i < s.size(); i += c)
	{
		o.push_back(s[i]);
		o.push_back(s[i + (c > 1)]);
	}
	b->pcm(o);
#endif
}

bool ReadInput(std::array<uint8, 128>& r)
{
#if BOOST_OS_LINUX || BOOST_OS_WINDOWS
	if (!s_enabled.load()) return false;
	if (auto b = bridge.load()) return b->input(r);
#endif
	return false;
}

MotionSample ReadMotion()
{
#if BOOST_OS_LINUX || BOOST_OS_WINDOWS
	if (s_enabled.load())
		if (auto b = bridge.load()) return b->motion();
#endif
	return {};
}

bool ReadTouch(float& x, float& y)
{
	std::array<uint8, 128> report{};
	if (!ReadInput(report)) return false;

	// The GamePad supplies ten filtered touch samples in the DRC input report.
	const int pressure = ((report[37] >> 4) & 7) |
		(((report[39] >> 4) & 7) << 3) |
		(((report[41] >> 4) & 7) << 6) |
		(((report[43] >> 4) & 7) << 9);
	int raw_x = 0;
	int raw_y = 0;
	for (int i = 0; i < 10; ++i)
	{
		const int offset = 36 + i * 4;
		raw_x += ((report[offset + 1] & 0x0f) << 8) | report[offset];
		raw_y += ((report[offset + 3] & 0x0f) << 8) | report[offset + 2];
	}
	if (pressure == 0) return false;

	raw_x /= 10;
	raw_y /= 10;
	const float gamepad_x = std::clamp(-23.1097f + raw_x * 0.2210755f, 0.0f, 854.0f);
	const float gamepad_y = std::clamp(507.639f - raw_y * 0.12772f, 0.0f, 480.0f);
	x = gamepad_x / 854.0f;
	y = gamepad_y / 480.0f;
	return true;
}

}

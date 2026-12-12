#pragma once
#include <array>
#include <chrono>
#include <span>
#include <stop_token>
#include <string>
#include <vector>
#include <utility>

class MotionSample;

namespace BaristaAppHook
{
struct Status
{
	bool enabled = false;
	bool connected = false;
	bool socketFileExists = false;
	bool gameActive = false;
	bool inputAvailable = false;
	std::string effectiveSocketPath;
	std::string configuredSocketPath;
	uint64 framesSent = 0;
	uint64 audioChunksSent = 0;
	uint64 inputReportsReceived = 0;
	sint64 lastInputMsAgo = -1;
	std::string rejectionReason;
	std::string lockHolder;
};

void Initialize(std::vector<uint8> idleRgb, unsigned width, unsigned height, const std::string& customSocketPath = "", bool enabled = true);
void Shutdown();
void SetGameActive(bool active);
bool WantsFrame(const char* source);
std::pair<uint64, uint64> CaptureSession();
void SubmitFrame(std::vector<uint8> rgb, unsigned width, unsigned height);
void SubmitAudio(std::span<const sint16> samples, unsigned channels);
bool ReadInput(std::array<uint8, 128>& report);
MotionSample ReadMotion();
// Reads one GamePad touchscreen contact in normalized screen coordinates.
bool ReadTouch(float& x, float& y);

// Prompts use nonzero IDs unique to the connection. Poll replies on the emulation thread.
enum class KeyboardOutcome { Submitted, Cancelled, Busy };
struct KeyboardResult
{
	uint32 id{};
	KeyboardOutcome outcome = KeyboardOutcome::Cancelled;
	std::string text;
};
bool RequestKeyboard(uint32 id, const std::string& title, const std::string& initialText, uint32 maxCharacters, bool password);
void CancelKeyboard(uint32 id);
bool ReadKeyboardResult(KeyboardResult& result);

#if BOOST_OS_LINUX || BOOST_OS_WINDOWS
struct AmiiboScanResult
{
	std::vector<uint8> pages;
	uint32 generation{};
	std::string serviceSession;
	std::string error;
	std::chrono::milliseconds retryAfter{};
	bool canWrite = false;
	bool noTag = false;
};
AmiiboScanResult ScanAmiibo(std::stop_token stop, std::pair<uint64, uint64> session);
AmiiboScanResult CheckAmiiboPresence(std::stop_token stop, std::pair<uint64, uint64> session, const std::string& serviceSession);
struct AmiiboWriteResult
{
	std::string error;
	uint32 generation{};
};
AmiiboWriteResult WriteAmiibo(std::stop_token stop, std::pair<uint64, uint64> session,
	const std::string& serviceSession, uint32 generation, std::span<const uint8> expected,
	std::span<const uint8> replacement);
#endif
#if BOOST_OS_LINUX
std::string StartLinuxSession(const std::string& interfaceName, std::stop_token stop);
bool HasLinuxSession();
bool CanScanLinuxAmiibo();
void ReleaseLinuxSession();
#endif

std::string GetDefaultSocketPath();
std::string GetEffectiveSocketPath();
bool IsConnected();
Status GetStatus();
void Reconfigure(const std::string& customSocketPath, bool enabled);
void Reconnect();
}

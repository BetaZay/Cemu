#include "BaristaAmiibo.h"

#if BOOST_OS_LINUX || BOOST_OS_WINDOWS
#include "Common/BaristaAppHook.h"
#include "nn_nfp.h"
#include <future>

namespace PhysicalAmiibo
{
	namespace
	{
		using Clock = std::chrono::steady_clock;
		using namespace std::chrono_literals;
		struct ScanRequest
		{
			uint64 detectionId{};
			std::pair<uint64, uint64> session{};
			bool operator==(const ScanRequest&) const = default;
		};

		// The scheduler owns this state. The menu can request a retry without starting a second reader.
		std::atomic<uint64> manualRequest{};
		ScanRequest lastAttempt;
		std::stop_source cancel;
		std::future<BaristaAppHook::AmiiboScanResult> pending;
		Clock::time_point nextCheck{};
	}

	void RequestScan(uint64 detectionId)
	{
		manualRequest.store(detectionId);
	}

	void Update(uint64 detectionId)
	{
		if (!detectionId && !pending.valid())
			return;
		if (pending.valid() && detectionId != lastAttempt.detectionId)
			cancel.request_stop();
		const auto now = Clock::now();
		if (now < nextCheck)
			return;
		nextCheck = now + 100ms;

		ScanRequest request{detectionId, BaristaAppHook::CaptureSession()};
#if BOOST_OS_LINUX
		if (!BaristaAppHook::CanScanLinuxAmiibo())
			request.session = {};
#endif
		const bool manual = manualRequest.exchange(0) == detectionId && detectionId != 0;
		if (pending.valid())
		{
			if (request != lastAttempt)
				cancel.request_stop();
			if (pending.wait_for(0s) != std::future_status::ready)
				return;
			auto result = pending.get();
			if (!cancel.stop_requested() && request == lastAttempt)
			{
				if (result.retryAfter.count() > 0)
				{
					lastAttempt = {};
					nextCheck = now + result.retryAfter;
					return;
				}
				if (!result.error.empty())
					cemuLog_log(LogType::Force, "Barista amiibo scan: {}", result.error);
				else if (nnNfp_touchAmiibo(result.pages, detectionId, request.session, result.serviceSession,
				                           result.generation, result.canWrite))
				{
					cemuLog_log(LogType::Force, "Barista amiibo scan: delivered a physical tag to the game.");
					return;
				}
				else
					cemuLog_log(LogType::Force, "Barista amiibo scan: Cemu could not load the tag.");
			}
			else
				lastAttempt = {};
		}
		if (!request.detectionId || !request.session.first || (request == lastAttempt && !manual))
			return;
		lastAttempt = request;
		cancel = std::stop_source{};
		try
		{
			pending = std::async(std::launch::async, BaristaAppHook::ScanAmiibo, cancel.get_token(), request.session);
		}
		catch (const std::system_error& error)
		{
			cemuLog_log(LogType::Force, "Could not start Barista amiibo scan: {}", error.what());
		}
	}

	void Reset()
	{
		cancel.request_stop();
		pending = {};
		manualRequest.store(0);
		lastAttempt = {};
		nextCheck = {};
	}
}
#endif

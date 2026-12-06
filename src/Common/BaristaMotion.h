#pragma once

#include "api/gamepad_motion.h"
#include "input/motion/MotionHandler.h"
#include <chrono>
#include <mutex>
#include <numbers>

namespace BaristaAppHook
{
class MotionTracker
{
	using Clock = std::chrono::steady_clock;
	static constexpr auto expiry = std::chrono::milliseconds(500);

public:
	void Update(const barista::GamePadMotion& sample, Clock::time_point now, uint64_t session)
	{
		std::lock_guard lock(m_mutex);
		if (m_received != Clock::time_point{} && m_session == session && m_sequence == sample.sequence)
			return;
		float seconds = 0.0f;
		if (m_received == Clock::time_point{} || m_session != session || now - m_received >= expiry)
			m_handler = {};
		else
		{
			if (!barista::IsNewerMotionSequence(sample.sequence, m_sequence)) return;
			seconds = std::chrono::duration<float>(now - m_received).count();
		}

		// Match SDLControllerProvider's axes at the WiiUMotionHandler boundary.
		const auto& g = sample.angularVelocityDegreesPerSecond;
		const auto& a = sample.accelerationG;
		constexpr float radians = std::numbers::pi_v<float> / 180.0f;
		m_handler.processMotionSample(seconds, g[0] * radians, -g[1] * radians, -g[2] * radians,
			-a[0], a[1], a[2]);
		m_latest = m_handler.getMotionSample();
		m_sequence = sample.sequence;
		m_session = session;
		m_received = now;
	}

	MotionSample Read(uint64_t session) const
	{
		std::lock_guard lock(m_mutex);
		if (m_session != session || Clock::now() - m_received >= expiry) return {};
		return m_latest;
	}

private:
	mutable std::mutex m_mutex;
	WiiUMotionHandler m_handler;
	MotionSample m_latest;
	Clock::time_point m_received{};
	uint64_t m_session = 0;
	uint16_t m_sequence = 0;
};
}

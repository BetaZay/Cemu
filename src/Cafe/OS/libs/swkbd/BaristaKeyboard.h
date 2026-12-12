#pragma once

#include "Common/BaristaAppHook.h"
#include <boost/nowide/utf/convert.hpp>
#include <algorithm>
#include <optional>

namespace swkbd
{
	// The receiver capacity includes the trailing UTF-16 zero. A positive
	// fixed limit can restrict it further, independently of the AppHook cap.
	constexpr sint32 ReceiverLimit(sint32 capacity, sint32 fixedLimit, sint32 storage)
	{
		if (capacity <= 1 || storage <= 1)
			return 0;
		const auto available = std::min(capacity, storage) - 1;
		return fixedLimit > 0 ? std::min(available, fixedLimit) : available;
	}

	// Only the emulation thread applies replies. Keep connection state outside
	// guest memory and never reuse a prompt ID when a game replaces its form.
	class BaristaKeyboard
	{
	public:
		bool Pending() const { return m_id != 0; }

		void Cancel()
		{
			if (Pending() && BaristaAppHook::CaptureSession() == m_session)
				BaristaAppHook::CancelKeyboard(m_id);
			m_id = 0;
		}

		void Open(const std::u16string& initial, uint32 limit)
		{
			Cancel();
			m_session = BaristaAppHook::CaptureSession();
			if (!m_session.first || !limit || initial.size() > limit)
				return;

			// Discard replies from forms closed by the title or local input.
			BaristaAppHook::KeyboardResult stale;
			while (BaristaAppHook::ReadKeyboardResult(stale)) {}

			using boost::nowide::utf::convert_string;
			const auto text = convert_string<char>(initial);
			if (convert_string<char16_t>(text) != initial)
				return; // An unpaired surrogate cannot round-trip through UTF-8.
			if (++m_nextId == 0)
				++m_nextId;
			m_limit = limit;
			if (!BaristaAppHook::RequestKeyboard(m_nextId, "Cemu", text, std::min(limit, 1024u), false))
				return;
			if (BaristaAppHook::CaptureSession() != m_session)
			{
				BaristaAppHook::CancelKeyboard(m_nextId);
				return;
			}
			m_id = m_nextId;
		}

		std::optional<std::u16string> Poll()
		{
			if (!Pending())
				return {};
			if (BaristaAppHook::CaptureSession() != m_session)
			{
				m_id = 0;
				return {};
			}
			BaristaAppHook::KeyboardResult result;
			while (BaristaAppHook::ReadKeyboardResult(result))
			{
				if (result.id != m_id)
					continue;
				m_id = 0;
				if (result.outcome != BaristaAppHook::KeyboardOutcome::Submitted ||
					BaristaAppHook::CaptureSession() != m_session)
					return {};
				// Barista counts Unicode scalars. The game's buffer counts UTF-16
				// code units. Never truncate a submitted string or split a pair.
				auto value = boost::nowide::utf::convert_string<char16_t>(result.text);
				if (value.size() > m_limit)
					return {};
				return value;
			}
			return {};
		}

	private:
		std::pair<uint64, uint64> m_session{};
		uint32 m_id{}, m_nextId{}, m_limit{};
	};
}

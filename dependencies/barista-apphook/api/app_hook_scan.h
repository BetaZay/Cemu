#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace barista::api
{
enum class ScanRetry
{
    None,
    NoTag,         // The reader completed the requested scan without finding a tag.
    WaitForReader  // The GamePad is disconnected or the reader is still scanning.
};

inline bool IsKnownScanState(std::string_view state)
{
    return state == "idle" || state == "scanning" || state == "found" ||
           state == "not-found" || state == "failed" || state == "cancelled" ||
           state == "writing" || state == "written";
}

inline std::string EncodeTagPages(std::span<const uint8_t> pages)
{
    constexpr char digits[] = "0123456789abcdef";
    std::string hex;
    hex.reserve(pages.size() * 2);
    for (uint8_t byte : pages)
    {
        hex.push_back(digits[byte >> 4]);
        hex.push_back(digits[byte & 15]);
    }
    return hex;
}

enum class WriteProgress { Waiting, Verified, Failed };

// Acknowledging the command only queues it. Only read-back of this operation
// and these exact pages is sufficient for reporting a successful guest save.
inline WriteProgress CheckWrite(uint32_t previous, uint32_t observed, std::string_view state,
                                std::string_view pages, std::string_view desired,
                                std::string_view message, std::string& error)
{
    if (observed == previous) return WriteProgress::Waiting;
    if (observed != previous + uint32_t{1})
        error = "Another NFC operation replaced the amiibo save.";
    else if (state == "writing")
        return WriteProgress::Waiting;
    else if (state == "written" && pages == desired)
        return WriteProgress::Verified;
    else if ((state == "failed" || state == "not-found" || state == "cancelled") && !message.empty())
        error = message;
    else
        error = "Barista could not verify the saved figure. Scan it again before retrying.";
    return WriteProgress::Failed;
}
}

#pragma once
#include "api/app_hook_scan.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <stop_token>
#include <string>
#include <vector>

namespace barista::api::windows
{
struct Endpoint
{
    uint16_t port;
    std::array<uint8_t, 32> key;
};
bool DiscoverEndpoint(Endpoint& endpoint, const std::atomic_bool& stopping);
bool ScanAmiibo(std::stop_token stop, std::vector<uint8_t>& pages, std::string& error, ScanRetry* retry = nullptr,
                uint32_t* generation = nullptr, std::string* serviceSession = nullptr,
                bool* canWrite = nullptr, uint32_t discoveryMs = 15000);
bool WriteAmiibo(std::stop_token stop, const std::string& serviceSession, uint32_t generation,
                 std::span<const uint8_t> expected, std::span<const uint8_t> replacement, std::string& error);
}

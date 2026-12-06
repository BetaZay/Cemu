#pragma once
#include "api/app_hook_scan.h"

#include <cstdint>
#include <stop_token>
#include <string>
#include <vector>

namespace barista::api::linux_nfc
{
// The Linux service binds ownership to the D-Bus connection that starts the session.
// StartSession and ScanAmiibo perform I/O and should be called on a worker thread.
std::string StartSession(const std::string& interfaceName, std::stop_token stop);
bool HasSession();
bool ScanAmiibo(std::stop_token stop, std::vector<uint8_t>& pages, std::string& error, ScanRetry* retry = nullptr,
                uint32_t* generation = nullptr, std::string* serviceSession = nullptr,
                bool* canWrite = nullptr, uint32_t discoveryMs = 15000);
bool WriteAmiibo(std::stop_token stop, const std::string& serviceSession, uint32_t generation,
                 std::span<const uint8_t> expected, std::span<const uint8_t> replacement, std::string& error);
void ReleaseSession();
}

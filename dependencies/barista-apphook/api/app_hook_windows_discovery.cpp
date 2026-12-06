#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#define NOMINMAX
#include <windows.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Data.Json.h>
#include "api/app_hook_windows_discovery.h"
#include <algorithm>
#include <chrono>
#include <thread>

namespace barista::api::windows
{
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
using winrt::Windows::Data::Json::JsonObject;
using winrt::Windows::Data::Json::JsonArray;
using winrt::Windows::Data::Json::JsonValue;
using winrt::Windows::Data::Json::IJsonObjectStatics;

namespace
{
constexpr auto getStatus = "{\"method\":\"GetStatus\",\"args\":[]}\n";
struct Apartment
{
    Apartment() { winrt::init_apartment(); }
    ~Apartment() { winrt::uninit_apartment(); }
};
JsonObject ParseServiceResponse(std::string_view reply)
{
    // Discovery and NFC run on workers with independent COM apartment lifetimes.
    const auto factory = winrt::get_activation_factory<IJsonObjectStatics>(winrt::hstring{winrt::name_of<JsonObject>()});
    return factory.Parse(winrt::to_hstring(reply));
}

template<class ShouldStop>
JsonObject CallService(std::string_view query, Clock::duration timeout, ShouldStop stopping)
{
    SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!manager)
        return nullptr;
    SC_HANDLE service = OpenServiceW(manager, L"Barista", SERVICE_QUERY_STATUS);
    CloseServiceHandle(manager);
    if (!service)
        return nullptr;
    SERVICE_STATUS_PROCESS status{};
    DWORD n = 0;
    const BOOL queried = QueryServiceStatusEx(service, SC_STATUS_PROCESS_INFO, reinterpret_cast<BYTE *>(&status),
                                              sizeof(status), &n);
    CloseServiceHandle(service);
    if (!queried || status.dwCurrentState != SERVICE_RUNNING)
        return nullptr;
    const auto deadline = Clock::now() + timeout;
    winrt::file_handle pipe;
    while (!stopping() && Clock::now() < deadline)
    {
        pipe.attach(CreateFileW(LR"(\\.\pipe\Barista.Status.v1)", FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE,
                                0, nullptr, OPEN_EXISTING, SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION,
                                nullptr));
        if (pipe || GetLastError() != ERROR_PIPE_BUSY)
            break;
        std::this_thread::sleep_for(10ms);
    }
    if (!pipe)
        return nullptr;
    ULONG pid = 0;
    if (!GetNamedPipeServerProcessId(pipe.get(), &pid) || pid != status.dwProcessId)
        return nullptr;
    if (stopping() || !WriteFile(pipe.get(), query.data(), static_cast<DWORD>(query.size()), &n, nullptr) || n != query.size())
        return nullptr;
    std::string reply;
    constexpr size_t replyLimit = 65536;
    while (!stopping() && Clock::now() < deadline && reply.size() < replyLimit)
    {
        DWORD available = 0;
        if (!PeekNamedPipe(pipe.get(), nullptr, 0, nullptr, &available, nullptr))
            return nullptr;
        if (!available)
        {
            std::this_thread::sleep_for(10ms);
            continue;
        }
        char buf[512];
        const DWORD size = std::min({available, static_cast<DWORD>(sizeof(buf)), static_cast<DWORD>(replyLimit - reply.size())});
        if (!ReadFile(pipe.get(), buf, size, &n, nullptr) || !n)
            return nullptr;
        reply.append(buf, n);
        if (reply.back() == '\n')
            break;
    }
    if (reply.empty() || reply.back() != '\n')
        return nullptr;
    return ParseServiceResponse(reply);
}

int HexDigit(wchar_t c)
{
    return c >= L'0' && c <= L'9' ? c - L'0' : c >= L'a' && c <= L'f' ? c - L'a' + 10 : -1;
}
}

bool DiscoverEndpoint(Endpoint &endpoint, const std::atomic_bool &stopping)
{
    const auto response = CallService("{\"method\":\"GetAppHook\",\"args\":[]}\n", 2s, [&] { return stopping.load(); });
    if (!response || !response.GetNamedBoolean(L"ok", false))
        return false;
    const auto result = response.GetNamedObject(L"result");
    const double port = result.GetNamedNumber(L"port");
    if (!(port >= 1 && port <= 65535) || port != static_cast<int>(port))
        return false;
    const auto token = result.GetNamedString(L"token");
    if (token.size() != 64)
        return false;
    for (size_t i = 0; i < token.size(); ++i)
    {
        const int digit = HexDigit(token[i]);
        if (digit < 0)
            return false;
        if (i % 2 == 0)
            endpoint.key[i / 2] = static_cast<uint8_t>(digit << 4);
        else
            endpoint.key[i / 2] |= static_cast<uint8_t>(digit);
    }
    endpoint.port = static_cast<uint16_t>(port);
    return true;
}

bool ScanAmiibo(std::stop_token stop, std::vector<uint8_t>& pages, std::string& error, ScanRetry* retry,
                uint32_t* readGeneration, std::string* serviceSession, bool* canWrite, uint32_t discoveryMs)
{
    if (retry) *retry = ScanRetry::None;
    error.clear();
    pages.clear();
    const auto stopping = [&] { return stop.stop_requested(); };
    try
    {
        Apartment apartment;
        const auto initial = CallService(getStatus, 4s, stopping);
        if (!initial || !initial.GetNamedBoolean(L"ok", false))
        {
            error = "Could not read the Barista session status.";
            return false;
        }
        const auto status = initial.GetNamedObject(L"result");
        const auto session = status.GetNamedString(L"windowsSessionId", L"");
        if (session.empty() || !status.GetNamedBoolean(L"running", false))
        {
            error = "Start a GamePad session in Barista before scanning.";
            return false;
        }
        auto readerReady = [&](const JsonObject& snapshot, double generation, bool beforeScan) {
            if (!snapshot.GetNamedBoolean(L"nfcSupported", false))
                error = "The running Barista backend does not support NFC scanning.";
            else
            {
                const auto state = winrt::to_string(snapshot.GetNamedString(L"nfcState"));
                const bool connected = snapshot.GetNamedBoolean(L"connected");
                if (!(generation >= 0 && generation <= UINT32_MAX) || generation != static_cast<uint32_t>(generation) || !IsKnownScanState(state))
                    error = "Barista returned an invalid NFC reader status.";
                else if (!connected || (beforeScan && (state == "scanning" || state == "writing")))
                {
                    error = connected ? "Barista is already scanning for an NFC tag." : "Connect the GamePad in Barista before scanning.";
                    if (retry && !stopping()) *retry = ScanRetry::WaitForReader;
                }
            }
            return error.empty();
        };
        const double generation = status.GetNamedNumber(L"nfcGeneration", -1);
        if (!readerReady(status, generation, true)) return false;
        const uint32_t expectedGeneration = static_cast<uint32_t>(generation) + 1;
        const auto scan = CallService("{\"method\":\"ScanNfc\",\"args\":[" + std::to_string(discoveryMs) + "]}\n", 5s, stopping);
        if (!scan || !scan.GetNamedBoolean(L"ok", false))
        {
            error = scan ? winrt::to_string(scan.GetNamedString(L"error", L"Barista refused the NFC scan."))
                         : "Barista did not answer the NFC scan request.";
            return false;
        }

        const auto deadline = Clock::now() + std::chrono::milliseconds(discoveryMs) + 8s;
        while (!stopping() && Clock::now() < deadline)
        {
            std::this_thread::sleep_for(250ms);
            const auto response = CallService(getStatus, 2s, stopping);
            if (!response || !response.GetNamedBoolean(L"ok", false))
            {
                error = stopping() ? "Barista scan cancelled." : "Could not read the Barista session status.";
                return false;
            }
            const auto current = response.GetNamedObject(L"result");
            if (current.GetNamedString(L"windowsSessionId", L"") != session || !current.GetNamedBoolean(L"running", false))
            {
                error = "The Barista GamePad session ended during the scan.";
                return false;
            }
            const double currentGeneration = current.GetNamedNumber(L"nfcGeneration", -1);
            if (currentGeneration >= 0 && currentGeneration != generation && currentGeneration != expectedGeneration)
            {
                error = "Another NFC scan replaced the Cemu scan in Barista.";
                return false;
            }
            if (!readerReady(current, currentGeneration, false)) return false;
            if (currentGeneration == generation)
                continue;
            const auto state = current.GetNamedString(L"nfcState");
            if (state == L"scanning" || state == L"idle")
                continue;
            if (stopping())
                break;
            if (state != L"found")
            {
                error = winrt::to_string(current.GetNamedString(L"nfcMessage", L"No amiibo was read."));
                if (error.empty()) error = "No amiibo was read.";
                if (retry && state == L"not-found") *retry = ScanRetry::NoTag;
                return false;
            }

            constexpr size_t tagBytes = 540;
            const auto hex = current.GetNamedString(L"nfcPages", L"");
            if (hex.size() == 2 * tagBytes)
            {
                std::vector<uint8_t> decoded;
                decoded.reserve(tagBytes);
                for (size_t i = 0; i < hex.size(); i += 2)
                {
                    const int high = HexDigit(hex[i]), low = HexDigit(hex[i + 1]);
                    if (high < 0 || low < 0) break;
                    decoded.push_back(static_cast<uint8_t>(high << 4 | low));
                }
                if (decoded.size() == tagBytes)
                {
                    pages = std::move(decoded);
                    if (readGeneration) *readGeneration = expectedGeneration;
                    if (serviceSession) *serviceSession = winrt::to_string(session);
                    if (canWrite) *canWrite = current.GetNamedBoolean(L"nfcWriteSupported", false);
                    return true;
                }
            }
            error = "Barista returned incomplete NTAG215 data.";
            return false;
        }
        error = stopping() ? "Barista scan cancelled." : "The Barista NFC scan timed out.";
    }
    catch (const winrt::hresult_error&)
    {
        error = "Could not read the NFC response from Barista.";
    }
    return false;
}

bool WriteAmiibo(std::stop_token stop, const std::string& serviceSession, uint32_t generation,
                 std::span<const uint8_t> expected, std::span<const uint8_t> replacement, std::string& error)
{
    error.clear();
    if (serviceSession.empty() || expected.size() != 540 || replacement.size() != 540)
    {
        error = "Missing the original physical amiibo scan.";
        return false;
    }
    const auto stopping = [&] { return stop.stop_requested(); };
    try
    {
        Apartment apartment;
        const auto session = winrt::to_hstring(serviceSession);
        const auto oldPages = EncodeTagPages(expected);
        const auto newPages = EncodeTagPages(replacement);
        auto status = [&]() -> JsonObject {
            const auto response = CallService(getStatus, 3s, stopping);
            if (response && response.GetNamedBoolean(L"ok", false))
            {
                const auto result = response.GetNamedObject(L"result");
                if (result.GetNamedString(L"windowsSessionId", L"") == session &&
                    result.GetNamedBoolean(L"running", false) && result.GetNamedBoolean(L"connected", false))
                    return result;
            }
            error = "Lost the GamePad session during the amiibo save.";
            return nullptr;
        };
        const auto initial = status();
        if (!initial) return false;
        if (!initial.GetNamedBoolean(L"nfcWriteSupported", false))
        {
            error = "The running Barista backend does not support physical amiibo saves.";
            return false;
        }
        if (initial.GetNamedNumber(L"nfcGeneration", -1) != generation ||
            winrt::to_string(initial.GetNamedString(L"nfcPages", L"")) != oldPages)
        {
            error = "The amiibo has changed since the scan. Scan it again.";
            return false;
        }
        JsonArray args;
        args.Append(JsonValue::CreateStringValue(session));
        args.Append(JsonValue::CreateNumberValue(generation));
        args.Append(JsonValue::CreateStringValue(winrt::to_hstring(oldPages)));
        args.Append(JsonValue::CreateStringValue(winrt::to_hstring(newPages)));
        JsonObject request;
        request.SetNamedValue(L"method", JsonValue::CreateStringValue(L"WriteNfc"));
        request.SetNamedValue(L"args", args);
        const auto accepted = CallService(winrt::to_string(request.Stringify()) + "\n", 5s, stopping);
        if (!accepted || !accepted.GetNamedBoolean(L"ok", false))
        {
            error = accepted ? winrt::to_string(accepted.GetNamedString(L"error", L"Barista refused the amiibo save."))
                             : "Barista did not acknowledge the amiibo save.";
            return false;
        }
        const auto deadline = Clock::now() + 60s;
        while (!stopping() && Clock::now() < deadline)
        {
            std::this_thread::sleep_for(150ms);
            const auto current = status();
            if (!current) return false;
            const double number = current.GetNamedNumber(L"nfcGeneration", -1);
            if (!(number >= 0 && number <= UINT32_MAX) || number != static_cast<uint32_t>(number))
            {
                error = "Barista returned an invalid NFC generation.";
                return false;
            }
            const auto progress = CheckWrite(generation, static_cast<uint32_t>(number),
                winrt::to_string(current.GetNamedString(L"nfcState")), winrt::to_string(current.GetNamedString(L"nfcPages", L"")),
                newPages, winrt::to_string(current.GetNamedString(L"nfcMessage", L"")), error);
            if (progress != WriteProgress::Waiting) return progress == WriteProgress::Verified;
        }
        error = "The amiibo save ended without a verified read-back.";
    }
    catch (const winrt::hresult_error&)
    {
        error = "Could not read the Barista amiibo save response.";
    }
    return false;
}
}

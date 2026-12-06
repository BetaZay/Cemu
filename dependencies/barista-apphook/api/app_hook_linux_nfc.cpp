#include "api/app_hook_linux_nfc.h"

#include <dbus/dbus.h>
#include <chrono>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <thread>
#include <utility>

namespace barista::api::linux_nfc
{
namespace
{
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
constexpr char Service[] = "org.barista.Service1";
constexpr char Path[] = "/org/barista/Service1";
constexpr char OwnerHelp[] = "Start the GamePad session in Cemu's Barista settings to scan here. "
    "For a session started in Barista, use GamePads > Scan amiibo > Save dump, then scan the file in Cemu.";

struct Session
{
    DBusConnection* bus = nullptr;
    std::string serviceOwner;
    std::stop_source released;
    std::mutex scanMutex;
    bool ready = false; // Protected by sessionMutex.

    ~Session()
    {
        if (bus)
        {
            // Barista watches its session owner's unique bus name and stops its own worker on disconnect.
            dbus_connection_close(bus);
            dbus_connection_unref(bus);
        }
    }
};

std::mutex sessionMutex;
std::shared_ptr<Session> current;

struct MessageDeleter { void operator()(DBusMessage* m) const { dbus_message_unref(m); } };
using Message = std::unique_ptr<DBusMessage, MessageDeleter>;
struct PendingDeleter { void operator()(DBusPendingCall* p) const { dbus_pending_call_unref(p); } };

struct WriteArgs
{
    dbus_uint32_t generation;
    std::string original, desired;
};

struct Client
{
    Session& session;
    std::stop_token stop;
    std::string& error;
    bool sentWithoutReply = false;
    bool ownerGone = false;

    bool cancelled() const { return stop.stop_requested() || session.released.stop_requested(); }

    Message call(const char* method, std::chrono::milliseconds timeout, const char* adapter = nullptr,
                 const WriteArgs* write = nullptr, dbus_uint32_t discoveryMs = 15000)
    {
        sentWithoutReply = false;
        ownerGone = false;
        if (cancelled()) { error = "Barista request cancelled."; return {}; }
        const char* destination = session.serviceOwner.empty() ? Service : session.serviceOwner.c_str();
        Message request(dbus_message_new_method_call(destination, Path, Service, method));
        if (!request) { error = "Could not allocate a Barista request."; return {}; }
        dbus_bool_t appended = true;
        if (write)
        {
            const char* original = write->original.c_str();
            const char* desired = write->desired.c_str();
            appended = dbus_message_append_args(request.get(), DBUS_TYPE_UINT32, &write->generation,
                DBUS_TYPE_STRING, &original, DBUS_TYPE_STRING, &desired, DBUS_TYPE_INVALID);
        }
        else if (adapter)
        {
            const char* mode = "real";
            dbus_message_set_allow_interactive_authorization(request.get(), true);
            appended = dbus_message_append_args(request.get(), DBUS_TYPE_STRING, &adapter,
                                                DBUS_TYPE_STRING, &mode, DBUS_TYPE_INVALID);
        }
        else if (std::string_view(method) == "ScanNfc")
        {
            appended = dbus_message_append_args(request.get(), DBUS_TYPE_UINT32, &discoveryMs, DBUS_TYPE_INVALID);
        }
        DBusPendingCall* pending = nullptr;
        if (!appended || !dbus_connection_send_with_reply(session.bus, request.get(), &pending, timeout.count()) || !pending)
        {
            ownerGone = !dbus_connection_get_is_connected(session.bus);
            error = "Could not send the request to Barista.";
            return {};
        }
        sentWithoutReply = true;
        std::unique_ptr<DBusPendingCall, PendingDeleter> guard(pending);
        const auto deadline = Clock::now() + timeout;
        while (!dbus_pending_call_get_completed(pending))
        {
            if (cancelled() || Clock::now() >= deadline)
            {
                dbus_pending_call_cancel(pending);
                error = cancelled() ? "Barista request cancelled." : "The Barista service timed out.";
                return {};
            }
            if (!dbus_connection_read_write_dispatch(session.bus, 50))
            {
                ownerGone = true;
                error = "Disconnected from the system D-Bus.";
                return {};
            }
        }
        Message reply(dbus_pending_call_steal_reply(pending));
        if (!reply) { error = "Barista did not reply."; return {}; }
        if (dbus_message_get_type(reply.get()) == DBUS_MESSAGE_TYPE_ERROR)
        {
            const std::string_view name = dbus_message_get_error_name(reply.get());
            const char* sender = dbus_message_get_sender(reply.get());
            // libdbus or the bus daemon can synthesize NoReply after the service received our request.
            sentWithoutReply = name == DBUS_ERROR_NO_REPLY && (!sender || std::string_view(sender) == DBUS_SERVICE_DBUS);
            ownerGone = name == DBUS_ERROR_NAME_HAS_NO_OWNER || name == DBUS_ERROR_SERVICE_UNKNOWN ||
                        name == DBUS_ERROR_DISCONNECTED || !dbus_connection_get_is_connected(session.bus);
            const char* detail = nullptr;
            dbus_message_get_args(reply.get(), nullptr, DBUS_TYPE_STRING, &detail, DBUS_TYPE_INVALID);
            error = detail && *detail ? detail : dbus_message_get_error_name(reply.get());
            return {};
        }
        sentWithoutReply = false;
        return reply;
    }
};

struct Status
{
    bool running = false, owned = false, nfc = false, canWrite = false;
    std::optional<bool> connected;
    std::optional<uint32_t> generation;
    std::string state, message, pages;
};

std::optional<Status> ReadStatus(Client& client)
{
    const auto reply = client.call("GetStatus", 3s);
    if (!reply) return {};
    if (!dbus_message_has_signature(reply.get(), "a{sv}"))
    {
        client.error = "Barista returned an invalid session status.";
        return {};
    }
    // Pin subsequent commands to this service process, including across a daemon restart.
    const char* sender = dbus_message_get_sender(reply.get());
    if (!sender || *sender != ':' || (!client.session.serviceOwner.empty() && client.session.serviceOwner != sender))
    {
        client.error = "The Barista service changed during the request.";
        return {};
    }
    if (client.session.serviceOwner.empty()) client.session.serviceOwner = sender;

    Status status;
    DBusMessageIter root, entries;
    dbus_message_iter_init(reply.get(), &root);
    dbus_message_iter_recurse(&root, &entries);
    while (dbus_message_iter_get_arg_type(&entries) == DBUS_TYPE_DICT_ENTRY)
    {
        DBusMessageIter entry, value;
        dbus_message_iter_recurse(&entries, &entry);
        const char* name;
        dbus_message_iter_get_basic(&entry, &name);
        dbus_message_iter_next(&entry);
        dbus_message_iter_recurse(&entry, &value);
        const std::string_view key(name);
        switch (dbus_message_iter_get_arg_type(&value))
        {
        case DBUS_TYPE_BOOLEAN:
        {
            dbus_bool_t b;
            dbus_message_iter_get_basic(&value, &b);
            if (key == "running") status.running = b;
            else if (key == "ownedByCaller") status.owned = b;
            else if (key == "connected") status.connected = b;
            else if (key == "nfcSupported") status.nfc = b;
            else if (key == "nfcWriteSupported") status.canWrite = b;
            break;
        }
        case DBUS_TYPE_UINT32:
            if (key == "nfcGeneration")
            {
                dbus_uint32_t generation;
                dbus_message_iter_get_basic(&value, &generation);
                status.generation = generation;
            }
            break;
        case DBUS_TYPE_STRING:
        {
            const char* s;
            dbus_message_iter_get_basic(&value, &s);
            if (key == "nfcState") status.state = s;
            else if (key == "nfcMessage") status.message = s;
            else if (key == "nfcPages") status.pages = s;
            break;
        }
        }
        dbus_message_iter_next(&entries);
    }
    return status;
}

bool DecodePages(std::string_view hex, std::vector<uint8_t>& pages)
{
    constexpr size_t tagBytes = 540;
    if (hex.size() != 2 * tagBytes) return false;
    auto digit = [](char c) {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::vector<uint8_t> decoded(tagBytes);
    for (size_t i = 0; i < tagBytes; ++i)
    {
        const int hi = digit(hex[i * 2]), lo = digit(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        decoded[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    pages = std::move(decoded);
    return true;
}

void ForgetEndedSession(const std::shared_ptr<Session>& session)
{
    std::lock_guard lock(sessionMutex);
    if (current == session) current.reset();
}
}

std::string StartSession(const std::string& interfaceName, std::stop_token stop)
{
    if (interfaceName.empty() || interfaceName.find('\0') != std::string::npos || !dbus_validate_utf8(interfaceName.c_str(), nullptr))
        return "Enter the name of the wireless interface used by Barista.";
    if (stop.stop_requested()) return "Barista request cancelled.";
    static const bool threadsReady = dbus_threads_init_default();
    if (!threadsReady) return "Could not initialize D-Bus.";
    auto session = std::make_shared<Session>();
    {
        std::lock_guard lock(sessionMutex);
        if (current) return "Cemu already owns or is starting a Barista session.";
        current = session;
    }
    DBusError busError = DBUS_ERROR_INIT;
    session->bus = dbus_bus_get_private(DBUS_BUS_SYSTEM, &busError);
    std::string error;
    if (session->bus)
    {
        dbus_connection_set_exit_on_disconnect(session->bus, false);
        Client client{*session, stop, error};
        if (const auto status = ReadStatus(client))
        {
            if (status->running)
                error = "A GamePad session is already running. End it in the app that started it, then start the session here.";
            else client.call("StartSession", 150s, interfaceName.c_str());
        }
    }
    else error = busError.message ? busError.message : "Could not connect to the system D-Bus.";
    dbus_error_free(&busError);

    {
        std::lock_guard lock(sessionMutex);
        if (current != session || stop.stop_requested()) error = "Barista request cancelled.";
        if (error.empty()) session->ready = true;
        else if (current == session) current.reset();
    }
    return error;
}

bool HasSession()
{
    std::lock_guard lock(sessionMutex);
    return current && current->ready;
}

bool ScanAmiibo(std::stop_token stop, std::vector<uint8_t>& pages, std::string& error, ScanRetry* retry,
                uint32_t* readGeneration, std::string* serviceSession, bool* canWrite, uint32_t discoveryMs)
{
    if (retry) *retry = ScanRetry::None;
    error.clear();
    pages.clear();
    std::shared_ptr<Session> session;
    {
        std::lock_guard lock(sessionMutex);
        if (current && current->ready) session = current;
    }
    if (!session) { error = OwnerHelp; return false; }
    std::unique_lock scan(session->scanMutex, std::try_to_lock);
    if (!scan) { error = "Cemu is already scanning for an amiibo."; return false; }
    Client client{*session, stop, error};
    const auto initial = ReadStatus(client);
    if (!initial)
    {
        if (client.ownerGone) ForgetEndedSession(session);
        return false;
    }
    auto readerReady = [&](const Status& status, bool beforeScan) {
        if (!status.nfc) error = "The running Barista service does not support NFC.";
        else if (!status.generation || !status.connected.has_value() || !IsKnownScanState(status.state))
            error = "Barista returned an invalid NFC reader status.";
        else if (!*status.connected || (beforeScan && (status.state == "scanning" || status.state == "writing")))
        {
            error = *status.connected ? "Barista is already scanning for an NFC tag." : "Connect the GamePad before scanning.";
            if (retry && !client.cancelled()) *retry = ScanRetry::WaitForReader;
        }
        return error.empty();
    };
    if (!initial->owned || !initial->running)
    {
        ForgetEndedSession(session);
        error = OwnerHelp;
        return false;
    }
    if (!readerReady(*initial, true)) return false;
    auto cancelScan = [&] {
        // Only this connection can initiate scans for this session. Serialize cancellation with new scans.
        std::string ignored;
        Client cleanup{*session, {}, ignored};
        cleanup.call("CancelNfc", 1s);
        if (cleanup.ownerGone) ForgetEndedSession(session);
    };
    if (!client.call("ScanNfc", 5s, nullptr, nullptr, discoveryMs))
    {
        // The engine may have accepted the request before its D-Bus reply was cancelled.
        if (client.ownerGone) ForgetEndedSession(session);
        else if (client.sentWithoutReply) cancelScan();
        return false;
    }

    const uint32_t expected = *initial->generation + uint32_t{1};
    const auto deadline = Clock::now() + std::chrono::milliseconds(discoveryMs) + 8s;
    while (!client.cancelled() && Clock::now() < deadline)
    {
        std::this_thread::sleep_for(200ms);
        const auto status = ReadStatus(client);
        if (!status)
        {
            if (client.ownerGone)
            {
                ForgetEndedSession(session);
                return false;
            }
            if (!client.cancelled() && !client.sentWithoutReply) return false;
            break;
        }
        if (!status->owned || !status->running)
        {
            ForgetEndedSession(session);
            error = "The Barista GamePad session ended during the scan.";
            return false;
        }
        if (status->generation && status->generation != initial->generation && status->generation != expected)
        {
            error = "Another NFC scan replaced this scan.";
            return false;
        }
        if (!readerReady(*status, false)) return false;
        if (status->generation == initial->generation) continue;
        if (status->state == "scanning" || status->state == "idle") continue;
        if (client.cancelled()) break;
        if (status->state != "found")
        {
            error = status->message.empty() ? "No amiibo was read." : status->message;
            if (retry && status->state == "not-found") *retry = ScanRetry::NoTag;
            return false;
        }
        if (DecodePages(status->pages, pages))
        {
            if (readGeneration) *readGeneration = expected;
            if (serviceSession) *serviceSession = dbus_bus_get_unique_name(session->bus);
            if (canWrite) *canWrite = status->canWrite;
            return true;
        }
        error = "Barista returned incomplete NTAG215 data.";
        return false;
    }
    if (client.cancelled()) error = "Barista scan cancelled.";
    else if (error.empty()) error = "The Barista NFC scan timed out.";
    cancelScan();
    return false;
}

bool WriteAmiibo(std::stop_token stop, const std::string& serviceSession, uint32_t generation,
                 std::span<const uint8_t> expected, std::span<const uint8_t> replacement, std::string& error)
{
    error.clear();
    std::shared_ptr<Session> session;
    {
        std::lock_guard lock(sessionMutex);
        if (current && current->ready) session = current;
    }
    if (!session || serviceSession != dbus_bus_get_unique_name(session->bus))
    {
        error = "The GamePad session changed. Scan the figure again.";
        return false;
    }
    if (expected.size() != 540 || replacement.size() != 540)
    {
        error = "Missing the original physical amiibo scan.";
        return false;
    }
    std::unique_lock operation(session->scanMutex, std::try_to_lock);
    if (!operation) { error = "Another amiibo operation is in progress."; return false; }
    Client client{*session, stop, error};
    auto getStatus = [&]() -> std::optional<Status> {
        auto status = ReadStatus(client);
        if (!status)
        {
            if (client.ownerGone) ForgetEndedSession(session);
            return {};
        }
        if (!status->owned || !status->running || !status->connected.value_or(false))
        {
            if (!status->owned || !status->running) ForgetEndedSession(session);
            error = "Lost the GamePad session during the amiibo save.";
            return {};
        }
        return status;
    };
    const auto initial = getStatus();
    if (!initial) return false;
    if (!initial->canWrite)
    {
        error = "The running Barista backend does not support physical amiibo saves.";
        return false;
    }
    const WriteArgs args{generation, EncodeTagPages(expected), EncodeTagPages(replacement)};
    if (initial->generation != generation || initial->pages != args.original)
    {
        error = "The amiibo has changed since the scan. Scan it again.";
        return false;
    }
    if (!client.call("WriteNfc", 5s, nullptr, &args)) return false;
    const auto deadline = Clock::now() + 60s;
    while (!client.cancelled() && Clock::now() < deadline)
    {
        std::this_thread::sleep_for(150ms);
        const auto status = getStatus();
        if (!status) return false;
        if (!status->generation)
        {
            error = "Barista returned an invalid NFC generation.";
            return false;
        }
        const auto progress = CheckWrite(generation, *status->generation, status->state, status->pages,
                                         args.desired, status->message, error);
        if (progress != WriteProgress::Waiting) return progress == WriteProgress::Verified;
    }
    error = "The amiibo save ended without a verified read-back.";
    return false;
}

void ReleaseSession()
{
    std::shared_ptr<Session> session;
    {
        std::lock_guard lock(sessionMutex);
        session = std::exchange(current, {});
    }
    if (session) session->released.request_stop();
}
}

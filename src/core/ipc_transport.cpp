#include "velocitycopy/ipc_transport.hpp"
#include "velocitycopy/elevation.hpp"

#include "velocitycopy/ipc_protocol.hpp"

#include <windows.h>
#include <sddl.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <limits>
#include <new>
#include <thread>
#include <atomic>
#include <utility>
#include <vector>

namespace velocitycopy {
namespace {

constexpr wchar_t kMutexName[] = L"Local\\VelocityCopy.Instance.v1";

class LocalSecurityDescriptor final {
public:
    LocalSecurityDescriptor() noexcept {
        HANDLE token = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
            return;
        }

        DWORD bytes = 0;
        (void)GetTokenInformation(token, TokenUser, nullptr, 0, &bytes);
        if (bytes == 0) {
            CloseHandle(token);
            return;
        }

        try {
            token_user_.resize(bytes);
        } catch (...) {
            CloseHandle(token);
            return;
        }

        if (!GetTokenInformation(
                token,
                TokenUser,
                token_user_.data(),
                bytes,
                &bytes)) {
            CloseHandle(token);
            token_user_.clear();
            return;
        }
        CloseHandle(token);

        const auto* user = reinterpret_cast<const TOKEN_USER*>(token_user_.data());
        LPWSTR sid_text = nullptr;
        if (!ConvertSidToStringSidW(user->User.Sid, &sid_text) || sid_text == nullptr) {
            return;
        }

        try {
            // An elevated instance only takes requests from elevated callers:
            // the user's medium-integrity processes share its SID, so without a
            // High no-write-up label any of them could make it copy into
            // protected folders without a UAC prompt.
            const std::wstring sddl =
                L"D:P(A;;GA;;;SY)(A;;GA;;;" + std::wstring(sid_text) + L")" +
                (process_is_elevated() ? L"S:(ML;;NW;;;HI)" : L"");
            LocalFree(sid_text);
            sid_text = nullptr;

            if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
                    sddl.c_str(),
                    SDDL_REVISION_1,
                    &descriptor_,
                    nullptr)) {
                descriptor_ = nullptr;
                return;
            }

            attributes_.nLength = sizeof(attributes_);
            attributes_.lpSecurityDescriptor = descriptor_;
            attributes_.bInheritHandle = FALSE;
        } catch (...) {
            if (sid_text != nullptr) {
                LocalFree(sid_text);
            }
            if (descriptor_ != nullptr) {
                LocalFree(descriptor_);
                descriptor_ = nullptr;
            }
        }
    }

    ~LocalSecurityDescriptor() {
        if (descriptor_ != nullptr) {
            LocalFree(descriptor_);
        }
    }

    LocalSecurityDescriptor(const LocalSecurityDescriptor&) = delete;
    LocalSecurityDescriptor& operator=(const LocalSecurityDescriptor&) = delete;

    [[nodiscard]] SECURITY_ATTRIBUTES* attributes() noexcept {
        return descriptor_ != nullptr ? &attributes_ : nullptr;
    }

private:
    std::vector<std::uint8_t> token_user_;
    PSECURITY_DESCRIPTOR descriptor_{};
    SECURITY_ATTRIBUTES attributes_{};
};

class UniqueHandle final {
public:
    explicit UniqueHandle(HANDLE handle = nullptr) noexcept : handle_(handle) {}
    ~UniqueHandle() { reset(); }

    UniqueHandle(const UniqueHandle&) = delete;
    UniqueHandle& operator=(const UniqueHandle&) = delete;

    UniqueHandle(UniqueHandle&& other) noexcept : handle_(std::exchange(other.handle_, nullptr)) {}
    UniqueHandle& operator=(UniqueHandle&& other) noexcept {
        if (this != &other) {
            reset();
            handle_ = std::exchange(other.handle_, nullptr);
        }
        return *this;
    }

    [[nodiscard]] HANDLE get() const noexcept { return handle_; }
    [[nodiscard]] bool valid() const noexcept {
        return handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE;
    }

    void reset(HANDLE replacement = nullptr) noexcept {
        if (valid()) CloseHandle(handle_);
        handle_ = replacement;
    }

private:
    HANDLE handle_{};
};

using SteadyClock = std::chrono::steady_clock;
constexpr DWORD kPipeBufferBytes = 64u * 1024u;
constexpr auto kFrameTimeout = std::chrono::seconds(5);

DWORD remaining_timeout_ms(const SteadyClock::time_point deadline) noexcept {
    const auto now = SteadyClock::now();
    if (now >= deadline) return 0;
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
    const auto count = remaining.count();
    if (count <= 0) return 1;
    return static_cast<DWORD>((std::min<std::int64_t>)(
        count, static_cast<std::int64_t>(std::numeric_limits<DWORD>::max())));
}

// Never release an OVERLAPPED, event or data buffer until the kernel has
// completed the exact operation, including the cancellation path.
bool finish_io(
    HANDLE pipe, OVERLAPPED& operation, const BOOL started, const DWORD start_error,
    DWORD& transferred, HANDLE stop_event, const DWORD timeout) noexcept {
    if (started) return GetOverlappedResult(pipe, &operation, &transferred, FALSE) != FALSE;
    if (start_error != ERROR_IO_PENDING) {
        SetLastError(start_error);
        return false;
    }
    HANDLE events[] = {stop_event, operation.hEvent};
    const DWORD waited = stop_event
        ? WaitForMultipleObjects(2, events, FALSE, timeout)
        : WaitForSingleObject(operation.hEvent, timeout);
    const DWORD completed = stop_event ? WAIT_OBJECT_0 + 1 : WAIT_OBJECT_0;
    if (waited == completed) return GetOverlappedResult(pipe, &operation, &transferred, FALSE) != FALSE;

    const DWORD error = waited == WAIT_TIMEOUT ? ERROR_SEM_TIMEOUT
        : (stop_event && waited == WAIT_OBJECT_0 ? ERROR_OPERATION_ABORTED : GetLastError());
    (void)CancelIoEx(pipe, &operation);
    (void)GetOverlappedResult(pipe, &operation, &transferred, TRUE);
    SetLastError(error);
    return false;
}

bool read_all(
    HANDLE pipe, void* data, const std::uint32_t bytes, HANDLE event,
    HANDLE stop_event, const SteadyClock::time_point deadline) noexcept {
    auto* cursor = static_cast<std::uint8_t*>(data);
    std::uint32_t total = 0;
    while (total < bytes) {
        const DWORD timeout = remaining_timeout_ms(deadline);
        if (timeout == 0 || WaitForSingleObject(stop_event, 0) == WAIT_OBJECT_0) return false;
        OVERLAPPED operation{};
        operation.hEvent = event;
        ResetEvent(event);
        DWORD received = 0;
        const BOOL started = ReadFile(pipe, cursor + total, bytes - total, &received, &operation);
        const DWORD error = started ? ERROR_SUCCESS : GetLastError();
        if (!finish_io(pipe, operation, started, error, received, stop_event, timeout) || received == 0) return false;
        total += received;
    }
    return true;
}

bool write_all(
    HANDLE pipe, const void* data, const std::uint32_t bytes, HANDLE event,
    const SteadyClock::time_point deadline) noexcept {
    const auto* cursor = static_cast<const std::uint8_t*>(data);
    std::uint32_t total = 0;
    while (total < bytes) {
        const DWORD timeout = remaining_timeout_ms(deadline);
        if (timeout == 0) { SetLastError(ERROR_SEM_TIMEOUT); return false; }
        OVERLAPPED operation{};
        operation.hEvent = event;
        ResetEvent(event);
        DWORD written = 0;
        const BOOL started = WriteFile(pipe, cursor + total, bytes - total, &written, &operation);
        const DWORD error = started ? ERROR_SUCCESS : GetLastError();
        if (!finish_io(pipe, operation, started, error, written, nullptr, timeout)) return false;
        if (written == 0) { SetLastError(ERROR_WRITE_FAULT); return false; }
        total += written;
    }
    return true;
}

void drain_admission_reply(HANDLE pipe, HANDLE stop_event, const SteadyClock::time_point deadline) noexcept {
    try {
        // DisconnectNamedPipe discards an unread buffered reply. Flush waits
        // for the peer's read, so bound and cancel its synchronous worker.
        std::atomic_bool abort_flush{false};
        std::jthread flusher([&] {
            if (!abort_flush.load(std::memory_order_acquire)) (void)FlushFileBuffers(pipe);
        });
        const HANDLE thread = static_cast<HANDLE>(flusher.native_handle());
        const HANDLE waits[] = {thread, stop_event};
        if (WaitForMultipleObjects(2, waits, FALSE, remaining_timeout_ms(deadline)) != WAIT_OBJECT_0) {
            abort_flush.store(true, std::memory_order_release);
            do {
                (void)CancelSynchronousIo(thread);
            } while (WaitForSingleObject(thread, 10) == WAIT_TIMEOUT);
        }
        flusher.join();
    } catch (...) {
        // Admission has already occurred; a missing reply remains ambiguous to
        // the client. Never undo or replay the admitted operation here.
    }
}

bool connected_client_in_same_session(HANDLE pipe) noexcept {
    ULONG client_process_id = 0;
    if (!GetNamedPipeClientProcessId(pipe, &client_process_id) || client_process_id == 0) {
        return false;
    }

    DWORD server_session = 0;
    DWORD client_session = 0;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &server_session) ||
        !ProcessIdToSessionId(static_cast<DWORD>(client_process_id), &client_session)) {
        return false;
    }

    return server_session == client_session;
}

} // namespace

std::wstring shell_pipe_name() noexcept {
    try {
        DWORD session_id = 0;
        if (!ProcessIdToSessionId(GetCurrentProcessId(), &session_id)) session_id = 0;
        return L"\\\\.\\pipe\\VelocityCopy.Session." + std::to_wstring(session_id) + L".v1";
    } catch (...) {
        return {};
    }
}

SingleInstance::SingleInstance() noexcept {
    LocalSecurityDescriptor security;
    if (security.attributes() == nullptr) {
        return;
    }

    HANDLE handle = CreateMutexW(security.attributes(), FALSE, kMutexName);
    mutex_ = handle;
    primary_ = handle != nullptr && GetLastError() != ERROR_ALREADY_EXISTS;
}

SingleInstance::~SingleInstance() {
    if (mutex_ != nullptr) CloseHandle(static_cast<HANDLE>(mutex_));
}

bool SingleInstance::valid() const noexcept { return mutex_ != nullptr; }
bool SingleInstance::primary() const noexcept { return primary_; }

ShellIpcServer::ShellIpcServer() noexcept {
    stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (stop_event_) create_pipe();
}

ShellIpcServer::~ShellIpcServer() {
    stop();
    close_pipe();
    if (stop_event_) CloseHandle(static_cast<HANDLE>(stop_event_));
}

bool ShellIpcServer::valid() const noexcept {
    return pipe_ != nullptr && pipe_ != INVALID_HANDLE_VALUE;
}

bool ShellIpcServer::stopping() const noexcept {
    return stopping_.load(std::memory_order_acquire);
}

bool ShellIpcServer::create_pipe(const bool first_instance) noexcept {
    close_pipe();
    if (stopping()) return false;

    const auto name = shell_pipe_name();
    if (name.empty()) return false;

    LocalSecurityDescriptor security;
    if (security.attributes() == nullptr) return false;

    constexpr DWORD kMaxPipeInstances = 8;
    const DWORD open_mode = PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED |
        (first_instance ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0);
    HANDLE pipe = CreateNamedPipeW(
        name.c_str(), open_mode,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, kMaxPipeInstances,
        kPipeBufferBytes, kPipeBufferBytes, 0, security.attributes());
    if (pipe == INVALID_HANDLE_VALUE) {
        pipe_ = nullptr;
        return false;
    }
    pipe_ = pipe;
    return true;
}

bool ShellIpcServer::recreate_pipe_or_stop() noexcept {
    if (stopping()) return false;
    if (create_pipe(false)) return true;
    stopping_.store(true, std::memory_order_release);
    return false;
}

void ShellIpcServer::close_pipe() noexcept {
    if (valid()) CloseHandle(static_cast<HANDLE>(pipe_));
    pipe_ = nullptr;
}

void ShellIpcServer::stop() noexcept {
    stopping_.store(true, std::memory_order_release);
    if (stop_event_) SetEvent(static_cast<HANDLE>(stop_event_));
}

std::optional<ShellRequest> ShellIpcServer::receive() noexcept {
    return receive_and_ack({});
}

std::optional<ShellRequest> ShellIpcServer::receive_and_ack(const std::function<bool(const ShellRequest&)>& admit) noexcept {
    if (!valid() || stopping()) return std::nullopt;
    HANDLE pipe = static_cast<HANDLE>(pipe_);
    const HANDLE stop_event = static_cast<HANDLE>(stop_event_);
    UniqueHandle event{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    if (!event.valid()) { stop(); return std::nullopt; }
    OVERLAPPED connection{};
    connection.hEvent = event.get();
    DWORD transferred = 0;
    const BOOL connected = ConnectNamedPipe(pipe, &connection);
    const DWORD error = connected ? ERROR_SUCCESS : GetLastError();
    if (error != ERROR_PIPE_CONNECTED &&
        !finish_io(pipe, connection, connected, error, transferred, stop_event, INFINITE)) {
        if (!stopping()) (void)recreate_pipe_or_stop();
        return std::nullopt;
    }

    // Stand up the next listening instance immediately so a concurrent sender
    // (e.g. rapid Ctrl+V while the UI thread processes admission) connects
    // without ERROR_PIPE_BUSY instead of falling back to Explorer paste.
    pipe_ = nullptr;
    if (!stopping()) {
        (void)create_pipe(false);
    }

    std::optional<ShellRequest> result;
    if (!stopping() && connected_client_in_same_session(pipe)) {
        // No timer runs while idle. A connected sender gets a bounded interval
        // to deliver one frame, so truncated/stalled clients cannot monopolize IPC.
        const auto deadline = SteadyClock::now() + kFrameTimeout;
        std::uint32_t size = 0;
        if (read_all(pipe, &size, sizeof(size), event.get(), stop_event, deadline) &&
            size > 0 && size <= kMaxShellMessageBytes) {
            try {
                std::vector<std::uint8_t> payload(size);
                if (read_all(pipe, payload.data(), size, event.get(), stop_event, deadline) && !stopping()) {
                    result = deserialize_shell_request(payload);
                }
            } catch (...) { result.reset(); }
        }
    }
    if (result && result->version == 3 && admit) {
        bool accepted = false;
        try { accepted = admit(*result); } catch (...) { accepted = false; }
        const std::uint8_t ack = accepted ? 1u : 0u;
        UniqueHandle ack_event{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
        const auto deadline = SteadyClock::now() + kFrameTimeout;
        if (ack_event.valid() && write_all(pipe, &ack, 1, ack_event.get(), deadline)) {
            drain_admission_reply(pipe, stop_event, deadline);
        }
    }
    if (valid()) {
        (void)DisconnectNamedPipe(pipe);
        CloseHandle(pipe);
    } else {
        // Keep the connected pipe instance for the next activation if standing
        // up a fresh instance failed.
        pipe_ = pipe;
        if (!DisconnectNamedPipe(pipe) && !stopping()) (void)recreate_pipe_or_stop();
    }
    if (stopping()) return std::nullopt;
    return result;
}

IpcSendResult send_shell_request(
    const ShellRequest& request,
    const std::uint32_t timeout_ms) noexcept {
    bool write_attempted = false;
    try {
        const auto payload = serialize_shell_request(request);
        if (!payload || payload->size() > std::numeric_limits<std::uint32_t>::max()) {
            return {false, static_cast<std::int32_t>(HRESULT_FROM_WIN32(ERROR_INVALID_DATA))};
        }
        if (timeout_ms == 0) {
            return {false, static_cast<std::int32_t>(HRESULT_FROM_WIN32(ERROR_SEM_TIMEOUT))};
        }

        const auto deadline = SteadyClock::now() + std::chrono::milliseconds(timeout_ms);
        const auto name = shell_pipe_name();
        if (name.empty()) {
            return {false, static_cast<std::int32_t>(HRESULT_FROM_WIN32(ERROR_INVALID_NAME))};
        }

        // WaitNamedPipe only observes availability at one instant. Another
        // sender can connect before CreateFile; retry that admission race
        // within the original deadline. No request bytes have been sent yet.
        UniqueHandle pipe;
        for (;;) {
            const auto connect_timeout = remaining_timeout_ms(deadline);
            if (connect_timeout == 0) {
                return {false, static_cast<std::int32_t>(HRESULT_FROM_WIN32(ERROR_SEM_TIMEOUT))};
            }
            if (!WaitNamedPipeW(name.c_str(), connect_timeout)) {
                return {false, static_cast<std::int32_t>(HRESULT_FROM_WIN32(GetLastError()))};
            }
            pipe.reset(CreateFileW(
                name.c_str(), request.version == 3 ? (GENERIC_READ | GENERIC_WRITE) : GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                FILE_FLAG_OVERLAPPED, nullptr));
            if (pipe.valid()) break;
            const DWORD error = GetLastError();
            if (error != ERROR_PIPE_BUSY) {
                return {false, static_cast<std::int32_t>(HRESULT_FROM_WIN32(error))};
            }
        }
        // The sender (Explorer after a paste or drop, or a second launch) owns
        // the foreground; VelocityCopy runs in the background. Without this
        // grant Windows blocks its window or decision from coming to the
        // front and only flashes the taskbar button.
        ULONG server_process = 0;
        if (GetNamedPipeServerProcessId(pipe.get(), &server_process) && server_process != 0) {
            (void)AllowSetForegroundWindow(server_process);
        }

        const auto payload_size = static_cast<std::uint32_t>(payload->size());
        std::vector<std::uint8_t> frame(sizeof(payload_size) + payload->size());
        std::memcpy(frame.data(), &payload_size, sizeof(payload_size));
        std::memcpy(frame.data() + sizeof(payload_size), payload->data(), payload->size());

        UniqueHandle event{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
        if (!event.valid()) return {false, static_cast<std::int32_t>(HRESULT_FROM_WIN32(GetLastError()))};
        write_attempted = true;
        if (!write_all(pipe.get(), frame.data(), static_cast<std::uint32_t>(frame.size()), event.get(), deadline)) {
            return {false, static_cast<std::int32_t>(HRESULT_FROM_WIN32(GetLastError())), true};
        }
        // Duplex v3 waits for the server's admission reply. Do not flush the
        // request first: synchronous FlushFileBuffers on a duplex pipe can
        // wait for the peer's response read and deadlock the handshake.
        if (request.version == 3) {
            std::uint8_t ack = 0;
            UniqueHandle ack_event{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
            if (!ack_event.valid()) return {false, static_cast<std::int32_t>(HRESULT_FROM_WIN32(GetLastError())), true};
            if (!read_all(pipe.get(), &ack, 1, ack_event.get(), nullptr, deadline))
                return {false, static_cast<std::int32_t>(HRESULT_FROM_WIN32(ERROR_SEM_TIMEOUT)), true};
            if (ack != 1u) return {false, static_cast<std::int32_t>(HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED)), false};
            return {true, S_OK};
        }
        // A buffered write can finish before the server accepts/validates the
        // client. Keep the client handle alive until all bytes are consumed.
        // FlushFileBuffers is synchronous even on an overlapped pipe handle.
        std::atomic_bool abort_flush{false};
        BOOL flushed = FALSE;
        DWORD flush_error = ERROR_OPERATION_ABORTED;
        std::jthread flusher([&] {
            if (abort_flush.load(std::memory_order_acquire)) return;
            flushed = FlushFileBuffers(pipe.get());
            flush_error = flushed ? ERROR_SUCCESS : GetLastError();
        });
        const HANDLE flush_thread = static_cast<HANDLE>(flusher.native_handle());
        const DWORD wait = WaitForSingleObject(flush_thread, remaining_timeout_ms(deadline));
        if (wait != WAIT_OBJECT_0) {
            const DWORD error = wait == WAIT_TIMEOUT ? ERROR_SEM_TIMEOUT : GetLastError();
            abort_flush.store(true, std::memory_order_release);
            // Cancellation may race the start of the synchronous flush. Repeat
            // only during shutdown until the worker has actually completed.
            do {
                (void)CancelSynchronousIo(flush_thread);
            } while (WaitForSingleObject(flush_thread, 10) == WAIT_TIMEOUT);
            flusher.join();
            return {false, static_cast<std::int32_t>(HRESULT_FROM_WIN32(error)), true};
        }
        flusher.join();
        // A receiver may consume/disconnect before the flush worker starts.
        // As with the original write-only contract, disconnect is not a durable
        // admission acknowledgement; only transport errors/timeouts are reported.
        if (!flushed && flush_error != ERROR_PIPE_NOT_CONNECTED && flush_error != ERROR_BROKEN_PIPE)
            return {false, static_cast<std::int32_t>(HRESULT_FROM_WIN32(flush_error)), true};
        return {true, S_OK};
    } catch (const std::bad_alloc&) {
        return {false, static_cast<std::int32_t>(E_OUTOFMEMORY), write_attempted};
    } catch (...) {
        return {false, static_cast<std::int32_t>(E_FAIL), write_attempted};
    }
}

} // namespace velocitycopy

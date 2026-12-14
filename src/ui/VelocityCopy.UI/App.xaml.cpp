#include "pch.h"
#include "App.xaml.h"
#include "MainWindow.xaml.h"
#include "Localization.h"
#include "DecisionSurface.h"

#include "velocitycopy/process_activation.hpp"
#include "velocitycopy/app_storage.hpp"
#include "velocitycopy/diagnostics.hpp"
#include "velocitycopy/elevation.hpp"
#include "velocitycopy/transfer_router.hpp"

#include <shellapi.h>

#include <chrono>
#include <cstdlib>
#include <optional>
#include <fstream>
#include <memory>
#include <future>
#include <cstring>

namespace winrt::VelocityCopyUI::implementation {
namespace {

std::optional<std::uintptr_t> parse_uintptr(const wchar_t* text) noexcept {
    if (text == nullptr || *text == L'\0') {
        return std::nullopt;
    }

    wchar_t* end = nullptr;
    const auto value = std::wcstoull(text, &end, 10);
    if (end == text || *end != L'\0') {
        return std::nullopt;
    }
    return static_cast<std::uintptr_t>(value);
}

std::optional<std::size_t> parse_size(const wchar_t* text) noexcept {
    const auto value = parse_uintptr(text);
    if (!value) {
        return std::nullopt;
    }
    return static_cast<std::size_t>(*value);
}

std::optional<velocitycopy::ShellRequest> inherited_shell_request() noexcept {
    int argc = 0;
    auto* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv == nullptr) {
        return std::nullopt;
    }

    std::optional<velocitycopy::ShellRequest> request;
    if (argc == 6 && std::wstring_view(argv[1]) == L"--shell-runtime" &&
        std::wstring_view(argv[2]) == L"--activation-handle" &&
        std::wstring_view(argv[4]) == L"--activation-size") {
        const auto handle = parse_uintptr(argv[3]);
        const auto size = parse_size(argv[5]);
        if (handle && size) {
            request = velocitycopy::read_inherited_shell_request(*handle, *size);
        }
    }

    LocalFree(argv);
    return request;
}

// `--elevated-handoff <file> <sha256>`: written by a standard VelocityCopy
// window that hit a protected destination and started this process via UAC.
std::optional<std::pair<std::filesystem::path, std::wstring>> elevated_handoff_arguments() noexcept {
    int argc = 0;
    auto* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv == nullptr) return std::nullopt;
    std::optional<std::pair<std::filesystem::path, std::wstring>> result;
    try {
        if (argc == 4 && std::wstring_view(argv[1]) == L"--elevated-handoff") {
            result.emplace(std::filesystem::path(argv[2]), std::wstring(argv[3]));
        }
    } catch (...) {
        result.reset();
    }
    LocalFree(argv);
    return result;
}

// The handoff lives in the requesting user's %LOCALAPPDATA%\VelocityCopy.
// When a standard user types an administrator's password at the UAC prompt,
// the elevated process runs as that administrator, whose own data folder
// differs; any <profile>\AppData\Local\VelocityCopy folder is accepted. The
// content is still bound by the SHA-256 on the command line.
bool handoff_in_app_data(const std::filesystem::path& file) noexcept {
    try {
        const auto actual = std::filesystem::weakly_canonical(file.parent_path());
        if (const auto directory = velocitycopy::app_data_directory()) {
            const auto expected = std::filesystem::weakly_canonical(*directory);
            if (_wcsicmp(expected.c_str(), actual.c_str()) == 0) return true;
        }
        const auto local = actual.parent_path();
        return _wcsicmp(actual.filename().c_str(), L"VelocityCopy") == 0 &&
            _wcsicmp(local.filename().c_str(), L"Local") == 0 &&
            _wcsicmp(local.parent_path().filename().c_str(), L"AppData") == 0;
    } catch (...) {
        return false;
    }
}

bool has_argument(const std::wstring_view expected) noexcept {
    int argc = 0;
    auto* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv == nullptr) return false;
    bool found = false;
    for (int index = 1; index < argc && !found; ++index) {
        found = std::wstring_view(argv[index]) == expected;
    }
    LocalFree(argv);
    return found;
}

// Classic deployment receives startup intent explicitly via --startup.
bool is_startup_activation() noexcept {
    // Classic/unpackaged startup is explicit. The installer is the only component
    // allowed to register the HKCU Run entry; runtime code must never repair it.
    return has_argument(L"--startup");
}

// ambiguous: the frame may have reached the primary even though no answer
// came back, so the transfer may already be running.
bool deliver_to_primary(const velocitycopy::ShellRequest& request, bool& ambiguous) noexcept {
    ambiguous = false;
    // Generate once per activation, not per connection attempt. Replays carry
    // the same identity so the primary can recognize them.
    velocitycopy::ShellRequest identified;
    try { identified = request; } catch (...) { return false; }
    GUID guid{};
    if (SUCCEEDED(CoCreateGuid(&guid))) {
        std::uint64_t id = 0;
        std::memcpy(&id, &guid, sizeof(id));
        if (id == 0) std::memcpy(&id, reinterpret_cast<const char*>(&guid) + sizeof(id), sizeof(id));
        if (id != 0) {
            identified.version = 3;
            identified.request_id = id;
        }
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    do {
        // Longer than the primary's 4 s admission wait, so a busy or cold-starting
        // primary can still answer instead of leaving the outcome unknown.
        const auto result = velocitycopy::send_shell_request(identified, 5000);
        if (result) return true;

        // Retry only failures known to have occurred before writing any frame.
        // A timeout while waiting for an idle pipe is safe to retry; a timeout
        // during a write or flush is not, even if the same error code is used.
        const bool transient_connection_failure =
            result.native_code == static_cast<std::int32_t>(HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)) ||
            result.native_code == static_cast<std::int32_t>(HRESULT_FROM_WIN32(ERROR_PIPE_BUSY)) ||
            result.native_code == static_cast<std::int32_t>(HRESULT_FROM_WIN32(ERROR_SEM_TIMEOUT));
        if (result.delivery_ambiguous || !transient_connection_failure) {
            velocitycopy::log_diagnostic(L"shell: IPC delivery failed; ambiguous result not retried");
            ambiguous = result.delivery_ambiguous;
            return false;
        }
        if (std::chrono::steady_clock::now() >= deadline) break;
        Sleep(100);
    } while (std::chrono::steady_clock::now() < deadline);
    return false;
}

void show_activation_error(const wchar_t* message) noexcept {
    MessageBoxW(nullptr, message, L"VelocityCopy",
                MB_OK | MB_ICONWARNING | MB_SETFOREGROUND);
}

} // namespace

App::App() {
    s_instance = this;
    if (!velocitycopy::localization::initialize()) {
        show_activation_error(L"VelocityCopy resources could not be loaded. Reinstall the application.");
        throw winrt::hresult_error(HRESULT_FROM_WIN32(ERROR_RESOURCE_DATA_NOT_FOUND));
    }
    UnhandledException([](IInspectable const&, Microsoft::UI::Xaml::UnhandledExceptionEventArgs const& e) {
        const auto message = e.Message();
        const auto exception = static_cast<std::int32_t>(e.Exception());
        const auto diagnostic = std::format(
            L"VelocityCopy UnhandledException 0x{:08X}: {}\n",
            static_cast<std::uint32_t>(exception),
            message.c_str());
        OutputDebugStringW(diagnostic.c_str());
        velocitycopy::log_diagnostic(std::format(
            L"crash: UnhandledException 0x{:08X}: {}",
            static_cast<std::uint32_t>(exception),
            message.c_str()));
        char* raw_path = nullptr;
        std::size_t path_size = 0;
        if (_dupenv_s(&raw_path, &path_size, "VELOCITYCOPY_DIAGNOSTIC_LOG") == 0 && raw_path != nullptr) {
            std::unique_ptr<char, decltype(&std::free)> path(raw_path, &std::free);
            std::ofstream log(path.get(), std::ios::app);
            if (log) log << "0x" << std::hex << static_cast<std::uint32_t>(exception)
                         << ": " << winrt::to_string(message) << '\n';
        }
    });
    InitializeComponent();
    DispatcherShutdownMode(Microsoft::UI::Xaml::DispatcherShutdownMode::OnExplicitShutdown);
}

App::~App() {
    explorer_paste_.stop();
    tray_.Remove();
    if (server_) {
        server_->stop();
    }
    ipc_thread_.request_stop();
    if (ipc_thread_.joinable()) {
        ipc_thread_.join();
    }
    server_.reset();
    instance_.reset();
    s_instance = nullptr;
}


void App::InitializeRecoveryFiles() noexcept {
    if (recovery_files_initialized_) return;
    recovery_files_initialized_ = true;
    try {
        if (const auto dir = velocitycopy::app_data_directory()) {
            std::vector<std::wstring> active_session_ids;
            active_session_ids.reserve(windows_.size());
            for (auto& [id, window] : windows_) {
                (void)id;
                if (auto main_window = window.try_as<VelocityCopyUI::MainWindow>()) {
                    if (auto* implementation = get_self<MainWindow>(main_window); implementation && !implementation->SessionId().empty())
                        active_session_ids.push_back(implementation->SessionId());
                }
            }
            const auto files = velocitycopy::list_recovery_files(*dir, active_session_ids);
            pending_recovery_files_.assign(files.begin(), files.end());
        }
    } catch (...) {}
}

std::optional<std::filesystem::path> App::TakeRecoveryFile() noexcept {
    InitializeRecoveryFiles();
    if (pending_recovery_files_.empty()) return std::nullopt;
    auto path = std::move(pending_recovery_files_.front());
    pending_recovery_files_.pop_front();
    return path;
}

void App::ReturnRecoveryFile(std::filesystem::path path) noexcept {
    try { pending_recovery_files_.push_front(std::move(path)); } catch (...) {}
}

void App::ApplyEfficiencyMode(const bool enabled) noexcept {
    const bool effective = enabled && !request_in_flight_ && pending_requests_.empty();
    if (efficiency_mode_enabled_ == effective) return;
    PROCESS_POWER_THROTTLING_STATE state{};
    state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    state.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
    state.StateMask = effective ? PROCESS_POWER_THROTTLING_EXECUTION_SPEED : 0;
    if (SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof(state))) {
        efficiency_mode_enabled_ = effective;
    }
}

void App::ReportEfficiencyVote(const std::uint64_t window_id, const bool eligible) noexcept {
    try { ApplyEfficiencyMode(efficiency_coordinator_.update(window_id, eligible)); } catch (...) {}
}

void App::RemoveEfficiencyVote(const std::uint64_t window_id) noexcept {
    try { ApplyEfficiencyMode(efficiency_coordinator_.remove(window_id)); } catch (...) {}
}

void App::SetShuttingDown(const bool value) noexcept {
    try { ApplyEfficiencyMode(efficiency_coordinator_.set_shutting_down(value)); } catch (...) {}
}

std::uint64_t App::NextWindowId() noexcept {
    return next_window_id_++;
}

VelocityCopyUI::MainWindow App::CreateMainWindow() {
    auto main_window = winrt::make<MainWindow>();
    if (auto* implementation = get_self<MainWindow>(main_window)) {
        windows_.insert_or_assign(implementation->WindowId(), main_window);
        velocitycopy::log_diagnostic(
            L"window: created id=" + std::to_wstring(implementation->WindowId()) +
            L" pid=" + std::to_wstring(GetCurrentProcessId()) +
            L" registered=" + std::to_wstring(windows_.size()));
    }
    return main_window;
}

bool App::AdmitShellRequest(const velocitycopy::ShellRequest& request) {
    // All admissions run on the UI dispatcher. Only committed admissions enter
    // this bounded replay cache; rejected work remains eligible for retry.
    const auto id = request.version == 3 ? request.request_id : 0;
    if (id != 0 && admitted_shell_ids_.contains(id)) {
        velocitycopy::log_diagnostic(L"shell: duplicate admitted request ignored");
        return true;
    }
    velocitycopy::ShellDispatchResult dispatch{};
    try { dispatch = shell_session_.dispatch(request); }
    catch (...) { velocitycopy::log_diagnostic(L"shell: transfer request failed during dispatch"); ShowPrimaryWindowError(); return false; }
    if (dispatch.status != velocitycopy::ShellDispatchStatus::Accepted) {
        ShowPrimaryWindowError();
        return false;
    }
    if (dispatch.job) {
        bool tracked = false;
        try {
            if (id != 0) {
                admitted_shell_ids_.insert(id);
                try { admitted_shell_order_.push_back(id); }
                catch (...) { admitted_shell_ids_.erase(id); throw; }
                tracked = true;
            }
            pending_requests_.push_back(std::move(*dispatch.job));
        } catch (...) {
            if (tracked) {
                admitted_shell_ids_.erase(id);
                admitted_shell_order_.pop_back();
            }
            velocitycopy::log_diagnostic(L"shell: transfer request failed during queue admission");
            ShowPrimaryWindowError();
            return false;
        }
        while (admitted_shell_order_.size() > 4096) {
            admitted_shell_ids_.erase(admitted_shell_order_.front());
            admitted_shell_order_.pop_front();
        }
        // Admission and starting the next request are distinct operations:
        // a failure to start must not be reported as failed admission.
        try {
            StartNextPendingRequest();
        } catch (...) {
            velocitycopy::log_diagnostic(L"shell: admitted request could not start processing");
            ShowPrimaryWindowError();
        }
        return true;
    }
    if (dispatch.show_window) ShowPrimaryWindow();
    return true;
}

void App::DeliverShellRequest(const velocitycopy::ShellRequest& request) {
    (void)AdmitShellRequest(request);
}

void App::StartNextPendingRequest() {
    if (request_in_flight_ || pending_requests_.empty()) {
        ApplyEfficiencyMode(efficiency_coordinator_.desired());
        return;
    }
    request_in_flight_ = true;
    ApplyEfficiencyMode(false);
    auto job = std::move(pending_requests_.front());
    pending_requests_.pop_front();
    ResolveStorageKeysAsync(std::move(job));
}

winrt::fire_and_forget App::ResolveStorageKeysAsync(velocitycopy::CopyJob job) {
    auto lifetime = get_strong();
    auto ui_thread = winrt::apartment_context{};
    velocitycopy::StorageKey destination_key{};
    velocitycopy::StorageKey source_key{};
    bool failed = false;
    try {
        co_await winrt::resume_background();
        destination_key = velocitycopy::resolve_storage_key(job.destination);
        std::vector<std::filesystem::path> parents;
        parents.reserve(job.sources.size());
        for (const auto& source : job.sources) {
            auto parent = source.parent_path();
            if (std::find(parents.begin(), parents.end(), parent) == parents.end()) parents.push_back(std::move(parent));
        }
        if (!parents.empty()) {
            source_key = velocitycopy::resolve_storage_key(parents.front());
            for (std::size_t index = 1; index < parents.size(); ++index) {
                const auto candidate = velocitycopy::resolve_storage_key(parents[index]);
                if (!velocitycopy::same_device(source_key, candidate)) {
                    source_key = {};
                    break;
                }
            }
        }
    } catch (...) {
        failed = true;
        velocitycopy::log_diagnostic(L"shell: storage-key resolution failed");
    }

    try {
        co_await ui_thread;
    } catch (...) {
        co_return;
    }
    try {
        if (failed) ShowPrimaryWindowError();
        else co_await DeliverConvertedJob(std::move(job), std::move(destination_key), std::move(source_key));
    } catch (...) {
        velocitycopy::log_diagnostic(L"shell: transfer request failed after storage-key resolution");
        ShowPrimaryWindowError();
    }
    request_in_flight_ = false;
    StartNextPendingRequest();
}

winrt::Windows::Foundation::IAsyncAction App::DeliverConvertedJob(velocitycopy::CopyJob job, velocitycopy::StorageKey destination_key, velocitycopy::StorageKey source_key) {
    auto lifetime = get_strong();
    const velocitycopy::TransferRequest request{job.destination, job.operation, destination_key, source_key};
    auto snapshot = [this] {
        std::vector<velocitycopy::ActiveSession> sessions;
        sessions.reserve(windows_.size());
        for (auto& [id, window] : windows_) {
            (void)id;
            if (auto main_window = window.try_as<VelocityCopyUI::MainWindow>()) {
                if (auto* implementation = get_self<MainWindow>(main_window)) {
                    if (auto session = implementation->SessionSnapshot()) sessions.push_back(std::move(*session));
                }
            }
        }
        return sessions;
    };
    auto find_window = [this](const std::uint64_t id) -> MainWindow* {
        const auto it = windows_.find(id);
        if (it == windows_.end()) return nullptr;
        if (auto main_window = it->second.try_as<VelocityCopyUI::MainWindow>()) return get_self<MainWindow>(main_window);
        return nullptr;
    };

    velocitycopy::RouteResult route{};
    for (int attempt = 0; attempt != 2; ++attempt) {
        const auto sessions = snapshot();
        route = velocitycopy::route_transfer(request, sessions, route_preferences_);
        if (route.decision == velocitycopy::RouteDecision::Ask) {
            auto* dialog_owner = find_window(route.window_id);
            if (dialog_owner == nullptr || route.offered.size() != 2) {
                velocitycopy::log_diagnostic(L"shell: routing decision dialog has no valid owner/options");
                ShowPrimaryWindowError();
                co_return;
            }

            // Ensure the modal routing decision has a visible owner. Explorer IPC can
            // arrive while the transfer window is minimized or hidden to the tray.
            dialog_owner->ShowFromTray();

            const bool same_destination_prompt =
                route.offered[0] == velocitycopy::RouteChoice::Append &&
                route.offered[1] == velocitycopy::RouteChoice::Wait;
            const std::wstring title = velocitycopy::localization::get_string(
                same_destination_prompt
                    ? L"RoutingDestinationInUseTitle"
                    : L"RoutingStorageInUseTitle").c_str();
            const std::wstring message = velocitycopy::localization::get_string(
                same_destination_prompt
                    ? L"RoutingDestinationInUseMessage"
                    : L"RoutingStorageInUseMessage").c_str();
            const std::wstring primary = velocitycopy::localization::get_string(
                same_destination_prompt ? L"RoutingActionAdd" : L"RoutingActionWait").c_str();
            const std::wstring secondary = velocitycopy::localization::get_string(
                same_destination_prompt ? L"RoutingActionWait" : L"RoutingActionParallel").c_str();
            const std::wstring remember_label =
                velocitycopy::localization::get_string(L"DialogRememberChoice").c_str();

            const auto decision = velocitycopy::ui::decode_decision(co_await dialog_owner->RequestDecisionAsync({
                dialog_owner->NativeOwner(),
                title,
                message,
                {},
                primary,
                secondary,
                {},
                remember_label,
                false,
            }));
            if (decision.choice == velocitycopy::ui::DecisionChoice::Cancel) {
                // The question closes with its window when that copy finishes or
                // is closed; the paste itself was not declined, so start it alone.
                auto* owner_now = find_window(route.window_id);
                if (owner_now == nullptr || owner_now->IsClosing()) {
                    velocitycopy::log_diagnostic(L"shell: routing window closed; starting the paste separately");
                    route.decision = velocitycopy::RouteDecision::StartNew;
                    break;
                }
                velocitycopy::log_diagnostic(L"shell: routing decision cancelled");
                co_return;
            }

            const auto selected = decision.choice == velocitycopy::ui::DecisionChoice::Primary
                ? route.offered[0]
                : route.offered[1];
            if (decision.verification_checked) {
                if (same_destination_prompt) route_preferences_.same_destination = selected;
                else route_preferences_.same_device = selected;
            }
            route.decision = selected == velocitycopy::RouteChoice::Append
                ? velocitycopy::RouteDecision::AppendTo
                : selected == velocitycopy::RouteChoice::Wait
                    ? velocitycopy::RouteDecision::WaitFor
                    : velocitycopy::RouteDecision::StartNew;
        }

        if (route.decision == velocitycopy::RouteDecision::AppendTo) {
            auto* target = find_window(route.window_id);
            const auto current = target ? target->SessionSnapshot() : std::nullopt;
            if (!target || !current || !current->accepting_appends) {
                if (attempt == 0) continue;
                route.decision = velocitycopy::RouteDecision::StartNew;
            } else {
                target->ShowFromTray();
                target->AppendTransfer(std::move(job));
                co_return;
            }
        }
        if (route.decision == velocitycopy::RouteDecision::WaitFor) {
            if (auto* target = find_window(route.window_id)) {
                target->ShowFromTray();
                target->EnqueueTransfer(std::move(job), std::move(destination_key), std::move(source_key));
                co_return;
            }
            if (attempt == 0) continue;
            route.decision = velocitycopy::RouteDecision::StartNew;
        }
        if (route.decision == velocitycopy::RouteDecision::StartNew) break;
    }

    MainWindow* target = nullptr;
    for (auto& [id, window] : windows_) {
        (void)id;
        if (auto main_window = window.try_as<VelocityCopyUI::MainWindow>()) {
            if (auto* implementation = get_self<MainWindow>(main_window);
                implementation && !implementation->HasActiveTransfer() && implementation->IsVisibleForRouting()) {
                target = implementation;
                break;
            }
        }
    }
    if (!target) {
        HWND reference_hwnd = nullptr;
        if (!windows_.empty()) {
            if (auto reference_window = windows_.rbegin()->second.try_as<VelocityCopyUI::MainWindow>()) {
                if (auto* reference = get_self<MainWindow>(reference_window)) reference_hwnd = reference->NativeOwner();
            }
        }

        auto window = CreateMainWindow();
        target = get_self<MainWindow>(window);
        if (target && reference_hwnd != nullptr) {
            MONITORINFO monitor_info{sizeof(monitor_info)};
            const HMONITOR monitor = MonitorFromWindow(reference_hwnd, MONITOR_DEFAULTTONEAREST);
            RECT reference_rect{};
            RECT new_rect{};
            if (monitor != nullptr && GetMonitorInfoW(monitor, &monitor_info) &&
                GetWindowRect(target->NativeOwner(), &new_rect)) {
                const int width = new_rect.right - new_rect.left;
                const int height = new_rect.bottom - new_rect.top;
                const UINT dpi = GetDpiForWindow(reference_hwnd);
                const int offset = MulDiv(32, dpi == 0 ? USER_DEFAULT_SCREEN_DPI : static_cast<int>(dpi), USER_DEFAULT_SCREEN_DPI);
                const int margin = offset;
                int x = monitor_info.rcWork.left + margin;
                int y = monitor_info.rcWork.top + margin;

                if (!IsIconic(reference_hwnd) && GetWindowRect(reference_hwnd, &reference_rect)) {
                    x = reference_rect.left + offset;
                    y = reference_rect.top + offset;
                    if (x + width > monitor_info.rcWork.right || y + height > monitor_info.rcWork.bottom) {
                        x = monitor_info.rcWork.left + margin;
                        y = monitor_info.rcWork.top + margin;
                    }
                }
                target->MoveNativeWindow(x, y);
            }
        }
    }
    if (target) {
        target->ShowFromTray();
        target->StartTransfer(std::move(job), std::move(destination_key), std::move(source_key));
    }
}

void App::ShowPrimaryWindowError() noexcept {
    try {
        Microsoft::UI::Xaml::Window target{nullptr};
        if (!windows_.empty()) target = windows_.rbegin()->second;
        if (!target) target = CreateMainWindow();
        if (auto main_window = target.try_as<VelocityCopyUI::MainWindow>()) if (auto* implementation = get_self<MainWindow>(main_window)) implementation->ShowRequestError();
    } catch (...) {
        velocitycopy::log_diagnostic(L"shell: could not show request error window");
    }
}

void App::RestoreMinimizedTransfers(const std::uint64_t restored_window_id) noexcept {
    if (restoring_transfers_) return;
    restoring_transfers_ = true;
    HWND restored{};
    try {
        for (auto& [id, window] : windows_) {
            auto main_window = window.try_as<VelocityCopyUI::MainWindow>();
            auto* implementation = main_window ? get_self<MainWindow>(main_window) : nullptr;
            if (implementation == nullptr) continue;
            const HWND hwnd = implementation->NativeOwner();
            if (id == restored_window_id) {
                restored = hwnd;
                continue;
            }
            // Only copies the person minimized; windows hidden to the tray
            // stay there until the tray icon is used.
            if (hwnd != nullptr && implementation->HasActiveTransfer() && IsWindowVisible(hwnd) && IsIconic(hwnd)) {
                ShowWindow(hwnd, SW_SHOWNOACTIVATE);
            }
        }
        if (restored != nullptr) {
            SetWindowPos(restored, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
    } catch (...) {
    }
    restoring_transfers_ = false;
}

void App::ShowPrimaryWindow() {
    velocitycopy::log_diagnostic(
        L"tray: show primary pid=" + std::to_wstring(GetCurrentProcessId()) +
        L" registered=" + std::to_wstring(windows_.size()));
    // Every window that is still copying (or waiting on a decision) comes
    // back, not only the newest one: two simultaneous copies hidden to the
    // tray must both be visible again. Oldest first so the newest ends on top.
    std::vector<VelocityCopyUI::MainWindow> busy;
    for (auto& [id, window] : windows_) {
        (void)id;
        if (auto main_window = window.try_as<VelocityCopyUI::MainWindow>()) {
            if (auto* implementation = get_self<MainWindow>(main_window); implementation && implementation->HasActiveTransfer()) {
                busy.push_back(main_window);
            }
        }
    }
    for (auto& main_window : busy) {
        if (auto* implementation = get_self<MainWindow>(main_window)) {
            velocitycopy::log_diagnostic(
                L"tray: show busy id=" + std::to_wstring(implementation->WindowId()) +
                L" pid=" + std::to_wstring(GetCurrentProcessId()));
            implementation->ShowFromTray();
        }
    }
    if (!busy.empty()) return;

    Microsoft::UI::Xaml::Window target{nullptr};
    if (!windows_.empty()) target = windows_.rbegin()->second;
    if (!target) target = CreateMainWindow();
    if (auto main_window = target.try_as<VelocityCopyUI::MainWindow>()) {
        if (auto* implementation = get_self<MainWindow>(main_window)) {
            velocitycopy::log_diagnostic(
                L"tray: selected id=" + std::to_wstring(implementation->WindowId()) +
                L" pid=" + std::to_wstring(GetCurrentProcessId()));
            implementation->ShowFromTray();
            implementation->OfferRecoveryIfIdle();
        }
    }
}

void App::OnWindowDestroyed(const std::uint64_t window_id) noexcept {
    RemoveEfficiencyVote(window_id);
    try {
        // Detach routing immediately: IPC/tray actions must never reuse a Window
        // after its HWND has entered WM_DESTROY. Keep a strong reference separately
        // until the native subclass callback has fully unwound.
        if (const auto it = windows_.find(window_id); it != windows_.end()) {
            retiring_windows_.push_back(it->second);
            windows_.erase(it);
        }
        velocitycopy::log_diagnostic(
            L"window: destroyed id=" + std::to_wstring(window_id) +
            L" pid=" + std::to_wstring(GetCurrentProcessId()) +
            L" registered=" + std::to_wstring(windows_.size()));
        auto weak = get_weak();
        (void)Microsoft::UI::Dispatching::DispatcherQueue::GetForCurrentThread().TryEnqueue(
            [weak] {
                auto self = weak.get();
                if (!self) return;
                self->retiring_windows_.clear();
                // Without a tray icon nothing can reopen a window: end the
                // elevated process with its last window.
                if (self->elevated_handoff_ && self->windows_.empty()) {
                    Microsoft::UI::Xaml::Application::Current().Exit();
                }
            });
    } catch (...) {}
}

void App::ExitFromTray() noexcept {
    explorer_paste_.stop();
    SetShuttingDown(true);
    tray_.Remove();
    for (auto& [id, window] : windows_) {
        (void)id;
        if (auto main_window = window.try_as<VelocityCopyUI::MainWindow>()) {
            if (auto* implementation = get_self<MainWindow>(main_window)) implementation->RequestAppExit();
        }
    }
    Microsoft::UI::Xaml::Application::Current().Exit();
}

void App::OnLaunched(Microsoft::UI::Xaml::LaunchActivatedEventArgs const&) {
    // Elevated copy for a protected destination. The standard instance keeps
    // the single-instance lock, the tray icon and Explorer IPC; this process
    // only runs the handed-over work and ends with its window. Honoured only
    // when actually elevated (UAC off would otherwise relaunch in a loop) and
    // only for a handoff in VelocityCopy's own data folder.
    if (const auto handoff = elevated_handoff_arguments();
        handoff && velocitycopy::process_is_elevated() && handoff_in_app_data(handoff->first)) {
        elevated_handoff_ = true;
        auto main_window = CreateMainWindow();
        if (auto* implementation = winrt::get_self<MainWindow>(main_window)) {
            implementation->ShowFromTray();
            implementation->RunElevatedHandoff(handoff->first, handoff->second);
        }
        return;
    }
    if (elevated_handoff_arguments()) {
        // A rejected handoff must not fall through to a normal (elevated)
        // primary instance; the requesting window reports the failure.
        velocitycopy::log_diagnostic(L"elevation: handoff rejected");
        Microsoft::UI::Xaml::Application::Current().Exit();
        return;
    }

    const bool startup_activation = is_startup_activation();
    const auto initial_request = inherited_shell_request();

    instance_ = std::make_unique<velocitycopy::SingleInstance>();
    if (!instance_->valid()) {
        if (!startup_activation) {
            show_activation_error(
                L"VelocityCopy is already running with different permissions. "
                L"Close it from the notification area and try again.");
        }
        Microsoft::UI::Xaml::Application::Current().Exit();
        return;
    }

    if (!instance_->primary()) {
        bool delivered = true;
        bool ambiguous = false;
        if (initial_request) {
            delivered = deliver_to_primary(*initial_request, ambiguous);
        } else if (!startup_activation) {
            velocitycopy::ShellRequest open{};
            open.action = velocitycopy::ShellAction::OpenVelocityCopy;
            delivered = deliver_to_primary(open, ambiguous);
        }
        if (!delivered && !startup_activation) {
            show_activation_error(
                !initial_request
                    ? L"VelocityCopy is running but did not respond."
                    : ambiguous
                        ? L"VelocityCopy did not confirm the transfer. It may have started: check VelocityCopy before trying again."
                        : L"VelocityCopy is running but did not respond. The transfer was not started.");
        }
        Microsoft::UI::Xaml::Application::Current().Exit();
        return;
    }

    auto deliver = [weak = get_weak()](const velocitycopy::ShellRequest& request) {
        if (auto self = weak.get()) self->DeliverShellRequest(request);
    };

    // Listen before the window and tray are built: a second launch or an
    // Explorer drop during a cold start (WinUI initialisation can take
    // seconds right after logon) waits in the pipe instead of timing out.
    // Requests are admitted on the dispatcher, after this function returns.
    server_ = std::make_shared<velocitycopy::ShellIpcServer>();
    if (!server_->valid()) {
        velocitycopy::log_diagnostic(L"shell: IPC server could not be created");
        server_.reset();
    } else {
        const auto dispatcher = Microsoft::UI::Dispatching::DispatcherQueue::GetForCurrentThread();
        auto server = server_;
        ipc_thread_ = std::jthread(
            [server, dispatcher, deliver = std::move(deliver)](std::stop_token stop_token) mutable {
                while (!stop_token.stop_requested() && !server->stopping()) {
                    auto request = server->receive_and_ack([&](const velocitycopy::ShellRequest& incoming) {
                        auto promise = std::make_shared<std::promise<bool>>();
                        auto future = promise->get_future();
                        // 0 = queued, 1 = admitting, 2 = abandoned. A request the
                        // sender was told was refused must never start later.
                        auto state = std::make_shared<std::atomic_int>(0);
                        if (!dispatcher.TryEnqueue([deliver, incoming, promise, state]() mutable {
                            int queued = 0;
                            if (!state->compare_exchange_strong(queued, 1)) {
                                promise->set_value(false);
                                return;
                            }
                            try {
                                if (auto self = App::Instance()) promise->set_value(self->AdmitShellRequest(incoming));
                                else promise->set_value(false);
                            } catch (...) { promise->set_value(false); }
                        })) return false;
                        if (future.wait_for(std::chrono::seconds(4)) != std::future_status::ready) {
                            int queued = 0;
                            if (state->compare_exchange_strong(queued, 2)) return false;
                            // Admission already started: report its real outcome.
                        }
                        return future.get();
                    });
                    if (!request) {
                        if (stop_token.stop_requested() || server->stopping()) return;
                        continue;
                    }
                    if (request->version == 2 && !dispatcher.TryEnqueue([deliver, value = std::move(*request)]() mutable {
                        deliver(value);
                    })) {
                        velocitycopy::log_diagnostic(L"shell: IPC request rejected because UI dispatcher is unavailable");
                        server->stop();
                        return;
                    }
                }
            });
    }

    auto main_window = CreateMainWindow();
    if (!tray_.Initialize(this)) {
        const auto error = GetLastError();
        velocitycopy::log_diagnostic(L"tray: initialization failed (Win32 " + std::to_wstring(error) + L")");
    } else if (startup_activation && has_argument(L"--installed")) {
        // Setup starts VelocityCopy hidden in the notification area; say so
        // once, otherwise finishing the installer looks like nothing happened.
        try {
            const auto title = velocitycopy::localization::get_string(L"InstalledNotificationTitle");
            const auto text = velocitycopy::localization::get_string(L"InstalledNotificationText");
            tray_.ShowNotification(title.c_str(), text.c_str());
        } catch (...) {
        }
    }
    if (!startup_activation) {
        if (auto* implementation = winrt::get_self<MainWindow>(main_window)) {
            implementation->ShowFromTray();
            if (!initial_request) {
                implementation->OfferRecoveryIfIdle();
            }
        }
    }

    if (initial_request) {
        DeliverShellRequest(*initial_request);
    }

    if (!explorer_paste_.start()) {
        velocitycopy::log_diagnostic(L"Explorer keyboard integration could not start");
        ShowPrimaryWindowError();
    }
}
}

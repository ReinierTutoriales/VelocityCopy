#include "pch.h"
#include "MainWindow.xaml.h"
#include "App.xaml.h"

#include <commctrl.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shlobj_core.h>

#pragma comment(lib, "dwmapi.lib")

using namespace winrt;

namespace winrt::VelocityCopyUI::implementation {
namespace {

constexpr UINT_PTR kTraySubclassId = 0x56434F50;

void sync_native_window_theme(
    HWND hwnd,
    Microsoft::UI::Xaml::ElementTheme theme) noexcept {
    if (hwnd == nullptr) return;

    const BOOL dark = theme == Microsoft::UI::Xaml::ElementTheme::Dark ? TRUE : FALSE;
    (void)DwmSetWindowAttribute(
        hwnd,
        DWMWA_USE_IMMERSIVE_DARK_MODE,
        &dark,
        sizeof(dark));
}

} // namespace

MainWindow::~MainWindow() {
    CancelDecisionQueue();
    try {
        if (about_window_) {
            auto about = about_window_;
            about_window_ = nullptr;
            about.Close();
        }
    } catch (...) {
        about_window_ = nullptr;
    }
    RemoveTrayIntegration();
}

void MainWindow::InitializeTrayIntegration() {
    if (hwnd_ != nullptr) return;
    try {
        auto window_native = this->m_inner.as<::IWindowNative>();
        if (FAILED(window_native->get_WindowHandle(&hwnd_)) || hwnd_ == nullptr) { hwnd_ = nullptr; return; }
        if (!SetWindowSubclass(hwnd_, &MainWindow::TraySubclassProc, kTraySubclassId,
                               reinterpret_cast<DWORD_PTR>(this))) { hwnd_ = nullptr; return; }

        // Keep native caption/Snap chrome synchronized with WinUI ActualTheme.
        sync_native_window_theme(hwnd_, RootGrid().ActualTheme());
        auto weak = get_weak();
        RootGrid().ActualThemeChanged(
            [weak](Microsoft::UI::Xaml::FrameworkElement const& sender, IInspectable const&) {
                if (auto self = weak.get()) {
                    sync_native_window_theme(self->NativeOwner(), sender.ActualTheme());
                }
            });

        // Every visible transfer window is a normal taskbar/switcher window. This is
        // essential for native Windows multi-window grouping and live thumbnail previews.
        // The notification-area icon remains app-level; it is not a replacement for the
        // taskbar representation of individual transfer windows.
        try { AppWindow().IsShownInSwitchers(true); } catch (...) {}

        tray_window_hidden_ = IsWindowVisible(hwnd_) == FALSE;
        RefreshEfficiencyMode();
    } catch (...) { RemoveTrayIntegration(); }
}

void MainWindow::RemoveTrayIntegration() noexcept {
    if (window_id_ != 0) {
        if (auto* app = App::Instance()) app->RemoveEfficiencyVote(window_id_);
    }
    if (hwnd_ != nullptr) (void)RemoveWindowSubclass(hwnd_, &MainWindow::TraySubclassProc, kTraySubclassId);
    hwnd_ = nullptr;
}

bool MainWindow::HasActiveTransfer() const noexcept {
    return execution_control_ != nullptr || interrupted_session_ != InterruptedSessionState::None || stop_requested_;
}

void MainWindow::DestroyCompletedWindow() noexcept {
    if (HasActiveTransfer()) return;
    tray_exit_requested_ = true;
    // Owned dialogs (an Explorer routing question, recovery, issues) die
    // with this window; complete them now instead of leaving them pending.
    CancelDecisionQueue();
    RefreshEfficiencyMode();
    try { Close(); } catch (...) {}
}

void MainWindow::HideToTray() noexcept {
    if (tray_exit_requested_ || hwnd_ == nullptr) {
        return;
    }
    if (auto* app = App::Instance(); app != nullptr && app->IsElevatedHandoff()) {
        // The elevated instance has no tray icon to come back from.
        ShowWindow(hwnd_, SW_MINIMIZE);
        return;
    }

    try {
        AppWindow().IsShownInSwitchers(false);
    } catch (...) {
    }

    ShowWindow(hwnd_, SW_HIDE);
    tray_window_hidden_ = true;
    RefreshEfficiencyMode();
}

void MainWindow::CancelAndCloseWindow() noexcept {
    if (tray_exit_requested_) return;

    // Closing a transfer window is an explicit cancellation of all work owned by that
    // window. Unlike the Cancel button, which preserves jobs explicitly placed in Wait,
    // the window-close affordance means this transfer surface itself is being retired.
    tray_exit_requested_ = true;
    CancelDecisionQueue();
    queued_sessions_.clear();

    try {
        AppWindow().IsShownInSwitchers(false);
    } catch (...) {
    }
    if (hwnd_ != nullptr) ShowWindow(hwnd_, SW_HIDE);
    tray_window_hidden_ = true;
    RefreshEfficiencyMode();

    // The executor owns references into this window while it is running, so request
    // cancellation first and let FinishCopy() perform the final Close/WM_DESTROY once
    // the worker has unwound. Stopped/conflict sessions close synchronously here.
    CancelCurrentSession();
}

void MainWindow::ShowFromTray() {
    if (hwnd_ == nullptr) {
        InitializeTrayIntegration();
    }

    try {
        AppWindow().IsShownInSwitchers(true);
    } catch (...) {
    }

    try {
        if (auto presenter = AppWindow().Presenter().try_as<Microsoft::UI::Windowing::OverlappedPresenter>();
            presenter && presenter.State() == Microsoft::UI::Windowing::OverlappedPresenterState::Minimized) {
            presenter.Restore();
        }
    } catch (...) {
    }

    // Window::Activate is the Windows App SDK show/activate path. It also makes a
    // previously hidden WinUI window visible without mixing SW_SHOW/SW_RESTORE with
    // AppWindow presenter state.
    Activate();
    if (hwnd_ != nullptr && GetForegroundWindow() != hwnd_) {
        // When launched from Explorer (e.g. Ctrl+V hook), Windows' foreground lock
        // can reject SetForegroundWindow inside Activate(), leaving the new copy
        // behind Explorer. Surface it above Explorer without stealing keyboard focus.
        (void)SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        (void)SetWindowPos(hwnd_, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    tray_window_hidden_ = false;
    RefreshEfficiencyMode();
}

void MainWindow::RequestAttention() noexcept {
    if (tray_exit_requested_ || session_ending_ || hwnd_ == nullptr) return;
    try {
        if (!IsWindowVisible(hwnd_) || IsIconic(hwnd_)) ShowFromTray();
    } catch (...) {
    }
    if (hwnd_ != nullptr && GetForegroundWindow() != hwnd_) {
        FLASHWINFO flash{sizeof(flash)};
        flash.hwnd = hwnd_;
        flash.dwFlags = FLASHW_ALL | FLASHW_TIMERNOFG;
        (void)FlashWindowEx(&flash);
    }
}

void MainWindow::ShowRequestError() {
    ShowFromTray();
    ShowError();
}

void MainWindow::RequestAppExit() noexcept {
    tray_exit_requested_ = true;
    CancelDecisionQueue();
    RefreshEfficiencyMode();
    if (hwnd_ != nullptr) PostMessageW(hwnd_, WM_CLOSE, 0, 0);
}

bool MainWindow::HasActiveWorkForEfficiencyMode() noexcept {
    if (execution_control_) {
        return true;
    }

    if (append_gate_) {
        std::lock_guard lock(append_gate_->mutex);
        if (append_gate_->planning_count != 0) {
            return true;
        }
    }

    return false;
}

void MainWindow::RefreshEfficiencyMode() noexcept {
    const bool enable =
        tray_window_hidden_ &&
        !tray_exit_requested_ &&
        !session_ending_ &&
        !HasActiveWorkForEfficiencyMode();
    if (window_id_ == 0) return;
    if (auto* app = App::Instance()) app->ReportEfficiencyVote(window_id_, enable);
}

LRESULT CALLBACK MainWindow::TraySubclassProc(
    HWND hwnd,
    UINT message,
    WPARAM wparam,
    LPARAM lparam,
    UINT_PTR,
    DWORD_PTR ref_data) {
    auto* self = reinterpret_cast<MainWindow*>(ref_data);
    if (self == nullptr) {
        return DefSubclassProc(hwnd, message, wparam, lparam);
    }
    static const UINT taskbar_button_created = RegisterWindowMessageW(L"TaskbarButtonCreated");
    if (taskbar_button_created != 0 && message == taskbar_button_created) {
        // Replay paused/error as well as running state when Explorer recreates
        // the button; interrupted sessions may have no new progress callbacks.
        self->taskbar_ = nullptr;
        self->next_taskbar_attempt_tick_ = 0;
        self->RefreshTaskbarProgress();
    }

    switch (message) {
    case WM_SYSCOMMAND:
        // Minimize must remain a native Windows minimize operation. Do not convert it
        // into "hide to tray": Windows needs the real top-level window in order to
        // provide taskbar grouping, per-window previews and normal restore behavior.
        if ((wparam & 0xFFF0) == SC_MINIMIZE && !self->tray_exit_requested_) {
            return DefSubclassProc(hwnd, message, wparam, lparam);
        }
        break;

    case WM_SIZE:
        // Restoring one copy from the taskbar brings the other minimized
        // copies back too, so simultaneous transfers are seen together.
        if (wparam == SIZE_MINIMIZED) {
            self->taskbar_minimized_ = true;
        } else if (std::exchange(self->taskbar_minimized_, false) && self->HasActiveTransfer()) {
            auto weak = self->get_weak();
            (void)self->dispatcher_.TryEnqueue([weak]() {
                if (auto window = weak.get()) {
                    if (auto* app = App::Instance()) app->RestoreMinimizedTransfers(window->window_id_);
                }
            });
        }
        break;

    case WM_CLOSE:
        if (!self->tray_exit_requested_) {
            if (self->HasActiveTransfer()) {
                self->CancelAndCloseWindow();
                return 0;
            }
            self->tray_exit_requested_ = true;
            self->CancelDecisionQueue();
            self->RefreshEfficiencyMode();
            break;
        }
        break;


    case WM_QUERYENDSESSION:
        return TRUE;

    case WM_ENDSESSION:
        if (wparam != FALSE) {
            self->session_ending_ = true;
            self->CancelDecisionQueue();
            if (auto* app = App::Instance()) app->SetShuttingDown(true);
            self->RefreshEfficiencyMode();
            self->PersistRecoveryQueueNoThrow();
        }
        break;

    case WM_DESTROY: {
        const auto id = self->window_id_;
        self->CancelDecisionQueue();
        self->RemoveTrayIntegration();
        if (auto* app = App::Instance()) app->OnWindowDestroyed(id);
        break;
    }
    }

    return DefSubclassProc(hwnd, message, wparam, lparam);
}

} // namespace winrt::VelocityCopyUI::implementation

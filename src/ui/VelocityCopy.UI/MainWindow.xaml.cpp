#include "pch.h"
#include "IconAssets.h"
#include "MainWindow.xaml.h"
#include "App.xaml.h"
#include "UiTokens.h"
#include "Localization.h"
#include "PerformanceGraphScale.h"
#include "TelemetryLayout.h"
#include "ExpandedLayout.h"
#if __has_include("MainWindow.g.cpp")
#include "MainWindow.g.cpp"
#endif

#include <limits>

using namespace winrt;
using namespace Windows::ApplicationModel::DataTransfer;
using namespace Windows::Storage;
using namespace Windows::Foundation;
using namespace Microsoft::UI::Xaml;
using namespace Microsoft::UI::Xaml::Controls;
using namespace Microsoft::UI::Xaml::Media;

namespace winrt::VelocityCopyUI::implementation {
namespace {

bool accepts_active_transfer_drop(
    const std::filesystem::path& active_destination,
    const std::shared_ptr<velocitycopy::ExecutionControl>& execution_control,
    const std::shared_ptr<velocitycopy::LiveCopyPlan>& live_plan,
    DragEventArgs const& args) {
    if (active_destination.empty() || (!execution_control && !live_plan)) {
        return false;
    }
    if (!args.DataView().Contains(StandardDataFormats::StorageItems())) {
        return false;
    }
    return (args.AllowedOperations() & DataPackageOperation::Copy) == DataPackageOperation::Copy;
}


} // namespace

MainWindow::MainWindow() {
    if (auto* app = App::Instance()) window_id_ = app->NextWindowId();
    InitializeComponent();
    // External Explorer drops must reach the window even when a child control
    // (notably ListView during its own reorder gesture) class-handles the
    // routed drag event. QueueList keeps AllowDrop/CanReorderItems for its
    // independent internal reorder path.
    RootGrid().AddHandler(
        UIElement::DragEnterEvent(),
        box_value(DragEventHandler{this, &MainWindow::OnDragEnter}),
        true);
    RootGrid().AddHandler(
        UIElement::DragOverEvent(),
        box_value(DragEventHandler{this, &MainWindow::OnDragOver}),
        true);
    RootGrid().AddHandler(
        UIElement::DropEvent(),
        box_value(DragEventHandler{this, &MainWindow::OnDrop}),
        true);
    dispatcher_ = Microsoft::UI::Dispatching::DispatcherQueue::GetForCurrentThread();
    ErrorBar().Closed([weak = get_weak()](InfoBar const&, InfoBarClosedEventArgs const&) {
        if (auto self = weak.get()) self->ResizeWindowToContent();
    });
    // ShowNotice measures the InfoBar right after IsOpen(true), before its
    // template and wrapped message have necessarily been laid out, and a later
    // Message/Title change or Text Size change alters its height without any
    // resize request. Re-fit whenever the open notice's real height changes so
    // the banner is never cut off at the bottom of the fixed-size window.
    ErrorBar().SizeChanged([weak = get_weak()](IInspectable const&, SizeChangedEventArgs const& args) {
        if (auto self = weak.get(); self && self->ErrorBar().IsOpen() &&
            std::abs(args.NewSize().Height - args.PreviousSize().Height) > 0.5f) {
            self->ResizeWindowToContent(true);
        }
    });
    ConfigureQueuePersistenceMenu();
    try {
        const auto pause = velocitycopy::localization::get_string(L"ActionPause");
        const auto cancel = velocitycopy::localization::get_string(L"ActionCancel");
        ToolTipService::SetToolTip(PauseButtonHost(), box_value(pause));
        ToolTipService::SetToolTip(CancelButtonHost(), box_value(cancel));
        const auto skip = velocitycopy::localization::get_string(L"ActionSkip");
        ToolTipService::SetToolTip(SkipButtonHost(), box_value(skip));
        Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(SkipButton(), skip);
        Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(PauseButton(), pause);
        Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(CancelButton(), cancel);
        Microsoft::UI::Xaml::Automation::AutomationProperties::SetHelpText(
            SourcePathText(), velocitycopy::localization::get_string(L"SourcePathRole"));
        Microsoft::UI::Xaml::Automation::AutomationProperties::SetHelpText(
            DestinationPathText(), velocitycopy::localization::get_string(L"DestinationPathRole"));

        const auto show_details = velocitycopy::localization::get_string(L"ActionShowDetails");
        DetailsButtonText().Text(velocitycopy::localization::get_string(L"ActionDetails"));
        ToolTipService::SetToolTip(DetailsButton(), box_value(show_details));
        Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(DetailsButton(), show_details);
        Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(
            TransferProgress(), velocitycopy::localization::get_string(L"TransferProgressName"));

    } catch (...) {
    }

    velocitycopy::ui::apply_window_material(this->m_inner.as<Window>());

    ExtendsContentIntoTitleBar(true);
    SetTitleBar(TitleBarDragRegion());
    base_caption_content_padding_ = CaptionContentGrid().Padding();

    try {
        auto app_window = AppWindow();
        if (auto presenter = app_window.Presenter().try_as<Microsoft::UI::Windowing::OverlappedPresenter>()) {
            presenter.IsMinimizable(true);
            presenter.IsMaximizable(false);
            presenter.IsResizable(false);
        }
        auto weak = get_weak();
        app_window.Changed([weak](
            Microsoft::UI::Windowing::AppWindow const& sender,
            Microsoft::UI::Windowing::AppWindowChangedEventArgs const& args) {
            if (auto self = weak.get()) {
                self->OnAppWindowChanged(sender, args);
            }
        });
        app_window.SetIcon(velocitycopy::ui::application_icon_path());
    } catch (...) {
    }

    InitializeTrayIntegration();
    ApplyTitleBarInset();

    RootGrid().Loaded([weak = get_weak()](IInspectable const&, RoutedEventArgs const&) {
        if (auto self = weak.get()) {
            try {
                const auto root = self->RootGrid().XamlRoot();
                if (root) {
                    self->last_rasterization_scale_ = root.RasterizationScale();
                    self->xaml_root_changed_revoker_ = root.Changed(auto_revoke,
                        [weak](Microsoft::UI::Xaml::XamlRoot const& changed_root, IInspectable const&) {
                            if (auto window = weak.get()) {
                                const double scale = changed_root.RasterizationScale();
                                if (!window->resize_in_progress_ &&
                                    scale > 0.0 &&
                                    std::abs(scale - window->last_rasterization_scale_) > 0.0001) {
                                    window->last_rasterization_scale_ = scale;
                                    window->ResizeWindowToContent(true);
                                    window->ScheduleTelemetryReserveSettle();
                                    window->ScheduleTelemetryGeometryProbe();
                                }
                            }
                        });
                }

                self->ui_settings_ = Windows::UI::ViewManagement::UISettings();
                self->last_text_scale_factor_ = self->ui_settings_.TextScaleFactor();
                self->text_scale_changed_revoker_ = self->ui_settings_.TextScaleFactorChanged(auto_revoke,
                    [weak, dispatcher = self->dispatcher_](Windows::UI::ViewManagement::UISettings const& sender, IInspectable const&) {
                        const double scale = sender.TextScaleFactor();
                        (void)dispatcher.TryEnqueue([weak, scale]() {
                            if (auto window = weak.get(); window && !window->tray_exit_requested_) {
                                if (std::abs(scale - window->last_text_scale_factor_) <= 0.0001) return;
                                window->last_text_scale_factor_ = scale;
                                window->UpdatePerformanceAxisWidth();
                                window->ResizeWindowToContent();
                                window->ScheduleTelemetryReserveSettle();
                                window->ScheduleTelemetryGeometryProbe();
                            }
                        });
                    });
            } catch (...) {
            }
            self->UpdatePerformanceAxisWidth();
            self->ResizeWindowToContent();
            self->ScheduleTelemetryGeometryProbe();
        }
    });
    ResizeWindowToContent();
    PositionInitialWindow();
}

void MainWindow::PositionInitialWindow() noexcept {
    try {
        if (hwnd_ == nullptr) return;

        RECT window_rect{};
        MONITORINFO monitor_info{sizeof(monitor_info)};
        const HMONITOR monitor = MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST);
        if (monitor == nullptr || !GetMonitorInfoW(monitor, &monitor_info) ||
            !GetWindowRect(hwnd_, &window_rect)) {
            return;
        }

        const int width = window_rect.right - window_rect.left;
        const int height = window_rect.bottom - window_rect.top;
        const int work_width = monitor_info.rcWork.right - monitor_info.rcWork.left;
        const int work_height = monitor_info.rcWork.bottom - monitor_info.rcWork.top;
        const int x = monitor_info.rcWork.left + (work_width - width) / 2;
        const int y = monitor_info.rcWork.top + (work_height - height) * 2 / 5;
        AppWindow().Move(Windows::Graphics::PointInt32{x, y});
    } catch (...) {
    }
}

void MainWindow::MoveNativeWindow(const int x, const int y) noexcept {
    try {
        AppWindow().Move(Windows::Graphics::PointInt32{x, y});
    } catch (...) {
    }
}

void MainWindow::ApplyTitleBarInset() noexcept {
    try {
        HWND hwnd = hwnd_;
        if (hwnd == nullptr) {
            auto window_native = this->m_inner.as<::IWindowNative>();
            if (FAILED(window_native->get_WindowHandle(&hwnd)) || hwnd == nullptr) {
                return;
            }
        }

        // Keep the last valid system-reserved caption inset while minimized.
        // Caption metrics are not stable/meaningful for an iconic window.
        if (IsIconic(hwnd)) return;

        const auto dpi = GetDpiForWindow(hwnd);
        if (dpi == 0) return;

        const auto title_bar = AppWindow().TitleBar();
        const double reported_right_inset_epx =
            title_bar.RightInset() * 96.0 / static_cast<double>(dpi);
        if (reported_right_inset_epx > 0.0) {
            title_bar_right_inset_epx_ =
                (std::max)(title_bar_right_inset_epx_, reported_right_inset_epx);
        }
        const double right_inset_epx =
            (std::max)(reported_right_inset_epx, title_bar_right_inset_epx_);
        double title_height_epx = velocitycopy::ui::token_double(L"CaptionRowHeight", 32);
        if (title_bar.Height() > 0) {
            title_height_epx = title_bar.Height() * 96.0 / static_cast<double>(dpi);
        }
        TitleBarDragRegion().Height(title_height_epx);
        CaptionRowDefinition().Height(GridLength{title_height_epx, GridUnitType::Pixel});
        CaptionContentGrid().Padding(Thickness{
            base_caption_content_padding_.Left,
            base_caption_content_padding_.Top,
            base_caption_content_padding_.Right + right_inset_epx,
            base_caption_content_padding_.Bottom});
    } catch (...) {
    }
}

void MainWindow::OnAppWindowChanged(
    Microsoft::UI::Windowing::AppWindow const&,
    Microsoft::UI::Windowing::AppWindowChangedEventArgs const& args) {
    ApplyTitleBarInset();

    // Minimize/restore is reported as a presenter change. Queue one more pass so
    // the system caption cluster has settled before the filename receives its
    // final right padding.
    if (args.DidPresenterChange() || args.DidSizeChange()) {
        auto weak = get_weak();
        (void)dispatcher_.TryEnqueue([weak]() {
            if (auto self = weak.get()) {
                self->ApplyTitleBarInset();
            }
        });
    }
}

void MainWindow::ResizeWindow(const int client_width_epx, const int client_height_epx, const bool preserve_position) {
    if (resize_in_progress_) return;
    try {
        HWND hwnd{};
        auto window_native = this->m_inner.as<::IWindowNative>();
        if (SUCCEEDED(window_native->get_WindowHandle(&hwnd)) && hwnd != nullptr) {
            if (IsIconic(hwnd)) return;
            const auto dpi = GetDpiForWindow(hwnd);
            if (dpi == 0) return;

            RECT window_rect{};
            RECT client_rect{};
            MONITORINFO monitor_info{sizeof(monitor_info)};
            const HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
            if (!GetWindowRect(hwnd, &window_rect) || !GetClientRect(hwnd, &client_rect) ||
                monitor == nullptr || !GetMonitorInfoW(monitor, &monitor_info)) return;
            const int frame_width =
                (window_rect.right - window_rect.left) - (client_rect.right - client_rect.left);
            const int frame_height =
                (window_rect.bottom - window_rect.top) - (client_rect.bottom - client_rect.top);
            const int safety_margin = MulDiv(
                velocitycopy::ui::token_int(L"ExpandedWorkAreaMargin", 16),
                static_cast<int>(dpi), 96);
            const int work_width = monitor_info.rcWork.right - monitor_info.rcWork.left;
            const int work_height = monitor_info.rcWork.bottom - monitor_info.rcWork.top;
            const int requested_client_width = MulDiv(client_width_epx, static_cast<int>(dpi), 96);
            const int requested_client_height = MulDiv(client_height_epx, static_cast<int>(dpi), 96);
            const int window_width = (std::min)(
                requested_client_width + frame_width,
                (std::max)(1, work_width - safety_margin * 2));
            const int window_height = (std::min)(
                requested_client_height + frame_height,
                (std::max)(1, work_height - safety_margin * 2));
            int x = window_rect.left;
            int y = window_rect.top;
            bool reposition = false;
            if (!preserve_position) {
                if (x < monitor_info.rcWork.left) {
                    x = monitor_info.rcWork.left + safety_margin;
                    reposition = true;
                } else if (x + window_width > monitor_info.rcWork.right) {
                    x = monitor_info.rcWork.right - safety_margin - window_width;
                    reposition = true;
                }
                if (y < monitor_info.rcWork.top) {
                    y = monitor_info.rcWork.top + safety_margin;
                    reposition = true;
                } else if (y + window_height > monitor_info.rcWork.bottom) {
                    y = monitor_info.rcWork.bottom - safety_margin - window_height;
                    reposition = true;
                }
            }

            resize_in_progress_ = true;
            SetWindowPos(hwnd, nullptr, x, y, window_width, window_height,
                         SWP_NOZORDER | SWP_NOACTIVATE | (reposition ? 0 : SWP_NOMOVE));
            resize_in_progress_ = false;
            ApplyTitleBarInset();
        }
    } catch (...) {
        resize_in_progress_ = false;
    }
}

void MainWindow::ResizeWindowToContent(const bool preserve_position) {
    if (resize_in_progress_) return;

    HWND hwnd = hwnd_;
    if (hwnd == nullptr) {
        auto window_native = this->m_inner.as<::IWindowNative>();
        if (FAILED(window_native->get_WindowHandle(&hwnd)) || hwnd == nullptr) return;
    }
    const auto dpi = GetDpiForWindow(hwnd);
    if (dpi == 0) return;

    MONITORINFO monitor_info{sizeof(monitor_info)};
    const HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    if (monitor == nullptr || !GetMonitorInfoW(monitor, &monitor_info)) return;

    const double work_width_epx =
        (monitor_info.rcWork.right - monitor_info.rcWork.left) * 96.0 / static_cast<double>(dpi);
    const double work_height_epx =
        (monitor_info.rcWork.bottom - monitor_info.rcWork.top) * 96.0 / static_cast<double>(dpi);
    const double work_margin = velocitycopy::ui::token_double(L"ExpandedWorkAreaMargin", 16);
    RECT outer_rect{}, client_rect{};
    if (!GetWindowRect(hwnd, &outer_rect) || !GetClientRect(hwnd, &client_rect)) return;
    const double frame_width_epx = ((outer_rect.right - outer_rect.left) -
        (client_rect.right - client_rect.left)) * 96.0 / static_cast<double>(dpi);
    const double frame_height_epx = ((outer_rect.bottom - outer_rect.top) -
        (client_rect.bottom - client_rect.top)) * 96.0 / static_cast<double>(dpi);
    const double normal_width = velocitycopy::ui::token_double(L"NormalWindowMinWidth", 380);
    const double preferred_width = velocitycopy::ui::token_double(L"ExpandedPreferredWidth", 640);
    const double three_column_threshold =
        velocitycopy::ui::token_double(L"ExpandedThreeColumnThreshold", 560);
    const double work_width_cap = velocitycopy::ui::layout::client_work_extent(
        work_width_epx, work_margin, frame_width_epx);
    const double text_scale = (std::max)(1.0, last_text_scale_factor_);
    // 380 epx scaled by Text Size is the minimum, not the final width: the window grows only
    // when the reserved bottom row (telemetry cells + actions + Details) cannot fit.
    ApplyTelemetryReserves();
    const double scaled_normal_width = normal_width * text_scale;
    const double required_normal_width = RequiredNormalWindowWidth();
    const double normal_target_width = velocitycopy::ui::layout::normal_target_width(
        scaled_normal_width, required_normal_width, work_width_cap);
    const double target_width = expanded_
        ? (std::max)(normal_target_width, (std::min)(preferred_width, work_width_cap))
        : normal_target_width;

    if (expanded_) {
        const double effective_width = target_width / text_scale;
        const auto previous_layout_mode = expanded_layout_mode_;
        expanded_layout_mode_ = effective_width >= three_column_threshold
            ? ExpandedLayoutMode::ThreeColumn
            : ExpandedLayoutMode::Narrow;
        if (previous_layout_mode != expanded_layout_mode_) {
            RefreshQueue(true);
        }
        if (expanded_layout_mode_ == ExpandedLayoutMode::ThreeColumn) {
            QueueSectionIcon().Visibility(Visibility::Collapsed);
            ExpandedRow0().Height(GridLength{1.0, GridUnitType::Star});
            ExpandedRow1().Height(GridLength{0.0, GridUnitType::Pixel});
            ExpandedRow2().Height(GridLength{0.0, GridUnitType::Pixel});
            ExpandedColumn0().Width(GridLength{1.0, GridUnitType::Star});
            ExpandedColumn1().Width(GridLength{1.0, GridUnitType::Star});
            ExpandedColumn2().Width(GridLength{0.0, GridUnitType::Pixel});
            Grid::SetRow(QueuePanel(), 0);
            Grid::SetColumn(QueuePanel(), 0);
            Grid::SetRow(DetailsViewport(), 0);
            Grid::SetColumn(DetailsViewport(), 1);
            Grid::SetColumnSpan(DetailsViewport(), 1);
            ExpandedViewport().VerticalScrollMode(ScrollMode::Disabled);
            ExpandedViewport().VerticalScrollBarVisibility(ScrollBarVisibility::Disabled);
            ExpandedViewport().IsTabStop(false);
            ExpandedRegion().ColumnSpacing(
                velocitycopy::ui::token_double(L"ExpandedColumnSpacing", 8));
            InformationPanel().Margin(
                velocitycopy::ui::token_thickness(L"ExpandedSectionMargin", Thickness{4.0}));
        } else {
            QueueSectionIcon().Visibility(Visibility::Visible);
            ExpandedRow0().Height(GridLength{1.0, GridUnitType::Star});
            ExpandedRow1().Height(GridLength{1.0, GridUnitType::Star});
            ExpandedRow2().Height(GridLength{0.0, GridUnitType::Pixel});
            ExpandedColumn0().Width(GridLength{1.0, GridUnitType::Star});
            ExpandedColumn1().Width(GridLength{0.0, GridUnitType::Pixel});
            ExpandedColumn2().Width(GridLength{0.0, GridUnitType::Pixel});
            Grid::SetRow(QueuePanel(), 0);
            Grid::SetColumn(QueuePanel(), 0);
            Grid::SetRow(DetailsViewport(), 1);
            Grid::SetColumn(DetailsViewport(), 0);
            Grid::SetColumnSpan(DetailsViewport(), 1);
            ExpandedViewport().VerticalScrollMode(ScrollMode::Auto);
            ExpandedViewport().VerticalScrollBarVisibility(ScrollBarVisibility::Auto);
            ExpandedRegion().ColumnSpacing(0.0);
            InformationPanel().Margin(
                velocitycopy::ui::token_thickness(L"ExpandedSectionMargin", Thickness{4.0}));
        }
    }

    const float measure_width = static_cast<float>(target_width);
    TransferSurface().InvalidateMeasure();
    TransferSurface().Measure({measure_width, std::numeric_limits<float>::infinity()});
    const double normal_height = TransferSurface().DesiredSize().Height;
    double notice_height = 0.0;
    if (ErrorBar().IsOpen()) {
        ErrorBar().Measure({measure_width, std::numeric_limits<float>::infinity()});
        notice_height = ErrorBar().DesiredSize().Height;
    }

    if (!expanded_) {
        ResizeWindow(
            static_cast<int>(std::ceil(target_width)),
            static_cast<int>(std::ceil(normal_height + notice_height)),
            preserve_position);
        return;
    }

    const double queue_min_height = velocitycopy::ui::token_double(L"QueueExpandedMinHeight", 176);
    const double details_min_height = velocitycopy::ui::token_double(L"DetailsExpandedMinHeight", 128);
    const double expanded_max_height = velocitycopy::ui::token_double(L"QueueExpandedMaxHeight", 340);
    const double available_expanded_height =
        (std::max)(1.0, velocitycopy::ui::layout::client_work_extent(
            work_height_epx, work_margin, frame_height_epx) - normal_height - notice_height);
    const double expanded_height_cap = (std::max)(
        1.0, (std::min)(expanded_max_height, available_expanded_height));
    ExpandedViewport().MaxHeight(expanded_height_cap);
    const auto expanded_padding = ExpandedRegion().Padding();
    const double expanded_column_spacing =
        velocitycopy::ui::token_double(L"ExpandedColumnSpacing", 8);
    const double expanded_content_width = (std::max)(
        1.0, target_width - expanded_padding.Left - expanded_padding.Right);
    const double panel_width = expanded_layout_mode_ == ExpandedLayoutMode::ThreeColumn
        ? (std::max)(1.0, (expanded_content_width - expanded_column_spacing) / 2.0)
        : expanded_content_width;

    // Information carries the speed graph; it is the only measured details panel.
    InformationPanel().Measure({
        static_cast<float>(panel_width), std::numeric_limits<float>::infinity()});
    const double information_height = InformationPanel().DesiredSize().Height;

    // Measure only bounded chrome, never the pending ListView at infinite height.
    const auto frame_padding = QueueFrame().Padding();
    const auto frame_border = QueueFrame().BorderThickness();
    const auto queue_margin = QueuePanel().Margin();
    const auto list_margin = QueueList().Margin();
    const double queue_chrome_width = frame_padding.Left + frame_padding.Right +
        frame_border.Left + frame_border.Right + queue_margin.Left + queue_margin.Right;
    const float queue_inner_width = static_cast<float>((std::max)(1.0, panel_width - queue_chrome_width));
    QueueHeaderBorder().Measure({queue_inner_width, std::numeric_limits<float>::infinity()});
    ActiveQueuePanel().Measure({queue_inner_width, std::numeric_limits<float>::infinity()});
    const double queue_chrome_height = QueueHeaderBorder().DesiredSize().Height +
        ActiveQueuePanel().DesiredSize().Height + frame_padding.Top + frame_padding.Bottom +
        frame_border.Top + frame_border.Bottom + queue_margin.Top + queue_margin.Bottom +
        list_margin.Top + list_margin.Bottom;
    const auto height = velocitycopy::ui::layout::expanded_height(
        queue_min_height, queue_chrome_height,
        velocitycopy::ui::token_double(L"QueuePendingMinHeight", 80),
        (std::max)(details_min_height, information_height),
        expanded_padding.Top + expanded_padding.Bottom, expanded_height_cap,
        expanded_layout_mode_ == ExpandedLayoutMode::ThreeColumn);
    ExpandedRow0().Height(GridLength{height.queue_height, GridUnitType::Pixel});
    if (expanded_layout_mode_ == ExpandedLayoutMode::Narrow) {
        ExpandedRow1().Height(GridLength{1.0, GridUnitType::Auto});
    }
    ExpandedViewport().VerticalScrollMode(height.scrolls ? ScrollMode::Auto : ScrollMode::Disabled);
    ExpandedViewport().VerticalScrollBarVisibility(height.scrolls ? ScrollBarVisibility::Auto : ScrollBarVisibility::Disabled);
    ExpandedViewport().IsTabStop(height.scrolls);

    ResizeWindow(
        static_cast<int>(std::ceil(target_width)),
        static_cast<int>(std::ceil(normal_height + notice_height + height.viewport_height)),
        preserve_position);
    RootGrid().UpdateLayout();
}

void MainWindow::SetProgressFraction(const double fraction) {
    const double progress_fraction = (std::clamp)(fraction, 0.0, 1.0);
    const double percent = progress_fraction * 100.0;
    TransferProgress().Value(percent);
    ProgressPercentText().Text(FormatProgressPercent(progress_fraction));
    taskbar_fraction_ = progress_fraction;
    RefreshTaskbarProgress();
}

void MainWindow::SetTaskbarState(const TBPFLAG state) noexcept {
    taskbar_state_ = state;
    RefreshTaskbarProgress();
}

void MainWindow::RefreshWindowTitle() noexcept {
    // Several copies show up as separate taskbar/Alt+Tab entries; name each
    // by its progress and destination folder so they can be told apart.
    try {
        std::wstring title = L"VelocityCopy";
        if (taskbar_state_ != TBPF_NOPROGRESS && !active_destination_.empty()) {
            auto folder = active_destination_.filename().wstring();
            if (folder.empty()) folder = active_destination_.wstring();
            title = taskbar_state_ == TBPF_INDETERMINATE
                ? std::format(L"{} \u2014 VelocityCopy", folder)
                : std::format(L"{} \u00B7 {} \u2014 VelocityCopy", FormatProgressPercent(taskbar_fraction_).c_str(), folder);
        }
        if (title == window_title_) return;
        window_title_ = title;
        Title(hstring(title));
    } catch (...) {
    }
}

void MainWindow::RefreshTaskbarProgress() noexcept {
    RefreshWindowTitle();
    if (hwnd_ == nullptr) return;
    if (!taskbar_) {
        // Explorer may be temporarily unavailable at startup. Retry with a
        // bounded cadence instead of permanently losing taskbar progress.
        const auto now = GetTickCount64();
        if (now < next_taskbar_attempt_tick_) return;
        next_taskbar_attempt_tick_ = now + 30000;
        if (FAILED(CoCreateInstance(__uuidof(TaskbarList), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(taskbar_.put()))) ||
            FAILED(taskbar_->HrInit())) {
            taskbar_ = nullptr;
            return;
        }
    }
    const auto state_result = taskbar_->SetProgressState(hwnd_, taskbar_state_);
    if (FAILED(state_result)) {
        // Explorer can restart after a successful HrInit. Drop the stale COM
        // interface and let the bounded initialization path reconnect.
        taskbar_ = nullptr;
        next_taskbar_attempt_tick_ = GetTickCount64() + 30000;
        return;
    }
    if (taskbar_state_ != TBPF_NOPROGRESS && taskbar_state_ != TBPF_INDETERMINATE) {
        constexpr ULONGLONG kScale = 10000;
        const auto fraction = (std::clamp)(taskbar_fraction_, 0.0, 1.0);
        if (FAILED(taskbar_->SetProgressValue(
                hwnd_, static_cast<ULONGLONG>(fraction * kScale), kScale))) {
            taskbar_ = nullptr;
            next_taskbar_attempt_tick_ = GetTickCount64() + 30000;
        }
    }
}

hstring MainWindow::FormatProgressPercent(const double fraction) {
    const double clamped = (std::clamp)(fraction, 0.0, 1.0);
    const double percent = clamped * 100.0;
    if (clamped > 0.0 && percent < 0.1) return hstring(L"<0.1%");
    if (percent > 0.0 && percent < 10.0) return hstring(std::format(L"{:.1f}%", percent));
    return hstring(std::format(L"{:.0f}%", percent));
}

void MainWindow::OnDragEnter(IInspectable const&, DragEventArgs const& args) {
    if (queue_drag_active_) return;
    args.AcceptedOperation(
        accepts_active_transfer_drop(active_destination_, execution_control_, live_plan_, args)
            ? DataPackageOperation::Copy
            : DataPackageOperation::None);
}

void MainWindow::OnDragOver(IInspectable const&, DragEventArgs const& args) {
    if (queue_drag_active_) return;
    args.AcceptedOperation(
        accepts_active_transfer_drop(active_destination_, execution_control_, live_plan_, args)
            ? DataPackageOperation::Copy
            : DataPackageOperation::None);
}

void MainWindow::OnDrop(IInspectable const&, DragEventArgs const& args) {
    if (queue_drag_active_) return;
    if (!accepts_active_transfer_drop(active_destination_, execution_control_, live_plan_, args)) {
        args.AcceptedOperation(DataPackageOperation::None);
        return;
    }

    args.AcceptedOperation(DataPackageOperation::Copy);
    args.Handled(true);
    HandleDropAsync(args);
}

fire_and_forget MainWindow::HandleDropAsync(DragEventArgs args) {
    auto lifetime = get_strong();
    auto deferral = args.GetDeferral();
    const auto target_gate = append_gate_;
    const auto target_operation = active_operation_;
    try {
        const auto target_destination = active_destination_;
        auto target_is_current = [&]() {
            return target_gate && append_gate_ == target_gate && !tray_exit_requested_ &&
                !cancel_requested_.load(std::memory_order_relaxed) &&
                active_destination_ == target_destination && active_operation_ == target_operation &&
                (execution_control_ || live_plan_);
        };
        if (active_destination_.empty() || (!execution_control_ && !live_plan_)) {
            deferral.Complete();
            co_return;
        }

        auto storage_items = co_await args.DataView().GetStorageItemsAsync();
        if (!target_is_current()) {
            args.AcceptedOperation(DataPackageOperation::None);
            deferral.Complete();
            co_return;
        }
        std::vector<std::filesystem::path> sources;
        sources.reserve(storage_items.Size());
        for (auto const& item : storage_items) {
            const auto path = item.Path();
            if (!path.empty()) {
                sources.emplace_back(path.c_str());
            }
        }
        if (sources.empty()) {
            deferral.Complete();
            co_return;
        }

        velocitycopy::CopyJob job{};
        job.id = next_job_id_++;
        job.sources = std::move(sources);
        job.destination = target_destination;
        job.operation = target_operation;
        AppendTransfer(std::move(job));
        deferral.Complete();
    } catch (...) {
        deferral.Complete();
        args.AcceptedOperation(DataPackageOperation::None);
        if (target_gate && append_gate_ == target_gate && !tray_exit_requested_ &&
            !cancel_requested_.load(std::memory_order_relaxed)) ShowError();
    }
}

void MainWindow::ApplyTransferVisualState(const TransferVisualState state) noexcept {
    try {
        auto icon = CurrentItemIcon();
        switch (state) {
        case TransferVisualState::Warning:
            icon.Glyph(L"\xE7BA");
            velocitycopy::ui::apply_icon_style(icon, L"WarningIconStyle");
            break;
        case TransferVisualState::Error:
            SetTaskbarState(TBPF_ERROR);
            icon.Glyph(L"\xEB90");
            velocitycopy::ui::apply_icon_style(icon, L"ErrorIconStyle");
            break;
        case TransferVisualState::Active:
        default:
            icon.Glyph(L"\xE8A5");
            velocitycopy::ui::apply_icon_style(icon, L"AccentIconStyle");
            break;
        }
    } catch (...) {
        OutputDebugStringW(L"VelocityCopy: ApplyTransferVisualState failed\n");
    }
}

void MainWindow::ResetTransferSurface() {
    ResetPerformanceHistory();
    ApplyTransferVisualState(TransferVisualState::Active);
    TransferProgress().ShowPaused(false);
    TransferProgress().ShowError(false);
    TransferBytesText().Text(L"");
    TransferFilesText().Text(L"");
    SourcePathText().Text(L"");
    DestinationPathText().Text(L"");
    ToolTipService::SetToolTip(SourcePathText(), nullptr);
    ToolTipService::SetToolTip(DestinationPathText(), nullptr);
    ErrorBar().IsOpen(false);
    ErrorBar().Title(L"");
    ErrorBar().Message(L"");
}

void MainWindow::EnsureDetailsLoaded() {
    if (ExpandedViewport()) return;

    const auto panel_template = DetailsHost().Resources().Lookup(
        box_value(L"ExpandedDetailsTemplate")).as<DataTemplate>();
    const auto viewport = panel_template.LoadContent().as<ScrollViewer>();
    const auto region = viewport.Content().as<Grid>();
    expanded_region_ = region;
    expanded_row0_ = viewport.FindName(L"ExpandedRow0").as<winrt::Microsoft::UI::Xaml::Controls::RowDefinition>();
    expanded_row1_ = viewport.FindName(L"ExpandedRow1").as<winrt::Microsoft::UI::Xaml::Controls::RowDefinition>();
    expanded_row2_ = viewport.FindName(L"ExpandedRow2").as<winrt::Microsoft::UI::Xaml::Controls::RowDefinition>();
    expanded_column0_ = viewport.FindName(L"ExpandedColumn0").as<winrt::Microsoft::UI::Xaml::Controls::ColumnDefinition>();
    expanded_column1_ = viewport.FindName(L"ExpandedColumn1").as<winrt::Microsoft::UI::Xaml::Controls::ColumnDefinition>();
    expanded_column2_ = viewport.FindName(L"ExpandedColumn2").as<winrt::Microsoft::UI::Xaml::Controls::ColumnDefinition>();
    queue_panel_ = viewport.FindName(L"QueuePanel").as<winrt::Microsoft::UI::Xaml::Controls::Grid>();
    queue_frame_ = viewport.FindName(L"QueueFrame").as<winrt::Microsoft::UI::Xaml::Controls::Border>();
    queue_header_border_ = viewport.FindName(L"QueueHeaderBorder").as<winrt::Microsoft::UI::Xaml::Controls::Border>();
    queue_section_icon_ = viewport.FindName(L"QueueSectionIcon").as<winrt::Microsoft::UI::Xaml::Controls::FontIcon>();
    queue_previous_page_button_ = viewport.FindName(L"QueuePreviousPageButton").as<winrt::Microsoft::UI::Xaml::Controls::Button>();
    queue_count_text_ = viewport.FindName(L"QueueCountText").as<winrt::Microsoft::UI::Xaml::Controls::TextBlock>();
    queue_next_page_button_ = viewport.FindName(L"QueueNextPageButton").as<winrt::Microsoft::UI::Xaml::Controls::Button>();
    queue_move_up_button_host_ = viewport.FindName(L"QueueMoveUpButtonHost").as<winrt::Microsoft::UI::Xaml::Controls::Grid>();
    queue_move_up_button_ = viewport.FindName(L"QueueMoveUpButton").as<winrt::Microsoft::UI::Xaml::Controls::Button>();
    queue_move_down_button_host_ = viewport.FindName(L"QueueMoveDownButtonHost").as<winrt::Microsoft::UI::Xaml::Controls::Grid>();
    queue_move_down_button_ = viewport.FindName(L"QueueMoveDownButton").as<winrt::Microsoft::UI::Xaml::Controls::Button>();
    queue_remove_button_host_ = viewport.FindName(L"QueueRemoveButtonHost").as<winrt::Microsoft::UI::Xaml::Controls::Grid>();
    queue_remove_button_ = viewport.FindName(L"QueueRemoveButton").as<winrt::Microsoft::UI::Xaml::Controls::Button>();
    active_queue_panel_ = viewport.FindName(L"ActiveQueuePanel").as<winrt::Microsoft::UI::Xaml::Controls::StackPanel>();
    active_queue_heading_ = viewport.FindName(L"ActiveQueueHeading").as<winrt::Microsoft::UI::Xaml::Controls::TextBlock>();
    active_queue_rows_ = viewport.FindName(L"ActiveQueueRows").as<winrt::Microsoft::UI::Xaml::Controls::StackPanel>();
    queue_list_ = viewport.FindName(L"QueueList").as<winrt::Microsoft::UI::Xaml::Controls::ListView>();
    details_viewport_ = viewport.FindName(L"DetailsViewport").as<winrt::Microsoft::UI::Xaml::Controls::Grid>();
    information_panel_ = viewport.FindName(L"InformationPanel").as<winrt::Microsoft::UI::Xaml::Controls::Grid>();
    strategy_summary_text_ = viewport.FindName(L"StrategySummaryText").as<winrt::Microsoft::UI::Xaml::Controls::TextBlock>();
    performance_scale_column_ = viewport.FindName(L"PerformanceScaleColumn").as<winrt::Microsoft::UI::Xaml::Controls::ColumnDefinition>();
    performance_scale_labels_ = viewport.FindName(L"PerformanceScaleLabels").as<winrt::Microsoft::UI::Xaml::Controls::Grid>();
    performance_scale_max_text_ = viewport.FindName(L"PerformanceScaleMaxText").as<winrt::Microsoft::UI::Xaml::Controls::TextBlock>();
    performance_scale_mid_text_ = viewport.FindName(L"PerformanceScaleMidText").as<winrt::Microsoft::UI::Xaml::Controls::TextBlock>();
    performance_scale_zero_text_ = viewport.FindName(L"PerformanceScaleZeroText").as<winrt::Microsoft::UI::Xaml::Controls::TextBlock>();
    performance_graph_ = viewport.FindName(L"PerformanceGraph").as<winrt::Microsoft::UI::Xaml::Controls::Canvas>();
    performance_graph_area_ = viewport.FindName(L"PerformanceGraphArea").as<winrt::Microsoft::UI::Xaml::Shapes::Polygon>();
    performance_graph_line_ = viewport.FindName(L"PerformanceGraphLine").as<winrt::Microsoft::UI::Xaml::Shapes::Polyline>();

    QueuePreviousPageButton().Click({this, &MainWindow::OnQueuePreviousPageClick});
    QueueNextPageButton().Click({this, &MainWindow::OnQueueNextPageClick});
    QueueMoveUpButton().Click({this, &MainWindow::OnQueueMoveUpClick});
    QueueMoveDownButton().Click({this, &MainWindow::OnQueueMoveDownClick});
    QueueRemoveButton().Click({this, &MainWindow::OnQueueRemoveClick});
    QueueList().SelectionChanged({this, &MainWindow::OnQueueSelectionChanged});
    QueueList().KeyDown({this, &MainWindow::OnQueueKeyDown});
    QueueList().DragItemsStarting({this, &MainWindow::OnQueueDragItemsStarting});
    QueueList().DragItemsCompleted({this, &MainWindow::OnQueueDragItemsCompleted});

    // ListView handles the mouse wheel internally. handledEventsToo lets
    // Queue hand a wheel detent to the outer Narrow viewport only after the
    // internal list reaches its boundary.
    QueueList().AddHandler(
        UIElement::PointerWheelChangedEvent(),
        box_value(Microsoft::UI::Xaml::Input::PointerEventHandler{
            this, &MainWindow::OnQueuePointerWheelChanged}),
        true);
    ActiveQueuePanel().SizeChanged([weak = get_weak()](IInspectable const&, SizeChangedEventArgs const& args) {
        if (auto self = weak.get(); self && self->expanded_ &&
            std::abs(args.NewSize().Height - args.PreviousSize().Height) > 0.5f) {
            self->ResizeWindowToContent();
        }
    });
    PerformanceGraph().SizeChanged([weak = get_weak()](IInspectable const&, SizeChangedEventArgs const&) {
        if (auto self = weak.get()) self->UpdatePerformanceGraph();
    });
    DetailsHost().Children().Append(viewport);
    expanded_viewport_ = viewport;
    SetStrategySummary(strategy_summary_);
    UpdatePerformanceAxisWidth();

    try {
        const auto move_up = velocitycopy::localization::get_string(L"ActionMoveUp");
        const auto move_down = velocitycopy::localization::get_string(L"ActionMoveDown");
        const auto remove = velocitycopy::localization::get_string(L"ActionRemove");
        ToolTipService::SetToolTip(QueueMoveUpButtonHost(), box_value(move_up));
        ToolTipService::SetToolTip(QueueMoveDownButtonHost(), box_value(move_down));
        ToolTipService::SetToolTip(QueueRemoveButtonHost(), box_value(remove));
        Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(QueueMoveUpButton(), move_up);
        Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(QueueMoveDownButton(), move_down);
        Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(QueueRemoveButton(), remove);
    } catch (...) {
        OutputDebugStringW(L"VelocityCopy: Details localization failed\n");
    }
}

void MainWindow::SetStrategySummary(hstring const& summary) {
    strategy_summary_ = summary;
    if (!ExpandedViewport()) return;
    StrategySummaryText().Text(summary);
    StrategySummaryText().Visibility(summary.empty() ? Visibility::Collapsed : Visibility::Visible);
}

void MainWindow::SetExpanded(const bool expanded) {
    if (expanded) EnsureDetailsLoaded();
    expanded_ = expanded;
    if (ExpandedViewport()) {
        ExpandedRegion().Visibility(expanded ? Visibility::Visible : Visibility::Collapsed);
    }
    try {
        const auto details_label = velocitycopy::localization::get_string(
            expanded ? L"ActionHideDetails" : L"ActionShowDetails");
        const auto details_button_label = expanded
            ? details_label
            : velocitycopy::localization::get_string(L"ActionDetails");
        DetailsButtonText().Text(details_button_label);
        DetailsChevronIcon().Glyph(expanded ? L"\uE70E" : L"\uE70D");
        ToolTipService::SetToolTip(DetailsButton(), box_value(details_label));
        Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(DetailsButton(), details_label);
    } catch (...) {
        OutputDebugStringW(L"VelocityCopy: SetExpanded failed\\n");
    }
    if (expanded) RefreshQueue();
    ResizeWindowToContent();
    ScheduleTelemetryGeometryProbe();
}
void MainWindow::OnDetailsClick(IInspectable const&, RoutedEventArgs const&) {
    SetExpanded(!expanded_);
    if (expanded_) {
        UpdatePerformanceGraph();
    }
}

void MainWindow::ResetPerformanceHistory() noexcept {
    last_performance_sample_ms_ = 0;
    performance_speed_samples_.clear();
    performance_scale_state_ = {};
    performance_graph_dirty_ = true;
    UpdatePerformanceGraph();
}

void MainWindow::ObservePerformanceSample(const double bytes_per_second) {
    if (performance_sampling_state_ != PerformanceSamplingState::Copying) return;
    const auto now = GetTickCount64();
    if (last_performance_sample_ms_ != 0 && now - last_performance_sample_ms_ < 500) return;
    last_performance_sample_ms_ = now;
    performance_speed_samples_.push_back(
        std::isfinite(bytes_per_second) && bytes_per_second > 0.0 ? bytes_per_second : 0.0);
    while (performance_speed_samples_.size() > 60) performance_speed_samples_.pop_front();

    const std::vector<double> samples(performance_speed_samples_.begin(), performance_speed_samples_.end());
    const auto stats = velocitycopy::ui::performance_window_stats(samples);
    if (stats.scale_reference_ready) {
        (void)velocitycopy::ui::update_performance_scale(
            performance_scale_state_, stats.scale_reference_bytes_per_second);
    }

    performance_graph_dirty_ = true;
    UpdatePerformanceGraph();
}

void MainWindow::UpdatePerformanceAxisWidth() {
    if (!ExpandedViewport()) return;
    try {
        auto label = PerformanceScaleMaxText();
        const auto previous_text = label.Text();
        label.Text(L"1000 MiB/s");
        label.Measure({std::numeric_limits<float>::infinity(), std::numeric_limits<float>::infinity()});
        const double measured_width = label.DesiredSize().Width;
        label.Text(previous_text);
        const auto axis_margin = PerformanceScaleLabels().Margin();
        const double required_width = measured_width + axis_margin.Left + axis_margin.Right;
        const double token_min_width = velocitycopy::ui::token_double(L"PerformanceAxisLabelMinWidth", 88.0);
        PerformanceScaleColumn().MinWidth((std::max)(token_min_width, required_width));
    } catch (...) {
        OutputDebugStringW(L"VelocityCopy: UpdatePerformanceAxisWidth failed\\n");
    }
}

void MainWindow::UpdatePerformanceGraph() {
    if (!expanded_) return;
    try {
        auto canvas = PerformanceGraph();
        const double width = canvas.ActualWidth();
        const double height = canvas.ActualHeight();
        if (width <= 0.0 || height <= 0.0) return;
        if (!performance_graph_dirty_ && width == performance_graph_width_ &&
            height == performance_graph_height_) return;

        const auto mark_rendered = [&] {
            performance_graph_width_ = width;
            performance_graph_height_ = height;
            performance_graph_dirty_ = false;
        };

        if (performance_speed_samples_.empty()) {
            PerformanceGraphLine().Points(PointCollection{});
            PerformanceGraphArea().Points(PointCollection{});
            constexpr double mib = 1024.0 * 1024.0;
            PerformanceScaleMaxText().Text(FormatPerformanceScaleSpeed(mib, mib));
            PerformanceScaleMidText().Text(FormatPerformanceScaleSpeed(mib / 2.0, mib));
            PerformanceScaleZeroText().Text(FormatPerformanceScaleSpeed(0.0, mib));
            mark_rendered();
            return;
        }

        constexpr double sample_capacity = 60.0;
        const auto scale = velocitycopy::ui::current_performance_scale(performance_scale_state_);
        const double scale_max = scale.ceiling_bytes_per_second;
        PerformanceScaleMaxText().Text(FormatPerformanceScaleSpeed(scale_max, scale.unit_bytes));
        PerformanceScaleMidText().Text(FormatPerformanceScaleSpeed(scale_max / 2.0, scale.unit_bytes));
        PerformanceScaleZeroText().Text(FormatPerformanceScaleSpeed(0.0, scale.unit_bytes));

        const double stroke_thickness = PerformanceGraphLine().StrokeThickness();
        const double stroke_inset = stroke_thickness / 2.0;
        const double baseline = height - stroke_inset;
        const double plot_height = (std::max)(1.0, height - stroke_thickness);
        const double slot = width / (sample_capacity - 1.0);
        const double first_x = (std::max)(
            0.0, width - slot * static_cast<double>(performance_speed_samples_.size() - 1));

        PointCollection line_points;
        PointCollection area_points;
        area_points.Append({static_cast<float>(first_x), static_cast<float>(baseline)});
        std::size_t index = 0;
        for (const double sample : performance_speed_samples_) {
            const double x = first_x + static_cast<double>(index) * slot;
            const double normalized = (std::clamp)(sample / scale_max, 0.0, 1.0);
            const double y = baseline - normalized * plot_height;
            const Point point{static_cast<float>(x), static_cast<float>(y)};
            line_points.Append(point);
            area_points.Append(point);
            ++index;
        }
        const double last_x = first_x + static_cast<double>(performance_speed_samples_.size() - 1) * slot;
        area_points.Append({static_cast<float>(last_x), static_cast<float>(baseline)});

        PerformanceGraphLine().Points(line_points);
        PerformanceGraphArea().Points(area_points);
        mark_rendered();
    } catch (...) {
        OutputDebugStringW(L"VelocityCopy: UpdatePerformanceGraph failed\n");
    }
}

void MainWindow::ShowNotice(
    InfoBarSeverity const severity,
    hstring const& title,
    hstring const& message,
    const bool update_transfer_state) {
    // Each caller owns the current notice action; never retain a stale handler.
    ErrorBar().ActionButton(nullptr);
    if (update_transfer_state) {
        TransferProgress().ShowError(severity == InfoBarSeverity::Error);
        if (severity == InfoBarSeverity::Error) {
            ApplyTransferVisualState(TransferVisualState::Error);
        } else if (severity == InfoBarSeverity::Warning) {
            ApplyTransferVisualState(TransferVisualState::Warning);
        } else if (severity == InfoBarSeverity::Success) {
            ApplyTransferVisualState(TransferVisualState::Active);
        }
    }
    ErrorBar().Severity(severity);
    ErrorBar().Title(title);
    ErrorBar().Message(message);
    ErrorBar().IsOpen(true);
    ResizeWindowToContent();
    // A notice inside a hidden or minimized window is never seen.
    if (severity == InfoBarSeverity::Error || severity == InfoBarSeverity::Warning) RequestAttention();

    auto weak = get_weak();
    (void)dispatcher_.TryEnqueue([weak]() {
        if (auto self = weak.get(); self && self->ErrorBar().IsOpen()) {
            self->ResizeWindowToContent();
        }
    });
}

void MainWindow::ShowError(hstring const& message) {
    hstring title;
    try {
        title = velocitycopy::localization::get_string(L"StatusFailed");
    } catch (...) {
    }
    ShowNotice(InfoBarSeverity::Error, title, message);
}

hstring MainWindow::FormatFailureReason(const std::int32_t native_code) {
    if (native_code == 0) {
        return {};
    }

    DWORD message_code = static_cast<DWORD>(native_code);
    const HRESULT hr = static_cast<HRESULT>(native_code);
    if (HRESULT_FACILITY(hr) == FACILITY_WIN32) {
        message_code = HRESULT_CODE(hr);
    }

    wchar_t* message_buffer = nullptr;
    const DWORD length = FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr,
        message_code,
        MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        reinterpret_cast<wchar_t*>(&message_buffer),
        0,
        nullptr);

    if (length != 0 && message_buffer != nullptr) {
        std::wstring message(message_buffer, length);
        LocalFree(message_buffer);
        while (!message.empty() && (message.back() == L'\r' || message.back() == L'\n' || message.back() == L' ' || message.back() == L'\t')) {
            message.pop_back();
        }
        if (!message.empty()) {
            // Online-only OneDrive/cloud files need the provider to download them
            // for this app; Windows lets users block that per app.
            if (HRESULT_FACILITY(hr) == FACILITY_WIN32) {
                switch (HRESULT_CODE(hr)) {
                case ERROR_CLOUD_FILE_PROVIDER_NOT_RUNNING:
                case ERROR_CLOUD_FILE_NETWORK_UNAVAILABLE:
                case ERROR_CLOUD_FILE_REQUEST_ABORTED:
                case ERROR_CLOUD_FILE_ACCESS_DENIED:
                case ERROR_CLOUD_FILE_REQUEST_TIMEOUT:
                    try {
                        message.append(L" ");
                        message.append(velocitycopy::localization::get_string(L"CloudFileHint").c_str());
                    } catch (...) {
                    }
                    break;
                default:
                    break;
                }
            }
            return hstring(message);
        }
    } else if (message_buffer != nullptr) {
        LocalFree(message_buffer);
    }

    return hstring(std::format(L"0x{:08X}", static_cast<std::uint32_t>(native_code)));
}

namespace {

hstring format_speed_value(const double bytes_per_second) {
    constexpr double kib = 1024.0;
    constexpr double mib = 1024.0 * 1024.0;
    constexpr double gib = 1024.0 * 1024.0 * 1024.0;
    if (bytes_per_second <= 0.0 || !std::isfinite(bytes_per_second)) {
        return hstring(L"—");
    }
    if (bytes_per_second >= gib) return hstring(std::format(L"{:.2f} GiB/s", bytes_per_second / gib));
    if (bytes_per_second >= mib) return hstring(std::format(L"{:.1f} MiB/s", bytes_per_second / mib));
    return hstring(std::format(L"{:.0f} KiB/s", bytes_per_second / kib));
}
}

hstring MainWindow::FormatSpeed(const double bytes_per_second) {
    return format_speed_value(bytes_per_second);
}

hstring MainWindow::FormatPerformanceScaleSpeed(
    const double bytes_per_second,
    const double unit_bytes) {
    constexpr double mib = 1024.0 * 1024.0;
    constexpr double gib = 1024.0 * 1024.0 * 1024.0;
    const double safe_unit = unit_bytes >= gib ? gib : mib;
    const double value = std::isfinite(bytes_per_second) && bytes_per_second > 0.0
        ? bytes_per_second / safe_unit
        : 0.0;
    auto text = std::format(L"{:.2f}", value);
    while (text.size() > 1 && text.back() == L'0') text.pop_back();
    if (!text.empty() && text.back() == L'.') text.pop_back();
    return hstring(text + (safe_unit >= gib ? L" GiB/s" : L" MiB/s"));
}

hstring MainWindow::FormatBytes(const std::uint64_t bytes) {
    constexpr double kib = 1024.0;
    constexpr double mib = 1024.0 * 1024.0;
    constexpr double gib = 1024.0 * 1024.0 * 1024.0;
    const double value = static_cast<double>(bytes);
    if (value >= gib) return hstring(std::format(L"{:.2f} GiB", value / gib));
    if (value >= mib) return hstring(std::format(L"{:.1f} MiB", value / mib));
    if (value >= kib) return hstring(std::format(L"{:.0f} KiB", value / kib));
    return hstring(std::format(L"{} B", bytes));
}

hstring MainWindow::FormatEta(const double seconds) {
    if (seconds <= 0.0 || !std::isfinite(seconds)) {
        return hstring(L"—");
    }
    const auto rounded = static_cast<std::uint64_t>(seconds + 0.5);
    const auto minutes = rounded / 60;
    const auto remaining = rounded % 60;
    if (minutes >= 60) {
        return hstring(std::format(L"{} h {:02} m", minutes / 60, minutes % 60));
    }
    if (minutes == 0) {
        return hstring(std::format(L"{} s", remaining));
    }
    return hstring(std::format(L"{} m {} s", minutes, remaining));
}

} // namespace winrt::VelocityCopyUI::implementation

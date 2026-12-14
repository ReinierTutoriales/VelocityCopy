#pragma once

#include "MainWindow.g.h"

#include "velocitycopy/app_storage.hpp"
#include "velocitycopy/destination_space.hpp"
#include "velocitycopy/elevation.hpp"
#include "velocitycopy/execution_control.hpp"
#include "velocitycopy/job_executor.hpp"
#include "velocitycopy/job_planner.hpp"
#include "velocitycopy/job_planning_worker.hpp"
#include "velocitycopy/live_copy_plan.hpp"
#include "velocitycopy/queue_archive.hpp"
#include "velocitycopy/shell_request.hpp"
#include "velocitycopy/shell_session.hpp"
#include "velocitycopy/transfer_router.hpp"
#include "velocitycopy/ui_snapshot.hpp"
#include "DecisionSurface.h"
#include "PerformanceGraphScale.h"

#include <chrono>
#include <condition_variable>
#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <utility>
#include <variant>
#include <winrt/Microsoft.UI.Xaml.Controls.h>
#include <winrt/Microsoft.UI.Xaml.Shapes.h>
#include <winrt/Windows.UI.ViewManagement.h>
#include <shobjidl_core.h>

namespace winrt::VelocityCopyUI::implementation {
// A session interrupted by Stop or by a destination conflict. The two are
// mutually exclusive; stop_requested_ stays separate because it is a
// transition in progress, not an interrupted state.
enum class InterruptedSessionState : std::uint8_t { None, Stopped, Conflict, Decision };
enum class PerformanceSamplingState : std::uint8_t { Idle, Planning, Copying, Paused, Stopped, Cancelling, Conflict };
enum class ExpandedLayoutMode : std::uint8_t { ThreeColumn, Narrow };
enum class TransferVisualState : std::uint8_t { Active, Warning, Error };

struct MainWindow : MainWindowT<MainWindow> {
    MainWindow();
    ~MainWindow();

    void ShowFromTray();
    // Brings a hidden or minimized window back and flashes its taskbar
    // button when Windows keeps the foreground elsewhere.
    void RequestAttention() noexcept;
    void OfferRecoveryIfIdle();
    void ShowRequestError();
    void RequestAppExit() noexcept;
    // Elevated instance: runs the work an unelevated window handed over.
    void RunElevatedHandoff(std::filesystem::path path, std::wstring sha256);
    [[nodiscard]] bool HasActiveTransfer() const noexcept;
    [[nodiscard]] std::uint64_t WindowId() const noexcept { return window_id_; }
    [[nodiscard]] const std::wstring& SessionId() const noexcept { return session_id_; }
    void StartTransfer(velocitycopy::CopyJob job, velocitycopy::StorageKey destination_key = {}, velocitycopy::StorageKey source_key = {});
    void AppendTransfer(velocitycopy::CopyJob job);
    void EnqueueTransfer(velocitycopy::CopyJob job, velocitycopy::StorageKey destination_key = {}, velocitycopy::StorageKey source_key = {});
    [[nodiscard]] std::optional<velocitycopy::ActiveSession> SessionSnapshot();
    [[nodiscard]] bool IsVisibleForRouting() const noexcept;
    [[nodiscard]] HWND NativeOwner() const noexcept { return hwnd_; }
    [[nodiscard]] bool IsClosing() const noexcept { return tray_exit_requested_ || session_ending_; }
    void MoveNativeWindow(int x, int y) noexcept;
    winrt::Windows::Foundation::IAsyncOperation<std::uint32_t> RequestDecisionAsync(velocitycopy::ui::DecisionOptions options);
    void OnDragEnter(IInspectable const&, Microsoft::UI::Xaml::DragEventArgs const&);
    void OnDragOver(IInspectable const&, Microsoft::UI::Xaml::DragEventArgs const&);
    void OnDrop(IInspectable const&, Microsoft::UI::Xaml::DragEventArgs const&);
    void OnPauseClick(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
    void OnSkipClick(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
    void OnStopClick(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
    void OnCancelClick(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
    void OnDetailsClick(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);

    void OnSaveQueueClick(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
    void OnLoadQueueClick(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
    void OnMenuStopClick(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
    void OnAboutClick(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
    void OnQueuePreviousPageClick(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
    void OnQueueNextPageClick(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
    void OnQueueMoveUpClick(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
    void OnQueueMoveDownClick(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
    void OnQueueRemoveClick(IInspectable const&, Microsoft::UI::Xaml::RoutedEventArgs const&);
    void OnQueueSelectionChanged(IInspectable const&, Microsoft::UI::Xaml::Controls::SelectionChangedEventArgs const&);
    void OnQueueKeyDown(IInspectable const&, Microsoft::UI::Xaml::Input::KeyRoutedEventArgs const&);
    void OnQueuePointerWheelChanged(IInspectable const&, Microsoft::UI::Xaml::Input::PointerRoutedEventArgs const&);
    void OnQueueDragItemsStarting(
        IInspectable const&,
        Microsoft::UI::Xaml::Controls::DragItemsStartingEventArgs const&);
    void OnQueueDragItemsCompleted(
        Microsoft::UI::Xaml::Controls::ListViewBase const&,
        Microsoft::UI::Xaml::Controls::DragItemsCompletedEventArgs const&);

private:
    struct QueuedTransfer {
        velocitycopy::CopyJob job;
        velocitycopy::StorageKey destination;
        velocitycopy::StorageKey source;
    };

    struct ConflictResumeIntent {
        std::uint64_t replace_file_id{};
        velocitycopy::ConflictPolicy policy{velocitycopy::ConflictPolicy::Prompt};
    };

    // A Resume requested while append planning was still running, executed
    // once planning completes. monostate: none pending. StoppedResume carries
    // no data; ConflictResume always carries its intent, so a conflict intent
    // can never exist without a pending request.
    struct StoppedResume {};
    struct ConflictResume {
        ConflictResumeIntent intent;
    };
    using PendingResume = std::variant<std::monostate, StoppedResume, ConflictResume>;

    // Pre-flight answer (low disk space, administrator rights) handed from the
    // UI back to the planning thread, which blocks on it before writing
    // anything. A stop request (Cancel, window teardown) releases the wait as
    // "do not proceed".
    struct PreflightAnswer {
        std::mutex mutex;
        std::condition_variable_any condition;
        std::optional<bool> proceed;

        void set(const bool value) {
            {
                std::lock_guard lock(mutex);
                if (!proceed) proceed = value;
            }
            condition.notify_all();
        }
        [[nodiscard]] bool wait(std::stop_token stop_token) {
            std::unique_lock lock(mutex);
            (void)condition.wait(lock, stop_token, [this] { return proceed.has_value(); });
            return proceed.value_or(false) && !stop_token.stop_requested();
        }
    };

    struct AppendGate {
        struct BoundedCondition {
            explicit BoundedCondition(bool* accepting_state) noexcept
                : accepting(accepting_state) {}

            std::condition_variable_any value;
            bool* accepting{};

            template <typename Lock, typename Predicate>
            bool wait(Lock& lock, const std::stop_token token, Predicate predicate) {
                const bool ready = value.wait_for(
                    lock,
                    token,
                    std::chrono::seconds(8),
                    std::move(predicate));
                if (!ready && accepting != nullptr) {
                    *accepting = false;
                    value.notify_all();
                }
                return ready;
            }

            void notify_all() noexcept {
                value.notify_all();
            }
        };

        std::mutex mutex;
        bool accepting{true};
        BoundedCondition condition{&accepting};
        std::size_t planning_count{};
    };

    winrt::fire_and_forget HandleDropAsync(Microsoft::UI::Xaml::DragEventArgs args);
    winrt::fire_and_forget ShowConflictDialogAsync(velocitycopy::JobResult conflict);
    winrt::fire_and_forget SaveQueueAsync();
    winrt::fire_and_forget LoadQueueAsync();
    winrt::fire_and_forget LoadQueueFromAsync(std::filesystem::path path, std::wstring expected_sha256);
    winrt::fire_and_forget MaybeOfferRecoveryAsync();
    void ShowAboutDialog() noexcept;
    void ConfigureQueuePersistenceMenu();
    void InitializeTrayIntegration();
    void RemoveTrayIntegration() noexcept;
    void HideToTray() noexcept;
    void CancelAndCloseWindow() noexcept;
    void DestroyCompletedWindow() noexcept;
    void RefreshEfficiencyMode() noexcept;
    [[nodiscard]] bool HasActiveWorkForEfficiencyMode() noexcept;
    void PersistRecoveryQueueNoThrow() noexcept;
    void ApplyTitleBarInset() noexcept;
    void PositionInitialWindow() noexcept;
    void OnAppWindowChanged(
        Microsoft::UI::Windowing::AppWindow const&,
        Microsoft::UI::Windowing::AppWindowChangedEventArgs const& args);
    static LRESULT CALLBACK TraySubclassProc(
        HWND hwnd,
        UINT message,
        WPARAM wparam,
        LPARAM lparam,
        UINT_PTR subclass_id,
        DWORD_PTR ref_data);
    void EnqueueAppend(
        velocitycopy::CopyJob job,
        std::shared_ptr<velocitycopy::LiveCopyPlan> target_plan,
        std::shared_ptr<velocitycopy::ExecutionControl> target_control,
        std::shared_ptr<AppendGate> target_gate,
        bool reservation_already_held);
    [[nodiscard]] bool StartCopyPlan(
        velocitycopy::CopyPlan plan,
        std::vector<velocitycopy::SourceRemovalRecovery> source_removals = {});
    void ResumeStoppedCopy();
    void ContinueInterruptedSessionAfterPlanning();
    void ResumeConflictCopy(std::uint64_t replace_file_id, velocitycopy::ConflictPolicy policy = velocitycopy::ConflictPolicy::Prompt);
    void CancelCurrentSession();
    void StartNextQueuedSession();
    [[nodiscard]] velocitycopy::JobResult RunLivePlanSession(
        std::shared_ptr<velocitycopy::LiveCopyPlan> plan,
        std::shared_ptr<velocitycopy::ExecutionControl> control,
        std::shared_ptr<AppendGate> gate,
        std::stop_token stop_token,
        bool publish_plan,
        std::uint64_t replace_file_id = 0,
        velocitycopy::ConflictPolicy conflict_policy = velocitycopy::ConflictPolicy::Prompt,
        bool retry_source_removals = false);
    void PublishLivePlan(std::shared_ptr<velocitycopy::LiveCopyPlan> plan);
    void RefreshQueue(bool force_visual_rebuild = false);
    void RefreshActiveQueue();
    // Applies the compact container style in Narrow mode only; returns true when the style changed
    // (existing containers keep their old style, so the visuals must be rebuilt).
    bool ApplyQueueItemStyle(bool narrow);
    void RefreshQueueCommandState();
    void RefreshExecutionMenuState();
    void RefreshQueueEditCommandState();
    void EnsureDetailsLoaded();
    auto const& ExpandedViewport() const noexcept { return expanded_viewport_; }
    auto const& ExpandedRegion() const noexcept { return expanded_region_; }
    auto const& ExpandedRow0() const noexcept { return expanded_row0_; }
    auto const& ExpandedRow1() const noexcept { return expanded_row1_; }
    auto const& ExpandedRow2() const noexcept { return expanded_row2_; }
    auto const& ExpandedColumn0() const noexcept { return expanded_column0_; }
    auto const& ExpandedColumn1() const noexcept { return expanded_column1_; }
    auto const& ExpandedColumn2() const noexcept { return expanded_column2_; }
    auto const& QueuePanel() const noexcept { return queue_panel_; }
    auto const& QueueFrame() const noexcept { return queue_frame_; }
    auto const& QueueHeaderBorder() const noexcept { return queue_header_border_; }
    auto const& QueueSectionIcon() const noexcept { return queue_section_icon_; }
    auto const& QueuePreviousPageButton() const noexcept { return queue_previous_page_button_; }
    auto const& QueueCountText() const noexcept { return queue_count_text_; }
    auto const& QueueNextPageButton() const noexcept { return queue_next_page_button_; }
    auto const& QueueMoveUpButtonHost() const noexcept { return queue_move_up_button_host_; }
    auto const& QueueMoveUpButton() const noexcept { return queue_move_up_button_; }
    auto const& QueueMoveDownButtonHost() const noexcept { return queue_move_down_button_host_; }
    auto const& QueueMoveDownButton() const noexcept { return queue_move_down_button_; }
    auto const& QueueRemoveButtonHost() const noexcept { return queue_remove_button_host_; }
    auto const& QueueRemoveButton() const noexcept { return queue_remove_button_; }
    auto const& ActiveQueuePanel() const noexcept { return active_queue_panel_; }
    auto const& ActiveQueueHeading() const noexcept { return active_queue_heading_; }
    auto const& ActiveQueueRows() const noexcept { return active_queue_rows_; }
    auto const& QueueList() const noexcept { return queue_list_; }
    auto const& DetailsViewport() const noexcept { return details_viewport_; }
    auto const& InformationPanel() const noexcept { return information_panel_; }
    auto const& StrategySummaryText() const noexcept { return strategy_summary_text_; }
    auto const& PerformanceScaleColumn() const noexcept { return performance_scale_column_; }
    auto const& PerformanceScaleLabels() const noexcept { return performance_scale_labels_; }
    auto const& PerformanceScaleMaxText() const noexcept { return performance_scale_max_text_; }
    auto const& PerformanceScaleMidText() const noexcept { return performance_scale_mid_text_; }
    auto const& PerformanceScaleZeroText() const noexcept { return performance_scale_zero_text_; }
    auto const& PerformanceGraph() const noexcept { return performance_graph_; }
    auto const& PerformanceGraphArea() const noexcept { return performance_graph_area_; }
    auto const& PerformanceGraphLine() const noexcept { return performance_graph_line_; }
    void SetExpanded(bool expanded);
    void SetStrategySummary(winrt::hstring const& summary);
    void ResetPerformanceHistory() noexcept;
    void ObservePerformanceSample(double bytes_per_second);
    void UpdatePerformanceGraph();
    void UpdatePerformanceAxisWidth();
    [[nodiscard]] std::vector<std::uint64_t> SelectedPendingIds();
    void ResizeWindow(int width_epx, int height_epx, bool preserve_position = false);
    void ResizeWindowToContent(bool preserve_position = false);
    void LogTelemetryGeometry();
    void ScheduleTelemetryGeometryProbe();
    bool ApplyTelemetryReserves();
    void ScheduleTelemetryReserveSettle();
    [[nodiscard]] double RequiredNormalWindowWidth();
    void SetTaskbarState(TBPFLAG state) noexcept;
    void RefreshTaskbarProgress() noexcept;
    void RefreshWindowTitle() noexcept;
    void SetProgressFraction(double fraction);
    void ResetCurrentItemState() noexcept;
    void ClearLiveTelemetry();
    void ResetInterruptedSessionState() noexcept;
    void SetExecutionButtonsPlanning();
    void SetExecutionButtonsRunning();
    void SetExecutionButtonsIdle();
    void SetExecutionButtonsStopped();
    void SetExecutionButtonsConflict();
    winrt::fire_and_forget ShowRetryDecisionAsync();
    winrt::fire_and_forget AskLowSpaceAsync(
        std::shared_ptr<PreflightAnswer> answer, std::uint64_t required_bytes, std::uint64_t available_bytes);
    winrt::fire_and_forget AskElevationAsync(std::shared_ptr<PreflightAnswer> answer);
    winrt::fire_and_forget ShowIssuesAsync();
    winrt::fire_and_forget ElevateParkedFailuresAsync();
    void ResumeParkedFailures();
    void ResolveParkedFailures();
    void StartDecisionSession(bool retry_source_removals);
    void FinalizeStoppedSessionIfEmpty();
    void FinalizeConflictSessionIfEmpty();
    void ApplySnapshot(const velocitycopy::UiSnapshot& snapshot);
    void FinishCopy(const velocitycopy::JobResult& result);
    void ApplyTransferVisualState(TransferVisualState state) noexcept;
    void ResetTransferSurface();
    void ShowNotice(Microsoft::UI::Xaml::Controls::InfoBarSeverity severity, hstring const& title, hstring const& message, bool update_transfer_state = true);
    void ShowError(hstring const& message = {});
    static hstring FormatFailureReason(std::int32_t native_code);
    static hstring FormatSpeed(double bytes_per_second);
    static hstring FormatPerformanceScaleSpeed(double bytes_per_second, double unit_bytes);
    static hstring FormatEta(double seconds);
    static hstring FormatProgressPercent(double fraction);
    static hstring FormatBytes(std::uint64_t bytes);

    std::wstring session_id_{velocitycopy::new_session_id()};
    std::uint64_t window_id_{};
    velocitycopy::JobPlanner planner_;
    velocitycopy::JobPlanningWorker append_planner_;
    velocitycopy::JobExecutor executor_;
    std::shared_ptr<velocitycopy::ExecutionControl> execution_control_;
    std::shared_ptr<AppendGate> append_gate_;
    velocitycopy::ProgressPresenter presenter_{100};
    std::filesystem::path active_destination_;
    velocitycopy::StorageKey active_destination_key_;
    velocitycopy::StorageKey active_source_key_;
    velocitycopy::FileOperation active_operation_{velocitycopy::FileOperation::Copy};
    std::deque<velocitycopy::CopyJob> deferred_same_destination_jobs_;
    // A UAC prompt for the parked work is open; its choices are locked.
    bool elevation_in_flight_{};
    bool keep_completed_window_open_{};
    std::deque<velocitycopy::CopyJob> deferred_interrupted_jobs_;
    std::deque<QueuedTransfer> queued_sessions_;
    std::shared_ptr<velocitycopy::LiveCopyPlan> live_plan_;
    std::vector<velocitycopy::PlannedFile> queue_snapshot_;
    std::size_t queue_page_offset_{};
    std::size_t queue_rendered_page_offset_{};
    std::vector<std::filesystem::path> planning_sources_;
    Microsoft::UI::Dispatching::DispatcherQueue dispatcher_{nullptr};
    Microsoft::UI::Xaml::Controls::MenuFlyoutItem save_queue_menu_item_{nullptr};
    Microsoft::UI::Xaml::Controls::MenuFlyoutItem load_queue_menu_item_{nullptr};
    Microsoft::UI::Xaml::Controls::MenuFlyoutItem stop_menu_item_{nullptr};
    Microsoft::UI::Xaml::Controls::MenuFlyoutItem about_menu_item_{nullptr};
    Microsoft::UI::Xaml::Window about_window_{nullptr};
    struct PendingDecision {
        PendingDecision() : turn(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}
        ~PendingDecision() { if (turn) CloseHandle(turn); }
        HANDLE turn{};
        std::atomic_bool cancelled{false};
    };
    void CancelDecisionQueue() noexcept;
    winrt::Windows::Foundation::IAsyncOperation<std::uint32_t> decision_operation_{nullptr};
    std::deque<std::shared_ptr<PendingDecision>> decision_queue_;
    Microsoft::UI::Xaml::Thickness base_caption_content_padding_{};
    double title_bar_right_inset_epx_{};
    std::atomic_bool cancel_requested_{false};
    double last_rasterization_scale_{};
    double last_text_scale_factor_{};
    bool resize_in_progress_{};
    Microsoft::UI::Dispatching::DispatcherQueueTimer geometry_probe_timer_{nullptr};
    std::wstring last_geometry_line_;
    bool geometry_probe_run_marked_{};
    bool geometry_probe_speed_active_{};
    bool queue_item_style_narrow_{};
    bool queue_drag_active_{};
    std::shared_ptr<velocitycopy::LiveCopyPlan> queue_drag_plan_;
    bool queue_refresh_force_rebuild_{};
    bool telemetry_reserves_applied_{};
    double telemetry_reserve_text_scale_{};
    double telemetry_reserve_raster_{};
    double telemetry_reserve_canary_{};
    Microsoft::UI::Dispatching::DispatcherQueueTimer telemetry_reserve_settle_timer_{nullptr};
    bool expanded_{};
    winrt::Microsoft::UI::Xaml::Controls::ScrollViewer expanded_viewport_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::Grid expanded_region_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::RowDefinition expanded_row0_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::RowDefinition expanded_row1_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::RowDefinition expanded_row2_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::ColumnDefinition expanded_column0_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::ColumnDefinition expanded_column1_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::ColumnDefinition expanded_column2_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::Grid queue_panel_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::Border queue_frame_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::Border queue_header_border_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::FontIcon queue_section_icon_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::Button queue_previous_page_button_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::TextBlock queue_count_text_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::Button queue_next_page_button_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::Grid queue_move_up_button_host_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::Button queue_move_up_button_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::Grid queue_move_down_button_host_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::Button queue_move_down_button_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::Grid queue_remove_button_host_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::Button queue_remove_button_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::StackPanel active_queue_panel_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::TextBlock active_queue_heading_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::StackPanel active_queue_rows_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::ListView queue_list_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::Grid details_viewport_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::Grid information_panel_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::TextBlock strategy_summary_text_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::ColumnDefinition performance_scale_column_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::Grid performance_scale_labels_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::TextBlock performance_scale_max_text_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::TextBlock performance_scale_mid_text_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::TextBlock performance_scale_zero_text_{nullptr};
    winrt::Microsoft::UI::Xaml::Controls::Canvas performance_graph_{nullptr};
    winrt::Microsoft::UI::Xaml::Shapes::Polygon performance_graph_area_{nullptr};
    winrt::Microsoft::UI::Xaml::Shapes::Polyline performance_graph_line_{nullptr};
    winrt::hstring strategy_summary_;
    ExpandedLayoutMode expanded_layout_mode_{ExpandedLayoutMode::ThreeColumn};
    Microsoft::UI::Xaml::XamlRoot::Changed_revoker xaml_root_changed_revoker_{};
    Windows::UI::ViewManagement::UISettings ui_settings_{nullptr};
    Windows::UI::ViewManagement::UISettings::TextScaleFactorChanged_revoker text_scale_changed_revoker_{};
    bool paused_{};
    // Windows 11 taskbar button progress (fill, paused yellow, error red).
    winrt::com_ptr<ITaskbarList3> taskbar_;
    ULONGLONG next_taskbar_attempt_tick_{};
    TBPFLAG taskbar_state_{TBPF_NOPROGRESS};
    double taskbar_fraction_{};
    std::wstring window_title_;
    hstring files_format_;
    // Problems of the last finished transfer, for the "View all" list.
    std::vector<velocitycopy::ItemResult> last_issues_;
    std::uint64_t last_issue_total_{};
    hstring files_format_singular_;
    InterruptedSessionState interrupted_session_{InterruptedSessionState::None};
    bool stop_requested_{};
    bool current_file_skippable_{};
    bool recovery_prompt_checked_{};
    bool recovery_prompt_active_{};
    std::uint64_t next_job_id_{1};
    std::uint64_t last_queue_completed_files_{};
    std::uint64_t last_queue_refresh_ms_{};
    std::uint64_t current_file_id_{};
    PerformanceSamplingState performance_sampling_state_{PerformanceSamplingState::Idle};
    std::uint64_t last_performance_sample_ms_{};
    std::deque<double> performance_speed_samples_;
    double performance_graph_width_{};
    double performance_graph_height_{};
    bool performance_graph_dirty_{true};
    velocitycopy::ui::PerformanceScaleState performance_scale_state_{};
    PendingResume pending_resume_{};
    HWND hwnd_{};
    bool tray_exit_requested_{};
    bool tray_window_hidden_{};
    bool taskbar_minimized_{};
    bool session_ending_{};
    std::jthread copy_thread_;
};
}

namespace winrt::VelocityCopyUI::factory_implementation {
struct MainWindow : MainWindowT<MainWindow, implementation::MainWindow> {};
}

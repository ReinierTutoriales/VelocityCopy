#include "pch.h"
#include "MainWindow.xaml.h"
#include "App.xaml.h"

using namespace winrt;

namespace winrt::VelocityCopyUI::implementation {

std::optional<velocitycopy::ActiveSession> MainWindow::SessionSnapshot() {
    if (tray_exit_requested_ || !HasActiveTransfer() || active_destination_.empty()) return std::nullopt;
    bool accepting = false;
    if (append_gate_) {
        std::lock_guard gate_lock(append_gate_->mutex);
        accepting = append_gate_->accepting;
    }
    return velocitycopy::ActiveSession{window_id_, active_destination_, active_operation_, accepting, active_destination_key_, active_source_key_};
}

bool MainWindow::IsVisibleForRouting() const noexcept {
    return !tray_exit_requested_ && hwnd_ != nullptr && !tray_window_hidden_ && IsWindowVisible(hwnd_) != FALSE;
}

void MainWindow::EnqueueTransfer(velocitycopy::CopyJob job, velocitycopy::StorageKey destination_key, velocitycopy::StorageKey source_key) {
    queued_sessions_.push_back({std::move(job), std::move(destination_key), std::move(source_key)});
    RefreshQueue();
}

void MainWindow::AppendTransfer(velocitycopy::CopyJob job) {
    RefreshEfficiencyMode();

    if (stop_requested_) {
        deferred_interrupted_jobs_.push_back(std::move(job));
        return;
    }

    if (interrupted_session_ != InterruptedSessionState::None && live_plan_ && append_gate_) {
        EnqueueAppend(std::move(job), live_plan_, nullptr, append_gate_, false);
        return;
    }

    auto target_plan = live_plan_;
    auto target_control = execution_control_;
    auto target_gate = append_gate_;
    if (!target_control || !target_gate) {
        EnqueueTransfer(std::move(job));
        return;
    }

    if (!target_plan) {
        bool reserved = false;
        {
            std::lock_guard gate_lock(target_gate->mutex);
            if (target_gate->accepting) {
                ++target_gate->planning_count;
                reserved = true;
            }
        }
        if (reserved) deferred_same_destination_jobs_.push_back(std::move(job));
        else EnqueueTransfer(std::move(job));
        return;
    }

    EnqueueAppend(std::move(job), std::move(target_plan), std::move(target_control), std::move(target_gate), false);
}

void MainWindow::ContinueInterruptedSessionAfterPlanning() {
    // Dispatch on interrupted state AND pending-resume alternative. A pending
    // alternative that does not match the state never resumes; it falls back
    // to the state's finalize-if-empty path. The resume paths clear
    // pending_resume_ (or re-defer it) themselves.
    if (interrupted_session_ == InterruptedSessionState::Conflict) {
        if (const auto* resume = std::get_if<ConflictResume>(&pending_resume_)) {
            const auto intent = resume->intent;  // copy: ResumeConflictCopy resets pending_resume_
            ResumeConflictCopy(intent.replace_file_id, intent.policy);
        } else {
            FinalizeConflictSessionIfEmpty();
        }
    } else if (interrupted_session_ == InterruptedSessionState::Stopped) {
        if (std::holds_alternative<StoppedResume>(pending_resume_)) {
            ResumeStoppedCopy();
        } else {
            FinalizeStoppedSessionIfEmpty();
        }
    }
}

void MainWindow::EnqueueAppend(
    velocitycopy::CopyJob job,
    std::shared_ptr<velocitycopy::LiveCopyPlan> target_plan,
    std::shared_ptr<velocitycopy::ExecutionControl> target_control,
    std::shared_ptr<AppendGate> target_gate,
    const bool reservation_already_held) {
    if (!target_plan || !target_gate) {
        EnqueueTransfer(std::move(job));
        return;
    }

    if (!reservation_already_held) {
        bool reserved = false;
        {
            std::lock_guard gate_lock(target_gate->mutex);
            if (target_gate->accepting) {
                ++target_gate->planning_count;
                reserved = true;
            }
        }
        if (!reserved) {
            if (interrupted_session_ != InterruptedSessionState::None) deferred_interrupted_jobs_.push_back(std::move(job));
            else EnqueueTransfer(std::move(job));
            return;
        }
    }

    auto weak = get_weak();
    auto dispatcher = dispatcher_;
    // Kept to re-route the request if the session stops accepting it while it
    // is still being planned (a large tree on a share can take longer than the
    // append gate waits).
    auto unplanned_job = job;
    (void)append_planner_.enqueue(
        std::move(job),
        [weak, dispatcher, target_plan, target_control, target_gate,
         unplanned_job = std::move(unplanned_job)](velocitycopy::JobPlanningResult result) mutable {
            auto release_reservation = [&]() {
                std::lock_guard gate_lock(target_gate->mutex);
                if (target_gate->planning_count != 0) --target_gate->planning_count;
                target_gate->condition.notify_all();
            };
            auto notify_failure = [weak, dispatcher, target_gate](const std::int32_t error_code) {
                (void)dispatcher.TryEnqueue([weak, target_gate, error_code]() {
                    if (auto self = weak.get(); self && self->append_gate_ == target_gate) {
                        self->ShowError(FormatFailureReason(error_code));
                        self->ContinueInterruptedSessionAfterPlanning();
                    }
                });
            };

            if (!result.plan) {
                release_reservation();
                if (result.error_code == static_cast<std::int32_t>(HRESULT_FROM_WIN32(ERROR_REQUEST_ABORTED))) {
                    // Explicit planner cancellation is a control transition, not
                    // a transfer failure. Reservations are released above, but
                    // the compact UI must not surface a spurious error banner.
                    return;
                }
                notify_failure(result.error_code);
                return;
            }

            velocitycopy::LivePlanAppendResult append_result = velocitycopy::LivePlanAppendResult::Drained;
            bool committed = false;
            {
                std::lock_guard gate_lock(target_gate->mutex);
                if (target_gate->accepting) {
                    append_result = target_plan->append(std::move(*result.plan), true);
                    committed = true;
                }
                if (target_gate->planning_count != 0) --target_gate->planning_count;
                target_gate->condition.notify_all();
            }
            if (!committed) {
                // The session drained or stopped while this was planned. Unless the
                // person cancelled it, the paste was never declined: run it next in
                // this window, or on its own once this window is closing.
                if (!target_control || target_control->directive() == velocitycopy::ExecutionDirective::Cancel) return;
                (void)dispatcher.TryEnqueue([weak, job = std::move(unplanned_job)]() mutable {
                    auto self = weak.get();
                    if (self && !self->IsClosing()) {
                        self->AppendTransfer(std::move(job));
                        if (!self->HasActiveTransfer()) self->StartNextQueuedSession();
                        return;
                    }
                    if (auto* app = App::Instance()) {
                        velocitycopy::ShellRequest request{};
                        request.action = velocitycopy::ShellAction::Transfer;
                        request.sources = std::move(job.sources);
                        request.destination = std::move(job.destination);
                        request.layout = job.layout;
                        request.operation = job.operation;
                        app->DeliverShellRequest(request);
                    }
                });
                return;
            }

            (void)dispatcher.TryEnqueue([weak, target_plan, target_control, target_gate, append_result]() mutable {
                if (auto self = weak.get()) {
                    if (self->live_plan_ != target_plan || self->execution_control_ != target_control || self->append_gate_ != target_gate)
                        return;
                    switch (append_result) {
                    case velocitycopy::LivePlanAppendResult::Appended:

                        self->RefreshQueue();
                        self->ContinueInterruptedSessionAfterPlanning();
                        return;
                    case velocitycopy::LivePlanAppendResult::Drained:
                    case velocitycopy::LivePlanAppendResult::DifferentDestination:
                    case velocitycopy::LivePlanAppendResult::DifferentOperation:
                    case velocitycopy::LivePlanAppendResult::DestinationCollision:
                    case velocitycopy::LivePlanAppendResult::SizeOverflow:
                    case velocitycopy::LivePlanAppendResult::InternalFailure:
                        // A collision means the appended items would overwrite
                        // files already queued in this session: say so instead
                        // of a bare "Failed" banner.
                        self->ShowError(append_result == velocitycopy::LivePlanAppendResult::DestinationCollision
                            ? FormatFailureReason(static_cast<std::int32_t>(HRESULT_FROM_WIN32(ERROR_FILE_EXISTS)))
                            : hstring{});
                        self->ContinueInterruptedSessionAfterPlanning();
                        return;
                    }
                }
            });
        });
}

} // namespace winrt::VelocityCopyUI::implementation

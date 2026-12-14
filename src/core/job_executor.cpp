#include "velocitycopy/job_executor.hpp"
#include "velocitycopy/diagnostics.hpp"
#include "velocitycopy/storage_topology.hpp"
#include "velocitycopy/source_removal_recovery.hpp"
#include "destination_path_guard.hpp"

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <format>
#include <limits>
#include <memory>
#include <optional>
#include <iterator>
#include <mutex>
#include <new>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace velocitycopy {
namespace {

// Records the native result of every failed item so a report can name the cause.
void log_item_failure(const std::int32_t code, const PlannedFile& file, const bool move) noexcept {
    try {
        log_diagnostic(std::format(
            L"transfer: item failed hr=0x{:08X} op={} source=\"{}\" destination=\"{}\"",
            static_cast<std::uint32_t>(code), move ? L"move" : L"copy",
            file.source.native(), file.destination.native()));
    } catch (...) {
    }
}

constexpr std::uint32_t kMaxCopyWorkers = 4;
constexpr std::int32_t kInvalidPlanState =
    static_cast<std::int32_t>(HRESULT_FROM_WIN32(ERROR_INVALID_STATE));
constexpr std::int32_t kUnhandledExecutorError =
    static_cast<std::int32_t>(HRESULT_FROM_WIN32(ERROR_UNHANDLED_EXCEPTION));

std::int32_t native_hresult(const std::error_code& code, const DWORD fallback = ERROR_INVALID_DATA) noexcept {
    const auto value = code.value();
    return static_cast<std::int32_t>(HRESULT_FROM_WIN32(value == 0 ? fallback : static_cast<DWORD>(value)));
}

void remove_partial_destination(const std::filesystem::path& destination) noexcept {
    std::error_code ec;
    (void)std::filesystem::remove(destination, ec);
}

void carry_directory_attributes(
    const std::filesystem::path& source,
    const std::filesystem::path& destination) noexcept {
    constexpr DWORD kCarried =
        FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_NOT_CONTENT_INDEXED;
    const DWORD source_attributes = GetFileAttributesW(source.c_str());
    if (source_attributes == INVALID_FILE_ATTRIBUTES || (source_attributes & kCarried) == 0) return;
    const DWORD destination_attributes = GetFileAttributesW(destination.c_str());
    if (destination_attributes == INVALID_FILE_ATTRIBUTES) return;
    (void)SetFileAttributesW(destination.c_str(), destination_attributes | (source_attributes & kCarried));
}

bool replaces_existing(const JobExecutionOptions& options, const std::uint64_t file_id) noexcept {
    return options.conflict_policy == ConflictPolicy::ReplaceAll ||
        (options.replace_file_id == file_id && options.conflict_policy != ConflictPolicy::KeepBoth);
}

bool keeps_both(const JobExecutionOptions& options, const std::uint64_t file_id) noexcept {
    return options.conflict_policy == ConflictPolicy::KeepBothAll ||
        (options.replace_file_id == file_id && options.conflict_policy == ConflictPolicy::KeepBoth);
}

bool destination_is_safe_to_discard(const std::filesystem::path& destination) noexcept {
    std::error_code ec;
    const bool existed = std::filesystem::exists(destination, ec);
    return !ec && !existed;
}

bool is_destination_conflict(const std::int32_t code) noexcept {
    return code == static_cast<std::int32_t>(HRESULT_FROM_WIN32(ERROR_FILE_EXISTS)) ||
           code == static_cast<std::int32_t>(HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS));
}

// Destination-wide conditions invalidate every remaining item, so they stay
// session-fatal instead of becoming one Failed result per file. A future cut
// may turn them into pause + notice.
bool is_session_fatal(const std::int32_t code) noexcept {
    return code == static_cast<std::int32_t>(HRESULT_FROM_WIN32(ERROR_DISK_FULL)) ||
           code == static_cast<std::int32_t>(HRESULT_FROM_WIN32(ERROR_HANDLE_DISK_FULL)) ||
           code == static_cast<std::int32_t>(HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED)) ||
           code == static_cast<std::int32_t>(HRESULT_FROM_WIN32(ERROR_NOT_READY)) ||
           // A dropped network share or an exhausted quota fails every remaining
           // file the same way; stop once instead of parking each one after its
           // own network timeout.
           code == static_cast<std::int32_t>(HRESULT_FROM_WIN32(ERROR_NETNAME_DELETED)) ||
           code == static_cast<std::int32_t>(HRESULT_FROM_WIN32(ERROR_UNEXP_NET_ERR)) ||
           code == static_cast<std::int32_t>(HRESULT_FROM_WIN32(ERROR_DISK_QUOTA_EXCEEDED));
}

bool is_already_gone(const std::error_code& ec) noexcept {
    return ec.value() == ERROR_FILE_NOT_FOUND || ec.value() == ERROR_PATH_NOT_FOUND;
}

// Keep each ancestor pinned while descending. Delete only the directory whose
// non-reparse handle was inspected, and keep memory proportional to tree depth.
std::int32_t remove_empty_source_directories(
    const std::vector<std::filesystem::path>& source_roots,
    ExecutionControl& control) noexcept {
    struct Frame {
        std::filesystem::path path;
        HANDLE handle{INVALID_HANDLE_VALUE};
        std::filesystem::directory_iterator cursor;
        ~Frame() { if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
    };
    try {
        for (const auto& root : source_roots) {
            std::error_code ec;
            if (!std::filesystem::is_directory(root, ec)) {
                if (ec && !is_already_gone(ec)) return native_hresult(ec);
                continue;
            }
            detail::DestinationPathGuard ancestors;
            if (!ancestors.lock_existing_chain(root.parent_path(), ec, FILE_SHARE_READ)) return native_hresult(ec);
            std::vector<std::unique_ptr<Frame>> stack;
            auto descend = [&](const std::filesystem::path& path) {
                auto frame = std::make_unique<Frame>();
                frame->path = path;
                frame->handle = CreateFileW(path.c_str(), DELETE | FILE_READ_ATTRIBUTES,
                    FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                    FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
                if (frame->handle == INVALID_HANDLE_VALUE) {
                    ec = std::error_code(static_cast<int>(GetLastError()), std::system_category());
                    return false;
                }
                if (!detail::safe_directory_handle(frame->handle, ec)) return false;
                frame->cursor = std::filesystem::directory_iterator(path, ec);
                if (ec) return false;
                stack.push_back(std::move(frame));
                return true;
            };
            if (!descend(root)) {
                if (is_already_gone(ec)) continue;
                return native_hresult(ec);
            }
            while (!stack.empty()) {
                auto directive = control.directive();
                if (directive == ExecutionDirective::Pause) directive = control.wait_while_paused();
                if (directive != ExecutionDirective::Run) return HRESULT_FROM_WIN32(ERROR_REQUEST_ABORTED);
                auto& frame = *stack.back();
                if (frame.cursor != std::filesystem::directory_iterator{}) {
                    const auto child = frame.cursor->path();
                    const bool directory = frame.cursor->is_directory(ec);
                    if (ec && !is_already_gone(ec)) return native_hresult(ec);
                    ec.clear();
                    frame.cursor.increment(ec);
                    if (ec && !is_already_gone(ec)) return native_hresult(ec);
                    ec.clear();
                    // A junction/symlink (reported as an item by the planner) or a
                    // folder this user cannot open stays; its parent is then not
                    // empty and stays too. Every file already moved, so this is
                    // not a failure of the Move.
                    if (directory && !descend(child) && !is_already_gone(ec) &&
                        ec.value() != ERROR_CANT_ACCESS_FILE && ec.value() != ERROR_ACCESS_DENIED) {
                        return native_hresult(ec);
                    }
                    ec.clear();
                } else {
                    // Close enumeration before marking this pinned directory for deletion.
                    frame.cursor = {};
                    FILE_DISPOSITION_INFO disposition{TRUE};
                    BOOL deleted = SetFileInformationByHandle(frame.handle, FileDispositionInfo,
                        &disposition, sizeof(disposition));
                    DWORD native = deleted ? ERROR_SUCCESS : GetLastError();
                    if (native == ERROR_ACCESS_DENIED) {
                        // NTFS refuses to delete a read-only folder (Explorer marks
                        // folders customised in Properties). The pinned handle denies
                        // rename, so the path still names this folder.
                        FILE_BASIC_INFO basic{};
                        if (GetFileInformationByHandleEx(frame.handle, FileBasicInfo, &basic, sizeof(basic)) &&
                            (basic.FileAttributes & FILE_ATTRIBUTE_READONLY) != 0 &&
                            SetFileAttributesW(frame.path.c_str(), basic.FileAttributes & ~FILE_ATTRIBUTE_READONLY)) {
                            deleted = SetFileInformationByHandle(frame.handle, FileDispositionInfo,
                                &disposition, sizeof(disposition));
                            native = deleted ? ERROR_SUCCESS : GetLastError();
                            if (!deleted) (void)SetFileAttributesW(frame.path.c_str(), basic.FileAttributes);
                        }
                    }
                    // A folder that still cannot be deleted is left in place.
                    if (!deleted && native != ERROR_DIR_NOT_EMPTY && native != ERROR_FILE_NOT_FOUND &&
                        native != ERROR_PATH_NOT_FOUND && native != ERROR_ACCESS_DENIED) {
                        return HRESULT_FROM_WIN32(native);
                    }
                    stack.pop_back();
                }
            }
        }
        return S_OK;
    } catch (const std::bad_alloc&) {
        return static_cast<std::int32_t>(E_OUTOFMEMORY);
    } catch (const std::system_error& error) {
        return native_hresult(error.code());
    } catch (...) {
        return kUnhandledExecutorError;
    }
}

struct ConcurrentResultState {
    mutable std::mutex mutex;
    std::int32_t first_error{S_OK};
    bool destination_conflict{};
    std::uint64_t conflict_file_id{};
    std::filesystem::path conflict_source;
    std::filesystem::path conflict_destination;

    void record_error(const std::int32_t code, const PlannedFile* file = nullptr) {
        std::lock_guard lock(mutex);
        if (first_error != S_OK) {
            return;
        }
        first_error = code;
        if (file != nullptr) {
            if (is_destination_conflict(code)) {
                destination_conflict = true;
            }
            conflict_file_id = file->id;
            conflict_source = file->source;
            conflict_destination = file->destination;
        }
    }

    [[nodiscard]] std::int32_t error() const {
        std::lock_guard lock(mutex);
        return first_error;
    }

    [[nodiscard]] JobResult failure_result() const {
        std::lock_guard lock(mutex);
        return {
            false,
            false,
            first_error,
            false,
            destination_conflict,
            conflict_file_id,
            conflict_source,
            conflict_destination,
        };
    }
};

WorkloadProfile workload_from_plan(const CopyPlan& plan) noexcept {
    return {
        plan.total_bytes,
        static_cast<std::uint64_t>(plan.files.size()),
        plan.largest_file_bytes,
    };
}

WorkloadProfile workload_from_live_plan(const LiveCopyPlan& plan) noexcept {
    const auto view = plan.resolution_view();
    const auto& counters = view.counters;
    return {
        counters.resolution_weight < counters.resolution_total
            ? counters.resolution_total - counters.resolution_weight
            : 0,
        plan.remaining_files(),
        plan.largest_file_bytes(),
    };
}

JobExecutionOptions recommend_for_roots(
    const StorageProfiler& profiler,
    const StrategySelector& selector,
    const std::vector<std::filesystem::path>& source_roots,
    const std::filesystem::path& destination_root,
    const WorkloadProfile& workload) noexcept {
    try {
    JobExecutionOptions options{};
    if (source_roots.empty() || destination_root.empty() || workload.file_count == 0) {
        return options;
    }

    const auto destination = profiler.inspect(destination_root);
    std::uint32_t worker_count = kMaxCopyWorkers;
    std::uint32_t shared_copy_flags = 0;
    std::uint32_t shared_buffer_bytes = 0;
    bool first_recommendation = true;
    bool source_destination_share_disk = false;
    bool disks_proven_distinct = true;
    bool all_proven_nonrotational_fixed = true;
    std::vector<StorageProfile> source_profiles;
    std::array<wchar_t, 32768> volume_root{};

    for (const auto& source_path : source_roots) {
        const StorageProfile* selected = nullptr;
        const bool root_known = GetVolumePathNameW(source_path.c_str(), volume_root.data(),
            static_cast<DWORD>(volume_root.size())) != FALSE;
        const auto same_root = [&](const StorageProfile& profile) {
            return root_known && !profile.volume_root.empty() &&
                CompareStringOrdinal(profile.volume_root.c_str(), -1,
                    volume_root.data(), -1, TRUE) == CSTR_EQUAL;
        };
        if (same_root(destination)) selected = &destination;
        else {
            const auto found = std::find_if(source_profiles.begin(), source_profiles.end(), same_root);
            if (found != source_profiles.end()) selected = &*found;
        }
        StorageProfile uncached;
        if (selected == nullptr) {
            uncached = profiler.inspect(source_path);
            if (same_root(uncached)) {
                source_profiles.push_back(std::move(uncached));
                selected = &source_profiles.back();
            } else selected = &uncached;
        }
        // Reuse volume/device facts for loose files on the same volume, but
        // resolve each path's actual mount point before selecting a profile.
        const auto& source = *selected;
        const auto recommendation = selector.choose(source, destination, workload);
        worker_count = std::min(worker_count, recommendation.suggested_queue_depth);

        const bool root_nonrotational_fixed =
            source.kind == StorageKind::Fixed && destination.kind == StorageKind::Fixed &&
            !source.remote && !destination.remote &&
            source.seek_penalty_available && destination.seek_penalty_available &&
            !source.incurs_seek_penalty && !destination.incurs_seek_penalty;
        all_proven_nonrotational_fixed = all_proven_nonrotational_fixed && root_nonrotational_fixed;

        source_destination_share_disk = source_destination_share_disk ||
            physical_storage_relationship(source, destination) == PhysicalStorageRelationship::SharedDisk;
        disks_proven_distinct = disks_proven_distinct &&
            physical_storage_relationship(source, destination) == PhysicalStorageRelationship::DisjointDisks;

        if (first_recommendation) {
            shared_copy_flags = recommendation.copy_flags;
            shared_buffer_bytes = recommendation.suggested_buffer_bytes;
            first_recommendation = false;
        } else {
            shared_copy_flags &= recommendation.copy_flags;
            shared_buffer_bytes = std::min(shared_buffer_bytes, recommendation.suggested_buffer_bytes);
        }
    }

    // Concurrent copies only between disks known to be different devices, or on
    // the same proven non-rotational fixed SSD when StrategySelector recommends
    // concurrency for many small files. Unknown or rotational topologies stay serial.
    if (!disks_proven_distinct && !(source_destination_share_disk && all_proven_nonrotational_fixed)) {
        worker_count = 1;
    }

    options.worker_count = std::clamp<std::uint32_t>(
        worker_count,
        1,
        static_cast<std::uint32_t>(std::min<std::uint64_t>(workload.file_count, kMaxCopyWorkers)));
    options.copy_flags = shared_copy_flags;
    options.suggested_buffer_bytes = shared_buffer_bytes;
    return options;
    } catch (...) {
        // Profiling is advisory; cache allocation failure stays serial/buffered.
        return {};
    }
}

} // namespace

JobResult JobExecutor::execute(
    const CopyJob& job,
    const JobProgressCallback& progress) const noexcept {
    try {
        auto plan = planner_.build(job);
        LiveCopyPlan live_plan(std::move(plan));
        return execute(live_plan, progress);
    } catch (const std::filesystem::filesystem_error& error) {
        return {
            false,
            false,
            native_hresult(error.code()),
        };
    } catch (const std::bad_alloc&) {
        return {false, false, static_cast<std::int32_t>(E_OUTOFMEMORY)};
    } catch (const std::system_error& error) {
        return {false, false, native_hresult(error.code())};
    } catch (...) {
        return {false, false, kUnhandledExecutorError};
    }
}

JobResult JobExecutor::execute(
    const CopyPlan& plan,
    const JobProgressCallback& progress) const noexcept {
    try {
        LiveCopyPlan live_plan(plan);
        return execute(live_plan, progress);
    } catch (const std::filesystem::filesystem_error& error) {
        return {
            false,
            false,
            native_hresult(error.code()),
        };
    } catch (const std::bad_alloc&) {
        return {false, false, static_cast<std::int32_t>(E_OUTOFMEMORY)};
    } catch (const std::system_error& error) {
        return {false, false, native_hresult(error.code())};
    } catch (...) {
        return {false, false, kUnhandledExecutorError};
    }
}

JobResult JobExecutor::execute(
    LiveCopyPlan& plan,
    const JobProgressCallback& progress) const noexcept {
    ExecutionControl control;
    return execute(plan, control, recommend_options(plan), progress);
}

JobResult JobExecutor::execute(
    LiveCopyPlan& plan,
    ExecutionControl& control,
    const JobProgressCallback& progress) const noexcept {
    return execute(plan, control, recommend_options(plan), progress);
}

JobExecutionOptions JobExecutor::recommend_options(
    const CopyJob& job,
    const CopyPlan& plan) const noexcept {
    return recommend_for_roots(
        storage_profiler_,
        strategy_selector_,
        job.sources,
        job.destination,
        workload_from_plan(plan));
}

JobExecutionOptions JobExecutor::recommend_options(const LiveCopyPlan& plan) const noexcept {
    try {
    return recommend_for_roots(
        storage_profiler_,
        strategy_selector_,
        plan.source_roots(),
        plan.destination_root(),
        workload_from_live_plan(plan));
    } catch (...) {
        return {};
    }
}

JobResult JobExecutor::execute(
    LiveCopyPlan& plan,
    ExecutionControl& control,
    const JobExecutionOptions& options,
    const JobProgressCallback& progress) const noexcept {
    try {
        auto finish = [&plan](JobResult result) noexcept {
            const auto view = plan.resolution_view();
            result.outcomes = view.outcomes;
            result.parked_files = view.parked_files;
            return result;
        };

        auto check_control = [&]() -> std::optional<JobResult> {
            auto directive = control.directive();
            if (directive == ExecutionDirective::Pause) directive = control.wait_while_paused();
            if (directive == ExecutionDirective::Cancel)
                return finish({false, true, HRESULT_FROM_WIN32(ERROR_REQUEST_ABORTED), false});
            if (directive == ExecutionDirective::Stop) return finish({false, false, S_OK, true});
            return std::nullopt;
        };
        if (const auto result = check_control()) return *result;

        // A RetrySourceRemoval is already copied. It is deliberately never
        // unparked into transfer work; a resumed decision session retries only
        // deletion of the original source.
        if (options.retry_source_removals) {
            for (const auto& recovery : plan.parked_source_removals()) {
                if (const auto result = check_control()) return *result;
                const auto validation = validate_source_removal_recovery(recovery);
                if (validation == SourceRemovalValidation::TemporarilyUnavailable) {
                    continue;
                }
                if (validation == SourceRemovalValidation::ChangedOrMissing) {
                    if (!plan.resolve_parked(
                            recovery.file_id, ItemOutcome::CopiedSourceRetained,
                            recovery.hresult, recovery.destination_preexisted)) {
                        return finish({false, false, kInvalidPlanState});
                    }
                    continue;
                }
                if (validation == SourceRemovalValidation::AlreadyRemoved) {
                    if (!plan.resolve_parked(
                            recovery.file_id, ItemOutcome::Succeeded, S_OK,
                            recovery.destination_preexisted)) {
                        return finish({false, false, kInvalidPlanState});
                    }
                    continue;
                }
                if (!plan.begin_parked_retry(
                        recovery.file_id, RecoveryAction::RetrySourceRemoval)) {
                    return finish({false, false, kInvalidPlanState});
                }
                if (const auto result = check_control()) return *result;
                const auto remove_source = remove_verified_recovery_source(recovery);
                if (remove_source == S_OK) {
                    if (!plan.resolve_parked(
                            recovery.file_id, ItemOutcome::Succeeded, S_OK,
                            recovery.destination_preexisted)) {
                        return finish({false, false, kInvalidPlanState});
                    }
                } else if (!plan.record_parked_retry_failure(recovery.file_id, remove_source)) {
                    return finish({false, false, kInvalidPlanState});
                }
            }
        }

        const auto directory_batch = plan.pending_directories();
        for (const auto& directory : directory_batch.directories) {
            if (const auto result = check_control()) return *result;
            detail::DestinationPathGuard directory_guard;
            std::error_code ec;
            if (!directory_guard.prepare_directory(directory.destination, ec)) {
                const auto code = native_hresult(ec, ERROR_CANT_ACCESS_FILE);
                if (is_session_fatal(code)) {
                    return finish({false, false, code});
                }
                // Planned directories use the same locked, non-reparse chain
                // as file parents. Empty directories therefore cannot be
                // materialized through a junction/symlink outside the target.
                (void)plan.fail_pending_under(directory.destination, code);
            } else if (!directory.source.empty() && !directory_guard.handles.empty() &&
                       directory_guard.handles.back().created) {
                // A folder this transfer created keeps the source's Hidden /
                // System / not-indexed state (files keep theirs via CopyFile2).
                // The guard still pins the new non-reparse leaf here.
                carry_directory_attributes(directory.source, directory.destination);
            }
        }
        plan.mark_directories_materialized(directory_batch.through_index);

        if (const auto result = check_control()) return *result;
        const auto remaining_files = plan.remaining_files();
        if (remaining_files == 0) {
            // Parked items are still unresolved work. In particular, a Move
            // may have copied its destination while source deletion is parked
            // for an explicit retry decision. Do not touch source directories
            // until every item has reached a terminal outcome.
            if (const auto result = check_control()) return *result;
            if (plan.operation() == FileOperation::Move && plan.unresolved_files() == 0) {
                const auto cleanup = remove_empty_source_directories(plan.source_roots(), control);
                if (const auto result = check_control()) return *result;
                if (cleanup != S_OK) {
                    return finish({false, false, cleanup});
                }
            }
            return finish({true, false, S_OK});
        }

        const auto worker_count = std::clamp<std::uint32_t>(
            options.worker_count,
            1,
            static_cast<std::uint32_t>(std::min<std::uint64_t>(remaining_files, kMaxCopyWorkers)));
        ConcurrentResultState result_state;
        std::mutex callback_mutex;
        std::atomic<ULONGLONG> last_progress_tick_ms{0};
        std::vector<JobResult> worker_results(worker_count, {true, false, S_OK, false});
        std::vector<std::jthread> workers;
        workers.reserve(worker_count);

        // throttle: in-flight byte updates only. The first update of each file
        // is always delivered so the UI sees the current item and its Skip state.
        auto emit_progress = [&](const PlannedFile& file, bool active, bool skippable,
                                 bool throttle = false) -> bool {
            if (!progress) {
                return true;
            }
            const auto too_soon = [&](ULONGLONG now) {
                const auto prev = last_progress_tick_ms.load(std::memory_order_relaxed);
                return prev != 0 && now - prev < 16;
            };
            if (active && throttle && too_soon(GetTickCount64())) return true;
            std::lock_guard callback_lock(callback_mutex);
            // Another worker may have published while we waited for the callback.
            const auto now = GetTickCount64();
            if (active && throttle && too_soon(now)) return true;
            last_progress_tick_ms.store(now, std::memory_order_relaxed);
            // Single source of truth: the plan's per-item resolution state.
            const auto view = plan.resolution_view();
            const auto& outcomes = view.outcomes;
            const auto resolved_files = outcomes.succeeded + outcomes.skipped +
                outcomes.failed + outcomes.copied_source_retained;
            JobProgress aggregate{};
            aggregate.total_bytes = view.counters.resolution_total;
            aggregate.transferred_bytes = std::min(view.counters.resolution_weight, aggregate.total_bytes);
            aggregate.bytes_written_physical = view.counters.bytes_written_physical;
            aggregate.total_files = resolved_files + view.unresolved_files();
            aggregate.completed_files = resolved_files;
            aggregate.current_file_id = active ? file.id : 0;
            aggregate.current_file_skippable = active && skippable;
            aggregate.current_source = file.source;
            aggregate.current_destination = file.destination;
            if (progress(aggregate) == JobDecision::Cancel) {
                control.request_cancel();
                return false;
            }
            return true;
        };

        for (std::uint32_t worker_index = 0; worker_index < worker_count; ++worker_index) {
            workers.emplace_back([&, worker_index] {
                std::uint64_t held_file_id = 0;
                // Released when this worker ends, i.e. with the session.
                DestinationLease destination_lease;
                SourceLease source_lease;
                std::filesystem::path cross_device_source_root;
                for (;;) {
                try {
                    for (;;) {
                        auto directive = control.directive();
                        if (directive == ExecutionDirective::Pause) {
                            source_lease.reset();
                            directive = control.wait_while_paused();
                        }
                        if (directive == ExecutionDirective::Cancel) {
                            worker_results[worker_index] = {
                                false,
                                true,
                                static_cast<std::int32_t>(HRESULT_FROM_WIN32(ERROR_REQUEST_ABORTED)),
                                false,
                            };
                            return;
                        }
                        if (directive == ExecutionDirective::Stop) {
                            worker_results[worker_index] = {false, false, S_OK, true};
                            return;
                        }

                        auto file = plan.acquire_next();
                        if (!file) {
                            worker_results[worker_index] = {true, false, S_OK, false};
                            return;
                        }
                        const auto file_id = file->id;
                        held_file_id = file_id;

                        directive = control.directive();
                        if (directive == ExecutionDirective::Cancel || directive == ExecutionDirective::Stop) {
                            plan.release_active(file_id);
                            worker_results[worker_index] = directive == ExecutionDirective::Cancel
                                ? JobResult{
                                      false,
                                      true,
                                      static_cast<std::int32_t>(HRESULT_FROM_WIN32(ERROR_REQUEST_ABORTED)),
                                      false,
                                  }
                                : JobResult{false, false, S_OK, true};
                            return;
                        }

                        if (directive == ExecutionDirective::Pause) {
                            source_lease.reset();
                            directive = control.wait_while_paused();
                            if (directive == ExecutionDirective::Cancel || directive == ExecutionDirective::Stop) {
                                plan.release_active(file_id);
                                worker_results[worker_index] = directive == ExecutionDirective::Cancel
                                    ? JobResult{
                                          false,
                                          true,
                                          static_cast<std::int32_t>(HRESULT_FROM_WIN32(ERROR_REQUEST_ABORTED)),
                                          false,
                                      }
                                    : JobResult{false, false, S_OK, true};
                                return;
                            }
                        }

                        bool skip_allowed = destination_is_safe_to_discard(file->destination);
                        if (skip_allowed && control.consume_skip(file_id)) {

                            if (!plan.resolve_active(file_id, ItemOutcome::Skipped, S_OK, false)) {
                                result_state.record_error(kInvalidPlanState);
                                control.request_cancel();
                                worker_results[worker_index] = {
                                    false,
                                    false,
                                    kInvalidPlanState,
                                    false,
                                };
                                return;
                            }
                            if (!emit_progress(*file, false, false)) {
                                worker_results[worker_index] = {
                                    false,
                                    true,
                                    static_cast<std::int32_t>(HRESULT_FROM_WIN32(ERROR_REQUEST_ABORTED)),
                                    false,
                                };
                                return;
                            }
                            continue;
                        }
                        if (!skip_allowed) {
                            (void)control.consume_skip(file_id);
                        }

                        bool resume_from_pause = false;
                        source_lease.release_file();
                        struct ActiveSourceFileGuard final {
                            SourceLease& lease;
                            ~ActiveSourceFileGuard() noexcept { lease.release_file(); }
                        } active_source_file_guard{source_lease};
                        CopyResult completed_copy{};
                        bool skipped = false;
                        bool failed = false;

                        // Same-volume Move: a rename moves the file instantly
                        // instead of copying every byte and deleting the
                        // source. Any failure (other volume, sharing
                        // violation, existing destination under Fail policy)
                        // falls back to the regular copy path below, which
                        // also owns conflict reporting.
                        bool renamed = false;
                        if (plan.operation() == FileOperation::Move) {
                            const auto source_root = file->source.root_path();
                            if (cross_device_source_root.empty() || source_root != cross_device_source_root) {
                                const auto rename_policy =
                                    replaces_existing(options, file_id)
                                        ? ExistingDestinationPolicy::Replace
                                        : options.existing_destination;
                                const auto rename_result = engine_.rename_file(
                                    file->source, file->destination, rename_policy, &destination_lease,
                                    file->destination_case_sensitive, &source_lease);
                                renamed = rename_result.success;
                                if (!renamed) {
                                    // rename_file opened the source with DELETE access; release it before
                                    // CopyFile2 opens the source for the fallback copy.
                                    source_lease.release_file();
                                    if (rename_result.native_code ==
                                            static_cast<std::int32_t>(HRESULT_FROM_WIN32(ERROR_NOT_SAME_DEVICE)) &&
                                        !source_root.empty()) {
                                        cross_device_source_root = source_root;
                                    }
                                }
                            }
                        }

                        bool first_file_progress = true;
                        std::uint64_t last_attempt_bytes = 0;
                        while (!renamed) {
                            bool skip_requested = false;
                            const auto existing_policy =
                                replaces_existing(options, file_id)
                                    ? ExistingDestinationPolicy::Replace
                                    : options.existing_destination;

                            const auto result = engine_.copy_file(
                                file->source,
                                file->destination,
                                CopyOptions{
                                    resume_from_pause,
                                    existing_policy,
                                    options.copy_flags,
                                    options.suggested_buffer_bytes,
                                    &destination_lease,
                                    options.preserve_basic_metadata,
                                    &control,
                                    &source_lease,
                                    file->destination_case_sensitive,
                                },
                                [&](const CopyProgress& file_progress) {
                                    // Polls and stream boundaries often repeat the byte count.
                                    // A decrease (including a restart at zero) must still reach
                                    // the plan. Always process controls, even on a stalled copy.
                                    if (file_progress.transferred_bytes != last_attempt_bytes) {
                                        plan.record_attempt_bytes(file_id, file_progress.transferred_bytes);
                                        last_attempt_bytes = file_progress.transferred_bytes;
                                    }
                                    if (skip_allowed && control.consume_skip(file_id)) {
                                        skip_requested = true;
                                        return CopyDecision::Skip;
                                    }
                                    const auto current = control.directive();
                                    if (current == ExecutionDirective::Pause) {
                                        return CopyDecision::Pause;
                                    }
                                    if (current == ExecutionDirective::Stop) {
                                        return CopyDecision::Stop;
                                    }
                                    if (current == ExecutionDirective::Cancel) {
                                        return CopyDecision::Cancel;
                                    }
                                    const bool throttle = !first_file_progress;
                                    first_file_progress = false;
                                    return emit_progress(*file, true, skip_allowed, throttle)
                                        ? CopyDecision::Continue
                                        : CopyDecision::Cancel;
                                });

                            if (result.success) {
                                completed_copy = result;
                                break;
                            }

                            if (skip_requested) {

                                remove_partial_destination(file->destination);
                                if (!plan.resolve_active(file_id, ItemOutcome::Skipped, S_OK, false)) {
                                    result_state.record_error(kInvalidPlanState);
                                    control.request_cancel();
                                    worker_results[worker_index] = {
                                        false,
                                        false,
                                        kInvalidPlanState,
                                        false,
                                    };
                                    return;
                                }
                                skipped = true;
                                break;
                            }

                            if (result.native_code ==
                                static_cast<std::int32_t>(HRESULT_FROM_WIN32(ERROR_REQUEST_PAUSED))) {
                                const auto next = control.wait_while_paused();
                                if (next == ExecutionDirective::Cancel) {

                                    if (skip_allowed) {
                                        remove_partial_destination(file->destination);
                                    }
                                    plan.release_active(file_id);
                                    worker_results[worker_index] = {
                                        false,
                                        true,
                                        static_cast<std::int32_t>(HRESULT_FROM_WIN32(ERROR_REQUEST_ABORTED)),
                                        false,
                                    };
                                    return;
                                }
                                if (next == ExecutionDirective::Stop) {

                                    if (skip_allowed) {
                                        remove_partial_destination(file->destination);
                                    }
                                    plan.release_active(file_id);
                                    worker_results[worker_index] = {false, false, S_OK, true};
                                    return;
                                }
                                resume_from_pause = true;
                                continue;
                            }

                            const bool aborted = result.native_code ==
                                static_cast<std::int32_t>(HRESULT_FROM_WIN32(ERROR_REQUEST_ABORTED));
                            if (aborted && control.directive() == ExecutionDirective::Stop) {

                                if (skip_allowed) {
                                    remove_partial_destination(file->destination);
                                }
                                plan.release_active(file_id);
                                worker_results[worker_index] = {false, false, S_OK, true};
                                return;
                            }


                            const bool cancelled = aborted;
                            if (!cancelled && keeps_both(options, file_id) &&
                                is_destination_conflict(result.native_code)) {
                                // Keep the existing file: retarget this item to
                                // a free "name (n).ext" reserved in the plan and
                                // copy again from the start.
                                auto alternate = plan.redirect_active_destination(file_id);
                                if (!alternate) {
                                    plan.release_active(file_id);
                                    result_state.record_error(result.native_code, &*file);
                                    control.request_cancel();
                                    worker_results[worker_index] = {false, false, result.native_code, false};
                                    return;
                                }
                                file->destination = std::move(*alternate);
                                // The new name did not exist when reserved, so a
                                // partial copy there is ours to discard.
                                skip_allowed = true;
                                resume_from_pause = false;
                                // Same-volume Move: rename to the free name instead
                                // of copying every byte (and needing room for a
                                // second copy of the file).
                                if (plan.operation() == FileOperation::Move &&
                                    (cross_device_source_root.empty() ||
                                     file->source.root_path() != cross_device_source_root)) {
                                    const auto keep_both_rename = engine_.rename_file(
                                        file->source, file->destination, ExistingDestinationPolicy::Fail,
                                        &destination_lease, file->destination_case_sensitive, &source_lease);
                                    if (keep_both_rename.success) {
                                        renamed = true;
                                        break;
                                    }
                                    source_lease.release_file();
                                }
                                continue;
                            }
                            if (!cancelled &&
                                options.conflict_policy == ConflictPolicy::SkipAll &&
                                is_destination_conflict(result.native_code)) {
                                if (!plan.resolve_active(file_id, ItemOutcome::Skipped, S_OK, true)) {
                                    result_state.record_error(kInvalidPlanState);
                                    control.request_cancel();
                                    worker_results[worker_index] = {
                                        false,
                                        false,
                                        kInvalidPlanState,
                                        false,
                                    };
                                    return;
                                }
                                skipped = true;
                                break;
                            }
                            if (!cancelled && !is_session_fatal(result.native_code) &&
                                !is_destination_conflict(result.native_code)) {
                                if (skip_allowed) remove_partial_destination(file->destination);
                                log_item_failure(result.native_code, *file, plan.operation() == FileOperation::Move);
                                if (!plan.park_active(
                                        file_id, result.native_code, !skip_allowed,
                                        RecoveryAction::RetryTransfer)) {
                                    result_state.record_error(kInvalidPlanState);
                                    control.request_cancel();
                                    worker_results[worker_index] = {false, false, kInvalidPlanState, false};
                                    return;
                                }
                                failed = true;
                                break;
                            }
                            if (cancelled && skip_allowed) remove_partial_destination(file->destination);
                            plan.release_active(file_id);
                            if (!cancelled) {
                                log_item_failure(result.native_code, *file, plan.operation() == FileOperation::Move);
                                result_state.record_error(result.native_code, &*file);
                            }
                            control.request_cancel();
                            worker_results[worker_index] = {
                                false,
                                cancelled,
                                result.native_code,
                                false,
                            };
                            return;
                        }

                        if (skipped || failed) {
                            if (!emit_progress(*file, false, false)) {
                                worker_results[worker_index] = {
                                    false,
                                    true,
                                    static_cast<std::int32_t>(HRESULT_FROM_WIN32(ERROR_REQUEST_ABORTED)),
                                    false,
                                };
                                return;
                            }
                            continue;
                        }

                        if (plan.operation() == FileOperation::Move && !renamed) {
                            // Authorize deletion from the copied objects' provenance,
                            // never fingerprints of whatever now occupies the paths.
                            const SourceRemovalRecovery recovery{
                                file_id, S_OK, file->source, file->destination, !skip_allowed, 1,
                                completed_copy.source_fingerprint, completed_copy.destination_fingerprint};
                            auto directive = control.directive();
                            if (directive == ExecutionDirective::Pause) {
                                source_lease.reset();
                                directive = control.wait_while_paused();
                            }
                            if (directive == ExecutionDirective::Stop || directive == ExecutionDirective::Cancel) {
                                if (!plan.park_active_source_removal(file_id, HRESULT_FROM_WIN32(ERROR_REQUEST_ABORTED),
                                        !skip_allowed, recovery.source_fingerprint, recovery.destination_fingerprint)) {
                                    result_state.record_error(kInvalidPlanState);
                                }
                                worker_results[worker_index] = directive == ExecutionDirective::Stop
                                    ? JobResult{false, false, S_OK, true}
                                    : JobResult{false, true, HRESULT_FROM_WIN32(ERROR_REQUEST_ABORTED), false};
                                return;
                            }
                            source_lease.release_file(); // DELETE access requires releasing the read-only pin.
                            const auto remove_source = remove_verified_recovery_source(recovery);
                            if (remove_source != S_OK) {
                                if (!recovery.source_fingerprint.has_identity ||
                                    !recovery.destination_fingerprint.has_identity) {
                                    if (!plan.resolve_active(
                                            file_id, ItemOutcome::CopiedSourceRetained,
                                            remove_source, !skip_allowed)) {
                                        result_state.record_error(kInvalidPlanState);
                                        control.request_cancel();
                                        worker_results[worker_index] = {
                                            false, false, kInvalidPlanState, false,
                                        };
                                        return;
                                    }
                                    continue;
                                }
                                if (!plan.park_active_source_removal(
                                        file_id, remove_source, !skip_allowed,
                                        recovery.source_fingerprint,
                                        recovery.destination_fingerprint)) {
                                    result_state.record_error(kInvalidPlanState);
                                    control.request_cancel();
                                    worker_results[worker_index] = {
                                        false, false, kInvalidPlanState, false,
                                    };
                                    return;
                                }
                                if (!emit_progress(*file, false, false)) {
                                    worker_results[worker_index] = {
                                        false, true,
                                        static_cast<std::int32_t>(HRESULT_FROM_WIN32(ERROR_REQUEST_ABORTED)), false,
                                    };
                                    return;
                                }
                                continue;
                            }
                        }

                        if (!plan.resolve_active(file_id, ItemOutcome::Succeeded, S_OK, !skip_allowed)) {
                            result_state.record_error(kInvalidPlanState);
                            control.request_cancel();
                            worker_results[worker_index] = {false, false, kInvalidPlanState, false};
                            return;
                        }
                        if (!emit_progress(*file, false, false)) {
                            worker_results[worker_index] = {
                                false,
                                true,
                                static_cast<std::int32_t>(HRESULT_FROM_WIN32(ERROR_REQUEST_ABORTED)),
                                false,
                            };
                            return;
                        }

                        if (options.replace_file_id == file_id) {
                            worker_results[worker_index] = {true, false, S_OK, false};
                            return;
                        }

                        if (control.directive() == ExecutionDirective::Stop) {
                            worker_results[worker_index] = {false, false, S_OK, true};
                            return;
                        }
                    }
                } catch (const std::filesystem::filesystem_error& error) {
                    const auto native = native_hresult(error.code());
                    if (!is_session_fatal(native) && held_file_id != 0 &&
                        plan.park_active(held_file_id, native, false, RecoveryAction::RetryTransfer)) {
                        held_file_id = 0;
                        continue;
                    }
                    result_state.record_error(native);
                    control.request_cancel();
                    worker_results[worker_index] = {false, false, native, false};
                    return;
                } catch (const std::bad_alloc&) {
                    const auto native = static_cast<std::int32_t>(E_OUTOFMEMORY);
                    result_state.record_error(native);
                    control.request_cancel();
                    worker_results[worker_index] = {false, false, native, false};
                    return;
                } catch (const std::system_error& error) {
                    const auto native = native_hresult(error.code());
                    if (!is_session_fatal(native) && held_file_id != 0 &&
                        plan.park_active(held_file_id, native, false, RecoveryAction::RetryTransfer)) {
                        held_file_id = 0;
                        continue;
                    }
                    result_state.record_error(native);
                    control.request_cancel();
                    worker_results[worker_index] = {false, false, native, false};
                    return;
                } catch (...) {
                    result_state.record_error(kUnhandledExecutorError);
                    control.request_cancel();
                    worker_results[worker_index] = {
                        false,
                        false,
                        kUnhandledExecutorError,
                        false,
                    };
                    return;
                }
                }
            });
        }

        workers.clear();

        if (result_state.error() != S_OK) {
            return finish(result_state.failure_result());
        }
        for (const auto& worker_result : worker_results) {
            if (worker_result.cancelled) {
                return finish(worker_result);
            }
        }
        for (const auto& worker_result : worker_results) {
            if (worker_result.stopped) {
                return finish(worker_result);
            }
        }
        if (const auto result = check_control()) return *result;
        if (plan.operation() == FileOperation::Move && plan.unresolved_files() == 0) {
            const auto cleanup = remove_empty_source_directories(plan.source_roots(), control);
            if (const auto result = check_control()) return *result;
            if (cleanup != S_OK) {
                return finish({false, false, cleanup, false});
            }
        }
        return finish({true, false, S_OK, false});
    } catch (const std::filesystem::filesystem_error& error) {
        return {
            false,
            false,
            native_hresult(error.code()),
        };
    } catch (const std::bad_alloc&) {
        return {false, false, static_cast<std::int32_t>(E_OUTOFMEMORY)};
    } catch (const std::system_error& error) {
        return {false, false, native_hresult(error.code())};
    } catch (...) {
        return {false, false, kUnhandledExecutorError};
    }
}

} // namespace velocitycopy

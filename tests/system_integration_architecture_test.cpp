#include "architecture_support.hpp"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

#ifndef VELOCITYCOPY_SOURCE_DIR
#error VELOCITYCOPY_SOURCE_DIR must be defined
#endif

namespace {
std::string read_all(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) return {};
    std::string text{std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
    std::erase(text, '\r');
    return text;
}
bool contains(const std::string& text, const std::string& value) {
    return text.find(value) != std::string::npos;
}
int fail(int code, const char* message) {
    std::cerr << "system integration architecture contract " << code << ": " << message << '\n';
    return code;
}
}

int main() {
    const std::filesystem::path root{VELOCITYCOPY_SOURCE_DIR};
    const auto app = read_all(root / "src/ui/VelocityCopy.UI/App.xaml.cpp");
    const auto shell = read_all(root / "src/shell/drop_handler.cpp");
    const auto shell_data = read_all(root / "src/shell/shell_data.cpp");
    const auto ipc = read_all(root / "src/core/ipc_transport.cpp");
    const auto window = read_all(root / "src/ui/VelocityCopy.UI/MainWindow.xaml.cpp");
    const auto window_xaml = read_all(root / "src/ui/VelocityCopy.UI/MainWindow.xaml");
    const auto tray = read_all(root / "src/ui/VelocityCopy.UI/MainWindow.Tray.cpp");
    const auto app_tray = read_all(root / "src/ui/VelocityCopy.UI/AppTray.cpp");
    const auto persistence = read_all(root / "src/ui/VelocityCopy.UI/MainWindow.QueuePersistence.cpp");
    const auto recovery = read_all(root / "src/ui/VelocityCopy.UI/MainWindow.Recovery.cpp");
    const auto conflict = read_all(root / "src/ui/VelocityCopy.UI/MainWindow.Conflict.cpp");
    const auto ci_workflow = read_all(root / ".github/workflows/ci.yml");
    const auto package_workflow = read_all(root / ".github/workflows/package.yml");
    const auto release_workflow = read_all(root / ".github/workflows/release.yml");
    const auto installer_exe = read_all(root / "tools/VelocityCopy-Test-Installer.nsi");
    const auto installer_smoke = read_all(root / "tools/Install-VelocityCopy-Test.ps1");
    const auto signing_script = read_all(root / "tools/ci/Sign-VelocityCopyBinary.ps1");
    const auto signing_test = read_all(root / "tools/ci/Test-AuthenticodePipeline.ps1");
    const auto startup_helper = read_all(root / "src/app/startup_helper.cpp");
    const auto startup_profile_test = read_all(root / "tools/Test-StartupHelperProfiles.ps1");
    const auto docs = read_all(root / "docs/SYSTEM_INTEGRATION.md");

    if (app.empty() || shell.empty() || ipc.empty() ||
        window.empty() || window_xaml.empty() || tray.empty() || app_tray.empty() || persistence.empty() || recovery.empty() || conflict.empty() ||
        ci_workflow.empty() || package_workflow.empty() || release_workflow.empty() ||
        installer_exe.empty() || installer_smoke.empty() ||
        signing_script.empty() || signing_test.empty() ||
        startup_helper.empty() || startup_profile_test.empty() || docs.empty()) {
        return fail(1, "required integration source missing");
    }

    if (!contains(app, "--startup") ||
        !contains(app, "startup_activation") ||
        !contains(app, "ShellAction::OpenVelocityCopy")) {
        return fail(4, "startup must remain hidden and later launches must wake the primary instance");
    }

    if (!contains(shell, "send_shell_request") ||
        !contains(shell, "launch_velocitycopy_with_request") ||
        contains(shell, "SetWindowsHookEx") ||
        contains(shell, "ReadDirectoryChangesW")) {
        return fail(5, "Explorer extension must stay bounded and IPC-only");
    }
    const auto shell_dispatch = body_of(shell, "bool dispatch(");
    if (shell_dispatch.find("delivery.delivery_ambiguous") == std::string::npos ||
        shell_dispatch.find("delivery.delivery_ambiguous") > shell_dispatch.find("launch_velocitycopy_with_request")) {
        return fail(19, "an ambiguous shell delivery must not fall back to launching the same transfer");
    }

    if (!contains(window, "IsMinimizable(true)") ||
        !contains(window, "IsMaximizable(false)") ||
        !contains(tray, "SC_MINIMIZE") ||
        !contains(tray, "WM_CLOSE") ||
        !contains(tray, "WM_ENDSESSION") ||
        contains(tray, "SetWindowsHookEx") ||
        contains(tray, "WH_KEYBOARD_LL") ||
        contains(app_tray, "SetWindowsHookEx") ||
        contains(app_tray, "WH_KEYBOARD_LL") ||
        !contains(app_tray, "Shell_NotifyIconW(NIM_ADD") ||
        !contains(app_tray, "NOTIFYICON_VERSION_4") ||
        !contains(app_tray, "TaskbarCreated") ||
        !contains(app, "ProcessPowerThrottling") ||
        contains(tray, "Shell_NotifyIconW") ||
        contains(tray, "ProcessPowerThrottling") ||
        !contains(persistence, "recovery_file(") ||
        !contains(persistence, "session_id_")) {
        return fail(6, "resident UI must enforce tray, hook-free operation, EcoQoS and shutdown recovery contracts");
    }

    if (!contains(ipc, "ConvertSidToStringSidW") ||
        !contains(ipc, "PIPE_REJECT_REMOTE_CLIENTS") ||
        !contains(ipc, "GetNamedPipeClientProcessId") ||
        !contains(ipc, "connected_client_in_same_session") ||
        !contains(ipc, "CreateNamedPipeW")) {
        return fail(7, "IPC pipe and mutex must use explicit local-user security");
    }

    if (!contains(ci_workflow, "push:") ||
        !contains(ci_workflow, "pull_request:") ||
        !contains(ci_workflow, "cmake_arch: x64") ||
        !contains(ci_workflow, "cmake_arch: ARM64") ||
        !contains(ci_workflow, "cmake --build build/") ||
        !contains(ci_workflow, "ctest --test-dir build/x64") ||
        !contains(ci_workflow, "VELOCITYCOPY_ENABLE_ASAN=ON") ||
        !contains(ci_workflow, "RelWithDebInfo") ||
        contains(ci_workflow, "Add-AppxPackage") ||
        contains(ci_workflow, "makensis")) {
        return fail(8, "commit CI must compile x64/ARM64, run ASan, and stay free of packaging");
    }

    if (!contains(package_workflow, "workflow_dispatch:") ||
        !contains(package_workflow, "pull_request:") ||
        !contains(package_workflow, "branches: [main]") ||
        contains(package_workflow, "tags:") ||
        contains(package_workflow, "refs/tags/") ||
        !contains(package_workflow, "WindowsAppSDKSelfContained=true") ||
        !contains(package_workflow, "VelocityCopy-Setup-x64.exe") ||
        !contains(package_workflow, "VelocityCopy-Setup-ARM64.exe") ||
        !contains(package_workflow, "PAYLOAD_ARCH") ||
        !contains(package_workflow, "Cache pinned NSIS") ||
        !contains(package_workflow, "nsis-$version.zip") ||
        !contains(package_workflow, "Smoke install classic x64 installer") ||
        !contains(package_workflow, "Smoke uninstall classic x64 installer") ||
        !contains(package_workflow, "Exercise Authenticode pipeline with ephemeral certificate") ||
        contains(package_workflow, "Sign stable-tag") ||
        contains(package_workflow, "VELOCITYCOPY_SIGNING_PFX_BASE64") ||
        contains(package_workflow, "VELOCITYCOPY_SIGNING_PFX_PASSWORD") ||
        !contains(signing_script, "signtool") ||
        !contains(signing_script, "TimeStamperCertificate") ||
        !contains(signing_script, "SkipTimestamp") ||
        !contains(signing_test, "New-SelfSignedCertificate") ||
        !contains(signing_test, "-SkipTimestamp") ||
        contains(package_workflow, "choco ") ||
        contains(package_workflow, "Add-AppxPackage") ||
        contains(package_workflow, "VelocityCopy.msixbundle")) {
        return fail(9, "Package must validate classic x64/ARM64 builds on PR/main/manual only, with no tag publication or production signing path");
    }

    if (!contains(release_workflow, "workflow_dispatch:") ||
        !contains(release_workflow, "github.actor == github.repository_owner") ||
        !contains(release_workflow, "github.ref == 'refs/heads/main'") ||
        !contains(release_workflow, "actions/workflows/{workflow}/runs?branch=main&head_sha={sha}&event=push&status=success") ||
        !contains(release_workflow, "successful_push_run(\"ci.yml\", \"Windows CI\")") ||
        !contains(release_workflow, "successful_push_run(\"package.yml\", \"Windows Package\")") ||
        !contains(release_workflow, "run[\"head_sha\"] == sha") ||
        !contains(release_workflow, "run[\"head_branch\"] == \"main\"") ||
        !contains(release_workflow, "run[\"event\"] == \"push\"") ||
        !contains(release_workflow, "run[\"conclusion\"] == \"success\"") ||
        !contains(release_workflow, "artifacts if a[") ||
        !contains(release_workflow, "SHA256SUMS.txt") ||
        !contains(release_workflow, "\"gh\", \"release\", \"create\"") ||
        !contains(release_workflow, "Release tag points at the wrong commit") ||
        contains(release_workflow, "cmake --build") ||
        contains(release_workflow, "msbuild") ||
        contains(release_workflow, "makensis")) {
        return fail(20, "Release must be the single owner-only publication path and require exact successful CI and Package runs without rebuilding");
    }

    const auto occurrences = [](const std::string& text, const std::string& value) {
        std::size_t count = 0;
        for (auto at = text.find(value); at != std::string::npos; at = text.find(value, at + value.size())) ++count;
        return count;
    };
    // The Package gate still proves the Authenticode helper on disposable
    // copies. Run the test helper in-process so exceptions cannot be masked by
    // a child PowerShell exit code; production signing belongs to no Package
    // path while releases are explicitly unsigned.
    if (contains(package_workflow, "pwsh -NoProfile -File tools/ci/Test-AuthenticodePipeline.ps1") ||
        occurrences(package_workflow, "& ./tools/ci/Test-AuthenticodePipeline.ps1") != 2 ||
        contains(package_workflow, "& ./tools/ci/Sign-VelocityCopyBinary.ps1")) {
        return fail(18, "Package must exercise ephemeral Authenticode in-process without a production signing path");
    }

    if (!contains(window_xaml, "<ProgressBar x:Name=\"TransferProgress\"") ||
        contains(window_xaml, "<Border x:Name=\"ProgressFill\"") ||
        contains(window_xaml, "SizeChanged=\"OnTransferSurfaceSizeChanged\"") ||
        contains(window, "ProgressFill().Width(") ||
        contains(window, "OnTransferSurfaceSizeChanged(") ||
        !contains(window, "TransferProgress().Value(percent)") ||
        !contains(window, "TransferProgress().ShowError(") ||
        !contains(window, "TransferProgress().ShowPaused(")) {
        return fail(19, "transfer progress must use the native WinUI ProgressBar with native pause/error state");
    }

    if (!contains(installer_exe, "RequestExecutionLevel admin") ||
        !contains(installer_exe, "PAYLOAD_DIR") ||
        !contains(installer_exe, "PAYLOAD_ARCH") ||
        !contains(installer_exe, "IsARM64") ||
        !contains(installer_exe, "VelocityCopy.WinUI.exe") ||
        !contains(installer_exe, "MUI_FINISHPAGE_RUN_FUNCTION") ||
        contains(installer_exe, "!define MUI_FINISHPAGE_RUN \"$INSTDIR") ||
        !contains(installer_exe, "explorer.exe") ||
        !contains(installer_exe, "WriteUninstaller") ||
        !contains(installer_exe, "CreateShortcut") ||
        !contains(installer_exe, "Windows\\CurrentVersion\\Uninstall\\VelocityCopy") ||
        !contains(installer_exe, "!macro CloseRunningApp") ||
        !contains(installer_exe, "taskkill.exe") ||
        !contains(installer_exe, "/IM VelocityCopy.WinUI.exe /F") ||
        !contains(installer_exe, "GetTempFileName $1") ||
        contains(installer_exe, "VelocityCopy.Shell.dll.old") ||
        !contains(package_workflow, "Second upgrade with two write-locked shell generations failed") ||
        !contains(installer_smoke, "Launching VelocityCopy in startup/tray mode before uninstall smoke test") ||
        !contains(installer_smoke, "the install directory still exists") ||
        contains(installer_exe, "WriteRegStr HKCU \"Software\\Microsoft\\Windows\\CurrentVersion\\Run\"") ||
        !contains(installer_exe, "VelocityCopy.StartupHelper.exe") ||
        !contains(startup_helper, "GetShellWindow") ||
        !contains(startup_helper, "ProcessIdToSessionId") ||
        !contains(startup_helper, "OpenProcessToken") ||
        !contains(startup_helper, "ImpersonateLoggedOnUser") ||
        !contains(startup_helper, "RegOpenCurrentUser") ||
        !contains(startup_helper, "RevertToSelf") ||
        !contains(startup_profile_test, "CreateProcessWithLogonW") ||
        !contains(startup_profile_test, "VCStartupA") ||
        !contains(startup_profile_test, "VCStartupB") ||
        contains(installer_exe, "Add-AppxPackage")) {
        return fail(10, "classic install/uninstall must stop the resident app, retire mapped shell generations, configure startup for the interactive user, and prove profile isolation");
    }

    if (contains(app, "\\nbool is_startup_activation")) {
        return fail(11, "startup source must not comment out is_startup_activation with a literal escape");
    }

    if (!contains(app, "shell_session_.dispatch(request)") ||
        !contains(app, "StartTransfer(std::move(job), std::move(destination_key), std::move(source_key))") ||
        contains(app, "BeginShellLayoutAsync") ||
        contains(app, "CaptureClipboardFileSelection") ||
        contains(tray, "AddClipboardFormatListener") ||
        contains(tray, "WM_CLIPBOARDUPDATE")) {
        return fail(12, "transfer handoff must use its own shell snapshot and enter the queue directly");
    }
    if (!contains(docs, "IShellExtInit") || !contains(docs, "EcoQoS")) {
        return fail(13, "integration constraints must remain documented");
    }
    if (!contains(window, "StandardDataFormats::StorageItems()") ||
        !contains(window, "active_destination.empty()") ||
        !contains(window, "job.destination = target_destination") ||
        !contains(window, "job.operation = target_operation") ||
        !contains(window, "AppendTransfer(std::move(job))") ||
        contains(window, "preferred_drop_operation") ||
        contains(window, "DragDropModifiers::Control") ||
        contains(window, "DragDropModifiers::Shift")) {
        return fail(14, "drag-and-drop must append storage items only to the active transfer session");
    }

    if (!contains(shell_data, "SHGetPathFromIDListEx") ||
        !contains(shell, "resolve_folder_path(folder)") ||
        !contains(shell_data, "CF_HDROP") || !contains(shell, "IContextMenu") ||
        contains(shell, "IExplorerCommand") ||
        contains(shell, "SetMenuDefaultItem") ||
        !contains(shell_data, "CFSTR_PREFERREDDROPEFFECT") ||
        !contains(shell, "OleGetClipboard") ||
        !contains(shell, "clipboard_sources(request_)") ||
        !contains(installer_exe, "Directory\\Background\\shellex\\ContextMenuHandlers\\VelocityCopy") ||
        contains(installer_exe, "ExplorerCommandHandler") ||
        !contains(installer_exe, "DragDropHandlers")) {
        return fail(15, "Shell integration must retain explicit drag/drop commands and add on-demand clipboard paste without replacing Explorer defaults");
    }

    if (contains(recovery, "ContentDialog") || contains(recovery, "XamlRoot(") ||
        contains(conflict, "ContentDialog") ||
        contains(conflict, "ShowNativeDecisionDialog") ||
        !contains(conflict, "show_decision_async(")) {
        return fail(16, "decisions must use top-level surfaces outside the compact XAML root; conflict uses the WinUI decision surface");
    }

    if (!contains(conflict, "conflict.conflict_destination.wstring()") ||
        !contains(conflict, "conflict.conflict_source.wstring()") ||
        !contains(conflict, "RequestDecisionAsync(std::move(options))") ||
        contains(app, "ShowNativeDecisionDialog") || contains(recovery, "ShowNativeDecisionDialog") ||
        contains(app, "NativeDialogChoice") || contains(recovery, "NativeDialogChoice") ||
        !contains(app, "RequestDecisionAsync({") || !contains(recovery, "RequestDecisionAsync({")) {
        return fail(17, "all runtime decisions must use the serialized WinUI decision surface");
    }
    const auto drop = body_of(window, "fire_and_forget MainWindow::HandleDropAsync(");
    const auto await_items = drop.find("co_await args.DataView().GetStorageItemsAsync()");
    if (await_items == std::string::npos ||
        drop.find("const auto target_gate = append_gate_") > await_items ||
        drop.find("const auto target_destination = active_destination_") > await_items ||
        !contains(drop, "append_gate_ == target_gate") ||
        drop.find("if (!target_is_current())", await_items) > drop.find("AppendTransfer(")) {
        return fail(15, "an asynchronous drop must remain bound to its accepted session");
    }

    // makensis reads BOM-less scripts in the build machine's ANSI code page, which turns the
    // Spanish strings into mojibake; both the BOM and the explicit charset keep them UTF-8.
    if (!installer_exe.starts_with("\xEF\xBB\xBF") ||
        !contains(package_workflow, "/INPUTCHARSET UTF8")) {
        return fail(18, "the installer script must be compiled as UTF-8");
    }

    return 0;
}

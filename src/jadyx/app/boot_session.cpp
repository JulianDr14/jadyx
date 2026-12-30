// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Headless GATE-2 boot frontend for the Xbox/UWP AppContainer target.
//
// Brings up Core::System with the D3D12 renderer + native XAudio2 output, loads a payload staged in the
// app's sandboxed local storage, runs it through the dynarmic JIT, and emits a deterministic
// JIT-liveness marker. Input is the Xbox gamepad and/or a boot.cfg script
// (uwp_input.h).
//
// The Core::System bring-up is modeled on the proven desktop boot in src/yuzu_cmd/yuzu.cpp; the
// WinRT IFrameworkView wrapper is the UWP entry point that drives it.
//
// JIT-LIVENESS CONTRACT (agreed with AGENT QA for the GATE-2 checklist): GATE 2 means "Eden executed
// guest code via the JIT", not "the process didn't crash". The homebrew NRO (NO keys/firmware/ROM â€”
// house rule) issues svcOutputDebugString with the exact sentinel below; Eden's SVC handler logs
// OutputDebugString, so observing this line is positive proof the JIT decoded + executed guest code.


#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include <fmt/format.h>
#include <winrt/base.h>
#include <winrt/Windows.ApplicationModel.h>
#include <winrt/Windows.Storage.h>

#include "common/bug_tracker.h"
#include "common/fs/path_util.h"
#include "common/logging.h"
#include "common/scm_rev.h"
#include "common/settings.h"
#include "common/windows/cpu_pin.h"
#include "common/windows/sampling_profiler.h"
#include "core/arm/jit_prewarm.h"
#include "core/core.h"
#include "core/cpu_manager.h"
#include "core/file_sys/common_funcs.h"
#include "core/file_sys/content_archive.h"
#include "core/file_sys/control_metadata.h"
#include "core/file_sys/patch_manager.h"
#include "core/file_sys/registered_cache.h"
#include "core/file_sys/vfs/vfs_real.h"
#include "core/hle/kernel/guest_probe.h"
#include "core/hle/kernel/k_process.h"
#include "core/memory.h"
#include "core/memory/cheat_engine.h"
#include "core/hle/kernel/svc/svc_debug_string.h" // Kernel::Svc::SetDebugStringObserver
#include "core/hle/service/acc/profile_manager.h"
#include "core/hle/service/am/applet_manager.h"
#include "core/hle/service/am/frontend/applets.h"
#include "core/hle/service/filesystem/filesystem.h"
#include "core/loader/loader.h"
#include "core/perf_stats.h"
#include "hid_core/hid_core.h"
#include "video_core/frame_trace.h"
#include "video_core/gpu.h"
#include "video_core/gpu_thread.h"
#include "video_core/host1x/host1x.h"
#include "video_core/host1x/syncpoint_manager.h"
#include "video_core/performance_overlay.h"
#include "video_core/rasterizer_interface.h"
#include "video_core/renderer_base.h"

#include "jadyx/app/boot_config.h"
#include "jadyx/app/boot_diag.h"
#include "jadyx/app/boot_renderer_decls.h"
#include "jadyx/app/boot_session.h"
#include "jadyx/app/boot_settings.h"
#include "jadyx/app/boot_state.h"
#include "jadyx/app/freeze_watch.h"
#include "jadyx/app/headless_emu_window.h"
#include "jadyx/app/prewarm_budget.h"
#include "jadyx/app/session_memory.h"
#include "jadyx/app/session_menu.h"
#include "jadyx/content/content_service.h"
#include "jadyx/game/motion_view.h"
#include "jadyx/game/uwp_software_keyboard.h"
#include "jadyx/i18n/localization.h"
#include "jadyx/input/uwp_input.h"
#include "jadyx/library/game_library.h"
#include "jadyx/library/play_history.h"
#include "jadyx/mods/mod_framework.h"
#include "jadyx/mods/mod_layout.h"
#include "jadyx/mods/mod_log.h"
#include "jadyx/mods/mod_settings.h"
#include "jadyx/pulse/pulse_gate.h"
#include "jadyx/pulse/pulse_screen.h"
#include "jadyx/pulse/pulse_sessions.h"
#include "jadyx/pulse/pulse_store_gate.h"
#include "jadyx/settings/uwp_system_settings.h"
#include "jadyx/network/error_report.h"
#include "jadyx/network/nextendo/bcat_sync.h"
#include "jadyx/network/nextendo/service.h"
#include "jadyx/network/online_rooms.h"
#include "jadyx/settings/nextendo_page.h"
#include "jadyx/storage/network_import_gate.h"
#include "jadyx/storage/utf8.h"
#include "jadyx/storage/uwp_file_manager.h"
#include "jadyx/storage/uwp_rom_storage.h"
#include "jadyx/ui/launch_splash.h"

namespace Jadyx {

constexpr const char* JIT_LIVENESS_SENTINEL = "JADYX_JIT_ALIVE";
// Emitted by the payload after its framebuffer loop, so the boot keeps presenting until then.
constexpr const char* GFX_DONE_SENTINEL = "JADYX_GFX_DONE";


namespace {

// As Eden's firmware applet launcher: the applet's program from the system NAND, run as a
// library applet so AM hands it the input it would get from a game.
constexpr u64 mii_edit_program_id = static_cast<u64>(Service::AM::AppletProgramId::MiiEdit);

/// GameSession::Run's status when the game asked to start one of its programs (ExecuteProgram,
/// RestartProgram): RunHeadlessBoot boots it on a fresh System. Never leaves RunHeadlessBoot.
constexpr int PROGRAM_CHANGE = 21;

/// What a game hands the program it starts: which one, and from where.
struct ProgramChange {
    std::size_t program_index{};
    /// The program that asked, as Qt passes it: the loader picks the next one by its title.
    u64 previous_program_id{};
    /// The launch's missing-content allowance; the library grants it once per launch.
    bool allow_missing{};
    /// The data the game left for the next program (PushToUserChannel / the launch parameter).
    std::vector<std::vector<u8>> user_channel;
};

/// One game on a built System: finds its content, loads it, runs it and shuts it down. Declared in
/// the order the session needs things torn down: last first.
class GameSession {
public:
    GameSession(Core::System& system_, HeadlessEmuWindow& emu_window_, GamepadInput& input_,
                std::string& nro_path_, const BootSurface& surface_,
                const BootConfig& config_, bool mii_editor_,
                const ProgramChange* started_by_ = nullptr)
        : system{system_}, emu_window{emu_window_}, input{input_}, nro_path{nro_path_},
          surface{surface_}, config{config_}, mii_editor{mii_editor_}, started_by{started_by_},
          boot_screen{config_.play && surface_.core_window != nullptr && !config_.null_renderer} {}

    /// A process exit-style status, or PROGRAM_CHANGE with NextProgram() set.
    int Run();
    /// The program the game asked for, once Run returned PROGRAM_CHANGE.
    ProgramChange NextProgram() const {
        return {.program_index = static_cast<std::size_t>(requested_program.load()),
                .previous_program_id = program_id,
                .allow_missing = allow_missing};
    }

private:
    void Shutdown();
    /// Each returns a status when the session ended there.
    std::optional<int> PrepareContent();
    std::optional<int> LoadGuest();
    void EndBootScreen();
    void WatchSentinels();
    void StartGpu();
    void PrepareGame();
    void PreparePlugins();
    void StartGuest();
    int RunGpuFailureProbe();
    void FinishPrewarmBudget(u32 tick);
    /// Tells Nextendo a game starts; the advice to show the player, or empty.
    std::wstring StartNextendo();
    /// Nextendo is chosen and the game sees a network: its BCAT package, before guest code runs.
    void SyncNextendoBcat();
    int PlayLoop();
    int TimedRun();
    int WaitForSentinels();

    Core::System& system;
    HeadlessEmuWindow& emu_window;
    GamepadInput& input;
    std::string& nro_path;
    const BootSurface& surface;
    const BootConfig& config;
    const bool mii_editor;
    // Set when the game started this program from another one (RunHeadlessBoot's loop).
    const ProgramChange* const started_by;
    // Played by hand: the launch splash stays up from the library's exit to the game's first
    // frame. The renderer takes the window from the frontend's splash, then draws it itself until
    // the guest is about to run.
    const bool boot_screen;

    /// The D3D12 device was already gone when Load returned: the game never started.
    bool lost_during_start{};
    // Set only after a failed Load has returned from Core's own synchronous cleanup.
    // Other early Load failures still require the frontend to tear down the kernel.
    bool load_already_shutdown = false;
    // Set before system.Load, which brings the kernel up. A session that ends earlier (no Mii
    // editor in the NAND, blocked content) has no kernel to pause or tear down.
    bool load_started = false;
    // Shown while Pulse saves or resumes a session (pulse_screen.h); it draws through the GPU
    // thread, so it goes before anything is torn down.
    std::optional<PulseScreen> pulse_screen;
    // The splash over the guest's first frames (launch_splash.h); it draws as the Pulse screen.
    std::optional<LaunchScreen> launch_screen;
    // Only while played. First in Shutdown, as its workers read the System.
    std::optional<SessionMemory> memory;
    FileSys::ManualContentProvider manual_provider;
    Jadyx::UwpSoftwareKeyboard* keyboard_applet = nullptr;
    Content::LaunchResolution content;
    Service::AM::FrontendAppletParameters load_parameters;
    std::atomic<bool> guest_exited{false};
    // The program index the game asked to start, -1 until it does. Set from a guest service
    // thread; the play loop ends the session for it.
    std::atomic<s64> requested_program{-1};
    bool allow_missing = false;
    std::optional<Common::Pulse::Identity> pulse_identity;
    bool gpu_started = false, resumed = false;
    std::mutex live_mutex;
    std::condition_variable live_cv;
    std::atomic<bool> jit_alive{false};
    std::atomic<bool> gfx_done{false};
    u64 program_id{};
    bool nextendo_playing{}; ///< GameStarted was sent; Shutdown sends GameEnded.
    PrewarmBudget prewarm_budget;
};

int GameSession::Run() {
    if (const auto status = PrepareContent()) return *status;
    if (const auto status = LoadGuest()) return *status;
    WatchSentinels();
    StartGpu();
    PrepareGame();
    StartGuest();
    if (config.gpu_failure_probe) return RunGpuFailureProbe();
    if (config.play) return PlayLoop();
    if (config.run_seconds > 0) return TimedRun();
    return WaitForSentinels();
}

// Stops what runs over the System, then the guest. Every way out of a session that got this far.
void GameSession::Shutdown() {
    if (std::exchange(nextendo_playing, false)) Network::Nextendo::GameEnded();
    memory.reset();
    pulse_screen.reset();
    launch_screen.reset();
    Common::SamplingProfiler::Stop(); // writes the window in progress, if it runs
    Common::SamplingProfiler::SetGuestCodeReader({}, 0);
    if (config.gpu_failure_probe) WriteDiag("GPU recovery shutdown: input.Stop");
    input.Stop();
    Kernel::Svc::SetDebugStringObserver(nullptr); // detach before teardown
    Mods::ModLog::Detach();
    if (load_already_shutdown) {
        WriteDiag("shutdown: failed Load already cleaned up Core; skipping Pause and second shutdown");
    } else if (!load_started) {
        WriteDiag("shutdown: ended before Load; no kernel to pause or tear down");
    } else {
        if (g_gpu_command_failed.load(std::memory_order_acquire)) {
            // A discarded GPU batch may never signal a guest syncpoint. Release CPU owners
            // before Pause waits for them; Core shutdown repeats this idempotent cancellation.
            WriteDiag("GPU recovery shutdown: cancel waits before Pause");
            system.Host1x().GetSyncpointManager().CancelWaits();
            system.GPU().NotifyShutdown();
        }
        if (config.gpu_failure_probe) WriteDiag("GPU recovery shutdown: system.Pause");
        void(system.Pause());
        if (config.gpu_failure_probe) WriteDiag("GPU recovery shutdown: ShutdownMainProcess");
        system.ShutdownMainProcess();
    }
    if (config.gpu_failure_probe) WriteDiag("GPU recovery shutdown: HID unload");
    system.HIDCore().UnloadInputDevices();
    Common::BugTracker::RequestFlush(); // this game's summary, before the next one starts
    Jadyx::ErrorReport::GameEnded();     // its bugs go to the collector in the background
    Mods::ModLog::Clear();
    WriteDiag("step: shutdown complete");
}

std::optional<int> GameSession::PrepareContent() {
    // Filesystem + content plumbing, as yuzu_cmd does it, plus the manual content provider the Qt
    // and Android frontends fill from their game lists: a game dump loaded straight from its file
    // is only found through it, and without it the game has no control data (NACP), so no save
    // data sizes, and aborts.
    system.SetContentProvider(std::make_unique<FileSys::ContentProviderUnion>());
    system.RegisterContentProvider(FileSys::ContentProviderUnionSlot::FrontendManual,
                                   &manual_provider);
    system.SetFilesystem(MakeUwpFilesystem());
    system.GetFileSystemController().CreateFactories(*system.GetFilesystem());
    // A program the game started gets what the game left for it; a launch from the library, nothing.
    if (started_by) system.GetUserChannel() = started_by->user_channel;
    else system.GetUserChannel().clear();
    // Before Load: games read the profile name when they start.
    if (ApplyUserName(system.GetProfileManager(), LoadSystemSettings().user_name)) {
        WriteDiag("step: profile name from Settings > System");
    }
    // Played by hand, a game asking for text gets the on-screen keyboard (uwp_software_keyboard.h);
    // unattended runs keep the core's stand-in, which answers on its own.
    if (config.play) {
        auto keyboard = std::make_unique<Jadyx::UwpSoftwareKeyboard>();
        keyboard_applet = keyboard.get();
        Service::AM::Frontend::FrontendAppletSet applets; // The others stay the core's.
        applets.software_keyboard = std::move(keyboard);
        system.SetFrontendAppletSet(std::move(applets));
    }
    if (mii_editor) {
        const auto applet = system.GetFileSystemController().GetSystemNANDContents()->GetEntry(
            mii_edit_program_id, FileSys::ContentRecordType::Program);
        if (!applet) {
            WriteDiag("mii editor: not in the system NAND");
            Shutdown(); return MII_EDITOR_MISSING;
        }
        nro_path = applet->GetFullPath();
        system.GetFrontendAppletHolder().SetCurrentAppletId(Service::AM::AppletId::MiiEdit);
        WriteDiag("step: mii editor from the system NAND");
    } else if (const auto file = system.GetFilesystem()->OpenFile(nro_path, FileSys::OpenMode::Read);
        file != nullptr && manual_provider.AddEntriesFromContainer(file)) {
        WriteDiag("step: game contents registered");
    }
    allow_missing = started_by ? started_by->allow_missing : Content::ConsumeAllowMissing(nro_path);
    content = mii_editor ? Content::LaunchResolution{} :
        Content::ResolveLaunchContent(*system.GetFilesystem(), nro_path, manual_provider,
                                      allow_missing);
    if (content.error != Content::Error::None) {
        WriteDiag("content: launch blocked error=" + std::to_string(static_cast<int>(content.error)));
        Shutdown(); return 16;
    }
    if (content.managed)
        system.GetContentProviderUnion().SetApplicationContentOverride(content.application, &manual_provider);
    // The player's mod choices (which are off, and their order) before the loader reads any mod,
    // and nothing left of an install the app closed during.
    Mods::ClearScratch(Mods::DefaultModPaths());
    Mods::ApplyModChoices(Mods::DefaultModPaths());
    ConsumeStorageReadFailure();
    WriteDiag("step: filesystem factories created");
    return std::nullopt;
}

// Stops the renderer's splash before anything else presents.
void GameSession::EndBootScreen() {
    if (!boot_screen) return;
    D3D12::EndBootScreen(system.Renderer());
    SetLaunchStep(LaunchStep::Starting);
}

std::optional<int> GameSession::LoadGuest() {
    // As yuzu_cmd. Without the Application applet id, AM never sends the focus messages and a game
    // waits for them forever after its first ReceiveMessage (homebrew does not wait).
    load_parameters = mii_editor ?
        Service::AM::FrontendAppletParameters{
            .program_id = mii_edit_program_id,
            .applet_id = Service::AM::AppletId::MiiEdit,
            .applet_type = Service::AM::AppletType::LibraryApplet,
        } :
        Service::AM::FrontendAppletParameters{
            .applet_id = Service::AM::AppletId::Application,
        };
    // A program the game started, as Qt's OnExecuteProgram: launched by the application, so AM
    // hands it the user channel, and found by the asking program's title.
    if (started_by) {
        load_parameters.launch_type = Service::AM::LaunchType::ApplicationInitiated;
        load_parameters.program_index = static_cast<s32>(started_by->program_index);
        const u64 previous = started_by->previous_program_id;
        if (previous > static_cast<u64>(Service::AM::AppletProgramId::MaxProgramId)) {
            load_parameters.program_id = previous;
            load_parameters.previous_program_index =
                static_cast<s32>(previous - FileSys::GetBaseTitleID(previous));
        }
        WriteDiag("step: program " + std::to_string(started_by->program_index) +
                  " started by the game, " + std::to_string(started_by->user_channel.size()) +
                  " user channel entries");
    }
    // A guest that ends on its own (the Mii editor when the player is done) goes back to the
    // library; the play loop sees this between frames.
    system.RegisterExitCallback([this] { guest_exited.store(true); });
    // Run with no caller, the editor ends by asking to return to the main program
    // (ILibraryAppletSelfAccessor::ExitProcessAndReturn); here that is the library. A game asking
    // for one of its programs (a chapter, a restart) gets it on a fresh System.
    if (mii_editor)
        system.RegisterExecuteProgramCallback([this](std::size_t) { guest_exited.store(true); });
    else
        system.RegisterExecuteProgramCallback([this](std::size_t index) {
            requested_program.store(static_cast<s64>(index));
        });
    // Pulse: the identity this boot would save under, and the session it resumes if one matches.
    // Not in a multiplayer room, nor on Nextendo: a resumed snapshot would bring back a session the
    // room (or the server) never saw.
    // Not for a program the game started: a resume would replace it with the kept one, and a
    // session kept from a program other than the first would resume into the wrong program.
    const bool started_other_program = started_by && started_by->program_index != 0;
    const bool online_play = Online::InRoom() || Network::Nextendo::ServicePreferences().use_nextendo;
    // Nor for a game with a plugin loader: its plugins hold sockets and patched code, and a session
    // kept before a mod was installed would come back without it.
    const auto mod_paths = Mods::DefaultModPaths();
    const u64 base_title = FileSys::GetBaseTitleID(content.application);
    const bool plugins = !mii_editor &&
        Mods::HasPluginLoader(mod_paths.load, Common::FS::GetEdenPath(Common::FS::EdenPath::SDMCDir),
                              Mods::TitleFolder(base_title), Mods::DisabledFolders(mod_paths, base_title));
    if (plugins) WritePulseLog("the game runs plugins: no resume and no save this boot");
    if (config.pulse_sessions && PulseSessions::Enabled() && !mii_editor && !online_play && !plugins &&
        !started_other_program) {
        try {
            const auto file = system.GetFilesystem()->OpenFile(nro_path, FileSys::OpenMode::Read);
            const auto user = system.GetProfileManager().GetUser(0);
            if (file && user) {
                pulse_identity = PulseSessions::IdentityFor(nro_path, user->uuid, file->GetSize(),
                                                            content.application, content.version,
                                                            content.build_id);
            }
        } catch (const std::exception& e) {
            WritePulseLog(std::string("no identity: ") + e.what());
        }
    } else if (config.pulse_sessions && online_play) {
        WritePulseLog(Online::InRoom() ? "in a multiplayer room: no resume and no save this boot"
                                       : "on Nextendo: no resume and no save this boot");
    }
    if (boot_screen) {
        D3D12::SetWindowHandoff(ReleaseLaunchSplash);
        D3D12::SetBootScreen(DrawLaunchSplash);
    }
    Core::SystemResultStatus load_result{Core::SystemResultStatus::ErrorNotInitialized};
    if (pulse_identity && config.pulse_resume && !started_by &&
        PulseSessions::CanResume(*pulse_identity)) {
        WritePulseLog("resuming the kept session | " + MemoryReport());
        const auto resume_start = std::chrono::steady_clock::now();
        bool loaded = false;
        try {
            PulseSessions::Resume(system, *pulse_identity, [&](const Kernel::ProcessLayoutPin& pin) {
                system.Kernel().PinNextProcessLayout(pin);
                loaded = true;
                load_started = true;
                load_result = system.Load(emu_window, nro_path, load_parameters);
                load_already_shutdown = load_result != Core::SystemResultStatus::Success &&
                                        system.IsShuttingDown();
                if (load_result != Core::SystemResultStatus::Success) {
                    throw std::runtime_error("system.Load failed");
                }
                // The services the restore rebuilds talk to the GPU, as in the test bench.
                EndBootScreen();
                system.GPU().Start();
                system.GetCpuManager().OnGpuReady();
                gpu_started = true;
                std::string title;
                void(system.GetAppLoader().ReadTitle(title));
                pulse_screen.emplace(system, PulseScreen::Kind::Resume, Utf8ToUtf16(title));
            });
            resumed = true;
            WritePulseLog("session resumed in " +
                      std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(
                                         std::chrono::steady_clock::now() - resume_start)
                                         .count()) +
                      " ms | " + MemoryReport());
        } catch (const std::exception& e) {
            WritePulseLog(std::string("resume failed: ") + e.what());
            if (loaded) {
                // This System holds a half-rebuilt process and is never run: a fresh one boots.
                Shutdown();
                return PULSE_RESUME_FAILED;
            }
            PulseSessions::SetNotice(I18n::ToUtf8(I18n::Tr(I18n::Text::PulseNotResumed)));
        }
    }
    if (!resumed) {
        load_started = true;
        load_result = system.Load(emu_window, nro_path, load_parameters);
        load_already_shutdown = load_result != Core::SystemResultStatus::Success &&
                                system.IsShuttingDown();
    }
    // Unused when Load failed before the renderer came up.
    D3D12::SetWindowHandoff(nullptr);
    D3D12::SetBootScreen(nullptr);
    WriteDiag("step: system.Load() returned status " +
              std::to_string(static_cast<int>(load_result)) + " | " + MemoryReport());
    WriteDiag("memory map: " + LargestAllocations());
    if (load_result != Core::SystemResultStatus::Success) {
        LOG_CRITICAL(Frontend, "Headless boot: failed to load {} (status {})", nro_path,
                     static_cast<int>(load_result));
        // Some early Load failures leave kernel objects; others already shut Core down.
        // Stop frontend owners in both cases, but never run the kernel's teardown twice.
        Shutdown();
        // The loader already looked for the ExeFS in an installed update before giving up.
        if (load_result == Core::SystemResultStatus(u32(Core::SystemResultStatus::ErrorLoader) +
                                                    u32(Loader::ResultStatus::ErrorNoExeFS))) {
            return UPDATE_REQUIRED;
        }
        return 2;
    }
    // Lost while the renderer came up, but noticed by none of its calls. The game ends on its first
    // commands, through the usual recovery: Core cannot be torn down before it has run.
    lost_during_start = !resumed && D3D12::IsDeviceLost(system.Renderer());
    if (lost_during_start) WriteDiag("step: the D3D12 device was lost during the start");
    ApplyGameLanguage(system);
    if (config.bug_tracker) {
        const u64 id = system.GetApplicationProcessProgramID();
        std::string title;
        void(system.GetAppLoader().ReadTitle(title));
        Common::BugTracker::SetTitle(id, title);
        // The version with the update applied, as the player sees it.
        std::string version;
        const FileSys::PatchManager patches{FileSys::GetBaseTitleID(id), system.GetFileSystemController(),
                                            system.GetContentProvider()};
        if (const auto control = patches.GetControlMetadata(); control.first) {
            version = control.first->GetVersionString();
        }
        Jadyx::ErrorReport::GameStarted(id, std::move(title), std::move(version));
    }
    return std::nullopt;
}

void GameSession::WatchSentinels() {
    // Install the JIT-liveness observer BEFORE running any guest code: it watches every guest
    // svcOutputDebugString chunk for the sentinel and signals the wait below. Cheap no-op for any
    // write that isn't the sentinel; zero cost in builds that never install an observer.
    Kernel::Svc::SetDebugStringObserver([&](std::string_view chunk) {
        if (chunk.find(JIT_LIVENESS_SENTINEL) != std::string_view::npos) {
            jit_alive.store(true, std::memory_order_release);
            live_cv.notify_all();
        }
        if (chunk.find(GFX_DONE_SENTINEL) != std::string_view::npos) {
            gfx_done.store(true, std::memory_order_release);
            live_cv.notify_all();
        }
    });
}

void GameSession::StartGpu() {
    // Start the GPU host thread (null renderer â€” no device) and release the CPU manager.
    if (!gpu_started) {
        system.GPU().Start();
        WriteDiag("step: GPU host thread started");
        system.GetCpuManager().OnGpuReady();
    }

    if (Settings::values.use_disk_shader_cache.GetValue()) {
        // As yuzu_cmd: build the pipelines earlier sessions saved (LocalState/jadyx/shader/<title>/
        // d3d12.bin) before the guest runs, so they do not stutter in; the ones the game meets
        // later are appended to the file. The renderer shows the progress on screen.
        WriteDiag("step: building the disk shader cache | " + MemoryReport());
        VideoCore::RendererBase& renderer = system.Renderer();
        if (pulse_screen) pulse_screen->ShadersStarting();
        renderer.ReadRasterizer()->LoadDiskResources(
            system.GetApplicationProcessProgramID(), std::stop_token{},
            [this, &renderer](VideoCore::LoadCallbackStage, size_t done, size_t total) {
                // A resume's screen and the splash show the count themselves; two presenters
                // would race.
                if (pulse_screen) pulse_screen->Shaders(done, total);
                else if (boot_screen) SetLaunchStep(LaunchStep::Shaders, done, total);
                else D3D12::ShowLoadProgress(renderer, done, total);
            });
        WriteDiag("step: disk shader cache built | " + MemoryReport());
    }
}

void GameSession::PrepareGame() {
    program_id = system.GetApplicationProcessProgramID();
    ApplyGameGraphics(system, config, LoadGameGraphics(program_id));
    // The game's own controller style replaces Settings' one boot applied, before any guest code.
    const GameControllerBasics basics = LoadGameControllerBasics(program_id);
    input.SetGameControllerBasics(basics, false);
    if (basics.style && *basics.style != input.Options().style) {
        ApplyControllerStyleSettings(*basics.style);
        system.HIDCore().ReloadInputDevices();
    }
    input.SetGameRightStick(LoadGameRightStick(program_id));
    input.SetMotion(LoadGameMotion(program_id));
    input.SetGameRumble(LoadGameRumble(program_id));
    if (!mii_editor) PreparePlugins();
    // The game's own offline mode over Settings > System's, before any guest code runs; boot.cfg's
    // airplane=1 wins over both.
    if (const auto offline = LoadGameOfflineMode(program_id); offline && !config.airplane_mode)
        Settings::values.airplane_mode.SetValue(*offline);
    // In a multiplayer room, or on Nextendo, the game must see a network: it is how it reaches
    // the others.
    const bool online_play = Online::InRoom() || Network::Nextendo::ServicePreferences().use_nextendo;
    if (online_play && !config.airplane_mode && Settings::values.airplane_mode.GetValue()) {
        Settings::values.airplane_mode.SetValue(false);
        WriteDiag(Online::InRoom() ? "network: in a multiplayer room, offline mode is off for this game"
                                   : "network: on Nextendo, offline mode is off for this game");
    }
    WriteDiag(Settings::values.airplane_mode.GetValue() ? "network: offline mode, the game sees no internet"
                                                        : "network: the game sees the internet");
    SyncNextendoBcat();
    prewarm_budget = PrewarmBudget{LoadPrewarmStep(program_id)};
    if (config.jit_prewarm != BootConfig::JitPrewarm::Off) {
        // All guest cores are still stopped. Each owns a separate JIT; never
        // compile into an instance concurrently with Run or another compiler.
        // A resume warms too: its JIT starts empty like a boot's, and without the pass the
        // whole game compiled in its first minute (bursts of 25k blocks in one frame). The
        // blocks are checked against the restored code, so a session's own loads are safe.
        if (auto* process = system.ApplicationProcess()) {
            const u64 prewarm_mib =
                config.jit_prewarm_mib != 0 ? config.jit_prewarm_mib : prewarm_budget.MiBPerCore();
            WriteDiag(std::string{"step: CPU JIT profile/prewarm starting ("} +
                      (process->Is64Bit() ? "A64" : "A32") + "), " +
                      std::to_string(prewarm_mib) + " MiB per core" +
                      (config.jit_prewarm_mib != 0 ? " (boot.cfg)" : "") + " | " +
                      MemoryReport());
            if (pulse_screen) pulse_screen->CpuStarting();
            Core::ConfigureApplicationPrewarm(system,
                config.jit_prewarm == BootConfig::JitPrewarm::Warm,
                [this](size_t done, size_t total) {
                    // A resume's screen and the splash show the count themselves; two presenters
                    // would race.
                    if (pulse_screen) pulse_screen->Cpu(done, total);
                    else if (boot_screen) SetLaunchStep(LaunchStep::Cpu, done, total);
                    else D3D12::ShowCpuLoadProgress(system.Renderer(), done, total);
                },
                prewarm_mib * PrewarmBudget::MiB);
            WriteDiag("step: CPU JIT profile/prewarm ready | " + MemoryReport());
        }
    }
}

// A game with a plugin loader: its plugins' settings on the emulated SD card and their log.
void GameSession::PreparePlugins() {
    const u64 title = FileSys::GetBaseTitleID(program_id);
    auto& profiles = system.GetProfileManager();
    const auto playing = profiles.GetUser(0);
    if (!Mods::ModLog::Start(title, playing ? playing->AsU128() : u128{})) return;
    WriteDiag("mods: the game runs with a plugin loader, log in jadyx_mods.txt");
    if (title != Mods::ArcropolisTitle) return;
    const auto sd = Common::FS::GetEdenPath(Common::FS::EdenPath::SDMCDir);
    for (std::size_t i = 0; i < Service::Account::MAX_USERS; ++i) {
        const auto user = profiles.GetUser(i);
        if (!user || user->IsInvalid()) continue;
        const auto id = user->AsU128();
        if (!Mods::PrepareArcropolis(sd, id[0], id[1])) WriteDiag("mods: ARCropolis' settings could not be written");
    }
}

void GameSession::StartGuest() {
    if (auto* process = system.ApplicationProcess()) {
        Common::SamplingProfiler::SetGuestCodeReader(
            [&guest = process->GetMemory()](u64 address, void* out, size_t size) {
                return guest.ReadBlock(address, out, size);
            },
            GetInteger(process->GetPageTable().GetCodeRegionStart()));
    }
    if (config.profile) {
        const auto output =
            Common::FS::GetEdenPath(Common::FS::EdenPath::LogDir) / "jadyx_profile.txt";
        Common::SamplingProfiler::Start({.hz = config.profile_hz,
                                         .window_seconds = config.profile_window,
                                         .output = output});
        WriteDiag("step: sampling profiler on, " + std::to_string(config.profile_hz) +
                  " Hz, " + std::to_string(config.profile_window) + " s windows");
    }
    // Run the guest. CpuManager spins up guest threads; dynarmic compiles + executes their code.
    // A resume's screen stays over it until the game presents.
    if (pulse_screen) pulse_screen->GameStarting();
    // The splash goes on over the guest until the game presents (a resume's screen ended it).
    if (boot_screen && !pulse_screen) {
        EndBootScreen();
        launch_screen.emplace(system);
    }
    void(system.Run());
    WriteDiag("step: CPU pin " + Common::Windows::CpuPinReport());
    input.Start(system.HIDCore());
}

int GameSession::RunGpuFailureProbe() {
    WriteDiag("GPU recovery probe: injecting callback failure");
    system.GPU().RunOnGpuThread([&] {
        if (config.gpu_removal_probe) {
            D3D12::RemoveDeviceForProbe(system.Renderer());
        }
        throw std::runtime_error("injected GPU allocation failure for recovery gate");
    });
    WriteDiag("GPU recovery probe: failed callback waiter released");
    // Completion of a second request also proves that the failed GPU thread can drain host
    // sync work after its observer has run, without racing that observer's notification.
    system.GPU().RunOnGpuThread([] {});
    WriteDiag("GPU recovery probe: second callback completed");
    if (!g_gpu_command_failed.load(std::memory_order_acquire)) {
        throw std::runtime_error("GPU exception recovery probe did not notify frontend");
    }
    WriteDiag("GPU recovery probe: starting shutdown");
    Shutdown();
    WriteDiag("GPU failure recovery probe PASS: host waiter released and shutdown completed");
    return 0;
}

// The next session's prewarm budget follows this one's headroom (PrewarmBudget).
void GameSession::FinishPrewarmBudget(u32 tick) {
    if (prewarm_budget.Finish(tick / TICKS_PER_SECOND)) {
        SavePrewarmStep(program_id, static_cast<std::int32_t>(prewarm_budget.Step()));
        WriteDiag("JIT prewarm budget raised to " +
                  std::to_string(prewarm_budget.MiBPerCore()) +
                  " MiB per core for this game's next session");
    }
}

void GameSession::SyncNextendoBcat() {
    namespace Nx = Network::Nextendo;
    if (mii_editor || program_id == 0 || Settings::values.airplane_mode.GetValue() ||
        !Nx::ServicePreferences().use_nextendo)
        return;
    const u64 title_id = FileSys::GetBaseTitleID(program_id);
    // The folder the emulated bcat services serve (BISFactory::GetBCATDirectory).
    const auto cache = Common::FS::GetEdenPath(Common::FS::EdenPath::NANDDir) / "system" / "save" /
                       "bcat" / fmt::format("{:016X}", title_id);
    const auto result = Nx::SyncBcat(title_id, cache, std::chrono::seconds{12});
    WriteDiag(std::string{"nextendo: BCAT "} + Nx::BcatSyncName(result.outcome) + " (" +
              result.detail + ")");
}

std::wstring GameSession::StartNextendo() {
    namespace Nx = Network::Nextendo;
    const u64 title_id = FileSys::GetBaseTitleID(program_id);
    // The name and version with the update applied, as the catalog lists them.
    std::string name;
    std::string version;
    const FileSys::PatchManager patches{title_id, system.GetFileSystemController(), system.GetContentProvider()};
    if (const auto control = patches.GetControlMetadata(); control.first) {
        name = control.first->GetApplicationName();
        version = control.first->GetVersionString();
    }
    if (name.empty()) void(system.GetAppLoader().ReadTitle(name));
    Nx::GameStarted(title_id, name);
    nextendo_playing = true;
    // Nextendo is the chosen network: the cheats the game booted with stop (the menu offers none).
    if (Nx::ServicePreferences().use_nextendo) {
        if (auto* engine = system.GetCheatEngine()) {
            engine->Reload({});
            WriteDiag("nextendo: cheats off while Nextendo is chosen");
        }
    }
    const auto check = Nx::CheckGame(title_id, version);
    const auto text = LaunchAdviceText(check.advice);
    if (text == I18n::Text::Count) return {};
    WriteDiag("nextendo: launch advice " + std::to_string(static_cast<int>(check.advice)));
    return I18n::Format(text, {Utf8ToUtf16(check.recommended_version), Utf8ToUtf16(version)});
}

int GameSession::PlayLoop() {
    // Played by hand: the guest runs until the app is closed from the console, which ends the
    // process. The diag keeps a heartbeat of how long it ran and how much memory it used.
    // Q on a keyboard (the PC) ends the session cleanly instead, so the run can be told apart
    // from a crash.
    WriteDiag("step: system.Run() issued, playing until the app is closed | " + MemoryReport());
    // Play history (play_history.h): the launch is recorded now, play time while the guest runs
    // (never with the menu open), saved each minute since the dashboard can end the process.
    std::optional<PlaySession> play_session;
    if (!mii_editor) play_session.emplace(nro_path, program_id);
    SessionMenu menu{{system, input, emu_window, config, surface, pulse_screen, launch_screen,
                      pulse_identity, keyboard_applet, program_id, mii_editor}};
    // Nextendo: presence says what is played, and the catalog's word on this game (a version it
    // does not accept, a game it does not serve) shows once the game draws, past the splash.
    std::wstring nextendo_notice;
    if (!mii_editor && program_id != 0) nextendo_notice = StartNextendo();
    constexpr u32 NextendoNoticeTick = 400; // 8 s
    constexpr auto TICK = std::chrono::milliseconds(20);
    memory.emplace(system, config, program_id, prewarm_budget);
    // Pulse: after a resume the presented frames are logged each second for 30 s, so a guest
    // that freezes shows when it stopped.
    u64 resume_frames = 0;
    // Report 0 and 2 of a freeze also list what each guest core runs and every guest thread.
    FreezeWatch freeze_watch{[&system = system] {
        return Kernel::GuestProbe::Report(system.Kernel(), 3, std::chrono::milliseconds{300});
    }};
    // The motion view (motion_view.h): redrawn every other tick while the emulated gyro is on,
    // removed once when it turns off or hides. Posted from here only, so never after Shutdown.
    bool motion_view_shown = false;
    const auto play_start = std::chrono::steady_clock::now();
    for (u32 tick = 1;; ++tick) {
        std::this_thread::sleep_for(TICK);
        if (tick == NextendoNoticeTick && !nextendo_notice.empty())
            menu.ShowNotice(L"NEXTENDO", std::move(nextendo_notice), std::chrono::seconds{8});
        if (tick % 2 == 0) {
            const MotionViewState view = input.MotionView();
            constexpr u32 MovingLingerMs = 2500;
            const bool visible = view.mode != MotionMode::Off && view.view != MotionViewMode::Hidden &&
                                 (view.view != MotionViewMode::Moving || view.still_ms < MovingLingerMs);
            if (visible) {
                const float seconds =
                    std::chrono::duration<float>(std::chrono::steady_clock::now() - play_start).count();
                D3D12::PostGameMotionView(system.Renderer(),
                                          DrawMotionView(view, D3D12::GameMenuScreenSize(system.Renderer()), seconds));
                motion_view_shown = true;
            } else if (motion_view_shown) {
                D3D12::PostGameMotionView(system.Renderer(), std::nullopt);
                motion_view_shown = false;
            }
        }
        freeze_watch.Tick(menu.IsOpen() || system.IsPaused());
        if (play_session) play_session->Tick(!menu.IsOpen());
        memory->Tick(tick, menu.IsOpen());
        if (ConsumeStorageReadFailure()) {
            WriteDiag("content: storage read failed; closing guest for library recovery");
            Shutdown(); return 16;
        }
        if (g_gpu_command_failed.load(std::memory_order_acquire)) {
            WriteDiag("GPU command failed; shutting down game for library recovery | " + MemoryReport());
            Shutdown();
            return lost_during_start ? 2 : 15; // 2: the game did not start
        }
        if (resumed && tick % TICKS_PER_SECOND == 0 && tick <= 30 * TICKS_PER_SECOND) {
            const u32 second = tick / TICKS_PER_SECOND;
            const u64 frames = system.GetPerfStats().TotalGameFrames();
            WritePulseLog("resumed +" + std::to_string(second) + " s: " +
                          std::to_string(frames - resume_frames) + " frames" +
                          (menu.IsOpen() ? " (menu)" : ""));
            resume_frames = frames;
        }
        if (config.hunt_at > 0 && tick == config.hunt_at * TICKS_PER_SECOND) {
            D3D12::HuntNextFrames();
            WriteDiag("hunt_at: bottleneck capture requested for next guest frames");
        }
        if (config.frame_trace_on_drop > 0 && tick == 1) {
            VideoCore::FrameTrace::ArmOnSwapIntervalRise(300, 180, config.frame_trace_on_drop);
            WriteDiag("frame_trace_on_drop: frame chain timeline armed");
        }
        if (config.frame_trace_at > 0 && tick == config.frame_trace_at * TICKS_PER_SECOND) {
            VideoCore::FrameTrace::Start(480);
            WriteDiag("frame_trace_at: frame chain timeline requested");
        }
        if (config.quit_at > 0 && tick == config.quit_at * TICKS_PER_SECOND) {
            WriteDiag("quit_at: shutting down | " + MemoryReport());
            FinishPrewarmBudget(tick);
            Shutdown();
            return 0;
        }
        if (Jadyx::QuitRequested()) {
            WriteDiag("step: Q pressed after " + std::to_string(tick / 50) +
                      " s, shutting down | " + MemoryReport());
            FinishPrewarmBudget(tick);
            Shutdown();
            LOG_INFO(Frontend, "Headless boot: session closed with Q.");
            return 0;
        }
        if (const s64 next = requested_program.load(); next >= 0) {
            WriteDiag("step: the game asked for its program " + std::to_string(next) + " after " +
                      std::to_string(tick / 50) + " s; starting it | " + MemoryReport());
            FinishPrewarmBudget(tick);
            Shutdown();
            return PROGRAM_CHANGE;
        }
        if (guest_exited.load()) {
            WriteDiag("step: the guest exited after " + std::to_string(tick / 50) +
                      " s; back to the library | " + MemoryReport());
            FinishPrewarmBudget(tick);
            Shutdown();
            return RETURN_TO_LIBRARY;
        }
        if (menu.Update() == SessionMenu::Outcome::BackToLibrary) {
            FinishPrewarmBudget(tick);
            Shutdown();
            return RETURN_TO_LIBRARY;
        }
        memory->Report(tick);
    }
}

int GameSession::TimedRun() {
    // Timed mode: the clock, or the payload's own end sentinel. The payload counts as having run if
    // the process is still alive when either comes; the log says what it drew.
    WriteDiag("step: system.Run() issued, running for " + std::to_string(config.run_seconds) +
              " s | " + MemoryReport());
    for (u32 second = 1; second <= config.run_seconds; ++second) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        if (ConsumeStorageReadFailure()) {
            WriteDiag("content: storage read failed; closing guest for library recovery");
            Shutdown(); return 16;
        }
        if (g_gpu_command_failed.load(std::memory_order_acquire)) {
            WriteDiag("GPU command failed during timed gate | " + MemoryReport());
            Shutdown();
            return lost_during_start ? 2 : 15; // 2: the game did not start
        }
        // A payload that says it has finished ends the run early; run_seconds is then a backstop.
        if (gfx_done.load(std::memory_order_acquire)) {
            WriteDiag("step: payload finished after " + std::to_string(second) + " s");
            break;
        }
        if (second % 10 == 0) {
            WriteDiag("step: running, " + std::to_string(second) + " s | " + MemoryReport());
            if (second % 30 == 0) {
                WriteDiag("memory map: " + LargestAllocations());
            }
        }
    }
    Shutdown();
    LOG_INFO(Frontend, "Headless boot: timed run of {} s finished.", config.run_seconds);
    return 0;
}

int GameSession::WaitForSentinels() {
    WriteDiag("step: system.Run() issued, waiting for the JIT sentinel | " + MemoryReport());

    // Headless: no window event loop. Wait for the guest to execute through the JIT and emit the
    // sentinel; the timeout is only a backstop (a hung/failed boot), not the success path.
    constexpr auto kLivenessTimeout = std::chrono::seconds(30);
    {
        std::unique_lock lock(live_mutex);
        live_cv.wait_for(lock, kLivenessTimeout,
                         [&] { return jit_alive.load(std::memory_order_acquire); });
    }
    const bool alive = jit_alive.load(std::memory_order_acquire);
    WriteDiag(std::string(alive ? "step: sentinel observed"
                                : "step: sentinel NOT observed within timeout") +
              " | " + MemoryReport());

    // With a real renderer the payload goes on to draw frames; keep the guest running so they reach
    // the screen, until it reports the loop finished (or the backstop expires).
    if (alive && surface.core_window != nullptr) {
        constexpr auto kGfxTimeout = std::chrono::seconds(30);
        {
            std::unique_lock lock(live_mutex);
            live_cv.wait_for(lock, kGfxTimeout,
                             [&] { return gfx_done.load(std::memory_order_acquire); });
        }
        WriteDiag(std::string(gfx_done.load() ? "step: framebuffer loop finished"
                                              : "step: framebuffer loop NOT finished in time") +
                  " | " + MemoryReport());
    }

    Shutdown();

    if (alive) {
        LOG_INFO(Frontend, "Headless boot: JIT liveness CONFIRMED ('{}' observed).",
                 JIT_LIVENESS_SENTINEL);
        return 0;
    }
    LOG_CRITICAL(Frontend, "Headless boot: JIT-liveness sentinel '{}' not observed within timeout.",
                 JIT_LIVENESS_SENTINEL);
    return 3;
}

} // namespace

// Returns a process exit-style status. 0 == boot reached the run phase cleanly.
int RunHeadlessBoot(const std::string& launch_path, const BootSurface& surface,
                    const BootConfig& config) {
    // The library's Mii editor entry boots the firmware's applet instead of a game.
    const bool mii_editor = launch_path == MiiEditorLaunch;
    std::string nro_path = launch_path;
    // The editor is not a game: no performance overlay over it; games get the player's choice back.
    struct OverlayRestore {
        bool active;
        ~OverlayRestore() {
            if (!active) return;
            const auto settings = LoadSystemSettings();
            PublishStatsOverlay(settings.show_performance_stats, settings.stats);
        }
    } overlay_restore{mii_editor};
    if (!config.log_filter.empty()) {
        Settings::values.log_filter = config.log_filter;
    }
    Common::Log::Initialize();
    if (config.bug_tracker) {
        // Idempotent: the library launches several games in one process.
        Common::BugTracker::Install(Common::FS::GetEdenPath(Common::FS::EdenPath::LogDir),
                                  std::string(Common::g_build_fullname) + " (" +
                                      Common::g_scm_desc + ")");
    }
    if (config.rom_storage_checks)
        return RunRomStorageGate(config.rom_storage_checks == 2, WriteDiag) ? 0 : 15;
    if (config.file_manager_gate) return RunFileManagerGate(WriteDiag) ? 0 : 15;
    if (config.log_export_gate) return RunLogExportGate(
        std::filesystem::path{std::wstring{winrt::Windows::Storage::ApplicationData::Current().LocalFolder().Path()}},
        WriteDiag) ? 0 : 15;
    if (config.network_import_gate) return RunNetworkImportGate(
        std::filesystem::path{std::wstring{winrt::Windows::Storage::ApplicationData::Current().LocalFolder().Path()}},
        WriteDiag) ? 0 : 15;
    ApplyBootConfig(config, surface, mii_editor);

    if (config.pulse_store) {
        const auto result = RunPulseStoreGate(
            {.diag = [](const std::string& line) { WriteDiag(line); }, .restart = [] { RestartApp(); }});
        if (result != PulseStoreGateResult::Pass) return 17;
        if (!config.pulse_cycles) return 0;
    }
    if (config.pulse_cycles) {
        return RunPulseGate(launch_path, {.cycles = config.pulse_cycles,
                                       .seed = config.pulse_seed,
                                       .core_window = config.null_renderer ? nullptr
                                                                           : surface.core_window,
                                       .width = surface.width,
                                       .height = surface.height,
                                       .diag = [](const std::string& line) { WriteDiag(line); }});
    }

    // A game that starts another of its programs (or restarts itself) gets it on a fresh System,
    // as each library launch does, with the data it left for it.
    std::optional<ProgramChange> program_change;
    for (;;) {
        Core::System system{};
        g_gpu_command_failed.store(false, std::memory_order_release);
        VideoCommon::GPUThread::SetExceptionObserver([](const char* message) {
            // Logged here, on the GPU thread: tells a stuck recovery apart from a GPU thread that
            // never got to report its failure.
            if (!g_gpu_command_failed.exchange(true, std::memory_order_acq_rel)) {
                WriteDiag(std::string("GPU thread reported a failure: ") + message);
            }
        });
        WriteDiag("step: Core::System constructed");
        system.Initialize();
        WriteDiag("step: system.Initialize() done");
        system.ApplySettings();
        WriteDiag("step: system.ApplySettings() done");

        HeadlessEmuWindow emu_window{surface.core_window, surface.width, surface.height};

        // Before Load, so HID starts with player 1 connected and bound to the gamepad engine.
        GamepadInput input{config.input_script};
        system.HIDCore().ReloadInputDevices();

        // The library's splash is gone: the renderer's own one covers the next program's load.
        if (program_change) SetLaunchStep(LaunchStep::Loading);
        GameSession session{system,     emu_window, input,
                            nro_path,   surface,    config,
                            mii_editor, program_change ? &*program_change : nullptr};
        const int status = session.Run();
        if (status != PROGRAM_CHANGE) return status;
        program_change = session.NextProgram();
        // Shutdown keeps it: the AM hands it to the next program at Load.
        program_change->user_channel = std::move(system.GetUserChannel());
    }
}

} // namespace Jadyx

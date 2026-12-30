// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Controller input for the Xbox/UWP frontend. Player 1 (a Pro Controller unless another style is
// chosen, controller_style.h) is fed from two sources:
// - the first Xbox gamepad (Windows.Gaming.Input), mapped by position like a Switch pad;
// - an optional boot.cfg script ("input=<seconds>:<buttons>[:<milliseconds>]"), so unattended
//   runs on the PC and the console press the same buttons at the same times.
// Both drive Eden's "virtual_gamepad" input engine, which hid_core binds to every player.

#pragma once

#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "common/common_types.h"
#include "jadyx/input/controller_basics.h"
#include "jadyx/input/controller_style.h"
#include "jadyx/input/motion_emu.h"
#include "jadyx/input/right_stick_settings.h"
#include "jadyx/input/rumble_settings.h"
#include "jadyx/ui/ui_actions.h"
#include "jadyx/ui/text_entry.h"

namespace Core::HID {
class HIDCore;
}
namespace InputCommon {
class VirtualAmiibo;
class VirtualGamepad;
}

namespace Jadyx {

/// One step of a boot.cfg input script: hold `buttons` (VirtualButton bits) and the stick
/// directions from `at_ms` after the guest starts, for `duration_ms`.
struct InputStep {
    u32 at_ms{};
    u32 duration_ms{};
    u32 buttons{};
    float left_x{}, left_y{}, right_x{}, right_y{};
    std::string text;
};

/// Parses "<seconds>:<A+B+...>[:<milliseconds>]", e.g. "25:L+R" or "40:LS_RIGHT+B:3000".
/// Buttons: A B X Y L R ZL ZR PLUS MINUS UP DOWN LEFT RIGHT LS RS HOME CAPTURE; stick directions:
/// LS_UP LS_DOWN LS_LEFT LS_RIGHT and the RS_ ones. Without a duration a step lasts 200 ms.
[[nodiscard]] std::optional<InputStep> ParseInputStep(std::string_view spec);

/// Q on the keyboard: the player asked to close the app (play mode shuts the guest down).
void RequestQuit();
[[nodiscard]] bool QuitRequested();
/// Escape on the keyboard: open or close the in-game menu (game_menu.h).
void RequestGameMenu();
/// The window lost the focus (the Xbox button opened the guide): open the menu, never close it.
void RequestGameMenuOpen();

/// A real key while a game's on-screen keyboard is up: a typed character or a command.
struct TextEntryKey {
    wchar_t character{};
    std::optional<TextEntry::Command> command;
};
/// While active, the real keyboard types into the game's keyboard instead of driving the pad.
void SetTextEntryActive(bool active);
[[nodiscard]] bool TextEntryActive();
void PushTextEntryKey(TextEntryKey key);
[[nodiscard]] std::vector<TextEntryKey> TakeTextEntryKeys();

/// Raw relative mouse motion in pixels (x right, y down), from the window's thread. While a game
/// plays it turns the emulated gyro when the mouse is its source and the game's gyro is on, or
/// else moves the right stick when RightStickSettings::mouse is on.
void AddMouseMotion(int dx, int dy);
/// A mouse is plugged in (Windows' MouseCapabilities, checked at most once a second). Any thread.
[[nodiscard]] bool MousePresent();

struct ControllerOptions {
    bool swap_face_buttons{}; // Xbox A/B/X/Y -> Switch B/A/Y/X (physical positions).
    float deadzone{0.12f};
    std::wstring controller_id; // Empty=auto; persistent RawGameController ID otherwise.
    ConsoleControllerStyle style{ConsoleControllerStyle::Auto}; // What the guest sees.
    /// Settings > Controller's; a game can keep its own (GameRightStick).
    RightStickSettings right_stick;
    /// The emulated gyro's controls, for every game that turns it on.
    MotionSource motion_source{MotionSource::RightStick};
    MotionShakeButton motion_shake{MotionShakeButton::StickClick};
    /// The game's rumble on the pad; a game can keep its own (GameRumble).
    RumbleSettings rumble;
};
ControllerOptions LoadControllerOptions();
bool SaveControllerOptions(const ControllerOptions& options);
/// Settings > Controller's style, A/B/X/Y and dead zone.
[[nodiscard]] inline ControllerBasics ControllerBasicsOf(const ControllerOptions& options) {
    return {options.style, options.swap_face_buttons, options.deadzone};
}
/// A game's own style, A/B/X/Y and dead zone (an unset field follows Settings > Controller).
GameControllerBasics LoadGameControllerBasics(u64 program_id);
bool SaveGameControllerBasics(u64 program_id, const GameControllerBasics& game);
/// A game's own right stick settings (an unset field follows Settings > Controller).
GameRightStick LoadGameRightStick(u64 program_id);
bool SaveGameRightStick(u64 program_id, const GameRightStick& game);
/// A game's own rumble settings (an unset field follows Settings > Controller).
GameRumble LoadGameRumble(u64 program_id);
bool SaveGameRumble(u64 program_id, const GameRumble& game);
/// A game's emulated gyro (motion_emu.h) and when its controller shows on screen.
struct GameMotion {
    MotionMode mode{MotionMode::Off};
    MotionViewMode view{MotionViewMode::Always};
    MotionStickMode stick{MotionStickMode::Lean};
    std::uint8_t stick_sensitivity{100}; ///< MotionStickSensitivitySteps.
};
GameMotion LoadGameMotion(u64 program_id);
bool SaveGameMotion(u64 program_id, const GameMotion& motion);

/// Player 1 / handheld settings for `style` (before HIDCore().ReloadInputDevices()). Handheld
/// connects Eden's handheld controller instead of player 1 and undocks the console, like Eden's
/// own input settings; Auto starts as a Pro Controller.
void ApplyControllerStyleSettings(ConsoleControllerStyle style);

class GamepadInput {
public:
    /// Registers the virtual_gamepad and virtual_amiibo engines; do it before
    /// HIDCore().ReloadInputDevices().
    explicit GamepadInput(std::vector<InputStep> script);
    /// Unregisters the engines; call HIDCore().UnloadInputDevices() first.
    ~GamepadInput();

    /// The tag reader the guest polls; the in-game menu puts and removes the amiibo.
    [[nodiscard]] InputCommon::VirtualAmiibo& Amiibo() { return *amiibo; }

    GamepadInput(const GamepadInput&) = delete;
    GamepadInput& operator=(const GamepadInput&) = delete;

    /// Starts polling the gamepad and the script clock (call when the guest starts running). In
    /// automatic style it also reconnects player 1 as a controller the game accepts.
    void Start(Core::HID::HIDCore& hid);
    /// Stops polling and releases every input.
    void Stop();

    /// Menu shortcut presses and, while the menu is open, its navigation, oldest first.
    [[nodiscard]] std::vector<MenuAction> TakeMenuActions();
    /// While open, the pad drives the menu and the game sees every button released.
    void SetMenuOpen(bool open);
    [[nodiscard]] ControllerOptions Options();
    /// Snapshot of the selected pad: bit 0 swaps face labels, bit 1 uses Nintendo colors.
    [[nodiscard]] u8 MenuPromptMapping() const { return menu_prompt_mapping.load(); }
    /// Applies (and saves) options changed in the menu; a new style reconnects player 1 now.
    void SetOptions(const ControllerOptions& options);
    /// The running game's own right stick settings, over the options' (not saved here).
    void SetGameRightStick(const GameRightStick& game);
    /// This game's own style, A/B/X/Y and dead zone over Options(). A new style reconnects
    /// player 1 at once, unless `reconnect` is false (at boot, where the settings already hold it).
    void SetGameControllerBasics(const GameControllerBasics& game, bool reconnect = true);
    [[nodiscard]] GameControllerBasics GameControllerBasicsSettings();
    [[nodiscard]] GameRightStick GameRightStickSettings();
    /// The running game's own rumble settings, over the options' (not saved here).
    void SetGameRumble(const GameRumble& game);
    [[nodiscard]] GameRumble GameRumbleSettings();
    /// The running game's emulated gyro (not saved here). While on, the gyro stick and the shake
    /// button (ControllerOptions) no longer reach the game.
    void SetMotion(const GameMotion& motion);
    [[nodiscard]] GameMotion Motion();
    /// What the on-screen controller shows now. Any thread.
    [[nodiscard]] MotionViewState MotionView();

private:
    void Run(std::stop_token stop);
    /// The style the guest currently sees; in Auto, switches to one the game supports first.
    ConsoleControllerStyle SyncControllerStyle();
    /// Options() with this game's own style, A/B/X/Y and dead zone: what the game plays with.
    [[nodiscard]] ControllerOptions PlayedOptions();

    std::shared_ptr<InputCommon::VirtualGamepad> gamepad;
    std::shared_ptr<InputCommon::VirtualAmiibo> amiibo;
    std::vector<InputStep> script;
    std::mutex options_mutex;
    ControllerOptions options;
    GameRightStick game_right_stick; // Guarded by options_mutex.
    GameControllerBasics game_basics; // Guarded by options_mutex.
    GameMotion game_motion;          // Guarded by options_mutex.
    GameRumble game_rumble;          // Guarded by options_mutex.
    std::mutex motion_mutex;
    MotionViewState motion_view; // Guarded by motion_mutex.
    std::atomic<bool> style_changed{};
    std::atomic<bool> menu_open{};
    std::atomic<u8> menu_prompt_mapping{};
    std::mutex menu_mutex;
    std::vector<MenuAction> menu_actions;
    Core::HID::HIDCore* hid{};
    std::jthread thread;
};

} // namespace Jadyx

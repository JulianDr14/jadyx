// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cwchar>
#include <span>
#include <type_traits>
#include <utility>
#include <mutex>
#include <winrt/Windows.System.h>
#include "jadyx/input/keyboard_bindings.h"
#include "input_common/drivers/keyboard.h"
#include "input_common/main.h"

#include <winrt/Windows.Devices.Input.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Gaming.Input.h>
#include <winrt/Windows.Storage.h>
#include <winrt/Windows.System.Profile.h>

#include "common/input.h"
#include "common/logging.h"
#include "common/settings.h"
#include "common/thread.h"
#include "jadyx/input/uwp_input.h"
#include "jadyx/i18n/localization.h"
#include "jadyx/input/uwp_controllers.h"
#include "jadyx/input/controller_catalog.h"
#include "jadyx/input/menu_input_capture.h"
#include "jadyx/input/mouse_stick.h"
#include "jadyx/input/player_slots.h"
#include "jadyx/input/dsu_client.h"
#include "jadyx/settings/uwp_system_settings.h"
#include "jadyx/game/game_menu.h"
#include "hid_core/frontend/emulated_controller.h"
#include "hid_core/hid_core.h"
#include "input_common/drivers/virtual_amiibo.h"
#include "input_common/drivers/virtual_gamepad.h"
#include "input_common/input_poller.h"

namespace Jadyx {

namespace {

using VirtualButton = InputCommon::VirtualGamepad::VirtualButton;
using VirtualStick = InputCommon::VirtualGamepad::VirtualStick;
using winrt::Windows::Gaming::Input::Gamepad;
using winrt::Windows::Gaming::Input::GamepadButtons;

constexpr std::string_view ENGINE = "virtual_gamepad";
/// The name EmulatedController asks for; without this engine it gets a device with no NFC.
constexpr std::string_view AMIIBO_ENGINE = "virtual_amiibo";
constexpr std::size_t PLAYER = 0;
/// Eden's handheld controller reads virtual_gamepad port 8; it gets the same input as player 1.
constexpr std::size_t HANDHELD_PORT = 8;
static_assert(static_cast<size_t>(VirtualButton::ButtonCapture) + 1 == KeyboardButtonCount);
static_assert(static_cast<u32>(VirtualButton::ButtonSL) == PadBit::SLLeft &&
              static_cast<u32>(VirtualButton::ButtonCapture) == PadBit::Capture);
/// Every VirtualButton plus the right Joy-Con SL/SR a single Joy-Con style presses.
constexpr u32 NUM_BUTTONS = PadBit::Count;
constexpr u32 DEFAULT_STEP_MS = 200;
constexpr auto POLL_INTERVAL = std::chrono::milliseconds(4);
/// Below this the stick reads as centered; the rest of the range is rescaled to 0..1.
/// Analog triggers count as ZL/ZR pressed past this.
constexpr double TRIGGER_THRESHOLD = 0.5;

constexpr u32 Bit(VirtualButton button) {
    return 1U << static_cast<u32>(button);
}

struct ButtonName {
    std::string_view name;
    VirtualButton button;
};
constexpr std::array BUTTON_NAMES{
    ButtonName{"A", VirtualButton::ButtonA},        ButtonName{"B", VirtualButton::ButtonB},
    ButtonName{"X", VirtualButton::ButtonX},        ButtonName{"Y", VirtualButton::ButtonY},
    ButtonName{"L", VirtualButton::TriggerL},       ButtonName{"R", VirtualButton::TriggerR},
    ButtonName{"ZL", VirtualButton::TriggerZL},     ButtonName{"ZR", VirtualButton::TriggerZR},
    ButtonName{"PLUS", VirtualButton::ButtonPlus},  ButtonName{"MINUS", VirtualButton::ButtonMinus},
    ButtonName{"UP", VirtualButton::ButtonUp},      ButtonName{"DOWN", VirtualButton::ButtonDown},
    ButtonName{"LEFT", VirtualButton::ButtonLeft},  ButtonName{"RIGHT", VirtualButton::ButtonRight},
    ButtonName{"LS", VirtualButton::StickL},        ButtonName{"RS", VirtualButton::StickR},
    ButtonName{"HOME", VirtualButton::ButtonHome},  ButtonName{"CAPTURE", VirtualButton::ButtonCapture},
};

/// Xbox buttons by label: Xbox A is Switch A (on the bottom, where the Switch has B), and so on.
struct GamepadMapping {
    GamepadButtons xbox;
    VirtualButton button;
};
constexpr std::array GAMEPAD_MAPPINGS{
    GamepadMapping{GamepadButtons::A, VirtualButton::ButtonA},
    GamepadMapping{GamepadButtons::B, VirtualButton::ButtonB},
    GamepadMapping{GamepadButtons::X, VirtualButton::ButtonX},
    GamepadMapping{GamepadButtons::Y, VirtualButton::ButtonY},
    GamepadMapping{GamepadButtons::LeftShoulder, VirtualButton::TriggerL},
    GamepadMapping{GamepadButtons::RightShoulder, VirtualButton::TriggerR},
    GamepadMapping{GamepadButtons::LeftThumbstick, VirtualButton::StickL},
    GamepadMapping{GamepadButtons::RightThumbstick, VirtualButton::StickR},
    GamepadMapping{GamepadButtons::Menu, VirtualButton::ButtonPlus},
    GamepadMapping{GamepadButtons::View, VirtualButton::ButtonMinus},
    GamepadMapping{GamepadButtons::DPadUp, VirtualButton::ButtonUp},
    GamepadMapping{GamepadButtons::DPadDown, VirtualButton::ButtonDown},
    GamepadMapping{GamepadButtons::DPadLeft, VirtualButton::ButtonLeft},
    GamepadMapping{GamepadButtons::DPadRight, VirtualButton::ButtonRight},
};

struct PadState {
    u32 buttons{};
    float left_x{}, left_y{}, right_x{}, right_y{};

    bool operator==(const PadState&) const = default;
};

void ApplyDeadzone(double x, double y, float deadzone, float& out_x, float& out_y) {
    const double length = std::hypot(x, y);
    if (length <= deadzone) {
        out_x = out_y = 0.0f;
        return;
    }
    const double scale = std::min(1.0, (length - deadzone) / (1.0 - deadzone)) / length;
    out_x = static_cast<float>(x * scale);
    out_y = static_cast<float>(y * scale);
}

std::atomic<u32> pressed_keys{0};
/// Mouse motion since the input thread last took it, in pixels.
std::atomic<int> mouse_dx{0};
std::atomic<int> mouse_dy{0};
std::atomic<bool> quit_requested{false};
std::atomic<bool> game_menu_requested{false};
std::atomic<bool> game_menu_open_requested{false};

struct KeyboardRuntime {
    std::mutex mutex;
    std::shared_ptr<InputCommon::Keyboard> engine{std::make_shared<InputCommon::Keyboard>("keyboard")};
    std::vector<std::unique_ptr<Common::Input::InputDevice>> devices;
};
KeyboardRuntime& KeyboardInput() { static KeyboardRuntime runtime; return runtime; }

void ApplyKeyboard(PadState& state) {
    const u32 keys = pressed_keys.load(std::memory_order_relaxed);
    state.buttons |= keys & ((1U << KeyboardButtonCount) - 1);
    auto stick = [&](size_t first, float& x, float& y) {
        const float dx = ((keys >> (first + 3)) & 1) - static_cast<float>((keys >> (first + 2)) & 1);
        const float dy = ((keys >> first) & 1) - static_cast<float>((keys >> (first + 1)) & 1);
        if ((dx || dy) && x == 0 && y == 0) {
            const float scale = dx && dy ? 0.70710678f : 1.0f;
            x = dx * scale; y = dy * scale;
        }
    };
    stick(20, state.left_x, state.left_y);
    stick(24, state.right_x, state.right_y);
}

PadState PadStateFrom(const ControllerReading& full, const ControllerDevice& pad, const ControllerOptions& options) {
    const auto& reading = full.gamepad;
    const auto buttons = MapFaceButtons(reading.Buttons,
        SwapControllerFaceButtons(pad, options.swap_face_buttons));
    PadState state{};
    for (const GamepadMapping& mapping : GAMEPAD_MAPPINGS) {
        if ((buttons & mapping.xbox) == mapping.xbox) {
            state.buttons |= Bit(mapping.button);
        }
    }
    if (full.home) state.buttons |= Bit(VirtualButton::ButtonHome);
    if (full.capture) state.buttons |= Bit(VirtualButton::ButtonCapture);
    if (reading.LeftTrigger > TRIGGER_THRESHOLD) {
        state.buttons |= Bit(VirtualButton::TriggerZL);
    }
    if (reading.RightTrigger > TRIGGER_THRESHOLD) {
        state.buttons |= Bit(VirtualButton::TriggerZR);
    }
    ApplyDeadzone(reading.LeftThumbstickX, reading.LeftThumbstickY, options.deadzone, state.left_x, state.left_y);
    ApplyDeadzone(reading.RightThumbstickX, reading.RightThumbstickY, options.deadzone, state.right_x,
                  state.right_y);
    return state;
}

PadState ReadGamepad(const ControllerDevice& pad, const ControllerOptions& options) {
    return PadStateFrom(ReadController(pad), pad, options);
}

/// Diagnostic: player 1's press/release of L, A and ZR, to line up guest GPU activity with them.
void LogWatchedButtons(const PadState& state) {
    static std::atomic<u64> last_logged{};
    const u64 watched = state.buttons & (Bit(VirtualButton::TriggerL) |
                                         Bit(VirtualButton::ButtonA) |
                                         Bit(VirtualButton::TriggerZR));
    const u64 previous = last_logged.exchange(watched);
    if (previous != watched) {
        LOG_WARNING(Input, "Pad: L {} A {} ZR {}",
                    (watched & Bit(VirtualButton::TriggerL)) ? "down" : "up",
                    (watched & Bit(VirtualButton::ButtonA)) ? "down" : "up",
                    (watched & Bit(VirtualButton::TriggerZR)) ? "down" : "up");
    }
}

/// Sends what changed from `applied` to `state` to one virtual_gamepad port.
void ApplyPadState(InputCommon::VirtualGamepad& gamepad, std::size_t port, const PadState& state,
                   const PadState& applied) {
    for (u32 button = 0; button < NUM_BUTTONS; ++button) {
        const u32 bit = 1U << button;
        if ((state.buttons ^ applied.buttons) & bit) {
            gamepad.SetButtonState(port, static_cast<int>(button), (state.buttons & bit) != 0);
        }
    }
    if (state.left_x != applied.left_x || state.left_y != applied.left_y) {
        gamepad.SetStickPosition(port, VirtualStick::Left, state.left_x, state.left_y);
    }
    if (state.right_x != applied.right_x || state.right_y != applied.right_y) {
        gamepad.SetStickPosition(port, VirtualStick::Right, state.right_x, state.right_y);
    }
}

/// A DSU pad (dsu_client.h) as a Switch pad: its buttons already by position, the sticks with the
/// player's deadzone.
PadState PadStateFromDsu(const Dsu::PadInput& in, const ControllerOptions& options) {
    PadState state{};
    const auto set = [&](bool down, VirtualButton button) {
        if (down) state.buttons |= Bit(button);
    };
    set(in.a, VirtualButton::ButtonA);
    set(in.b, VirtualButton::ButtonB);
    set(in.x, VirtualButton::ButtonX);
    set(in.y, VirtualButton::ButtonY);
    set(in.l, VirtualButton::TriggerL);
    set(in.r, VirtualButton::TriggerR);
    set(in.zl, VirtualButton::TriggerZL);
    set(in.zr, VirtualButton::TriggerZR);
    set(in.plus, VirtualButton::ButtonPlus);
    set(in.minus, VirtualButton::ButtonMinus);
    set(in.lstick, VirtualButton::StickL);
    set(in.rstick, VirtualButton::StickR);
    set(in.up, VirtualButton::ButtonUp);
    set(in.down, VirtualButton::ButtonDown);
    set(in.left, VirtualButton::ButtonLeft);
    set(in.right, VirtualButton::ButtonRight);
    set(in.home, VirtualButton::ButtonHome);
    ApplyDeadzone(in.lx, in.ly, options.deadzone, state.left_x, state.left_y);
    ApplyDeadzone(in.rx, in.ry, options.deadzone, state.right_x, state.right_y);
    return state;
}

/// Adds a second pad playing the same player: buttons from either, each stick from the one
/// pushed further.
void MergePadState(PadState& into, const PadState& other) {
    into.buttons |= other.buttons;
    const auto further = [](float& x, float& y, float ox, float oy) {
        if (ox * ox + oy * oy > x * x + y * y) {
            x = ox;
            y = oy;
        }
    };
    further(into.left_x, into.left_y, other.left_x, other.left_y);
    further(into.right_x, into.right_y, other.right_x, other.right_y);
}

/// The PlayerSlots id of a DSU pad.
std::wstring DsuPlayerId(u64 key) {
    wchar_t text[24]{};
    std::swprintf(text, std::size(text), L"dsu:%llx", static_cast<unsigned long long>(key));
    return text;
}

/// A pad playing one of players 2-8: it only reaches the game; the keyboard, the boot.cfg script
/// and the in-game menu stay player 1's. A Windows pad, or a DSU pad (`dsu`, its key).
struct ExtraPlayer {
    std::optional<ControllerDevice> pad;
    u64 dsu{};
    ConsoleControllerStyle style{ConsoleControllerStyle::Pro}; // As last connected.
    PadState applied;
    u32 held{}; // Buttons down last poll, to reconnect on a press.
    MenuInputCapture capture;
};

/// The VirtualButton bit the emulated gyro's shake button takes from the game.
u32 ShakeButtonBit(MotionShakeButton button, MotionSource source) {
    switch (button) {
    case MotionShakeButton::LB: return Bit(VirtualButton::TriggerL);
    case MotionShakeButton::RB: return Bit(VirtualButton::TriggerR);
    case MotionShakeButton::LT: return Bit(VirtualButton::TriggerZL);
    case MotionShakeButton::RT: return Bit(VirtualButton::TriggerZR);
    case MotionShakeButton::StickClick: break;
    }
    return Bit(source == MotionSource::LeftStick ? VirtualButton::StickL : VirtualButton::StickR);
}

/// The game's rumble on one Windows gamepad, written only when it changes.
struct RumbleOutput {
    winrt::Windows::Gaming::Input::Gamepad pad{nullptr};
    float low{}, high{};

    void Send(const std::optional<ControllerDevice>& device, float next_low, float next_high) {
        const auto next = device ? device->pad : winrt::Windows::Gaming::Input::Gamepad{nullptr};
        if (next != pad) {
            Stop(); // A pad that stopped playing this player must not keep shaking.
            pad = next;
        }
        const auto unchanged = [](float previous, float requested) {
            return previous == requested || (requested != 0.0f && std::abs(requested - previous) < 0.01f);
        };
        if (!pad || (unchanged(low, next_low) && unchanged(high, next_high))) return;
        Write(next_low, next_high);
    }
    void Stop() {
        if (pad && (low != 0.0f || high != 0.0f)) Write(0.0f, 0.0f);
        pad = nullptr;
        low = high = 0.0f;
    }

private:
    void Write(float next_low, float next_high) {
        // The first writes and then one in 200, to see the rumble reach the pad.
        static std::atomic<u32> writes{0};
        const u32 write = writes.fetch_add(1, std::memory_order_relaxed);
        const bool log_write = write < 40 || write % 200 == 0;
        try {
            winrt::Windows::Gaming::Input::GamepadVibration vibration{};
            vibration.LeftMotor = next_low;   // The heavy motor: the Switch's low band.
            vibration.RightMotor = next_high; // The light one: its high band.
            pad.Vibration(vibration);
            low = next_low;
            high = next_high;
            if (log_write) LOG_INFO(Input, "rumble pad #{}: low={:.2f} high={:.2f}", write, next_low, next_high);
        } catch (const winrt::hresult_error& e) {
            // Keep the last successful state so the next poll can retry.
            if (log_write) LOG_WARNING(Input, "rumble pad #{}: failed {:08x}", write, static_cast<u32>(e.code()));
        } catch (...) {}
    }
};

/// The game's rumble for `port`, strongest of each band over both of its motors.
std::pair<float, float> GameRumbleOf(Core::HID::HIDCore& hid, std::size_t port) {
    // WinRT sets persistent motor levels. Match SDL's maximum duration for an unrenewed request.
    constexpr auto rumble_timeout = std::chrono::seconds(2);
    const auto* controller = hid.GetEmulatedControllerByIndex(port);
    if (!controller || !controller->IsConnected()) return {};
    float low = 0.0f, high = 0.0f;
    for (const auto device : {Core::HID::DeviceIndex::Left, Core::HID::DeviceIndex::Right}) {
        const auto value = controller->GetRecentVibrationValue(device, rumble_timeout);
        low = std::max(low, value.low_amplitude);
        high = std::max(high, value.high_amplitude);
    }
    return {low, high};
}

bool IsConsole() {
    static const bool console = [] {
        try {
            return winrt::Windows::System::Profile::AnalyticsInfo::VersionInfo().DeviceFamily() == L"Windows.Xbox";
        } catch (const winrt::hresult_error&) { return false; }
    }();
    return console;
}

/// Settings > Controller's right stick, saved under `prefix`; invalid values stay default.
RightStickSettings LoadRightStick(const winrt::Windows::Foundation::Collections::IPropertySet& values,
                                  std::wstring_view prefix) {
    RightStickSettings stick;
    const auto key = [&](std::wstring_view field) { return winrt::hstring{std::wstring{prefix} + std::wstring{field}}; };
    try {
        if (values.HasKey(key(L"invert_x"))) stick.invert_x = winrt::unbox_value<bool>(values.Lookup(key(L"invert_x")));
        if (values.HasKey(key(L"invert_y"))) stick.invert_y = winrt::unbox_value<bool>(values.Lookup(key(L"invert_y")));
        if (values.HasKey(key(L"mouse"))) stick.mouse = winrt::unbox_value<bool>(values.Lookup(key(L"mouse")));
        if (values.HasKey(key(L"sensitivity"))) {
            const auto value = winrt::unbox_value<int32_t>(values.Lookup(key(L"sensitivity")));
            if (IsSensitivityStep(StickSensitivitySteps, value)) stick.stick_sensitivity = static_cast<u8>(value);
        }
        if (values.HasKey(key(L"mouse_sensitivity"))) {
            const auto value = winrt::unbox_value<int32_t>(values.Lookup(key(L"mouse_sensitivity")));
            if (IsSensitivityStep(MouseSensitivitySteps, value)) stick.mouse_sensitivity = static_cast<u8>(value);
        }
    } catch (...) {}
    return stick;
}

} // namespace

ControllerOptions LoadControllerOptions() {
    ControllerOptions options;
    try {
        const auto values = winrt::Windows::Storage::ApplicationData::Current().LocalSettings().Values();
        if (values.HasKey(L"controller_device"))
            options.controller_id = winrt::unbox_value<winrt::hstring>(values.Lookup(L"controller_device")).c_str();
        if (values.HasKey(L"controller_swap_face"))
            options.swap_face_buttons = winrt::unbox_value<bool>(values.Lookup(L"controller_swap_face"));
        if (values.HasKey(L"controller_style")) {
            const auto style = winrt::unbox_value<int32_t>(values.Lookup(L"controller_style"));
            if (style >= 0 && static_cast<size_t>(style) < ConsoleControllerStyleCount)
                options.style = static_cast<ConsoleControllerStyle>(style);
        }
        if (values.HasKey(L"controller_deadzone")) {
            const float zone = static_cast<float>(winrt::unbox_value<double>(values.Lookup(L"controller_deadzone")));
            if (std::isfinite(zone) && zone >= 0.01f && zone <= 0.5f) options.deadzone = zone;
        }
        options.right_stick = LoadRightStick(values, L"controller_rstick_");
        if (values.HasKey(L"controller_motion_stick")) {
            const auto value = winrt::unbox_value<int32_t>(values.Lookup(L"controller_motion_stick"));
            if (value >= 0 && value < MotionSourceCount) options.motion_source = static_cast<MotionSource>(value);
        }
        if (values.HasKey(L"controller_motion_shake")) {
            const auto value = winrt::unbox_value<int32_t>(values.Lookup(L"controller_motion_shake"));
            if (value >= 0 && value < MotionShakeButtonCount)
                options.motion_shake = static_cast<MotionShakeButton>(value);
        }
        if (values.HasKey(L"controller_rumble"))
            options.rumble.on = winrt::unbox_value<bool>(values.Lookup(L"controller_rumble"));
        if (values.HasKey(L"controller_rumble_strength")) {
            const auto value = winrt::unbox_value<int32_t>(values.Lookup(L"controller_rumble_strength"));
            if (IsSensitivityStep(RumbleStrengthSteps, value)) options.rumble.strength = static_cast<u8>(value);
        }
    } catch (...) { /* Missing or invalid settings retain safe defaults. */ }
    // "Keyboard only" with no keyboard left the console unplayable: back to automatic.
    try {
        if (options.controller_id == KeyboardControllerId && IsConsole() &&
            winrt::Windows::Devices::Input::KeyboardCapabilities{}.KeyboardPresent() == 0)
            options.controller_id.clear();
    } catch (const winrt::hresult_error&) {}
    return options;
}

bool SaveControllerOptions(const ControllerOptions& options) {
    try {
        const auto values = winrt::Windows::Storage::ApplicationData::Current().LocalSettings().Values();
        values.Insert(L"controller_swap_face", winrt::box_value(options.swap_face_buttons));
        values.Insert(L"controller_device", winrt::box_value(winrt::hstring{options.controller_id}));
        values.Insert(L"controller_deadzone", winrt::box_value(static_cast<double>(options.deadzone)));
        values.Insert(L"controller_style", winrt::box_value(static_cast<int32_t>(options.style)));
        const auto& stick = options.right_stick;
        values.Insert(L"controller_rstick_invert_x", winrt::box_value(stick.invert_x));
        values.Insert(L"controller_rstick_invert_y", winrt::box_value(stick.invert_y));
        values.Insert(L"controller_rstick_sensitivity", winrt::box_value(static_cast<int32_t>(stick.stick_sensitivity)));
        values.Insert(L"controller_rstick_mouse", winrt::box_value(stick.mouse));
        values.Insert(L"controller_rstick_mouse_sensitivity", winrt::box_value(static_cast<int32_t>(stick.mouse_sensitivity)));
        // The key predates the mouse: 0 and 1 are the right and left sticks, as they were.
        values.Insert(L"controller_motion_stick", winrt::box_value(static_cast<int32_t>(options.motion_source)));
        values.Insert(L"controller_motion_shake", winrt::box_value(static_cast<int32_t>(options.motion_shake)));
        values.Insert(L"controller_rumble", winrt::box_value(options.rumble.on));
        values.Insert(L"controller_rumble_strength", winrt::box_value(static_cast<int32_t>(options.rumble.strength)));
        return true;
    } catch (...) { return false; }
}

namespace {
std::wstring GameRightStickKey(std::wstring_view field, u64 program_id) {
    wchar_t id[17];
    swprintf(id, std::size(id), L"%016llx", static_cast<unsigned long long>(program_id));
    return L"game_rstick_" + std::wstring{field} + L"_" + id;
}
} // namespace

namespace {
std::wstring GameControllerKey(std::wstring_view field, u64 program_id) {
    wchar_t id[17];
    swprintf(id, std::size(id), L"%016llx", static_cast<unsigned long long>(program_id));
    return L"game_controller_" + std::wstring{field} + L"_" + id;
}
} // namespace

GameControllerBasics LoadGameControllerBasics(u64 program_id) {
    GameControllerBasics game;
    if (program_id == 0) return game;
    try {
        const auto values = winrt::Windows::Storage::ApplicationData::Current().LocalSettings().Values();
        const winrt::hstring style_key{GameControllerKey(L"style", program_id)};
        if (values.HasKey(style_key)) {
            const auto style = winrt::unbox_value<int32_t>(values.Lookup(style_key));
            if (style >= 0 && style < static_cast<int32_t>(ConsoleControllerStyleCount))
                game.style = static_cast<ConsoleControllerStyle>(style);
        }
        const winrt::hstring swap_key{GameControllerKey(L"swap_face", program_id)};
        if (values.HasKey(swap_key)) game.swap_face_buttons = winrt::unbox_value<bool>(values.Lookup(swap_key));
        const winrt::hstring zone_key{GameControllerKey(L"deadzone", program_id)};
        if (values.HasKey(zone_key)) {
            const auto zone = static_cast<float>(winrt::unbox_value<double>(values.Lookup(zone_key)));
            if (std::isfinite(zone) && zone >= 0.01f && zone <= 0.5f) game.deadzone = zone;
        }
    } catch (...) { /* A missing or invalid value follows Settings > Controller. */ }
    return game;
}

bool SaveGameControllerBasics(u64 program_id, const GameControllerBasics& game) {
    if (program_id == 0) return false;
    try {
        const auto values = winrt::Windows::Storage::ApplicationData::Current().LocalSettings().Values();
        const auto save = [&](std::wstring_view field, const std::optional<winrt::Windows::Foundation::IInspectable>& value) {
            const winrt::hstring key{GameControllerKey(field, program_id)};
            if (value) values.Insert(key, *value);
            else if (values.HasKey(key)) values.Remove(key);
        };
        using winrt::Windows::Foundation::IInspectable;
        save(L"style", game.style ? std::optional<IInspectable>{winrt::box_value(static_cast<int32_t>(*game.style))}
                                  : std::nullopt);
        save(L"swap_face", game.swap_face_buttons ? std::optional<IInspectable>{winrt::box_value(*game.swap_face_buttons)}
                                                  : std::nullopt);
        save(L"deadzone", game.deadzone ? std::optional<IInspectable>{winrt::box_value(static_cast<double>(*game.deadzone))}
                                        : std::nullopt);
        return true;
    } catch (...) { return false; }
}

GameRightStick LoadGameRightStick(u64 program_id) {
    GameRightStick game;
    if (program_id == 0) return game;
    try {
        const auto values = winrt::Windows::Storage::ApplicationData::Current().LocalSettings().Values();
        const auto flag = [&](std::wstring_view field, std::optional<bool>& out) {
            const winrt::hstring key{GameRightStickKey(field, program_id)};
            if (values.HasKey(key)) out = winrt::unbox_value<bool>(values.Lookup(key));
        };
        const auto percent = [&](std::wstring_view field, std::span<const u8> steps, std::optional<u8>& out) {
            const winrt::hstring key{GameRightStickKey(field, program_id)};
            if (!values.HasKey(key)) return;
            const auto value = winrt::unbox_value<int32_t>(values.Lookup(key));
            if (IsSensitivityStep(steps, value)) out = static_cast<u8>(value);
        };
        flag(L"invert_x", game.invert_x);
        flag(L"invert_y", game.invert_y);
        percent(L"sensitivity", StickSensitivitySteps, game.stick_sensitivity);
        flag(L"mouse", game.mouse);
        percent(L"mouse_sensitivity", MouseSensitivitySteps, game.mouse_sensitivity);
    } catch (...) { /* A missing or invalid value follows Settings > Controller. */ }
    return game;
}

bool SaveGameRightStick(u64 program_id, const GameRightStick& game) {
    if (program_id == 0) return false;
    try {
        const auto values = winrt::Windows::Storage::ApplicationData::Current().LocalSettings().Values();
        const auto save = [&](std::wstring_view field, const auto& value) {
            const winrt::hstring key{GameRightStickKey(field, program_id)};
            if (!value) {
                if (values.HasKey(key)) values.Remove(key);
            } else if constexpr (std::is_same_v<std::decay_t<decltype(*value)>, bool>) {
                values.Insert(key, winrt::box_value(*value));
            } else {
                values.Insert(key, winrt::box_value(static_cast<int32_t>(*value)));
            }
        };
        save(L"invert_x", game.invert_x);
        save(L"invert_y", game.invert_y);
        save(L"sensitivity", game.stick_sensitivity);
        save(L"mouse", game.mouse);
        save(L"mouse_sensitivity", game.mouse_sensitivity);
        return true;
    } catch (...) { return false; }
}

namespace {
std::wstring GameRumbleKey(std::wstring_view field, u64 program_id) {
    wchar_t id[17];
    swprintf(id, std::size(id), L"%016llx", static_cast<unsigned long long>(program_id));
    return L"game_rumble_" + std::wstring{field} + L"_" + id;
}
} // namespace

GameRumble LoadGameRumble(u64 program_id) {
    GameRumble game;
    if (program_id == 0) return game;
    try {
        const auto values = winrt::Windows::Storage::ApplicationData::Current().LocalSettings().Values();
        const winrt::hstring on_key{GameRumbleKey(L"on", program_id)};
        if (values.HasKey(on_key)) game.on = winrt::unbox_value<bool>(values.Lookup(on_key));
        const winrt::hstring strength_key{GameRumbleKey(L"strength", program_id)};
        if (values.HasKey(strength_key)) {
            const auto value = winrt::unbox_value<int32_t>(values.Lookup(strength_key));
            if (IsSensitivityStep(RumbleStrengthSteps, value)) game.strength = static_cast<u8>(value);
        }
    } catch (...) { /* A missing or invalid value follows Settings > Controller. */ }
    return game;
}

bool SaveGameRumble(u64 program_id, const GameRumble& game) {
    if (program_id == 0) return false;
    try {
        const auto values = winrt::Windows::Storage::ApplicationData::Current().LocalSettings().Values();
        const winrt::hstring on_key{GameRumbleKey(L"on", program_id)};
        if (game.on) values.Insert(on_key, winrt::box_value(*game.on));
        else if (values.HasKey(on_key)) values.Remove(on_key);
        const winrt::hstring strength_key{GameRumbleKey(L"strength", program_id)};
        if (game.strength) values.Insert(strength_key, winrt::box_value(static_cast<int32_t>(*game.strength)));
        else if (values.HasKey(strength_key)) values.Remove(strength_key);
        return true;
    } catch (...) { return false; }
}

KeyboardBindings LoadKeyboardBindings() {
    auto bindings = DefaultKeyboardBindings;
    try {
        const auto values = winrt::Windows::Storage::ApplicationData::Current().LocalSettings().Values();
        if (!values.HasKey(L"keyboard_bindings_v1")) return bindings;
        const auto stored = winrt::to_string(winrt::unbox_value<winrt::hstring>(values.Lookup(L"keyboard_bindings_v1")));
        const Common::ParamPackage package{stored};
        KeyboardBindings parsed{};
        for (size_t i = 0; i < parsed.size(); ++i) {
            const Common::ParamPackage key{package.Get(std::to_string(i), "")};
            const int code = key.Get("code", -1);
            if (key.Get("engine", "") != "keyboard" || code < 0 || code > 254 || code == 27)
                return bindings;
            if (!AssignKeyboardKey(parsed, i, static_cast<unsigned>(code))) return bindings;
        }
        return parsed;
    } catch (const winrt::hresult_error&) { return bindings; }
}
bool SaveKeyboardBindings(const KeyboardBindings& bindings) {
    try {
        Common::ParamPackage package;
        for (size_t i = 0; i < bindings.size(); ++i)
            package.Set(std::to_string(i), InputCommon::GenerateKeyboardParam(static_cast<int>(bindings[i])));
        winrt::Windows::Storage::ApplicationData::Current().LocalSettings().Values().Insert(
            L"keyboard_bindings_v1", winrt::box_value(winrt::to_hstring(package.Serialize())));
        return true;
    } catch (const winrt::hresult_error&) { return false; }
}
std::wstring KeyboardKeyName(unsigned key) {
    using I18n::Text;
    const auto tr = [](Text id) { return std::wstring{I18n::Tr(id)}; };
    if (!key) return tr(Text::KeyUnassigned);
    if ((key >= 'A' && key <= 'Z') || (key >= '0' && key <= '9')) return std::wstring(1, static_cast<wchar_t>(key));
    if (key >= 112 && key <= 135) return L"F" + std::to_wstring(key - 111);
    if (key >= 96 && key <= 105) return L"Num " + std::to_wstring(key - 96);
    switch (key) {
    case 8: return tr(Text::KeyBackspace); case 9: return L"Tab"; case 13: return L"Enter";
    case 16: return L"Shift"; case 17: return L"Ctrl"; case 18: return L"Alt";
    case 32: return tr(Text::KeySpace); case 33: return tr(Text::KeyPageUp); case 34: return tr(Text::KeyPageDown);
    case 35: return tr(Text::KeyEnd); case 36: return tr(Text::KeyHome); case 37: return tr(Text::KeyLeft);
    case 38: return tr(Text::KeyUp); case 39: return tr(Text::KeyRight); case 40: return tr(Text::KeyDown);
    case 45: return L"Insert"; case 46: return tr(Text::KeyDelete); case 106: return L"Num *";
    case 107: return L"Num +"; case 109: return L"Num -"; case 110: return L"Num .";
    case 111: return L"Num /"; default: return I18n::Format(Text::KeyNumbered, {std::to_wstring(key)});
    }
}
void InitializeKeyboardBindings() {
    auto& runtime = KeyboardInput();
    std::scoped_lock lock{runtime.mutex};
    runtime.devices.clear();
    runtime.engine->ReleaseAllKeys();
    pressed_keys.store(0, std::memory_order_relaxed);
    const auto bindings = LoadKeyboardBindings();
    InputCommon::InputFactory factory{runtime.engine};
    for (size_t i = 0; i < bindings.size(); ++i) {
        if (!bindings[i]) continue;
        auto device = factory.Create(Common::ParamPackage{InputCommon::GenerateKeyboardParam(static_cast<int>(bindings[i]))});
        device->SetCallback({[i](const Common::Input::CallbackStatus& status) {
            const u32 bit = 1U << i;
            if (status.button_status.value) pressed_keys.fetch_or(bit, std::memory_order_relaxed);
            else pressed_keys.fetch_and(~bit, std::memory_order_relaxed);
        }});
        runtime.devices.push_back(std::move(device));
    }
}
bool RunKeyboardInputSelfTest() {
    auto engine = std::make_shared<InputCommon::Keyboard>("keyboard");
    InputCommon::InputFactory factory{engine};
    bool down = false;
    unsigned edges = 0;
    const auto serialized = InputCommon::GenerateKeyboardParam('Q');
    const Common::ParamPackage params{serialized};
    if (params.Get("engine", "") != "keyboard" || params.Get("code", 0) != 'Q') return false;
    auto device = factory.Create(params);
    device->SetCallback({[&](const Common::Input::CallbackStatus& status) {
        down = status.button_status.value; ++edges;
    }});
    engine->PressKey('Q');
    if (!down || edges != 1) return false;
    engine->PressKey('Q');
    if (edges != 1) return false;
    engine->ReleaseKey('Q');
    if (down || edges != 2) return false;
    engine->PressKey('Q');
    engine->ReleaseAllKeys();
    if (down || edges != 4) return false;
    const u32 previous = pressed_keys.exchange((1U << 20) | (1U << 23) | (1U << 24));
    PadState state{};
    ApplyKeyboard(state);
    pressed_keys.store(previous);
    return state.left_x > 0.70f && state.left_x < 0.71f &&
           state.left_y == state.left_x && state.right_y == 1.0f;
}
void SetKeyboardKey(unsigned key, bool pressed) {
    auto& runtime = KeyboardInput();
    std::scoped_lock lock{runtime.mutex};
    if (pressed) runtime.engine->PressKey(static_cast<int>(key));
    else runtime.engine->ReleaseKey(static_cast<int>(key));
}
void ResetKeyboardKeys() {
    auto& runtime = KeyboardInput();
    std::scoped_lock lock{runtime.mutex};
    runtime.engine->ReleaseAllKeys();
    pressed_keys.store(0, std::memory_order_relaxed);
}

void RequestQuit() {
    quit_requested.store(true, std::memory_order_relaxed);
}

bool QuitRequested() {
    return quit_requested.load(std::memory_order_relaxed);
}

void RequestGameMenu() {
    game_menu_requested.store(true, std::memory_order_relaxed);
}

void RequestGameMenuOpen() {
    game_menu_open_requested.store(true, std::memory_order_relaxed);
}

namespace {
std::atomic<bool> text_entry_active{};
std::mutex text_entry_mutex;
std::vector<TextEntryKey> text_entry_keys;
} // namespace

void SetTextEntryActive(bool active) {
    text_entry_active.store(active, std::memory_order_relaxed);
    if (active) ResetKeyboardKeys(); // Nothing held reaches the game while typing.
    std::scoped_lock lock{text_entry_mutex};
    text_entry_keys.clear();
}

bool TextEntryActive() {
    return text_entry_active.load(std::memory_order_relaxed);
}

void PushTextEntryKey(TextEntryKey key) {
    if (!TextEntryActive()) return;
    std::scoped_lock lock{text_entry_mutex};
    text_entry_keys.push_back(key);
}

std::vector<TextEntryKey> TakeTextEntryKeys() {
    std::scoped_lock lock{text_entry_mutex};
    return std::exchange(text_entry_keys, {});
}

bool MousePresent() {
    // Asked at most once a second: the menus draw it every frame.
    static std::mutex mutex;
    static std::chrono::steady_clock::time_point checked{};
    static bool present{};
    std::scoped_lock lock{mutex};
    const auto now = std::chrono::steady_clock::now();
    if (checked == std::chrono::steady_clock::time_point{} || now - checked >= std::chrono::seconds{1}) {
        checked = now;
        try {
            present = winrt::Windows::Devices::Input::MouseCapabilities{}.MousePresent() != 0;
        } catch (...) { present = false; }
    }
    return present;
}

void AddMouseMotion(int dx, int dy) {
    mouse_dx.fetch_add(dx, std::memory_order_relaxed);
    mouse_dy.fetch_add(dy, std::memory_order_relaxed);
}

std::optional<InputStep> ParseInputStep(std::string_view spec) {
    InputStep step{.duration_ms = DEFAULT_STEP_MS, .text = std::string{spec}};
    const std::size_t first = spec.find(':');
    if (first == std::string_view::npos) {
        return std::nullopt;
    }
    const std::string seconds{spec.substr(0, first)};
    char* end = nullptr;
    const double at = std::strtod(seconds.c_str(), &end);
    if (end == seconds.c_str() || at < 0.0) {
        return std::nullopt;
    }
    step.at_ms = static_cast<u32>(at * 1000.0);
    std::string_view buttons = spec.substr(first + 1);
    if (const std::size_t second = buttons.find(':'); second != std::string_view::npos) {
        const std::string duration{buttons.substr(second + 1)};
        step.duration_ms = static_cast<u32>(std::strtoul(duration.c_str(), nullptr, 10));
        buttons = buttons.substr(0, second);
    }
    while (!buttons.empty()) {
        const std::size_t plus = buttons.find('+');
        const std::string_view name = buttons.substr(0, plus);
        buttons = plus == std::string_view::npos ? std::string_view{} : buttons.substr(plus + 1);
        if (const auto it = std::ranges::find(BUTTON_NAMES, name, &ButtonName::name);
            it != BUTTON_NAMES.end()) {
            step.buttons |= Bit(it->button);
        } else if (name == "LS_UP") {
            step.left_y = 1.0f;
        } else if (name == "LS_DOWN") {
            step.left_y = -1.0f;
        } else if (name == "LS_LEFT") {
            step.left_x = -1.0f;
        } else if (name == "LS_RIGHT") {
            step.left_x = 1.0f;
        } else if (name == "RS_UP") {
            step.right_y = 1.0f;
        } else if (name == "RS_DOWN") {
            step.right_y = -1.0f;
        } else if (name == "RS_LEFT") {
            step.right_x = -1.0f;
        } else if (name == "RS_RIGHT") {
            step.right_x = 1.0f;
        } else {
            return std::nullopt;
        }
    }
    return step;
}

GamepadInput::GamepadInput(std::vector<InputStep> script_)
    : gamepad{std::make_shared<InputCommon::VirtualGamepad>(std::string{ENGINE})},
      amiibo{std::make_shared<InputCommon::VirtualAmiibo>(std::string{AMIIBO_ENGINE})},
      script{std::move(script_)}, options{LoadControllerOptions()} {
    InitializeKeyboardBindings();
    Common::Input::RegisterInputFactory(std::string{ENGINE},
                                        std::make_shared<InputCommon::InputFactory>(gamepad));
    Common::Input::RegisterOutputFactory(std::string{ENGINE},
                                         std::make_shared<InputCommon::OutputFactory>(gamepad));
    Common::Input::RegisterInputFactory(std::string{AMIIBO_ENGINE},
                                        std::make_shared<InputCommon::InputFactory>(amiibo));
    Common::Input::RegisterOutputFactory(std::string{AMIIBO_ENGINE},
                                         std::make_shared<InputCommon::OutputFactory>(amiibo));
}

GamepadInput::~GamepadInput() {
    Stop();
    Common::Input::UnregisterInputFactory(std::string{ENGINE});
    Common::Input::UnregisterOutputFactory(std::string{ENGINE});
    Common::Input::UnregisterInputFactory(std::string{AMIIBO_ENGINE});
    Common::Input::UnregisterOutputFactory(std::string{AMIIBO_ENGINE});
}

namespace {
Core::HID::NpadStyleIndex ToNpadStyle(ConsoleControllerStyle style) {
    switch (style) {
    case ConsoleControllerStyle::DualJoycon:  return Core::HID::NpadStyleIndex::JoyconDual;
    case ConsoleControllerStyle::Handheld:    return Core::HID::NpadStyleIndex::Handheld;
    case ConsoleControllerStyle::LeftJoycon:  return Core::HID::NpadStyleIndex::JoyconLeft;
    case ConsoleControllerStyle::RightJoycon: return Core::HID::NpadStyleIndex::JoyconRight;
    default:                                  return Core::HID::NpadStyleIndex::Fullkey;
    }
}

Settings::ControllerType ToSettingsType(ConsoleControllerStyle style) {
    switch (style) {
    case ConsoleControllerStyle::DualJoycon:  return Settings::ControllerType::DualJoyconDetached;
    case ConsoleControllerStyle::Handheld:    return Settings::ControllerType::Handheld;
    case ConsoleControllerStyle::LeftJoycon:  return Settings::ControllerType::LeftJoycon;
    case ConsoleControllerStyle::RightJoycon: return Settings::ControllerType::RightJoycon;
    default:                                  return Settings::ControllerType::ProController;
    }
}

/// The style of a player controller (handheld is its own controller, see SyncControllerStyle).
ConsoleControllerStyle FromNpadStyle(Core::HID::NpadStyleIndex style) {
    switch (style) {
    case Core::HID::NpadStyleIndex::JoyconDual:  return ConsoleControllerStyle::DualJoycon;
    case Core::HID::NpadStyleIndex::JoyconLeft:  return ConsoleControllerStyle::LeftJoycon;
    case Core::HID::NpadStyleIndex::JoyconRight: return ConsoleControllerStyle::RightJoycon;
    default:                                     return ConsoleControllerStyle::Pro;
    }
}

SupportedControllerStyles SupportedStyles(const Core::HID::HIDCore& hid) {
    const auto tag = hid.GetSupportedStyleTag();
    return {.fullkey = tag.fullkey != 0, .joycon_dual = tag.joycon_dual != 0,
            .handheld = tag.handheld != 0, .joycon_left = tag.joycon_left != 0,
            .joycon_right = tag.joycon_right != 0};
}
} // namespace

void ApplyControllerStyleSettings(ConsoleControllerStyle style) {
    auto& players = Settings::values.players.GetValue();
    const bool handheld = style == ConsoleControllerStyle::Handheld;
    players[PLAYER].connected = !handheld;
    players[PLAYER].controller_type = ToSettingsType(style);
    // Players 2-8 start disconnected; the input loop connects one per extra pad it finds.
    for (std::size_t player = PLAYER + 1; player < MaxPlayers; ++player) {
        players[player].connected = false;
        players[player].controller_type = Settings::ControllerType::ProController;
    }
    players[HANDHELD_PORT].connected = handheld;
    players[HANDHELD_PORT].controller_type = Settings::ControllerType::Handheld;
    if (handheld) {
        // A console with its Joy-Cons attached is undocked; Eden's settings force the same.
        Settings::values.use_docked_mode.SetValue(Settings::ConsoleMode::Handheld);
    }
    LOG_INFO(Input, "UWP input: player 1 presented as {}",
             ConsoleControllerStyleLogName(style));
}

ConsoleControllerStyle GamepadInput::SyncControllerStyle() {
    using Core::HID::NpadIdType;
    using Core::HID::NpadStyleIndex;
    auto* player = hid->GetEmulatedController(NpadIdType::Player1);
    auto* handheld = hid->GetEmulatedController(NpadIdType::Handheld);
    const auto seen = [&] {
        if (handheld->IsConnected()) return ConsoleControllerStyle::Handheld;
        return FromNpadStyle(player->GetNpadStyleIndex());
    };
    const auto current = seen();
    const auto chosen = PlayedOptions().style;
    // A style picked in the in-game menu applies at once; otherwise an explicit one is left to
    // Eden, which already reconnects it as it did at boot.
    const bool forced = style_changed.exchange(false);
    if (chosen != ConsoleControllerStyle::Auto && !forced) return current;
    const auto supported = SupportedStyles(*hid);
    // Keep whatever the guest already accepts, including Eden's own Pro -> dual Joy-Con fallback.
    const bool active = handheld->IsConnected() || player->IsConnected();
    if (!forced && active && IsStyleSupported(current, supported)) return current;
    const auto wanted = chosen != ConsoleControllerStyle::Auto ? chosen : AutoControllerStyle(supported);
    if (!IsStyleSupported(wanted, supported)) {
        if (forced) {
            LOG_WARNING(Input, "UWP input: this game does not accept {}",
                        ConsoleControllerStyleLogName(wanted));
        }
        return current;
    }
    if (active && wanted == current) return current;
    if (wanted == ConsoleControllerStyle::Handheld) {
        player->Disconnect();
        handheld->SetNpadStyleIndex(NpadStyleIndex::Handheld);
        handheld->Connect();
    } else {
        handheld->Disconnect();
        player->Disconnect();
        player->SetNpadStyleIndex(ToNpadStyle(wanted));
        player->Connect();
    }
    LOG_INFO(Input, "UWP input: player 1 reconnected from {} as {}",
             ConsoleControllerStyleLogName(current),
             ConsoleControllerStyleLogName(wanted));
    return seen();
}

std::vector<MenuAction> GamepadInput::TakeMenuActions() {
    std::scoped_lock lock{menu_mutex};
    return std::exchange(menu_actions, {});
}

void GamepadInput::SetMenuOpen(bool open) {
    menu_open.store(open, std::memory_order_relaxed);
}

namespace {
std::wstring GameMotionKey(std::wstring_view field, u64 program_id) {
    wchar_t id[17];
    swprintf(id, std::size(id), L"%016llx", static_cast<unsigned long long>(program_id));
    return L"game_motion_" + std::wstring{field} + L"_" + id;
}
} // namespace

GameMotion LoadGameMotion(u64 program_id) {
    GameMotion motion;
    if (program_id == 0) return motion;
    try {
        const auto values = winrt::Windows::Storage::ApplicationData::Current().LocalSettings().Values();
        const winrt::hstring mode_key{GameMotionKey(L"mode", program_id)};
        if (values.HasKey(mode_key)) {
            const auto value = winrt::unbox_value<int32_t>(values.Lookup(mode_key));
            motion.mode = MotionModeFromStored(value);
        }
        const winrt::hstring view_key{GameMotionKey(L"view", program_id)};
        if (values.HasKey(view_key)) {
            const auto value = winrt::unbox_value<int32_t>(values.Lookup(view_key));
            if (value >= 0 && value < MotionViewModeCount) motion.view = static_cast<MotionViewMode>(value);
        }
        const winrt::hstring stick_key{GameMotionKey(L"stick", program_id)};
        if (values.HasKey(stick_key)) {
            const auto value = winrt::unbox_value<int32_t>(values.Lookup(stick_key));
            if (value >= 0 && value < MotionStickModeCount) motion.stick = static_cast<MotionStickMode>(value);
        }
        const winrt::hstring sensitivity_key{GameMotionKey(L"sensitivity", program_id)};
        if (values.HasKey(sensitivity_key)) {
            const auto value = winrt::unbox_value<int32_t>(values.Lookup(sensitivity_key));
            if (IsSensitivityStep(MotionStickSensitivitySteps, value)) motion.stick_sensitivity = static_cast<u8>(value);
        }
    } catch (...) { /* A missing or invalid value is off. */ }
    return motion;
}

bool SaveGameMotion(u64 program_id, const GameMotion& motion) {
    if (program_id == 0) return false;
    try {
        const auto values = winrt::Windows::Storage::ApplicationData::Current().LocalSettings().Values();
        values.Insert(winrt::hstring{GameMotionKey(L"mode", program_id)},
                      winrt::box_value(static_cast<int32_t>(motion.mode)));
        values.Insert(winrt::hstring{GameMotionKey(L"view", program_id)},
                      winrt::box_value(static_cast<int32_t>(motion.view)));
        values.Insert(winrt::hstring{GameMotionKey(L"stick", program_id)},
                      winrt::box_value(static_cast<int32_t>(motion.stick)));
        values.Insert(winrt::hstring{GameMotionKey(L"sensitivity", program_id)},
                      winrt::box_value(static_cast<int32_t>(motion.stick_sensitivity)));
        return true;
    } catch (...) { return false; }
}

ControllerOptions GamepadInput::Options() {
    std::scoped_lock lock{options_mutex};
    return options;
}

ControllerOptions GamepadInput::PlayedOptions() {
    std::scoped_lock lock{options_mutex};
    ControllerOptions played = options;
    const ControllerBasics basics = ResolveControllerBasics(ControllerBasicsOf(options), game_basics);
    played.style = basics.style;
    played.swap_face_buttons = basics.swap_face_buttons;
    played.deadzone = basics.deadzone;
    return played;
}

void GamepadInput::SetOptions(const ControllerOptions& next) {
    bool new_style;
    {
        std::scoped_lock lock{options_mutex};
        new_style = game_basics.style.value_or(options.style) != game_basics.style.value_or(next.style);
        options = next;
    }
    if (!SaveControllerOptions(next)) {
        LOG_WARNING(Input, "UWP input: controller options not saved");
    }
    if (new_style) {
        style_changed.store(true);
    }
}

void GamepadInput::SetGameControllerBasics(const GameControllerBasics& game, bool reconnect) {
    bool new_style;
    {
        std::scoped_lock lock{options_mutex};
        new_style = game_basics.style.value_or(options.style) != game.style.value_or(options.style);
        game_basics = game;
    }
    if (new_style && reconnect) {
        style_changed.store(true);
    }
}

GameControllerBasics GamepadInput::GameControllerBasicsSettings() {
    std::scoped_lock lock{options_mutex};
    return game_basics;
}

void GamepadInput::SetGameRightStick(const GameRightStick& game) {
    std::scoped_lock lock{options_mutex};
    game_right_stick = game;
}

GameRightStick GamepadInput::GameRightStickSettings() {
    std::scoped_lock lock{options_mutex};
    return game_right_stick;
}

void GamepadInput::SetGameRumble(const GameRumble& game) {
    std::scoped_lock lock{options_mutex};
    game_rumble = game;
}

GameRumble GamepadInput::GameRumbleSettings() {
    std::scoped_lock lock{options_mutex};
    return game_rumble;
}

void GamepadInput::SetMotion(const GameMotion& motion) {
    std::scoped_lock lock{options_mutex};
    game_motion = motion;
}

GameMotion GamepadInput::Motion() {
    std::scoped_lock lock{options_mutex};
    return game_motion;
}

MotionViewState GamepadInput::MotionView() {
    std::scoped_lock lock{motion_mutex};
    return motion_view;
}

void GamepadInput::Start(Core::HID::HIDCore& hid_) {
    hid = &hid_;
    // A focus lost while the game was still loading does not pause it once it starts.
    game_menu_open_requested.store(false, std::memory_order_relaxed);
    if (!thread.joinable()) {
        thread = std::jthread([this](std::stop_token stop) { Run(stop); });
    }
}

void GamepadInput::Stop() {
    if (thread.joinable()) {
        thread.request_stop();
        thread.join();
    }
    gamepad->ResetControllers();
    ResetKeyboardKeys();
}

void GamepadInput::Run(std::stop_token stop) {
    // Each poll is a few microseconds, but a late one is felt as input lag: at a lower priority
    // the guest cores and the GPU thread (time critical, floating on any core when no map pins
    // them) can keep it waiting for tens of milliseconds.
    Common::SetCurrentThreadName("PadInput");
    Common::SetCurrentThreadPriority(Common::ThreadPriority::Critical);
    struct Apartment {
        Apartment() { winrt::init_apartment(winrt::apartment_type::multi_threaded); }
        ~Apartment() { winrt::uninit_apartment(); }
    };
    std::optional<Apartment> apartment;
    bool controller_api_ready = true;
    try { apartment.emplace(); }
    catch (const winrt::hresult_error&) {
        LOG_ERROR(Input, "UWP input: cannot initialize controller apartment");
        controller_api_ready = false;
    }
    const auto start = std::chrono::steady_clock::now();
    std::optional<ControllerDevice> pad;
    PadState applied{};
    ConsoleControllerStyle style = ConsoleControllerStyle::Pro;
    u32 style_polls = 0;
    MenuComboFilter combo;
    PadShortcutFilter custom_shortcut;
    u32 menu_held = 0; // Navigation bits held last poll, for press edges.
    MenuInputCapture menu_capture;
    MouseStick mouse;
    MotionEmu motion;
    RumbleOutput player1_rumble;
    std::array<RumbleOutput, MaxPlayers> extra_rumble; // Index 0 unused, as `extras`.
    // Since the emulated controller last moved, and since its last resting sample.
    float motion_still_ms = 1e6f;
    float motion_rest_ms = 0.0f;
    auto last_poll = std::chrono::steady_clock::now();
    ControllerCatalog<ControllerDevice> controllers;
    std::vector<bool> announced(script.size());
    PlayerSlots slots;
    std::array<ExtraPlayer, MaxPlayers> extras; // Index 0 unused: player 1 is `pad`.
    // Player 1's pad, kept while a read fails so it is not handed to another player meanwhile.
    std::wstring player1_id;
    SupportedControllerStyles supported{};
    // DSU pads (dsu_client.h): the automatic ones that pressed a button and play, the one playing
    // player 1 while no Windows pad does, and what the slots last saw of them.
    std::vector<DsuClient::PadFrame> dsu_pads;
    std::vector<u64> dsu_joined;
    u64 dsu_player1{};
    std::wstring dsu_signature;
    const auto playing = [&](std::size_t player) { return extras[player].pad || extras[player].dsu != 0; };
    // Eden binds player N to virtual_gamepad port N; connecting it is all the game needs to see
    // a new controller, as when a pad is paired on a Switch.
    const auto connect_extra = [&](std::size_t player) {
        auto& extra = extras[player];
        const auto wanted = ExtraPlayerStyle(style, supported);
        // Connect would refuse it; trying again every poll would only fill the log.
        if (!IsStyleSupported(wanted, supported)) return;
        auto* controller = hid->GetEmulatedControllerByIndex(player);
        if (controller->IsConnected() && controller->GetNpadStyleIndex() == ToNpadStyle(wanted)) {
            extra.style = wanted;
            return;
        }
        controller->Disconnect();
        controller->SetNpadStyleIndex(ToNpadStyle(wanted));
        controller->Connect();
        extra.style = wanted;
        LOG_INFO(Input, "UWP input: player {} is {} as {}", player + 1,
                 extra.pad ? winrt::to_string(extra.pad->name) : winrt::to_string(DsuPlayerId(extra.dsu)),
                 ConsoleControllerStyleLogName(wanted));
    };
    const auto release_extra = [&](std::size_t player) {
        auto& extra = extras[player];
        ApplyPadState(*gamepad, player, {}, extra.applied);
        hid->GetEmulatedControllerByIndex(player)->Disconnect();
        LOG_INFO(Input, "UWP input: player {} left", player + 1);
        extra = {};
    };
    if (controller_api_ready) LogRawControllers();
    while (!stop.stop_requested()) {
        // Games declare the controllers they accept after boot: check again twice a second, and
        // at once after the menu picked another style.
        if (style_polls++ % 125 == 0 || style_changed.load()) {
            style = SyncControllerStyle();
            supported = SupportedStyles(*hid);
            // A player keeps the style the game (or its controller applet) connected it as while
            // the game accepts it; one the game dropped stays out until its pad presses a button.
            for (std::size_t player = 1; player < MaxPlayers; ++player) {
                auto* controller = hid->GetEmulatedControllerByIndex(player);
                if (!playing(player) || !controller->IsConnected()) continue;
                const auto current = FromNpadStyle(controller->GetNpadStyleIndex());
                if (IsStyleSupported(current, supported)) extras[player].style = current;
                else connect_extra(player);
            }
        }
        // The gamepad list is cheap to query but changes rarely: look again twice a second.
        const ControllerOptions current_options = PlayedOptions();
        const RightStickSettings right_stick = ResolveRightStick(current_options.right_stick, GameRightStickSettings());
        const RumbleSettings rumble_settings = ResolveRumble(current_options.rumble, GameRumbleSettings());
        // DSU pads: the client runs while it has servers or moves the gyro. An automatic pad
        // plays once it presses a button, and stops when it goes away.
        {
            const bool want_dsu = current_options.motion_source == MotionSource::Phone || DsuClient::HasServers();
            DsuClient::SetWanted(DsuClient::Wanter::Input, want_dsu);
            dsu_pads = want_dsu ? DsuClient::Pads(std::chrono::milliseconds{500}) : std::vector<DsuClient::PadFrame>{};
            std::erase_if(dsu_joined, [&](u64 key) {
                return std::ranges::none_of(dsu_pads, [&](const auto& frame) {
                    return frame.key == key && frame.assign == DsuAssign::Auto;
                });
            });
            for (const auto& frame : dsu_pads) {
                if (frame.assign == DsuAssign::Auto && frame.input.AnyButton() &&
                    std::ranges::find(dsu_joined, frame.key) == dsu_joined.end()) {
                    dsu_joined.push_back(frame.key);
                    LOG_INFO(Input, "UWP input: DSU pad {} joined", winrt::to_string(DsuPlayerId(frame.key)));
                }
            }
        }
        if (controller_api_ready) {
            try {
                const bool catalog_changed = controllers.Update(std::chrono::steady_clock::now(),
                                   EnumerateControllers, SameControllerList);
                const auto& devices = controllers.Devices();
                const auto& chosen_id = current_options.controller_id;
                // The console has no other way to pick one: a chosen pad that left is automatic.
                const bool automatic = chosen_id.empty() ||
                    (IsConsole() && chosen_id != KeyboardControllerId && !controllers.Select(chosen_id));
                const auto selected = controllers.Select(automatic ?
                    PreferredPlayerOne(player1_id, slots, [&](const std::wstring& id) {
                        return controllers.Select(id) != nullptr;
                    }) : chosen_id);
                if (selected) player1_id = selected->id;
                else if (!automatic)
                    player1_id = chosen_id == KeyboardControllerId ? std::wstring{} : chosen_id;
                const bool selection_changed = bool(pad) != bool(selected) ||
                    (pad && selected && pad->id != selected->id);
                if (catalog_changed || selection_changed)
                    pad = selected ? std::optional<ControllerDevice>{*selected} : std::nullopt;
                if (selection_changed) {
                    if (pad) {
                        LOG_INFO(Input, "UWP input: player 1 is {} ({}, {} layout, {} connected)",
                                 winrt::to_string(pad->name),
                                 pad->pad ? "Windows gamepad" : pad->raw ? "generic" : "Pro Controller HID",
                                 pad->nintendo ? "Nintendo" : "Xbox", devices.size());
                    } else {
                        LOG_INFO(Input, "UWP input: controller disconnected ({} connected)",
                                 devices.size());
                    }
                }
                // A joined automatic DSU pad plays player 1 while no Windows pad does; the first
                // one keeps it.
                const auto auto_joined = [&](u64 key) {
                    return std::ranges::find(dsu_joined, key) != dsu_joined.end();
                };
                if (pad || !auto_joined(dsu_player1)) dsu_player1 = 0;
                if (!pad && dsu_player1 == 0 && !dsu_joined.empty()) dsu_player1 = dsu_joined.front();
                // DSU pads for players 2-8: the joined automatic ones, and those set to a player.
                std::vector<std::wstring> dsu_ids;
                std::array<std::wstring, MaxPlayers> pinned{};
                for (const auto& frame : dsu_pads) {
                    const u8 chosen = DsuPinnedPlayer(frame.assign);
                    if (chosen >= 2) {
                        if (pinned[chosen - 1].empty()) pinned[chosen - 1] = DsuPlayerId(frame.key);
                        dsu_ids.push_back(DsuPlayerId(frame.key));
                    } else if (frame.assign == DsuAssign::Auto && auto_joined(frame.key) && frame.key != dsu_player1) {
                        dsu_ids.push_back(DsuPlayerId(frame.key));
                    }
                }
                std::wstring signature;
                for (std::size_t player = 1; player < MaxPlayers; ++player) signature += pinned[player] + L"|";
                for (const auto& id : dsu_ids) signature += id + L";";
                const bool dsu_changed = signature != dsu_signature;
                dsu_signature = std::move(signature);
                if (catalog_changed || selection_changed || dsu_changed) {
                    // Every other pad plays players 2-8, unless Settings > System turned them off.
                    std::vector<std::wstring> ids;
                    for (const auto& device : devices) {
                        if (device && device.id != player1_id) ids.push_back(device.id);
                    }
                    ids.insert(ids.end(), dsu_ids.begin(), dsu_ids.end());
                    const auto changed = slots.Assign(ids, pinned);
                    for (std::size_t player = 1; player < MaxPlayers; ++player) {
                        const auto& id = slots.Id(player);
                        const bool moved = std::ranges::find(changed, player) != changed.end();
                        if (moved && playing(player)) release_extra(player);
                        if (id.empty()) continue;
                        if (id.starts_with(L"dsu:")) {
                            extras[player].pad.reset();
                            extras[player].dsu = std::wcstoull(id.c_str() + 4, nullptr, 16);
                        } else {
                            // Refresh the device too: a catalog change can bring a new WinRT object.
                            extras[player].pad = *std::ranges::find(devices, id, &ControllerDevice::id);
                            extras[player].dsu = 0;
                        }
                        if (moved) connect_extra(player);
                    }
                }
            } catch (...) {
                pad.reset();
            }
        }
        const auto elapsed = static_cast<u32>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                  std::chrono::steady_clock::now() - start)
                                                  .count());
        PadState state{};
        // Set when this pad replaced View + Menu: whether its own shortcut fired.
        std::optional<bool> custom_fired;
        if (pad) {
            try {
                if (pad->menu_shortcut) {
                    PadSnapshot snapshot = ReadPadSnapshot(*pad);
                    custom_fired = ApplyMenuShortcut(*pad->menu_shortcut, snapshot, custom_shortcut, elapsed);
                    state = PadStateFrom(ReadingFromSnapshot(*pad, snapshot), *pad, current_options);
                } else {
                    state = ReadGamepad(*pad, current_options);
                }
                LogWatchedButtons(state);
            } catch (...) {
                controllers.ReadFailed();
                pad.reset();
            }
        }
        menu_prompt_mapping.store(pad ?
            static_cast<u8>((SwapControllerFaceButtons(*pad, current_options.swap_face_buttons) ? 1 : 0) |
                           (pad->pro ? 2 : 0)) : 0);
        ApplyKeyboard(state);
        // DSU pads playing player 1 add to it like a second pad in the same hands; each pad says
        // whom it plays, for the menus.
        for (const auto& frame : dsu_pads) {
            const bool player1 = frame.assign == DsuAssign::Player1 || (frame.key == dsu_player1 && dsu_player1 != 0);
            if (player1) MergePadState(state, PadStateFromDsu(frame.input, current_options));
            u8 player = player1 ? 1 : 0;
            for (std::size_t p = 1; p < MaxPlayers && player == 0; ++p)
                if (extras[p].dsu == frame.key) player = static_cast<u8>(p + 1);
            DsuClient::SetResolved(frame.key, player);
        }
        // The right stick: sensitivity on the pad's or the keyboard's, the mouse over both while
        // it moves, then the inversion over whichever it was. While the mouse moves the gyro it
        // never reaches the stick.
        const auto now = std::chrono::steady_clock::now();
        const float poll_ms = std::chrono::duration<float, std::milli>(now - last_poll).count();
        last_poll = now;
        const GameMotion game_motion_now = Motion();
        const bool mouse_gyro =
            game_motion_now.mode != MotionMode::Off && current_options.motion_source == MotionSource::Mouse;
        ScaleStick(state.right_x, state.right_y, right_stick.stick_sensitivity);
        const int dx = mouse_dx.exchange(0, std::memory_order_relaxed);
        const int dy = mouse_dy.exchange(0, std::memory_order_relaxed);
        if (right_stick.mouse && !mouse_gyro && !menu_open.load(std::memory_order_relaxed) && !TextEntryActive()) {
            if (dx != 0 || dy != 0)
                mouse.Move(static_cast<float>(dx), static_cast<float>(dy), right_stick.mouse_sensitivity);
            if (!mouse.Idle()) {
                const auto position = mouse.Update(poll_ms);
                state.right_x = position.x;
                state.right_y = position.y;
            }
        } else {
            mouse.Reset();
        }
        InvertStick(state.right_x, state.right_y, right_stick.invert_x, right_stick.invert_y);
        for (std::size_t index = 0; index < script.size(); ++index) {
            const InputStep& step = script[index];
            if (elapsed < step.at_ms || elapsed >= step.at_ms + step.duration_ms) {
                continue;
            }
            if (!announced[index]) {
                announced[index] = true;
                LOG_INFO(Input, "UWP input: script step {} at {} ms", step.text, elapsed);
            }
            state.buttons |= step.buttons;
            // A scripted stick direction wins over the pad's.
            if (step.left_x != 0.0f || step.left_y != 0.0f) {
                state.left_x = step.left_x;
                state.left_y = step.left_y;
            }
            if (step.right_x != 0.0f || step.right_y != 0.0f) {
                state.right_x = step.right_x;
                state.right_y = step.right_y;
            }
        }
        // Menu shortcut: View + Menu (Switch - and +) held or the pad's own one, or Escape.
        bool plus = (state.buttons & Bit(VirtualButton::ButtonPlus)) != 0;
        bool minus = (state.buttons & Bit(VirtualButton::ButtonMinus)) != 0;
        // One snapshot for both navigation and guest filtering: closing the menu on the
        // frontend thread must not expose this poll's confirmation to the guest.
        const bool in_menu = menu_open.load(std::memory_order_relaxed);
        const bool toggle = (custom_fired ? *custom_fired : combo.Filter(plus, minus, elapsed)) |
                            game_menu_requested.exchange(false, std::memory_order_relaxed) |
                            (game_menu_open_requested.exchange(false, std::memory_order_relaxed) && !in_menu);
        state.buttons &= ~(Bit(VirtualButton::ButtonPlus) | Bit(VirtualButton::ButtonMinus));
        state.buttons |= (plus ? Bit(VirtualButton::ButtonPlus) : 0) |
                         (minus ? Bit(VirtualButton::ButtonMinus) : 0);
        // Menu navigation from the d-pad or the left stick, A to choose, B to go back, and X, Y
        // and the bumpers for page actions.
        const auto nav = [&](VirtualButton button, bool stick) {
            return (state.buttons & Bit(button)) != 0 || stick;
        };
        const u32 held = (nav(VirtualButton::ButtonUp, state.left_y > 0.5f) ? 1U : 0U) |
                         (nav(VirtualButton::ButtonDown, state.left_y < -0.5f) ? 2U : 0U) |
                         (nav(VirtualButton::ButtonLeft, state.left_x < -0.5f) ? 4U : 0U) |
                         (nav(VirtualButton::ButtonRight, state.left_x > 0.5f) ? 8U : 0U) |
                         (nav(VirtualButton::ButtonA, false) ? 16U : 0U) |
                         (nav(VirtualButton::ButtonB, false) ? 32U : 0U) |
                         (nav(VirtualButton::ButtonX, false) ? 64U : 0U) |
                         (nav(VirtualButton::ButtonY, false) ? 128U : 0U) |
                         (nav(VirtualButton::TriggerL, false) ? 256U : 0U) |
                         (nav(VirtualButton::TriggerR, false) ? 512U : 0U) |
                         // Menu alone, as the shortcut's filter let it through.
                         (plus ? 1024U : 0U);
        const u32 pressed = held & ~menu_held;
        menu_held = held;
        if (toggle || (in_menu && pressed)) {
            std::scoped_lock lock{menu_mutex};
            if (toggle) menu_actions.push_back(MenuAction::Toggle);
            if (in_menu) {
                constexpr std::array NAV{MenuAction::Up,          MenuAction::Down,
                                         MenuAction::Left,        MenuAction::Right,
                                         MenuAction::Confirm,     MenuAction::Back,
                                         MenuAction::Alternate,   MenuAction::Refresh,
                                         MenuAction::PreviousTab, MenuAction::NextTab,
                                         MenuAction::Menu};
                for (std::size_t i = 0; i < NAV.size(); ++i)
                    if (pressed & (1U << i)) menu_actions.push_back(NAV[i]);
            }
        }
        // The emulated gyro: the chosen stick leans or turns the virtual controller (or the mouse
        // turns it) and the chosen button shakes it, instead of reaching the game, which reads its IMU.
        // Frozen while the menu pauses the game.
        {
            const MotionSource source = current_options.motion_source;
            // A DSU pad sends its own motion: the client runs while it is the source (above), even
            // with the gyro off, so it is ready when the player turns it on.
            const bool phone_gyro = source == MotionSource::Phone;
            const bool stick_gyro = !mouse_gyro && !phone_gyro;
            const bool left_gyro = source == MotionSource::LeftStick;
            const float raw_left_x = state.left_x, raw_left_y = state.left_y;
            const float raw_right_x = state.right_x, raw_right_y = state.right_y;
            const float gyro_x = !stick_gyro ? 0.0f : left_gyro ? raw_left_x : raw_right_x;
            const float gyro_y = !stick_gyro ? 0.0f : left_gyro ? raw_left_y : raw_right_y;
            const u32 raw_buttons = state.buttons;
            motion.SetMode(game_motion_now.mode);
            const bool motion_on = game_motion_now.mode != MotionMode::Off;
            const u32 shake_bit = phone_gyro ? 0 : ShakeButtonBit(current_options.motion_shake, source);
            const bool shaking = motion_on && (state.buttons & shake_bit) != 0;
            if (motion_on) {
                if (stick_gyro) {
                    if (left_gyro) state.left_x = state.left_y = 0.0f;
                    else state.right_x = state.right_y = 0.0f;
                }
                state.buttons &= ~shake_bit;
            }
            // The mouse turns it only while a game plays: not while the game's keyboard is up.
            const bool mouse_turns = mouse_gyro && !TextEntryActive();
            std::optional<MotionSample> sample;
            if (motion_on && !in_menu && phone_gyro) {
                // The chosen DSU pad's latest sample; while none arrives the pad lies still, flat.
                sample = DsuClient::GyroSample(std::chrono::milliseconds{300});
                if (!sample) sample = MotionSample{{}, {0.0f, 0.0f, -1.0f}, {}, {}};
            } else if (motion_on && !in_menu) {
                sample = mouse_gyro ? motion.StepMouse(poll_ms / 1000.0f, mouse_turns ? static_cast<float>(dx) : 0.0f,
                                                       mouse_turns ? static_cast<float>(dy) : 0.0f,
                                                       right_stick.mouse_sensitivity, shaking)
                         : game_motion_now.stick == MotionStickMode::Turn
                             ? motion.StepStickTurn(poll_ms / 1000.0f, gyro_x, gyro_y, shaking,
                                                    game_motion_now.stick_sensitivity)
                             : motion.Step(poll_ms / 1000.0f, gyro_x, gyro_y, shaking,
                                           game_motion_now.stick_sensitivity);
            } else if (!motion_on) {
                motion_rest_ms += poll_ms;
                // A pad lying still on a table, now and then, so a game that reads it sees one.
                if (motion_rest_ms >= 500.0f) sample = MotionSample{{}, {0.0f, 0.0f, -1.0f}, {}, {}};
            }
            if (sample) {
                const float sample_ms = motion_on ? poll_ms : motion_rest_ms;
                const auto delta_us = static_cast<u64>(std::max(sample_ms, 1.0f) * 1000.0f);
                motion_rest_ms = 0.0f;
                for (const std::size_t port : {PLAYER, HANDHELD_PORT}) {
                    gamepad->SetMotionState(port, delta_us, sample->gyro.x, sample->gyro.y, sample->gyro.z,
                                            sample->accel.x, sample->accel.y, sample->accel.z);
                }
                const float turn = std::abs(sample->gyro.x) + std::abs(sample->gyro.y) + std::abs(sample->gyro.z);
                const bool moving = turn > 0.02f || sample->shake.x != 0.0f || sample->shake.z != 0.0f ||
                                    (motion_on && (std::abs(gyro_x) > 0.05f || std::abs(gyro_y) > 0.05f)) ||
                                    (mouse_turns && (dx != 0 || dy != 0));
                motion_still_ms = moving ? 0.0f : std::min(motion_still_ms + poll_ms, 1e6f);
            }
            // The game's rumble, player 1 or the handheld controller (only one is connected): on
            // the real pad, and the strongest band for the picture.
            const auto [player_low, player_high] = GameRumbleOf(*hid, PLAYER);
            const auto [handheld_low, handheld_high] = GameRumbleOf(*hid, HANDHELD_PORT);
            const float rumble_low = in_menu ? 0.0f : std::max(player_low, handheld_low);
            const float rumble_high = in_menu ? 0.0f : std::max(player_high, handheld_high);
            {
                // Each start of the game's rumble, the first ones: what the pump saw and did with it.
                static bool was_rumbling = false;
                static u32 starts = 0;
                const bool rumbling = rumble_low > 0.0f || rumble_high > 0.0f;
                if (rumbling && !was_rumbling && starts++ < 40) {
                    LOG_INFO(Input, "rumble pump #{}: player={:.2f}/{:.2f} handheld={:.2f}/{:.2f} pad={} on={} strength={}",
                             starts, player_low, player_high, handheld_low, handheld_high,
                             pad && pad->pad ? "gamepad" : (pad ? "hid" : "none"), rumble_settings.on,
                             rumble_settings.strength);
                }
                was_rumbling = rumbling;
            }
            player1_rumble.Send(pad, RumbleMotor(rumble_settings, rumble_low),
                                RumbleMotor(rumble_settings, rumble_high));
            const float rumble = std::max(rumble_low, rumble_high);
            const bool by_position = pad && SwapControllerFaceButtons(*pad, current_options.swap_face_buttons);
            std::scoped_lock lock{motion_mutex};
            motion_view.mode = game_motion_now.mode;
            motion_view.view = game_motion_now.view;
            if (sample && motion_on) {
                motion_view.orientation = sample->orientation;
                motion_view.shake = sample->shake;
            } else if (!motion_on) {
                motion_view.orientation = {};
                motion_view.shake = {};
            }
            motion_view.left_x = raw_left_x;
            motion_view.left_y = raw_left_y;
            motion_view.right_x = raw_right_x;
            motion_view.right_y = raw_right_y;
            motion_view.buttons = raw_buttons;
            motion_view.by_position = by_position;
            motion_view.rumble = std::clamp(rumble, 0.0f, 1.0f);
            motion_view.still_ms = static_cast<u32>(motion_still_ms);
            motion_view.in_menu = in_menu;
        }
        menu_capture.Filter(state, in_menu);
        const StylePad styled = MapPadToStyle(
            {state.buttons, state.left_x, state.left_y, state.right_x, state.right_y}, style);
        state = {styled.buttons, styled.left_x, styled.left_y, styled.right_x, styled.right_y};
        if (state != applied) {
            // Player 1 and the handheld controller both mirror the pad; only one is connected.
            for (const std::size_t port : {PLAYER, HANDHELD_PORT}) {
                ApplyPadState(*gamepad, port, state, applied);
            }
            applied = state;
        }
        for (std::size_t player = 1; player < MaxPlayers; ++player) {
            auto& extra = extras[player];
            if (!playing(player)) continue;
            PadState extra_state{};
            if (extra.dsu != 0) {
                // Gone: the next slot check frees the player.
                const auto frame = std::ranges::find(dsu_pads, extra.dsu, &DsuClient::PadFrame::key);
                if (frame != dsu_pads.end()) {
                    extra_state = PadStateFromDsu(frame->input, current_options);
                    // Its own gyro moves its own controller, while the game's gyro is on.
                    if (frame->motion && game_motion_now.mode != MotionMode::Off && !in_menu) {
                        const auto& m = *frame->motion;
                        gamepad->SetMotionState(player, static_cast<u64>(std::max(poll_ms, 1.0f) * 1000.0f), m.gyro.x,
                                                m.gyro.y, m.gyro.z, m.accel.x, m.accel.y, m.accel.z);
                    }
                }
            } else {
                try {
                    extra_state = ReadGamepad(*extra.pad, current_options);
                } catch (...) {} // Gone: the next catalog check frees the player.
            }
            // The same right stick settings as player 1, like the deadzone (the mouse is player 1's).
            ScaleStick(extra_state.right_x, extra_state.right_y, right_stick.stick_sensitivity);
            InvertStick(extra_state.right_x, extra_state.right_y, right_stick.invert_x, right_stick.invert_y);
            // A pad the game disconnected (the controller applet, single-player modes) joins
            // again with a press, like a paired pad on a Switch.
            const bool joined = (extra_state.buttons & ~extra.held) != 0;
            extra.held = extra_state.buttons;
            if (joined && !in_menu && !hid->GetEmulatedControllerByIndex(player)->IsConnected())
                connect_extra(player);
            extra.capture.Filter(extra_state, in_menu);
            const StylePad extra_styled = MapPadToStyle({extra_state.buttons, extra_state.left_x,
                extra_state.left_y, extra_state.right_x, extra_state.right_y}, extra.style);
            extra_state = {extra_styled.buttons, extra_styled.left_x, extra_styled.left_y,
                           extra_styled.right_x, extra_styled.right_y};
            if (extra_state != extra.applied) {
                ApplyPadState(*gamepad, player, extra_state, extra.applied);
                extra.applied = extra_state;
            }
            const auto [extra_low, extra_high] = in_menu ? std::pair{0.0f, 0.0f} : GameRumbleOf(*hid, player);
            extra_rumble[player].Send(extra.pad, RumbleMotor(rumble_settings, extra_low),
                                      RumbleMotor(rumble_settings, extra_high));
        }
        for (std::size_t player = 1; player < MaxPlayers; ++player) {
            if (!extras[player].pad) extra_rumble[player].Stop(); // DSU pads have no motors here.
        }
        std::this_thread::sleep_for(POLL_INTERVAL);
    }
    // No pad keeps shaking once the game is gone.
    player1_rumble.Stop();
    for (auto& output : extra_rumble) output.Stop();
    // Nor are DSU servers asked for their pads (the library asks again on its pages), which play
    // nobody now.
    for (const auto& frame : dsu_pads) DsuClient::SetResolved(frame.key, 0);
    DsuClient::SetWanted(DsuClient::Wanter::Input, false);
}

} // namespace Jadyx

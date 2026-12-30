// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
// Build with src/jadyx/i18n/localization.cpp and src/jadyx/i18n/locales/*.cpp.
#include <cstdio>
#include <cstdlib>
#include <source_location>
#include "jadyx/game/game_menu.h"
#include "jadyx/settings/system_page.h"

int main() {
    using namespace Jadyx;
    auto check = [](bool ok, std::source_location where = std::source_location::current()) {
        if (ok) return;
        std::fprintf(stderr, "game-menu: check failed at line %u\n", static_cast<unsigned>(where.line()));
        std::fflush(stderr);
        std::abort();
    };

    // Both pressed together: never reach the game, fire once after a second held.
    {
        MenuComboFilter f;
        int fires = 0;
        for (std::uint32_t t = 0; t <= 1500; t += 4) {
            bool plus = true, minus = true;
            fires += f.Filter(plus, minus, t);
            check(!plus && !minus);
        }
        check(fires == 1);
        bool plus = false, minus = false;
        check(!f.Filter(plus, minus, 1504) && !plus && !minus);
    }
    // View first, Menu 40 ms later: still the combo, - never delivered; released early: no fire.
    {
        MenuComboFilter f;
        bool fired = false;
        for (std::uint32_t t = 0; t < 600; t += 4) {
            bool plus = t >= 40, minus = true;
            fired |= f.Filter(plus, minus, t);
            check(!plus && !minus);
        }
        bool plus = false, minus = false;
        f.Filter(plus, minus, 604);
        check(!fired && !plus && !minus);
    }
    // A quick tap of + reaches the game (on release), then releases.
    {
        MenuComboFilter f;
        bool plus = true, minus = false;
        f.Filter(plus, minus, 0);
        check(!plus);
        plus = true;
        f.Filter(plus, minus, 30);
        check(!plus);
        plus = false;
        f.Filter(plus, minus, 60);
        check(plus && !minus);
        plus = false;
        f.Filter(plus, minus, 64);
        check(!plus);
    }
    // A held + is delivered after the pending window and stays delivered.
    {
        MenuComboFilter f;
        bool delivered = false;
        for (std::uint32_t t = 0; t <= 400; t += 4) {
            bool plus = true, minus = false;
            f.Filter(plus, minus, t);
            if (t >= MenuComboFilter::PendingMs) check(plus);
            else check(!plus);
            delivered |= plus;
        }
        check(delivered);
    }

    // Quick menu, in Spanish: actions, and a page each for the controller and the display.
    I18n::SetUiLanguage(*I18n::FindUiLanguage(L"es"));
    GameMenu menu{{ConsoleControllerStyle::Auto, false, 0.12f}};
    check(menu.CurrentPage() == GameMenu::Page::Quick && menu.PageTitle() == L"Jadyx Hub");
    check(menu.Rows().size() == 4 && menu.SelectedItem() == GameMenu::Continue);
    check(menu.Rows()[0].kind == GameMenuRow::Kind::Action && menu.Rows()[0].icon == UiIcon::Play);
    check(menu.Apply(MenuAction::Confirm) == GameMenuResult::Resume);
    check(menu.Apply(MenuAction::Back) == GameMenuResult::Resume);
    check(menu.Apply(MenuAction::Toggle) == GameMenuResult::Resume);
    check(menu.Apply(MenuAction::Up) == GameMenuResult::None && menu.SelectedItem() == GameMenu::Library);
    check(menu.Apply(MenuAction::Confirm) == GameMenuResult::Library);
    check(menu.Apply(MenuAction::Down) == GameMenuResult::None && menu.SelectedItem() == GameMenu::Continue);
    // The controller's page: left does nothing on its row, A opens it, B comes back to the row.
    menu.Apply(MenuAction::Down);
    check(menu.SelectedItem() == GameMenu::ControllerPage && menu.Rows()[1].kind == GameMenuRow::Kind::Page);
    check(menu.Rows()[1].detail.find(L"12%") != std::wstring::npos);
    check(menu.Apply(MenuAction::Left) == GameMenuResult::None && menu.CurrentPage() == GameMenu::Page::Quick);
    check(menu.Apply(MenuAction::Confirm) == GameMenuResult::None);
    check(menu.CurrentPage() == GameMenu::Page::Controller && menu.PageTitle() == L"Mando");
    check(menu.Rows().size() == 7 && menu.SelectedItem() == GameMenu::Style && !menu.Rows()[0].icon);
    check(menu.Apply(MenuAction::Right) == GameMenuResult::SettingsChanged);
    check(menu.Settings().style == ConsoleControllerStyle::Pro);
    check(menu.Apply(MenuAction::Left) == GameMenuResult::SettingsChanged);
    check(menu.Apply(MenuAction::Left) == GameMenuResult::SettingsChanged);
    check(menu.Settings().style == ConsoleControllerStyle::RightJoycon);
    check(menu.Rows()[0].label == L"La consola lo ve como");
    check(menu.Rows()[0].kind == GameMenuRow::Kind::Choice);
    check(menu.Rows()[0].value.find(L"Joy-Con derecho") != std::wstring::npos);
    menu.Apply(MenuAction::Down);
    check(menu.Apply(MenuAction::Confirm) == GameMenuResult::SettingsChanged && menu.Settings().swap_face_buttons);
    menu.Apply(MenuAction::Down);
    check(menu.Apply(MenuAction::Right) == GameMenuResult::SettingsChanged && menu.Settings().deadzone > 0.15f);
    check(menu.Apply(MenuAction::Right) == GameMenuResult::SettingsChanged && menu.Settings().deadzone < 0.10f);
    check(menu.Rows()[2].value == L"8%");
    // The right stick's page: A opens it, B comes back to its entry. Without a game its rows
    // change Settings' values, with nothing under them.
    check(menu.Apply(MenuAction::Down) == GameMenuResult::None && menu.SelectedItem() == GameMenu::RightStickPage);
    check(menu.Rows()[3].label == L"Stick derecho" && menu.Rows()[3].detail == L"100%");
    check(menu.Apply(MenuAction::Left) == GameMenuResult::None && menu.CurrentPage() == GameMenu::Page::Controller);
    check(menu.Apply(MenuAction::Confirm) == GameMenuResult::None && menu.CurrentPage() == GameMenu::Page::RightStick);
    check(menu.PageTitle() == L"Stick derecho" && menu.ParentTitle() == L"Mando" && menu.OnControllerPage());
    check(menu.Rows().size() == 3 && menu.SelectedItem() == GameMenu::RStickInvertX);
    check(menu.Rows()[0].label == L"Invertir eje X del stick derecho" && menu.Rows()[0].value == L"No");
    check(menu.Apply(MenuAction::Confirm) == GameMenuResult::RightStickChanged);
    check(menu.Settings().right_stick_global.invert_x && !menu.Settings().right_stick.invert_x);
    check(menu.Rows()[0].value == L"Sí" && menu.Rows()[0].detail.empty());
    menu.Apply(MenuAction::Down);
    menu.Apply(MenuAction::Down);
    check(menu.SelectedItem() == GameMenu::RStickSensitivity && menu.Rows()[2].value == L"100%");
    check(menu.Apply(MenuAction::Left) == GameMenuResult::RightStickChanged);
    check(menu.Settings().right_stick_global.stick_sensitivity == 90 && menu.Rows()[2].value == L"90%");
    check(menu.Apply(MenuAction::Down) == GameMenuResult::None && menu.SelectedItem() == GameMenu::RStickInvertX);
    check(menu.Apply(MenuAction::Back) == GameMenuResult::None && menu.CurrentPage() == GameMenu::Page::Controller);
    check(menu.SelectedItem() == GameMenu::RightStickPage && menu.Rows()[3].detail == L"90% · X invertido");
    // The mouse's page: one row says what it moves, nothing, the right stick or the gyro.
    check(menu.Apply(MenuAction::Down) == GameMenuResult::None && menu.SelectedItem() == GameMenu::MousePage);
    check(menu.Rows()[4].detail == L"Nada · No hay mouse conectado");
    menu.Apply(MenuAction::Confirm);
    check(menu.CurrentPage() == GameMenu::Page::Mouse && menu.Rows().size() == 2);
    check(menu.Rows()[0].label == L"Usar el mouse como" && menu.Rows()[0].value == L"Nada" &&
          menu.Rows()[0].detail == L"No hay mouse conectado");
    check(menu.Apply(MenuAction::Right) == GameMenuResult::MouseUseChanged && menu.Settings().right_stick_global.mouse &&
          menu.Settings().motion_source == MotionSource::RightStick && menu.Rows()[0].value == L"Stick derecho");
    check(menu.Apply(MenuAction::Right) == GameMenuResult::MouseUseChanged && !menu.Settings().right_stick_global.mouse &&
          menu.Settings().motion_source == MotionSource::Mouse && menu.Rows()[0].value == L"Giroscopio");
    check(menu.Apply(MenuAction::Right) == GameMenuResult::MouseUseChanged && !menu.Settings().right_stick_global.mouse &&
          menu.Settings().motion_source == MotionSource::RightStick && menu.Rows()[0].value == L"Nada");
    menu.Apply(MenuAction::Down);
    check(menu.SelectedItem() == GameMenu::RStickMouseSensitivity && menu.Rows()[1].label == L"Sensibilidad");
    check(menu.Apply(MenuAction::Back) == GameMenuResult::None && menu.SelectedItem() == GameMenu::MousePage);
    // Without a game the rumble's rows change Settings' too.
    menu.Apply(MenuAction::Down);
    check(menu.SelectedItem() == GameMenu::RumblePage && menu.Rows()[5].detail == L"Sí · 100%");
    menu.Apply(MenuAction::Confirm);
    check(menu.Rows()[0].label == L"Vibración" && menu.Rows()[0].value == L"Sí");
    check(menu.Apply(MenuAction::Confirm) == GameMenuResult::RumbleChanged && !menu.Settings().rumble_global.on &&
          !menu.Settings().rumble.on);
    menu.Apply(MenuAction::Down);
    check(menu.Apply(MenuAction::Left) == GameMenuResult::RumbleChanged && menu.Settings().rumble_global.strength == 75);
    check(menu.Apply(MenuAction::Back) == GameMenuResult::None && menu.Rows()[5].detail == L"No");
    // Without a game there is no gyro to keep: the rumble is followed by the DSU controllers only.
    check(menu.Apply(MenuAction::Down) == GameMenuResult::None && menu.SelectedItem() == GameMenu::DsuPage);
    check(menu.Rows()[6].label == L"Mandos DSU" && menu.Rows()[6].detail == L"Ninguno");
    check(menu.Apply(MenuAction::Down) == GameMenuResult::None && menu.SelectedItem() == GameMenu::Style);
    check(menu.Apply(MenuAction::Back) == GameMenuResult::None);
    check(menu.CurrentPage() == GameMenu::Page::Quick && menu.SelectedItem() == GameMenu::ControllerPage);
    check(menu.Rows()[1].detail.find(L"8%") != std::wstring::npos);
    // Presses the menu's own rows ignore.
    for (const auto action : {MenuAction::Alternate, MenuAction::Refresh, MenuAction::PreviousTab,
                              MenuAction::NextTab})
        check(menu.Apply(action) == GameMenuResult::None);

    // Without a game the style, A/B/X/Y and dead zone rows changed Settings' values.
    check(menu.Settings().controller_global.style == ConsoleControllerStyle::RightJoycon &&
          menu.Settings().controller_global.swap_face_buttons && menu.Settings().controller_global.deadzone < 0.10f &&
          menu.Settings().controller == GameControllerBasics{});

    // A game's style, A/B/X/Y and dead zone: its own, Settings' untouched, as the right stick.
    {
        GameMenuSettings basics_settings{};
        basics_settings.controller_global = {ConsoleControllerStyle::Pro, false, 0.12f};
        basics_settings.style = ConsoleControllerStyle::Pro;
        basics_settings.right_stick_per_game = true;
        GameMenu game{basics_settings, true};
        while (game.SelectedItem() != GameMenu::ControllerPage) game.Apply(MenuAction::Down);
        game.Apply(MenuAction::Confirm);
        const auto row = [&](GameMenu::Item item) {
            while (game.SelectedItem() != item) game.Apply(MenuAction::Down);
            return game.Rows()[game.Selected()];
        };
        check(row(GameMenu::Style).detail == L"Como en Ajustes");
        check(game.Apply(MenuAction::Right) == GameMenuResult::SettingsChanged);
        check(game.Settings().controller.style == ConsoleControllerStyle::DualJoycon &&
              game.Settings().style == ConsoleControllerStyle::DualJoycon &&
              game.Settings().controller_global.style == ConsoleControllerStyle::Pro);
        check(row(GameMenu::Style).detail == L"Solo este juego");
        check(game.Apply(MenuAction::Left) == GameMenuResult::SettingsChanged && !game.Settings().controller.style);
        check(row(GameMenu::FaceButtons).detail == L"Como en Ajustes");
        check(game.Apply(MenuAction::Confirm) == GameMenuResult::SettingsChanged);
        check(game.Settings().controller.swap_face_buttons == true && game.Settings().swap_face_buttons &&
              !game.Settings().controller_global.swap_face_buttons);
        check(row(GameMenu::FaceButtons).detail == L"Solo este juego");
        check(row(GameMenu::Deadzone).value == L"12%" && row(GameMenu::Deadzone).detail == L"Como en Ajustes");
        check(game.Apply(MenuAction::Right) == GameMenuResult::SettingsChanged);
        check(game.Settings().controller.deadzone.value_or(0.0f) > 0.15f && game.Settings().controller_global.deadzone == 0.12f);
        check(row(GameMenu::Deadzone).value == L"18%" && row(GameMenu::Deadzone).detail == L"Solo este juego");
    }

    // A game's right stick: a step from what the row shows is the game's own, and landing back on
    // Settings' value follows Settings again.
    {
        GameMenuSettings stick_settings{};
        stick_settings.right_stick_global.stick_sensitivity = 125;
        stick_settings.right_stick.invert_y = true;
        stick_settings.right_stick_per_game = true;
        GameMenu game{stick_settings, true};
        while (game.SelectedItem() != GameMenu::ControllerPage) game.Apply(MenuAction::Down);
        game.Apply(MenuAction::Confirm);
        const auto row = [&](GameMenu::Item item) {
            while (game.SelectedItem() != item) game.Apply(MenuAction::Down);
            return game.Rows()[game.Selected()];
        };
        const auto open = [&](GameMenu::Item entry) {
            if (game.CurrentPage() != GameMenu::Page::Controller) game.Apply(MenuAction::Back);
            row(entry);
            game.Apply(MenuAction::Confirm);
        };
        open(GameMenu::RightStickPage);
        check(row(GameMenu::RStickInvertY).value == L"Sí" && row(GameMenu::RStickInvertY).detail == L"Solo este juego");
        check(game.Apply(MenuAction::Right) == GameMenuResult::RightStickChanged);
        check(!game.Settings().right_stick.invert_y && !game.Settings().right_stick_global.invert_y);
        check(row(GameMenu::RStickInvertY).detail == L"Como en Ajustes");
        check(row(GameMenu::RStickSensitivity).value == L"125%" && row(GameMenu::RStickSensitivity).detail == L"Como en Ajustes");
        check(game.Apply(MenuAction::Right) == GameMenuResult::RightStickChanged);
        check(game.Settings().right_stick.stick_sensitivity == 150 && game.Settings().right_stick_global.stick_sensitivity == 125);
        check(row(GameMenu::RStickSensitivity).value == L"150%" && row(GameMenu::RStickSensitivity).detail == L"Solo este juego");
        game.Apply(MenuAction::Left);
        check(!game.Settings().right_stick.stick_sensitivity);
        // The mouse: what it moves is the game's own unless it lands on Settings'.
        open(GameMenu::MousePage);
        check(row(GameMenu::MouseUseRow).value == L"Nada" && row(GameMenu::MouseUseRow).detail == L"No hay mouse conectado");
        check(game.Apply(MenuAction::Confirm) == GameMenuResult::MouseUseChanged);
        check(game.Settings().right_stick.mouse == true && !game.Settings().right_stick_global.mouse);
        check(row(GameMenu::MouseUseRow).value == L"Stick derecho");
        check(row(GameMenu::RStickMouseSensitivity).value == L"100%");
        game.Apply(MenuAction::Right);
        check(game.Settings().right_stick.mouse_sensitivity == 125);
        // The rumble: Settings' unless the game keeps its own, as the right stick.
        open(GameMenu::RumblePage);
        check(row(GameMenu::Rumble).value == L"Sí" && row(GameMenu::Rumble).detail == L"Como en Ajustes");
        check(game.Apply(MenuAction::Confirm) == GameMenuResult::RumbleChanged);
        check(game.Settings().rumble.on == false && game.Settings().rumble_global.on);
        check(row(GameMenu::Rumble).value == L"No" && row(GameMenu::Rumble).detail == L"Solo este juego");
        check(row(GameMenu::RumbleStrength).value == L"100%");
        check(game.Apply(MenuAction::Right) == GameMenuResult::RumbleChanged);
        check(game.Settings().rumble.strength == 125 && game.Settings().rumble_global.strength == 100);
        game.Apply(MenuAction::Left);
        check(!game.Settings().rumble.strength);
        // The emulated gyro is the game's own, yes or no; its source and shake button are
        // Settings'; the on-screen controller always, while moving or not at all.
        open(GameMenu::GyroPage);
        check(game.PageTitle() == L"Giroscopio" && game.Rows().size() == 6);
        check(row(GameMenu::Motion).value == L"No" && !row(GameMenu::Motion).detail.empty());
        check(game.Apply(MenuAction::Right) == GameMenuResult::MotionChanged &&
              game.Settings().motion == MotionMode::On);
        check(row(GameMenu::Motion).value == L"Sí");
        check(game.Apply(MenuAction::Left) == GameMenuResult::MotionChanged &&
              game.Settings().motion == MotionMode::Off);
        game.Apply(MenuAction::Confirm);
        check(row(GameMenu::GyroSource).value == L"Stick derecho");
        check(game.Apply(MenuAction::Right) == GameMenuResult::MouseUseChanged &&
              game.Settings().motion_source == MotionSource::LeftStick &&
              row(GameMenu::GyroSource).value == L"Stick izquierdo");
        // What the stick does is the game's own: leans it, or turns it for a cursor.
        check(row(GameMenu::GyroStick).value == L"Lo inclina");
        check(game.Apply(MenuAction::Right) == GameMenuResult::MotionChanged &&
              game.Settings().motion_stick == MotionStickMode::Turn && row(GameMenu::GyroStick).value == L"Lo gira");
        // And how much of it: 125 % one step up, and back.
        check(row(GameMenu::GyroSensitivity).value == L"100%");
        const auto turn_hint = row(GameMenu::GyroSensitivity).detail;
        check(game.Apply(MenuAction::Right) == GameMenuResult::MotionChanged &&
              game.Settings().motion_stick_sensitivity == 125 && row(GameMenu::GyroSensitivity).value == L"125%");
        check(game.Apply(MenuAction::Left) == GameMenuResult::MotionChanged &&
              game.Settings().motion_stick_sensitivity == 100 && !turn_hint.empty());
        check(row(GameMenu::GyroShake).value == L"Pulsar el stick del giroscopio");
        check(game.Apply(MenuAction::Right) == GameMenuResult::GyroControlsChanged &&
              game.Settings().motion_shake == MotionShakeButton::LB && row(GameMenu::GyroShake).value == L"LB");
        check(game.Apply(MenuAction::Left) == GameMenuResult::GyroControlsChanged &&
              game.Settings().motion_shake == MotionShakeButton::StickClick);
        check(game.Apply(MenuAction::Left) == GameMenuResult::GyroControlsChanged &&
              game.Settings().motion_shake == MotionShakeButton::RT);
        check(game.Apply(MenuAction::Right) == GameMenuResult::GyroControlsChanged);
        // The mouse as the source: no stick lost, its sensitivity shows here and a stick click is
        // the right stick's.
        check(row(GameMenu::GyroSource).value == L"Stick izquierdo");
        check(game.Apply(MenuAction::Right) == GameMenuResult::MouseUseChanged &&
              game.Settings().motion_source == MotionSource::Mouse && !game.Settings().right_stick.mouse.value_or(false));
        check(row(GameMenu::GyroSource).value == L"Mouse" && row(GameMenu::GyroSource).detail == L"No hay mouse conectado");
        check(game.Rows().size() == 5 && row(GameMenu::GyroShake).value == L"Pulsar el stick derecho");
        check(row(GameMenu::RStickMouseSensitivity).value == L"125%");
        game.Apply(MenuAction::Back);
        check(game.SelectedItem() == GameMenu::GyroPage);
        check(row(GameMenu::MousePage).detail.starts_with(L"Giroscopio · 125%"));
        open(GameMenu::GyroPage);
        check(row(GameMenu::GyroSource).value == L"Mouse");
        // A DSU server: choosing it turns the game's gyro on; which pad's motion replaces the shake
        // button, automatic until a pad with a gyro is picked.
        check(game.Apply(MenuAction::Right) == GameMenuResult::MouseUseChanged &&
              game.Settings().motion_source == MotionSource::Phone && game.Settings().motion == MotionMode::On);
        check(row(GameMenu::GyroSource).value == L"Servidor DSU" && game.Rows().size() == 4);
        check(row(GameMenu::GyroDsuPad).label == L"Mando del giroscopio" &&
              row(GameMenu::GyroDsuPad).value == L"Automático");
        DsuStatus dsu{};
        const std::uint64_t pad_key = DsuPadKey(0xC0A80117, 26760, 0);
        dsu.servers.push_back({L"192.168.1.23", DsuServerState::Connected, 62,
                               {DsuPadStatus{pad_key, 0, DsuAssign::Auto, 0, true}}});
        game.SetDsu(dsu);
        check(game.SelectedItem() == GameMenu::GyroDsuPad);
        check(game.Apply(MenuAction::Right) == GameMenuResult::GyroDsuPadChanged &&
              game.Settings().dsu.gyro_pad == pad_key && row(GameMenu::GyroDsuPad).value != L"Automático");
        check(game.Apply(MenuAction::Right) == GameMenuResult::GyroDsuPadChanged && game.Settings().dsu.gyro_pad == 0);
        // The DSU page: search, add, then each server with its pads under it.
        open(GameMenu::DsuPage);
        check(game.CurrentPage() == GameMenu::Page::Dsu && game.PageTitle() == L"Mandos DSU" && game.Rows().size() == 4);
        check(game.Rows()[0].label == L"Buscar en la red" && game.Rows()[1].label == L"Añadir servidor" &&
              game.Rows()[2].label == L"192.168.1.23" && game.Rows()[2].value == L"Conectado" &&
              game.Rows()[3].label.find(L"Mando 1") != std::wstring::npos);
        check(game.SelectedItem() == GameMenu::DsuSearch && game.Apply(MenuAction::Right) == GameMenuResult::None &&
              game.Apply(MenuAction::Confirm) == GameMenuResult::DsuSearch);
        check(row(GameMenu::DsuAdd).label == L"Añadir servidor" &&
              game.Apply(MenuAction::Confirm) == GameMenuResult::DsuAdd);
        row(GameMenu::DsuServer);
        check(game.Apply(MenuAction::Alternate) == GameMenuResult::DsuRemove && game.SelectedDsu().server == 0 &&
              game.SelectedDsu().pad_key == 0);
        row(GameMenu::DsuPad);
        check(game.Apply(MenuAction::Right) == GameMenuResult::DsuAssignChanged &&
              game.SelectedDsu().pad_key == pad_key && game.SelectedDsu().assign == DsuAssign::Player1 &&
              game.Rows()[3].value == L"Jugador 1");
        // A new status keeps the cursor on the same pad; a refused address shows on Add.
        dsu.servers[0].pads[0].assign = DsuAssign::Player1;
        dsu.servers[0].pads[0].player = 1;
        game.SetDsu(dsu, true);
        check(game.SelectedItem() == GameMenu::DsuPad && game.SelectedDsu().pad_key == pad_key);
        check(game.Rows()[1].detail.starts_with(L"Esa no es una dirección IP"));
        game.Apply(MenuAction::Back);
        check(game.SelectedItem() == GameMenu::DsuPage);
        open(GameMenu::GyroPage);
        check(row(GameMenu::GyroSource).value == L"Servidor DSU");
        check(game.Apply(MenuAction::Right) == GameMenuResult::MouseUseChanged &&
              game.Settings().motion_source == MotionSource::RightStick && game.Rows().size() == 6);
        check(row(GameMenu::MotionView).value == L"Siempre");
        check(game.Apply(MenuAction::Right) == GameMenuResult::MotionChanged &&
              game.Settings().motion_view == MotionViewMode::Moving);
        check(game.Apply(MenuAction::Right) == GameMenuResult::MotionChanged &&
              game.Settings().motion_view == MotionViewMode::Hidden && row(GameMenu::MotionView).value == L"No");
    }
    // Without a title id there is no game to keep a gyro for: no rows.
    {
        GameMenu global{GameMenuSettings{}};
        while (global.SelectedItem() != GameMenu::ControllerPage) global.Apply(MenuAction::Down);
        global.Apply(MenuAction::Confirm);
        for (std::size_t i = 0; i < 40; ++i) {
            check(global.SelectedItem() != GameMenu::Motion && global.SelectedItem() != GameMenu::MotionView);
            global.Apply(MenuAction::Down);
        }
    }

    // A game with a title id offers its cheats after the screenshot, with how many are on.
    GameMenuSettings shot_settings{};
    shot_settings.screenshot = true;
    GameMenu with_cheats{shot_settings, true};
    with_cheats.SetCheatsOn(3);
    check(with_cheats.Rows().size() == 8);
    check(with_cheats.Rows()[1].label == L"Captura de pantalla" && with_cheats.Rows()[1].icon == UiIcon::Camera);
    check(with_cheats.Rows()[2].kind == GameMenuRow::Kind::Page && with_cheats.Rows()[2].detail == L"3 activos");
    with_cheats.Apply(MenuAction::Down);
    check(with_cheats.Apply(MenuAction::Confirm) == GameMenuResult::Screenshot);
    with_cheats.SetScreenshotNote(L"Guardada: x.png");
    check(with_cheats.Rows()[1].detail == L"Guardada: x.png");
    check(with_cheats.Apply(MenuAction::Down) == GameMenuResult::None && with_cheats.SelectedItem() == GameMenu::Cheats);
    check(with_cheats.Apply(MenuAction::Right) == GameMenuResult::None);
    check(with_cheats.Apply(MenuAction::Confirm) == GameMenuResult::Cheats);
    with_cheats.SetCheatsOn(1);
    check(with_cheats.Rows()[2].detail == L"1 activo");
    // Mods only inform, after the cheats: no button does anything on them.
    with_cheats.SetModsOn(2);
    check(with_cheats.Rows().size() == 9 && with_cheats.Rows()[3].kind == GameMenuRow::Kind::Info);
    with_cheats.Apply(MenuAction::Down);
    check(with_cheats.SelectedItem() == GameMenu::Mods && with_cheats.Apply(MenuAction::Confirm) == GameMenuResult::None);
    GameMenu mods_only{{}};
    mods_only.SetModsOn(1);
    check(mods_only.Rows().size() == 5);
    mods_only.Apply(MenuAction::Down);
    check(mods_only.SelectedItem() == GameMenu::Mods);

    // A game with a title id has its own offline mode after the display page: as in Settings >
    // System, then on, then off.
    GameMenuSettings offline_settings{};
    offline_settings.offline_default = true;
    GameMenu offline{offline_settings, true};
    while (offline.SelectedItem() != GameMenu::OfflineMode) offline.Apply(MenuAction::Down);
    const auto offline_value = [&] { return offline.Rows()[offline.Selected()].value; };
    check(offline_value() == L"Sistema · Sí" && offline.Rows()[offline.Selected()].icon == UiIcon::Airplane);
    check(offline.Apply(MenuAction::Right) == GameMenuResult::OfflineModeChanged &&
          offline.Settings().offline_mode == true && offline_value() == L"Sí");
    check(offline.Apply(MenuAction::Confirm) == GameMenuResult::OfflineModeChanged &&
          offline.Settings().offline_mode == false && offline_value() == L"No");
    check(offline.Apply(MenuAction::Right) == GameMenuResult::OfflineModeChanged && !offline.Settings().offline_mode);
    check(offline.Apply(MenuAction::Left) == GameMenuResult::OfflineModeChanged &&
          offline.Settings().offline_mode == false);
    check(offline.Apply(MenuAction::Left) == GameMenuResult::OfflineModeChanged &&
          offline.Settings().offline_mode == true);
    check(offline.Apply(MenuAction::Left) == GameMenuResult::OfflineModeChanged && !offline.Settings().offline_mode);
    // Without a title id there is nothing to keep it under.
    for (const auto& row : GameMenu{offline_settings}.Rows()) check(row.icon != UiIcon::Airplane);

    // A game with a title id has a Graphics page, with what can change while it runs, in the
    // library's sections; each opens its own page and goes back to its row.
    {
        GameMenu graphics{{}, true};
        while (graphics.SelectedItem() != GameMenu::GraphicsMenu) graphics.Apply(MenuAction::Down);
        check(graphics.Apply(MenuAction::Confirm) == GameMenuResult::None);
        check(graphics.CurrentPage() == GameMenu::Page::Graphics && graphics.PageTitle() == L"Gráficos y rendimiento");
        check(graphics.Rows().size() == 4 && graphics.OnGraphicsPage() && !graphics.SelectedGainCost());
        check(graphics.Rows()[0].label == L"Imagen" && graphics.Rows()[0].detail == L"Nitidez, fluidez y resolución");
        const auto open = [&](GameMenu::Item entry, GameMenu::Page page) {
            while (graphics.SelectedItem() != entry) graphics.Apply(MenuAction::Down);
            check(graphics.Apply(MenuAction::Confirm) == GameMenuResult::None && graphics.CurrentPage() == page);
            check(graphics.ParentTitle() == L"Gráficos y rendimiento" && graphics.OnGraphicsPage() && graphics.Selected() == 0);
        };
        const auto back = [&](GameMenu::Item entry) {
            check(graphics.Apply(MenuAction::Back) == GameMenuResult::None);
            check(graphics.CurrentPage() == GameMenu::Page::Graphics && graphics.SelectedItem() == entry);
        };
        open(GameMenu::GfxImagePage, GameMenu::Page::GraphicsImage);
        check(graphics.PageTitle() == L"Imagen" && graphics.Rows().size() == 3);
        check(graphics.SelectedItem() == GameMenu::GfxUpscaling);
        check(graphics.Rows()[0].detail == L"Como en Ajustes");
        // Under the rows: what the focused setting gains and costs.
        const auto gain_cost = graphics.SelectedGainCost();
        check(gain_cost && gain_cost->first == L"Gana: imagen más nítida en la TV" &&
              gain_cost->second == L"Cuesta: un poco de GPU");
        check(graphics.Apply(MenuAction::Right) == GameMenuResult::GraphicsChanged);
        check(graphics.Settings().graphics.upscaling.has_value() && graphics.Rows()[0].detail == L"Solo este juego");
        back(GameMenu::GfxImagePage);
        // The row steps the game's own value, whichever page it is on.
        open(GameMenu::GfxPerformancePage, GameMenu::Page::GraphicsPerformance);
        while (graphics.SelectedItem() != GameMenu::GfxGuestClock) graphics.Apply(MenuAction::Down);
        check(graphics.Apply(MenuAction::Confirm) == GameMenuResult::GraphicsChanged &&
              graphics.Settings().graphics.slow_guest_clock);
        // The fixed core map follows Settings until the game picks its own; it applies at once.
        while (graphics.SelectedItem() != GameMenu::GfxFixedCoreMap) graphics.Apply(MenuAction::Down);
        check(!graphics.Settings().graphics.fixed_core_map.has_value());
        check(graphics.Rows()[graphics.Selected()].detail == L"Como en Ajustes");
        check(graphics.Apply(MenuAction::Right) == GameMenuResult::GraphicsChanged &&
              graphics.Settings().graphics.fixed_core_map == true);
        check(graphics.Rows()[graphics.Selected()].detail == L"Solo este juego");
        back(GameMenu::GfxPerformancePage);
        open(GameMenu::GfxFixesPage, GameMenu::Page::GraphicsFixes);
        check(graphics.Rows().size() == 4);
        while (graphics.SelectedItem() != GameMenu::GfxExactGpuReads) graphics.Apply(MenuAction::Down);
        check(!graphics.Settings().graphics.exact_gpu_reads);
        check(graphics.Apply(MenuAction::Confirm) == GameMenuResult::GraphicsChanged &&
              graphics.Settings().graphics.exact_gpu_reads);
        back(GameMenu::GfxFixesPage);
        open(GameMenu::GfxMemoryPage, GameMenu::Page::GraphicsMemory);
        check(graphics.Rows().size() == 1 && graphics.SelectedItem() == GameMenu::GfxTextureMemory);
        check(graphics.Apply(MenuAction::Right) == GameMenuResult::GraphicsChanged &&
              graphics.Settings().graphics.advanced.texture_cap_mib == 512);
        // Up and Down stay in the menu's cursor: they change nothing.
        check(graphics.Apply(MenuAction::Down) == GameMenuResult::None &&
              graphics.Settings().graphics.advanced.texture_cap_mib == 512);
        // Y on any graphics page: the game follows Settings again.
        check(graphics.Apply(MenuAction::Refresh) == GameMenuResult::GraphicsChanged);
        check(graphics.Settings().graphics == GameGraphics{});
        check(graphics.Apply(MenuAction::Refresh) == GameMenuResult::None); // nothing left of its own
        back(GameMenu::GfxMemoryPage);
        check(graphics.Apply(MenuAction::Back) == GameMenuResult::None);
        check(graphics.Apply(MenuAction::Refresh) == GameMenuResult::None); // not on the Quick page
        check(graphics.CurrentPage() == GameMenu::Page::Quick && graphics.SelectedItem() == GameMenu::GraphicsMenu);

        // The Handheld style already forces the console's mode.
        GameMenuSettings handheld{};
        handheld.style = ConsoleControllerStyle::Handheld;
        GameMenu handheld_menu{handheld, true};
        while (handheld_menu.SelectedItem() != GameMenu::GraphicsMenu) handheld_menu.Apply(MenuAction::Down);
        handheld_menu.Apply(MenuAction::Confirm);
        handheld_menu.Apply(MenuAction::Confirm);
        check(handheld_menu.CurrentPage() == GameMenu::Page::GraphicsImage && handheld_menu.Rows().size() == 2);

        // Without a title id there is nothing to keep it under.
        GameMenu no_title{{}};
        for (std::size_t i = 0; i < no_title.Rows().size(); ++i) {
            check(no_title.SelectedItem() != GameMenu::GraphicsMenu);
            no_title.Apply(MenuAction::Down);
        }
    }

    // PC: full screen on the display page; the Series menu never shows it.
    GameMenu pc{{ConsoleControllerStyle::Auto, false, 0.12f, true, false}};
    while (pc.SelectedItem() != GameMenu::DisplayPage) pc.Apply(MenuAction::Down);
    check(pc.Apply(MenuAction::Right) == GameMenuResult::None && pc.CurrentPage() == GameMenu::Page::Display);
    check(pc.Rows().size() == 2 && pc.Rows()[1].label == L"Pantalla completa" && pc.Rows()[1].value == L"No");
    pc.Apply(MenuAction::Up);
    check(pc.SelectedItem() == GameMenu::FullScreen && pc.Selected() == 1);
    check(pc.Apply(MenuAction::Confirm) == GameMenuResult::FullScreen && pc.Settings().fullscreen);
    check(pc.Apply(MenuAction::Right) == GameMenuResult::FullScreen && !pc.Settings().fullscreen);
    GameMenu series{{}};
    series.Apply(MenuAction::Down);
    series.Apply(MenuAction::Down);
    series.Apply(MenuAction::Confirm);
    check(series.CurrentPage() == GameMenu::Page::Display && series.Rows().size() == 1);
    for (const auto& row : series.Rows()) check(row.label != L"Pantalla completa");
    // The same menu follows the interface language.
    I18n::SetUiLanguage(*I18n::FindUiLanguage(L"en"));
    check(pc.PageTitle() == L"Display" && pc.Rows()[1].label == L"Full screen" && pc.Rows()[1].value == L"No");
    check(pc.Apply(MenuAction::Back) == GameMenuResult::None && pc.Rows()[0].label == L"Resume");
    // Both entry points start off and toggle the same persisted setting model.
    SystemPage system_page;
    check(!system_page.settings.show_performance_stats);
    system_page.selected = SystemPage::PerformanceStats;
    // The row opens the statistics' own page; its first row is the switch.
    check(HandleSystemInput(system_page, SystemInput::Right) == SystemPageEffect::None && !system_page.stats_open);
    check(HandleSystemInput(system_page, SystemInput::Confirm) == SystemPageEffect::None && system_page.stats_open);
    check(system_page.stats_selected == 0);
    check(HandleSystemInput(system_page, SystemInput::Confirm) == SystemPageEffect::Changed);
    check(system_page.settings.show_performance_stats);
    check(HandleSystemInput(system_page, SystemInput::Left) == SystemPageEffect::Changed);
    check(!system_page.settings.show_performance_stats);
    {
        // Defaults: Full, online lines on, normal text, every Custom line on.
        const StatsOptions defaults;
        check(OverlayMask(defaults) == VideoCore::OverlayItem::All);
        check(TextSizeStep(defaults.text_size) == 0);
        // Profiles: Standard is FPS + GPU + RAM, Minimal is FPS alone.
        using namespace VideoCore::OverlayItem;
        check(ProfileItems(StatsProfile::Standard, 0) == (Fps | Gpu | Memory));
        check(ProfileItems(StatsProfile::Minimal, OwnLines) == Fps);
        check(ProfileItems(StatsProfile::Full, 0) == OwnLines);
        check(ProfileItems(StatsProfile::Custom, Cpu | Hitch | Network) == (Cpu | Hitch));
        // The online lines follow their own switch in every profile.
        StatsOptions minimal{StatsProfile::Minimal};
        check(OverlayMask(minimal) == (Fps | Network));
        minimal.network = false;
        check(OverlayMask(minimal) == Fps);
        // Four rows, plus a switch per line only in Custom.
        check(StatsRows(defaults).size() == 4);
        check(StatsRows(StatsOptions{StatsProfile::Custom}).size() == 10);
        check(RowItem(StatsRow::Fps) == StatsItem::Fps && RowItem(StatsRow::Hitch) == StatsItem::Hitch);
        // Out-of-range saved values fall back.
        StatsOptions broken{static_cast<StatsProfile>(9), 0xffffffffu, true, static_cast<StatsTextSize>(7)};
        broken = SanitizeStatsOptions(broken);
        check(broken.profile == StatsProfile::Full && broken.text_size == StatsTextSize::Normal &&
              broken.custom_items == OwnLines);

        // The page: Down to the profile, Right steps Full -> Standard -> Minimal -> Custom -> Full.
        auto& stats = system_page.settings.stats;
        check(HandleSystemInput(system_page, SystemInput::Down) == SystemPageEffect::None);
        check(system_page.stats_selected == 1);
        check(HandleSystemInput(system_page, SystemInput::Right) == SystemPageEffect::Changed &&
              stats.profile == StatsProfile::Standard);
        check(HandleSystemInput(system_page, SystemInput::Left) == SystemPageEffect::Changed &&
              stats.profile == StatsProfile::Full);
        check(HandleSystemInput(system_page, SystemInput::Left) == SystemPageEffect::Changed &&
              stats.profile == StatsProfile::Custom);
        // Custom: the last row is the stutter line; Up wraps to it and A switches it off.
        system_page.stats_selected = 0;
        check(HandleSystemInput(system_page, SystemInput::Up) == SystemPageEffect::None &&
              system_page.stats_selected == 9);
        check(HandleSystemInput(system_page, SystemInput::Confirm) == SystemPageEffect::Changed);
        check(stats.custom_items == (OwnLines & ~Hitch) && OverlayMask(stats) == ((All & ~Hitch)));
        // Leaving Custom while on one of its lines keeps the focus inside the page.
        stats.profile = StatsProfile::Minimal;
        check(HandleSystemInput(system_page, SystemInput::Down) == SystemPageEffect::None &&
              system_page.stats_selected < 4);
        // Online switch and text size.
        system_page.stats_selected = 2;
        check(HandleSystemInput(system_page, SystemInput::Confirm) == SystemPageEffect::Changed && !stats.network);
        system_page.stats_selected = 3;
        check(HandleSystemInput(system_page, SystemInput::Right) == SystemPageEffect::Changed &&
              stats.text_size == StatsTextSize::Large && TextSizeStep(stats.text_size) == 1);
        check(HandleSystemInput(system_page, SystemInput::Left) == SystemPageEffect::Changed);
        check(HandleSystemInput(system_page, SystemInput::Left) == SystemPageEffect::Changed &&
              TextSizeStep(stats.text_size) == -1);
        // The row on the System page names the profile once on; B leaves the page.
        system_page.settings.show_performance_stats = true;
        check(SystemRowValue(system_page, SystemPage::PerformanceStats) == L"Minimal");
        check(StatsRowValue(system_page.settings, StatsRow::Profile) == L"Minimal");
        check(HandleSystemInput(system_page, SystemInput::Back) == SystemPageEffect::None && !system_page.stats_open &&
              system_page.selected == SystemPage::PerformanceStats);
        system_page.settings = {};
    }
    const auto open_display = [&](GameMenu& m) {
        while (m.SelectedItem() != GameMenu::DisplayPage) m.Apply(MenuAction::Down);
        m.Apply(MenuAction::Confirm);
    };
    GameMenu stats_menu{{}};
    check(!stats_menu.Settings().show_performance_stats);
    open_display(stats_menu);
    check(stats_menu.SelectedItem() == GameMenu::PerformanceStats);
    check(stats_menu.Apply(MenuAction::Confirm) == GameMenuResult::PerformanceStatsChanged);
    check(stats_menu.Settings().show_performance_stats);
    auto saved = stats_menu.Settings();
    GameMenu reopened{saved};
    check(reopened.Settings().show_performance_stats);
    check(stats_menu.Apply(MenuAction::Right) == GameMenuResult::PerformanceStatsChanged);
    check(!stats_menu.Settings().show_performance_stats);

    GameMenuSettings diagnostic_settings{};
    diagnostic_settings.material_capture = true;
    GameMenu diagnostic{diagnostic_settings};
    const auto normal_rows = GameMenu{GameMenuSettings{}}.Rows();
    check(diagnostic.Rows().size() == normal_rows.size() + 1);
    while (diagnostic.SelectedItem() != GameMenu::CaptureGraphics) diagnostic.Apply(MenuAction::Down);
    check(diagnostic.Rows()[diagnostic.Selected()].label == L"Capture graphics and resume");
    check(diagnostic.Apply(MenuAction::Left) == GameMenuResult::None);
    check(diagnostic.Apply(MenuAction::Right) == GameMenuResult::None);
    check(diagnostic.Apply(MenuAction::Confirm) == GameMenuResult::CaptureGraphics);
    check(diagnostic.Apply(MenuAction::Back) == GameMenuResult::Resume);
    I18n::SetUiLanguage(*I18n::FindUiLanguage(L"es"));
    check(diagnostic.Rows()[diagnostic.Selected()].label == L"Capturar gráficos y continuar");
    for (const auto& row : normal_rows) check(row.label != L"Capture graphics and resume");
    GameMenuSettings hunt_settings{};
    hunt_settings.performance_capture = true;
    GameMenu hunt{hunt_settings};
    check(hunt.Rows().size() == normal_rows.size() + 1);
    while (hunt.SelectedItem() != GameMenu::CapturePerformance) hunt.Apply(MenuAction::Down);
    check(hunt.Rows()[hunt.Selected()].label == L"Capturar rendimiento y continuar");
    check(hunt.Apply(MenuAction::Left) == GameMenuResult::None);
    check(hunt.Apply(MenuAction::Confirm) == GameMenuResult::CapturePerformance);
    I18n::SetUiLanguage(*I18n::FindUiLanguage(L"en"));
    check(hunt.Rows()[hunt.Selected()].label == L"Capture performance and resume");
    for (const auto& row : normal_rows) check(row.label != L"Capture performance and resume");
    // The Amiibo row: after the mods, or the cheats, or the first rows; reachable, and it only
    // opens while the game reads tags.
    {
        GameMenu game{GameMenuSettings{}, true};
        const auto without = game.Rows().size();
        game.SetAmiibo(AmiiboReader::Off);
        check(game.Rows().size() == without + 1);
        game.SetAmiibo(AmiiboReader::Looking);
        check(game.Rows().size() == without + 1);
        GameMenu with_mods{GameMenuSettings{}, true};
        with_mods.SetModsOn(2);
        with_mods.SetAmiibo(AmiiboReader::Off);
        while (with_mods.SelectedItem() != GameMenu::Mods) with_mods.Apply(MenuAction::Down);
        with_mods.Apply(MenuAction::Down);
        check(with_mods.SelectedItem() == GameMenu::Amiibo);
        check(with_mods.Rows()[with_mods.Selected()].kind == GameMenuRow::Kind::Info);
        check(with_mods.Rows()[with_mods.Selected()].icon == UiIcon::User);
        check(!with_mods.Rows()[with_mods.Selected()].detail.empty());
        check(with_mods.Apply(MenuAction::Confirm) == GameMenuResult::None);
        check(with_mods.Apply(MenuAction::Right) == GameMenuResult::None);

        with_mods.SetAmiibo(AmiiboReader::Looking);
        check(with_mods.Rows()[with_mods.Selected()].kind == GameMenuRow::Kind::Page);
        check(with_mods.Apply(MenuAction::Left) == GameMenuResult::None);
        check(with_mods.Apply(MenuAction::Right) == GameMenuResult::None);
        check(with_mods.Apply(MenuAction::Confirm) == GameMenuResult::Amiibo);

        with_mods.SetAmiibo(AmiiboReader::Placed, L"Figure");
        check(with_mods.Rows()[with_mods.Selected()].detail == L"Figure");
        check(with_mods.Apply(MenuAction::Confirm) == GameMenuResult::Amiibo);

        GameMenu only_cheats{GameMenuSettings{}, true};
        only_cheats.SetAmiibo(AmiiboReader::Off);
        while (only_cheats.SelectedItem() != GameMenu::Cheats) only_cheats.Apply(MenuAction::Down);
        only_cheats.Apply(MenuAction::Down);
        check(only_cheats.SelectedItem() == GameMenu::Amiibo);
        only_cheats.Apply(MenuAction::Down);
        check(only_cheats.SelectedItem() == GameMenu::ControllerPage);

        // A row nobody asked for stays out of the menu without a game.
        for (const auto& row : GameMenu{GameMenuSettings{}}.Rows()) check(row.icon != UiIcon::User);
    }
    std::puts("game menu: controller combo, pages, navigation, settings, cheats, screenshot, "
              "opt-in capture, amiibo PASS");
}

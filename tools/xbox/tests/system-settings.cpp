// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
// Build with src/jadyx/i18n/localization.cpp and src/jadyx/i18n/locales/*.cpp.
#include <cstdio>
#include <cstdlib>
#include <set>
#include "jadyx/settings/system_page.h"

int main() {
    using namespace Jadyx;
    using L = Settings::Language;
    using R = Settings::Region;
    auto check = [](bool ok) { if (!ok) std::abort(); };
    auto locale = [](std::wstring language, std::wstring region = {}) {
        return SystemLocale{{std::move(language)}, std::move(region)};
    };

    // Game language from Windows: the variant follows the region, from the tag or the home region.
    check(GameLanguageForLocale(locale(L"es-CO")) == L::SpanishLatin);
    check(GameLanguageForLocale(locale(L"es-419")) == L::SpanishLatin);
    check(GameLanguageForLocale(locale(L"es-ES")) == L::Spanish);
    check(GameLanguageForLocale(locale(L"es", L"ES")) == L::Spanish);
    check(GameLanguageForLocale(locale(L"es", L"MX")) == L::SpanishLatin);
    check(GameLanguageForLocale(locale(L"en-US")) == L::EnglishAmerican);
    check(GameLanguageForLocale(locale(L"en-GB")) == L::EnglishBritish);
    check(GameLanguageForLocale(locale(L"en", L"AU")) == L::EnglishBritish);
    check(GameLanguageForLocale(locale(L"fr-CA")) == L::FrenchCanadian);
    check(GameLanguageForLocale(locale(L"pt-BR")) == L::PortugueseBrazilian);
    check(GameLanguageForLocale(locale(L"pt-PT")) == L::Portuguese);
    check(GameLanguageForLocale(locale(L"zh-Hant-TW")) == L::ChineseTraditional);
    check(GameLanguageForLocale(locale(L"zh-CN")) == L::ChineseSimplified);
    check(GameLanguageForLocale(locale(L"ja-JP")) == L::Japanese);
    check(GameLanguageForLocale(locale(L"sv-SE")) == L::EnglishBritish);
    check(GameLanguageForLocale({}) == L::EnglishAmerican);
    // The first language in the list that a Switch has, not just the first one.
    check(GameLanguageForLocale(SystemLocale{{L"ca-ES", L"es-ES"}, {}}) == L::Spanish);
    check(GameLanguageForLocale(SystemLocale{{L"sv-SE", L"pt-BR", L"en-US"}, {}}) == L::PortugueseBrazilian);
    check(GameLanguageForLocale(SystemLocale{{L"sv-SE", L"fi-FI"}, {}}) == L::EnglishBritish);

    // Region: home region first, else the language's region; Europe for the rest of the world.
    check(RegionForLocale(locale(L"es-ES", L"CO")) == R::Usa);
    check(RegionForLocale(locale(L"es-ES")) == R::Europe);
    check(RegionForLocale(locale(L"ja-JP", L"JP")) == R::Japan);
    check(RegionForLocale(locale(L"en", L"NZ")) == R::Australia);
    check(RegionForLocale(locale(L"zh", L"HK")) == R::Taiwan);
    check(RegionForLocale(locale(L"de", L"DE")) == R::Europe);
    check(RegionForLocale({}) == R::Usa);

    // A game gets the closest language it declares.
    auto pick = [](L preferred, std::set<L> has) {
        return PickGameLanguage(preferred, [&](L language) { return has.contains(language); });
    };
    check(pick(L::SpanishLatin, {L::Spanish, L::EnglishAmerican}) == L::Spanish);
    check(pick(L::Spanish, {L::SpanishLatin, L::EnglishAmerican}) == L::SpanishLatin);
    check(pick(L::SpanishLatin, {L::French, L::EnglishBritish}) == L::EnglishBritish);
    check(pick(L::German, {L::Japanese}) == L::Japanese);
    check(pick(L::Korean, {}) == L::Korean);
    check(pick(L::French, {L::French, L::EnglishAmerican}) == L::French);

    // Choices step through "follow the system" and wrap both ways.
    const auto regions = SelectableRegions();
    check(StepChoice<R>(std::nullopt, regions, false) == regions.front());
    check(StepChoice<R>(std::nullopt, regions, true) == regions.back());
    check(!StepChoice<R>(regions.back(), regions, false));
    std::set<L> unique(SelectableGameLanguages().begin(), SelectableGameLanguages().end());
    check(unique.size() == SelectableGameLanguages().size());

    // User names: trimmed, control characters dropped, ten units, never a split surrogate pair.
    check(SanitizeUserName(L"  Ana  ") == L"Ana");
    check(SanitizeUserName(L"\tJulián\n") == L"Julián");
    check(SanitizeUserName(L"ABCDEFGHIJKLMN") == L"ABCDEFGHIJ");
    check(SanitizeUserName(L"ABCDEFGHI😀") == L"ABCDEFGHI");
    check(SanitizeUserName(L"   ").empty());

    // The page: values, changes and the name editor.
    I18n::SetUiLanguage(*I18n::FindUiLanguage(L"es"));
    SystemPage page;
    page.open = true;
    page.locale = locale(L"es-CO", L"CO");
    check(SystemRowValue(page, SystemPage::UserName) == L"Jadyx");
    check(SystemRowValue(page, SystemPage::InterfaceLanguage) == L"Automático · Español");
    check(SystemRowValue(page, SystemPage::GameLanguage) == L"Automático · Español (Latinoamérica)");
    check(SystemRowValue(page, SystemPage::Region) == L"Automático · América");
    page.selected = SystemPage::InterfaceLanguage;
    check(HandleSystemInput(page, SystemInput::Right) == SystemPageEffect::Changed);
    check(page.settings.ui_language == L"en");
    check(HandleSystemInput(page, SystemInput::Left) == SystemPageEffect::Changed);
    check(page.settings.ui_language.empty());
    page.selected = SystemPage::Region;
    check(HandleSystemInput(page, SystemInput::Confirm) == SystemPageEffect::Changed && page.settings.region);
    // Clock: 12 hours by default, toggled to 24.
    check(HandleSystemInput(page, SystemInput::Down) == SystemPageEffect::None &&
          page.selected == SystemPage::ClockFormat && !page.settings.clock_24h);
    check(SystemRowValue(page, SystemPage::ClockFormat) == L"12 horas");
    check(FormatClock(0, 5, false) == L"12:05 a. m." && FormatClock(13, 7, false) == L"1:07 p. m." &&
          FormatClock(12, 0, false) == L"12:00 p. m." && FormatClock(9, 3, true) == L"09:03");
    check(HandleSystemInput(page, SystemInput::Confirm) == SystemPageEffect::Changed && page.settings.clock_24h);
    check(HandleSystemInput(page, SystemInput::Confirm) == SystemPageEffect::Changed && !page.settings.clock_24h);
    // Game date: the Xbox's until one is picked; a field change starts a custom date from today.
    check(HandleSystemInput(page, SystemInput::Down) == SystemPageEffect::None &&
          page.selected == SystemPage::GameDate && !page.settings.game_date);
    check(SystemRowValue(page, SystemPage::GameDate).starts_with(L"Automático · "));
    check(HandleSystemInput(page, SystemInput::Confirm) == SystemPageEffect::Changed &&
          page.settings.game_date == TodayLocal());
    check(HandleSystemInput(page, SystemInput::Confirm) == SystemPageEffect::Changed && !page.settings.game_date);
    check(HandleSystemInput(page, SystemInput::Down) == SystemPageEffect::None && page.selected == SystemPage::DateYear);
    check(HandleSystemInput(page, SystemInput::Left) == SystemPageEffect::Changed &&
          page.settings.game_date && page.settings.game_date->year == TodayLocal().year - 1);
    page.settings.game_date = GameDate{2024, 3, 31};
    check(SystemRowValue(page, SystemPage::GameDate) == L"Personalizada · 31/03/2024");
    check(HandleSystemInput(page, SystemInput::Down) == SystemPageEffect::None && page.selected == SystemPage::DateMonth);
    check(HandleSystemInput(page, SystemInput::Left) == SystemPageEffect::Changed &&
          (page.settings.game_date == GameDate{2024, 2, 29}));
    check(HandleSystemInput(page, SystemInput::Down) == SystemPageEffect::None && page.selected == SystemPage::DateDay);
    check(HandleSystemInput(page, SystemInput::Right) == SystemPageEffect::Changed &&
          (page.settings.game_date == GameDate{2024, 2, 1}));
    check(StepGameDate({2099, 12, 31}, GameDateField::Year, false).year == 2000);
    check(DaysFromCivil({2000, 1, 1}) == 10957 && DaysFromCivil({2024, 3, 1}) - DaysFromCivil({2024, 2, 28}) == 2);
    check(GameDateOffsetSeconds({2026, 11, 13}, {2026, 11, 12}) == 86400);
    check(GameDateOffsetSeconds({2025, 11, 12}, {2026, 11, 12}) == -365 * 86400);
    page.settings.game_date.reset();
    // Surround sound is on by default (5.1 only reaches games when the Xbox outputs surround).
    check(HandleSystemInput(page, SystemInput::Down) == SystemPageEffect::None &&
          page.selected == SystemPage::SurroundSound && page.settings.surround_sound);
    check(SystemRowValue(page, SystemPage::SurroundSound) == L"Sí");
    check(HandleSystemInput(page, SystemInput::Confirm) == SystemPageEffect::Changed && !page.settings.surround_sound);
    check(SystemRowValue(page, SystemPage::SurroundSound) == L"No");
    check(HandleSystemInput(page, SystemInput::Left) == SystemPageEffect::Changed && page.settings.surround_sound);
    check(HandleSystemInput(page, SystemInput::Down) == SystemPageEffect::None &&
          page.selected == SystemPage::AdultMods);
    check(SystemRowValue(page, SystemPage::AdultMods) == L"Ocultos");
    check(HandleSystemInput(page, SystemInput::Right) == SystemPageEffect::Changed && page.settings.show_adult_mods);
    check(SystemRowValue(page, SystemPage::AdultMods) == L"Se muestran");
    check(HandleSystemInput(page, SystemInput::Down) == SystemPageEffect::None &&
          page.selected == SystemPage::PerformanceStats);
    // Off it reads No; on, the profile's name.
    check(SystemRowValue(page, SystemPage::PerformanceStats) == L"No");
    page.settings.show_performance_stats = true;
    page.settings.stats.profile = StatsProfile::Standard;
    check(SystemRowValue(page, SystemPage::PerformanceStats) == L"Estándar");
    page.settings.show_performance_stats = false;
    page.settings.stats = {};
    // Pulse sessions are on unless the player turns them off.
    check(HandleSystemInput(page, SystemInput::Down) == SystemPageEffect::None &&
          page.selected == SystemPage::PulseSessions && page.settings.pulse_sessions);
    check(HandleSystemInput(page, SystemInput::Confirm) == SystemPageEffect::Changed &&
          !page.settings.pulse_sessions);
    check(HandleSystemInput(page, SystemInput::Confirm) == SystemPageEffect::Changed &&
          page.settings.pulse_sessions);
    // Play time is on unless the player turns it off.
    check(HandleSystemInput(page, SystemInput::Down) == SystemPageEffect::None &&
          page.selected == SystemPage::PlayTime && page.settings.track_play_time);
    check(SystemRowValue(page, SystemPage::PlayTime) == L"Sí");
    check(HandleSystemInput(page, SystemInput::Left) == SystemPageEffect::Changed &&
          !page.settings.track_play_time && SystemRowValue(page, SystemPage::PlayTime) == L"No");
    check(HandleSystemInput(page, SystemInput::Right) == SystemPageEffect::Changed &&
          page.settings.track_play_time);
    // Games stay offline unless the player turns it off.
    check(HandleSystemInput(page, SystemInput::Down) == SystemPageEffect::None &&
          page.selected == SystemPage::OfflineMode && page.settings.offline_mode);
    check(SystemRowValue(page, SystemPage::OfflineMode) == L"Sí");
    check(HandleSystemInput(page, SystemInput::Confirm) == SystemPageEffect::Changed &&
          !page.settings.offline_mode && SystemRowValue(page, SystemPage::OfflineMode) == L"No");
    check(HandleSystemInput(page, SystemInput::Right) == SystemPageEffect::Changed &&
          page.settings.offline_mode);
    // USB drives are searched unless the player turns it off.
    check(HandleSystemInput(page, SystemInput::Down) == SystemPageEffect::None &&
          page.selected == SystemPage::UsbGames && page.settings.find_usb_games);
    check(HandleSystemInput(page, SystemInput::Confirm) == SystemPageEffect::Changed &&
          !page.settings.find_usb_games && SystemRowValue(page, SystemPage::UsbGames) == L"No");
    check(HandleSystemInput(page, SystemInput::Confirm) == SystemPageEffect::Changed &&
          page.settings.find_usb_games);
    // Save backup: off until a games folder is chosen; without one it only says where to add it.
    check(HandleSystemInput(page, SystemInput::Down) == SystemPageEffect::None &&
          page.selected == SystemPage::SaveBackup && page.save_backup.empty());
    check(SystemRowValue(page, SystemPage::SaveBackup) == L"No");
    check(HandleSystemInput(page, SystemInput::Right) == SystemPageEffect::None &&
          page.save_backup.empty() && !page.notice.empty());
    page.notice.clear();
    page.save_targets = {{"jadyx-games-a", L"Switch"}, {"jadyx-games-b", L"Juegos"}};
    check(HandleSystemInput(page, SystemInput::Right) == SystemPageEffect::SaveBackupChanged &&
          page.save_backup == "jadyx-games-a");
    check(SystemRowValue(page, SystemPage::SaveBackup) == L"Sí · Switch");
    check(HandleSystemInput(page, SystemInput::Confirm) == SystemPageEffect::SaveBackupChanged &&
          page.save_backup == "jadyx-games-b");
    check(HandleSystemInput(page, SystemInput::Right) == SystemPageEffect::SaveBackupChanged &&
          page.save_backup.empty());
    check(HandleSystemInput(page, SystemInput::Left) == SystemPageEffect::SaveBackupChanged &&
          page.save_backup == "jadyx-games-b");
    // A chosen folder the player then removed from the library.
    page.save_backup = "jadyx-games-gone";
    check(SystemRowValue(page, SystemPage::SaveBackup) == L"La carpeta ya no está en la biblioteca");
    check(HandleSystemInput(page, SystemInput::Right) == SystemPageEffect::SaveBackupChanged &&
          page.save_backup == "jadyx-games-a");
    page.save_backup.clear();
    page.save_targets.clear();
    check(HandleSystemInput(page, SystemInput::Down) == SystemPageEffect::None &&
          page.selected == SystemPage::MiiEditor);
    check(HandleSystemInput(page, SystemInput::Confirm) == SystemPageEffect::OpenMiiEditor);
    check(HandleSystemInput(page, SystemInput::Down) == SystemPageEffect::None &&
          page.selected == SystemPage::ClearCache);
    check(HandleSystemInput(page, SystemInput::Confirm) == SystemPageEffect::ClearCache);
    check(HandleSystemInput(page, SystemInput::Down) == SystemPageEffect::None &&
          page.selected == SystemPage::Updates);
    check(HandleSystemInput(page, SystemInput::Confirm) == SystemPageEffect::OpenUpdates);
    check(HandleSystemInput(page, SystemInput::Down) == SystemPageEffect::None &&
          page.selected == SystemPage::UserName);
    check(HandleSystemInput(page, SystemInput::Left) == SystemPageEffect::None && !page.name_editor);
    check(HandleSystemInput(page, SystemInput::Confirm) == SystemPageEffect::EditName && page.name_editor);
    check(FinishNameEditor(page, true) == SystemPageEffect::None && page.name_editor &&
          !page.editor_notice.empty());
    for (const wchar_t c : std::wstring_view{L"Ana"}) page.name_editor->Type(c);
    check(FinishNameEditor(page, true) == SystemPageEffect::NameDone && !page.name_editor);
    check(page.settings.user_name == L"Ana" && SystemRowValue(page, SystemPage::UserName) == L"Ana");
    HandleSystemInput(page, SystemInput::Confirm);
    page.name_editor->Type(L'X');
    check(FinishNameEditor(page, false) == SystemPageEffect::None && page.settings.user_name == L"Ana");
    check(HandleSystemInput(page, SystemInput::Back) == SystemPageEffect::None && !page.open);

    // Resolution: explicit choices win, the rest follow the system.
    SystemSettings settings;
    settings.region = R::Japan;
    const auto resolved = ResolveSystem(settings, locale(L"es-ES"));
    check(resolved.ui_language->tag == L"es" && resolved.game_language == L::Spanish &&
          resolved.region == R::Japan);
    settings.ui_language = L"en";
    check(ResolveSystem(settings, locale(L"es-ES")).ui_language->tag == L"en");

    std::puts("system settings: locale detection, regions, game language fallback, names and page PASS");
}

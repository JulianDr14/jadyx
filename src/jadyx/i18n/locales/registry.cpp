// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#include "jadyx/i18n/locales/catalogs.h"

namespace Jadyx::I18n {
namespace {
// CLDR: English and Spanish use "one" for exactly 1 and "other" for everything else.
PluralForm OneOrOther(std::uint64_t count) {
    return count == 1 ? PluralForm::One : PluralForm::Other;
}

// CLDR: Brazilian Portuguese and French use "one" for 0 and 1 ("0 jogo", "1 jogo", "2 jogos").
PluralForm ZeroOrOneIsOne(std::uint64_t count) {
    return count <= 1 ? PluralForm::One : PluralForm::Other;
}

// CLDR: Arabic has a form for 0, 1 and 2, and looks at the last two digits of the rest.
PluralForm ArabicForm(std::uint64_t count) {
    if (count == 0) return PluralForm::Zero;
    if (count == 1) return PluralForm::One;
    if (count == 2) return PluralForm::Two;
    const auto last = count % 100;
    if (last >= 3 && last <= 10) return PluralForm::Few;
    return last >= 11 ? PluralForm::Many : PluralForm::Other;
}

// English first: it is the fallback for any language and any missing text.
const std::array<UiLanguage, 5> languages{{
    {L"en", L"English", &EnglishCatalog, &OneOrOther},
    {L"es", L"Español", &SpanishCatalog, &OneOrOther},
    {L"pt-BR", L"Português (Brasil)", &PortugueseBrazilCatalog, &ZeroOrOneIsOne},
    {L"fr", L"Français", &FrenchCatalog, &ZeroOrOneIsOne},
    {L"ar", L"العربية", &ArabicCatalog, &ArabicForm, ArabicPlurals},
}};
} // namespace

std::span<const UiLanguage> UiLanguages() {
    return languages;
}
} // namespace Jadyx::I18n

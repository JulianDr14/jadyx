// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "jadyx/i18n/localization.h"

// One catalog per file in this folder; registry.cpp lists them.
namespace Jadyx::I18n {
extern const Catalog EnglishCatalog;
extern const Catalog SpanishCatalog;
extern const Catalog PortugueseBrazilCatalog;
extern const Catalog FrenchCatalog;
extern const Catalog ArabicCatalog;
extern const std::span<const PluralEntry> ArabicPlurals;
} // namespace Jadyx::I18n

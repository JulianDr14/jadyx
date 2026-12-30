// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#include "jadyx/library/uwp_library_canvas.h"
#include "jadyx/updates/update_ui.h"
#include <ctime>

#include <algorithm>
#include <array>
#include <cmath>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>
#include <d3d11.h>
#include <d2d1_1.h>
#include <d2d1effects.h>
#include <dwrite.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <wincodec.h>
#include <winrt/Windows.Gaming.Input.h>
#include <winrt/Windows.ApplicationModel.h>
#include <winrt/Windows.Storage.h>
#include <winrt/Windows.UI.Core.h>
#include "common/logging.h"
#include "jadyx/cheats/cheats_view.h"
#include "jadyx/library/game_library.h"
#include "jadyx/library/play_history.h"
#include "jadyx/library/game_options_page.h"
#include "jadyx/library/controller_sections.h"
#include "jadyx/library/library_layout.h"
#include "jadyx/content/content_view.h"
#include "jadyx/storage/storage_path.h"
#include "jadyx/mods/mods_view.h"
#include "jadyx/i18n/localization.h"
#include "jadyx/storage/network_portal.h"
#include "jadyx/network/room_ping.h"
#include "jadyx/ui/qr_code.h"
#include "jadyx/ui/ui_painter.h"
#include "jadyx/ui/text_entry_panel.h"
#include "jadyx/ui/tween.h"
#include "jadyx/ui/ui_text.h"
#include "jadyx/input/uwp_input.h"
#include "jadyx/input/dsu_client.h"
#include "jadyx/input/dsu_text.h"

namespace Jadyx {
using Microsoft::WRL::ComPtr;
using I18n::Tr;
using T = I18n::Text;
namespace {
/// What settings show for the keys and the firmware: their versions once they are known.
std::wstring KeysValue(const FileSetupStatus& status) {
    if (!status.keys_ready) return std::wstring{Tr(T::KeysMissing)};
    return status.versions.key_generation < 0 ? std::wstring{Tr(T::KeysReady)} :
        I18n::Format(T::KeysGeneration, {std::to_wstring(status.versions.key_generation)});
}
std::wstring FirmwareValue(const FileSetupStatus& status) {
    return status.versions.firmware.empty() ? I18n::Format(T::FirmwareFiles, {std::to_wstring(status.firmware_files)}) :
        I18n::Format(T::FirmwareVersion, {std::wstring{winrt::to_hstring(status.versions.firmware)}});
}
/// The gyro's shake button by the Xbox pad's names, as the in-game menu shows it.
std::wstring ShakeButtonName(MotionShakeButton button, MotionSource source) {
    switch (button) {
    case MotionShakeButton::LB: return L"LB";
    case MotionShakeButton::RB: return L"RB";
    case MotionShakeButton::LT: return L"LT";
    case MotionShakeButton::RT: return L"RT";
    case MotionShakeButton::StickClick: break;
    }
    return std::wstring{Tr(source == MotionSource::Mouse ? T::GyroShakeRightStickClick : T::GyroShakeStickClick)};
}
/// What moves the gyro, as Settings > Controller > Gyro names it.
std::wstring GyroSourceName(MotionSource source) {
    return std::wstring{Tr(source == MotionSource::Phone ? T::GyroPhone :
                           source == MotionSource::Mouse ? T::MousePage :
                           source == MotionSource::LeftStick ? T::GyroStickLeft : T::GyroStickRight)};
}
/// What the mouse does, as Settings > Controller > Mouse names it.
T MouseUseName(MouseUse use) {
    return use == MouseUse::Gyro ? T::GyroPage : use == MouseUse::RightStick ? T::GyroStickRight : T::MouseUseOff;
}
} // namespace
// The launcher owns a small D3D11/Direct2D surface only while selecting a game.
// Release every reference (including the swapchain) before D3D12 starts.
struct LibraryCanvas::Impl : UiPainter {
public:
    Impl(void* window, unsigned width, unsigned height) {
        ComPtr<ID3D11Device> device;
        winrt::check_hresult(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
            &device, nullptr, &context));
        ComPtr<IDXGIDevice> dxgi;
        winrt::check_hresult(device.As(&dxgi));
        ComPtr<IDXGIAdapter> adapter;
        winrt::check_hresult(dxgi->GetAdapter(&adapter));
        ComPtr<IDXGIFactory2> factory;
        winrt::check_hresult(adapter->GetParent(IID_PPV_ARGS(&factory)));
        DXGI_SWAP_CHAIN_DESC1 desc{};
        desc.Width = std::max(1U, width);
        desc.Height = std::max(1U, height);
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.BufferCount = 2;
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        // The window may still be bound to the launch splash's swapchain: when a game fails to
        // load at once, the splash is released just before this and DXGI lets the window go on
        // this (the UI) thread's event pump. Pump and retry for up to a second.
        HRESULT created = E_FAIL;
        for (int attempt = 0; attempt < 40; ++attempt) {
            created = factory->CreateSwapChainForCoreWindow(device.Get(),
                static_cast<IUnknown*>(window), &desc, nullptr, &swapchain);
            if (SUCCEEDED(created)) {
                if (attempt > 0) {
                    LOG_INFO(Frontend, "Library: window free after {} retries", attempt);
                }
                break;
            }
            winrt::Windows::UI::Core::CoreWindow core{nullptr};
            winrt::copy_from_abi(core, window);
            core.Dispatcher().ProcessEvents(
                winrt::Windows::UI::Core::CoreProcessEventsOption::ProcessAllIfPresent);
            ::Sleep(25);
        }
        winrt::check_hresult(created);
        ComPtr<ID2D1Factory1> d2d;
        winrt::check_hresult(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED,
                                              IID_PPV_ARGS(&d2d)));
        ComPtr<ID2D1Device> d2d_device;
        winrt::check_hresult(d2d->CreateDevice(dxgi.Get(), &d2d_device));
        winrt::check_hresult(d2d_device->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE,
                                                           &target));
        ComPtr<IDXGISurface> backbuffer;
        winrt::check_hresult(swapchain->GetBuffer(0, IID_PPV_ARGS(&backbuffer)));
        const auto properties = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
            D2D1::PixelFormat(desc.Format, D2D1_ALPHA_MODE_IGNORE));
        ComPtr<ID2D1Bitmap1> bitmap;
        winrt::check_hresult(target->CreateBitmapFromDxgiSurface(backbuffer.Get(),
                                                                &properties, &bitmap));
        target->SetTarget(bitmap.Get());
        ComPtr<IDWriteFactory> factory_write;
        winrt::check_hresult(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED,
            __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(factory_write.GetAddressOf())));
        Attach(target.Get(), factory_write.Get());
        winrt::check_hresult(CoCreateInstance(CLSID_WICImagingFactory, nullptr,
            CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)));
        // Cache the installed version so the footer follows manifest updates
        // without a second version constant or per-frame WinRT calls.
        const auto version = winrt::Windows::ApplicationModel::Package::Current().Id().Version();
        version_text = L"v" + std::to_wstring(version.Major) + L"." +
            std::to_wstring(version.Minor) + L"." + std::to_wstring(version.Build) +
            L"." + std::to_wstring(version.Revision);
        try {
            asset_root = std::filesystem::path{
                winrt::Windows::ApplicationModel::Package::Current().InstalledLocation().Path().c_str()} / L"Assets";
        } catch (const winrt::hresult_error&) { /* Pictures from the package stay unavailable. */ }
        const float scale = std::min(width / 1280.0f, height / 720.0f);
        target->SetTransform(D2D1::Matrix3x2F::Scale(std::max(scale, 0.01f), std::max(scale, 0.01f)) *
            D2D1::Matrix3x2F::Translation((width - 1280 * scale) / 2, (height - 720 * scale) / 2));
    }
    ~Impl() {
        target->SetTarget(nullptr);
        target.Reset();
        swapchain.Reset();
        context->ClearState();
        context->Flush();
    }
    void Draw(const LibraryView& view) {
        const auto& scan = view.scan;
        const auto& options = view.options;
        const auto& panel = view.panel;
        const auto& configuration = view.configuration;
        const auto now = Tween::Clock::now();
        SyncLanguage();
        prompt_family = PromptFamily::Keyboard;
        if (panel.xbox) prompt_family = PromptFamily::Xbox;
        else if (const auto index = SelectController(panel.devices, options.controller_id))
            prompt_family = panel.devices[*index].pro ? PromptFamily::Nintendo : PromptFamily::Xbox;
        swap_prompt_faces = false;
        if (const auto active = SelectController(panel.devices, options.controller_id))
            swap_prompt_faces = SwapControllerFaceButtons(panel.devices[*active], options.swap_face_buttons);
        if (view.app_mode) {
            DrawAppMode(view.app_memory_mib);
            return;
        }
        using LibraryLayout::LibraryTab;
        const bool library = !view.loading && view.selected < scan.entries.size();
        const LibraryEntry* game = library ? &scan.entries[view.selected] : nullptr;
        // Each tab enters settled: no scroll or focus transition carried over from another.
        if (view.tab != shown_tab) {
            shown_tab = view.tab;
            rows_shown = false;
        }
        const bool management = view.game_options.game || view.game_options.content;
        // Only the active library content prepares and draws its backdrop.
        if (!management && !configuration.network_screen) UpdateBackdrop(game, now);
        hits.clear();
        target->BeginDraw();
        target->Clear(D2D1::ColorF(Palette::Canvas));
        if (!management && !configuration.network_screen) DrawBackdrop(now);
        // The backdrop moves on its own while it shows (AmbientDue).
        ambient = !management && !configuration.network_screen && !backdrop_now.empty();
        last_frame = now;
        online_pulse = false; // The header sets it again while it marks the room.
        if(configuration.confirm_import){
            rows_shown=false;
            Type(Tr(T::SystemImportReview),TypeRole::HeadlineLarge,80,80,1120,Palette::Text);
            Type(configuration.review_text,TypeRole::BodyLarge,80,190,1120,Palette::Warning,1,TextAlign::Leading,10);
            for(size_t i=0;i<2;++i){const float x=80+static_cast<float>(i)*570;const bool focused=configuration.network_action==i;
                Round(x,590,540,64,14,focused?Palette::Accent:Palette::Surface);
                Type(Tr(i==0?T::Cancel:T::Import),TypeRole::LabelLarge,x+20,611,500,focused?Palette::OnAccent:Palette::Text);
                AddHit(x,590,540,64,LibraryHit::NetworkAction,i);
            }
        } else if (configuration.network_screen && configuration.network_update) {
            rows_shown = false; DrawUpdateGuide(configuration, view.system.update);
        } else if (view.system.updates_open) {
            rows_shown = false; DrawUpdates(view.system);
        } else if (configuration.network_screen) {
            // A dedicated page: only its controls populate the pointer hit map.
            rows_shown = false;
            DrawNetworkConnection(configuration);
        } else if (management) {
            rows_shown = false;
        } else if (view.tab == LibraryTab::Online) {
            rows_shown = false;
            // Like Settings: its own page over the dimmed art.
            Round(0, 0, 1280, 720, 0, Palette::Canvas, 0.62f);
            DrawOnline(view, now);
        } else if (view.tab == LibraryTab::Settings) {
            rows_shown = false;
            // Settings dims the art further: its own page, not a dialog over the library.
            Round(0, 0, 1280, 720, 0, Palette::Canvas, 0.62f);
            DrawSettings(view);
        } else if (game) {
            if (view.tab == LibraryTab::Home) {
                DrawRows(view, now);
                DrawHero(view, *game, now);
            } else {
                DrawShelf(view, now);
            }
        } else {
            rows_shown = false;
            Type(Tr(view.loading ? T::LoadingTitle : T::EmptyTitle), TypeRole::HeadlineLarge,
                 LibraryLayout::Margin, 220, 1000, Palette::Text, 1, TextAlign::Leading, 2);
            Type(Tr(view.loading ? T::LoadingBody : T::EmptyBody), TypeRole::BodyLarge,
                 LibraryLayout::Margin, 330, 900, Palette::TextSecondary, 1, TextAlign::Leading, 3);
            if (!view.notice.empty())
                Type(view.notice, TypeRole::Body, LibraryLayout::Margin, 430, 1000, Palette::Warning,
                     1, TextAlign::Leading, 2);
        }
        if (!management && !configuration.network_screen && !configuration.confirm_import && !view.system.updates_open) {
            DrawHeader(view, now);
            DrawFooter(view);
        }
        // On the Settings tab the controller's rows are its page; only the device list floats.
        // New room messages on the other tabs: a card under the header, top right.
        if (view.tab != LibraryTab::Online && !view.online.toast.empty() && !management)
            ChatNotice(view.online.toast, view.online.toast_more, Tr(T::ChatTitle), Tr(T::ChatAnswerOnline),
                       1280 - LibraryLayout::Margin - ChatNoticeWidth, 104);
        if (view.controller_panel && view.tab != LibraryTab::Settings) DrawControllerPanel(view);
        else if (view.controller_panel && panel.expanded) DrawControllerChoices(view, true);
        if (panel.keyboard.open) {
            DrawBindingEditor(panel.keyboard, 0, Tr(T::KeyboardTitle), Tr(T::KeyboardSubtitle), T::PressAKey, T::WaitingForKey, T::Back,
                              [&](size_t action) { return KeyboardKeyName(panel.keyboard.bindings[action]); },
                              [](size_t) { return false; });
        } else if (panel.pad_map.open) {
            const auto& map = panel.pad_map;
            const bool on_shortcut = map.selected == MenuShortcutAction;
            DrawBindingEditor(map, map.number, Tr(T::PadMapTitle), map.device_name,
                              on_shortcut ? T::PressACombination : T::PressAnInput,
                              on_shortcut ? T::WaitingForCombination : T::WaitingForInput, T::SaveAndBack,
                              [&](size_t action) {
                                  return action == MenuShortcutAction ?
                                      PadMenuShortcutName(map.menu_shortcut, map.bindings, map.standard) :
                                      PadSourceName(map.bindings[action], map.standard);
                              },
                              [&](size_t action) { return PadActionRequired(map.bindings, action); });
        } else if (panel.pad_picker.open) {
            DrawPadPicker(panel.pad_picker, panel.notice);
        }
        if (view.system.name_editor && ((configuration.open && view.system.open) || view.tab == LibraryTab::Online ||
                                        view.system.editor_purpose == EditorPurpose::DsuAddress ||
                                        view.system.editor_purpose == EditorPurpose::NetworkFolder ||
                                        view.system.editor_purpose == EditorPurpose::NetworkFolderUser ||
                                        view.system.editor_purpose == EditorPurpose::NetworkFolderPassword))
            DrawNameEditor(view.system);
        if (management) {
            DrawGameOptions(view.game_options);
            // The library owns the header. Pages replace its content, never its chrome.
            Round(0, 0, 1280, 94, 0, Palette::Canvas);
            DrawHeader(view, now);
        }
        if (!view.system.updates_open && !management && !configuration.network_screen && !configuration.open &&
            view.tab != LibraryTab::Settings && view.tab != LibraryTab::Online && !view.controller_panel &&
            !view.missing_content && !panel.BindingEditorOpen()) {
            if (view.system.updated) DrawUpdatedNotice(view.system.update.installed);
            else if (view.system.update.notice && view.system.update.release) DrawUpdateNotice(*view.system.update.release);
        }
        if (!view.game_options.game) management_collapse.Snap(0);
        if (view.missing_content) Content::DrawMissingContent(*this);
        // A text whose fallback font the system cannot read (0x8007067D, now and then on the
        // console) fails the frame, not the library: the next frame draws again.
        if (const HRESULT drawn = target->EndDraw(); FAILED(drawn)) {
            if (drawn == D2DERR_RECREATE_TARGET) winrt::throw_hresult(drawn);
            if (drawn != last_draw_error) LOG_WARNING(Frontend, "Library: frame failed: {:08X}", static_cast<u32>(drawn));
            last_draw_error = drawn;
        }
        winrt::check_hresult(swapchain->Present(1, 0));
        animating = scroll.Running(now) || focus_in.Running(now) || focus_out.Running(now) ||
                    hero.Running(now) || backdrop_fade.Running(now) || tab_slide.Running(now) ||
                    filter_slide.Running(now) || management_collapse.Running(now) ||
                    list_scroll.Running(now) || grid_scroll.Running(now);
    }
    /// Only this, over the whole screen, while Jadyx runs as an App: games do not fit its memory.
    void DrawAppMode(std::uint64_t memory_mib) {
        hits.clear();
        ambient = false;
        target->BeginDraw();
        target->Clear(D2D1::ColorF(Palette::Canvas));
        Card(140, 150, 1000, 420, 24);
        Type(Tr(T::AppModeTitle), TypeRole::HeadlineLarge, 190, 200, 900, Palette::Warning, 1, TextAlign::Leading, 2);
        Type(I18n::Format(T::AppModeBody, {std::to_wstring(memory_mib)}), TypeRole::BodyLarge, 190, 300, 900,
             Palette::Text, 1, TextAlign::Leading, 6);
        ControlPrompt(Navigation::Back, Tr(T::Exit), 190, 500);
        if (const HRESULT drawn = target->EndDraw(); FAILED(drawn)) {
            if (drawn == D2DERR_RECREATE_TARGET) winrt::throw_hresult(drawn);
            last_draw_error = drawn;
        }
        winrt::check_hresult(swapchain->Present(1, 0));
        animating = false;
    }
    /// The library's corner card for a new version: Y opens the update page, X hides it a day.
    void DrawUpdateNotice(const Updates::Release& release) {
        const auto version = winrt::to_hstring(Updates::FormatVersion(release.version));
        const auto text = I18n::Format(T::UpdaterNotice, {version.c_str()});
        const auto view_label = Tr(T::UpdaterView), hide_label = Tr(T::UpdaterHide);
        const float text_width = std::min(300.0f, MeasureType(text, TypeRole::LabelLarge) + 4);
        const float view_width = PromptWidth(Navigation::Pin, view_label);
        const float width = 20 + text_width + 24 + view_width + PromptWidth(Navigation::Rescan, hide_label) - 28 + 16;
        const float x = 1280 - LibraryLayout::Margin - width, y = 98;
        // Dot, text (20 px line) and prompts (32 px line) share the card's center line.
        const float center = y + 24;
        Card(x, y, width, 48, 14);
        Round(x + 12, center - 4, 8, 8, 4, Palette::Accent);
        Type(text, TypeRole::LabelLarge, x + 28, center - 10, text_width, Palette::Text);
        float next = x + 28 + text_width + 16;
        AddHit(next - 4, y, view_width - 20, 48, LibraryHit::UpdateNotice, 0);
        next += ControlPrompt(Navigation::Pin, view_label, next, center - 16);
        AddHit(next - 4, y, x + width - next + 4, 48, LibraryHit::UpdateNotice, 1);
        ControlPrompt(Navigation::Rescan, hide_label, next, center - 16);
    }
    /// The library's corner card after a guided install: this launch runs the new version.
    void DrawUpdatedNotice(const Updates::Version& installed) {
        const auto version = winrt::to_hstring(Updates::FormatVersion(installed));
        const auto text = I18n::Format(T::UpdaterUpdatedTo, {version.c_str()});
        const float text_width = std::min(360.0f, MeasureType(text, TypeRole::LabelLarge) + 4);
        const float width = 28 + text_width + 20;
        const float x = 1280 - LibraryLayout::Margin - width, y = 98, center = y + 24;
        Card(x, y, width, 48, 14);
        Round(x + 12, center - 4, 8, 8, 4, Palette::Accent);
        Type(text, TypeRole::LabelLarge, x + 28, center - 10, text_width, Palette::Text);
    }
    /// The update page's footer: A selects (when a row is there), B goes back.
    void DrawUpdatesFooter(bool select) {
        const float y = LibraryLayout::FooterTop + 12;
        float x = LibraryLayout::Margin;
        if (select) x += ControlPrompt(Navigation::Play, Tr(T::Select), x, y);
        const auto back = Tr(T::UpdaterBack);
        AddHit(x - 4, y - 6, PromptWidth(Navigation::Back, back) - 20, 44, LibraryHit::UpdateAction, UpdateBackHit);
        ControlPrompt(Navigation::Back, back, x, y);
    }
    void DrawUpdates(const SystemPage& page) {
        using namespace LibraryLayout;
        const auto& state = page.update;
        const auto release_version =
            state.release ? std::wstring{winrt::to_hstring(Updates::FormatVersion(state.release->version))} : std::wstring{};
        Round(0, 0, 1280, 720, 0, Palette::Canvas);
        if (page.update_detail && state.release) {
            // Every note, scrolled with the d-pad.
            Type(I18n::Format(T::UpdaterNotesTitle, {release_version}), TypeRole::HeadlineLarge, Margin, 40, 1150, Palette::Text);
            const auto language = I18n::CurrentUiLanguage().tag;
            if (update_detail_revision != state.revision || update_detail_language != language) {
                update_detail_revision = state.revision; update_detail_language = language;
                auto& lines = update_detail_lines; lines.clear();
                const std::wstring text = winrt::to_hstring(state.release->notes).c_str();
                for (std::size_t start = 0; start < text.size();) {
                    const auto newline = text.find(L'\n', start);
                    auto end = std::min(start + 110, newline == text.npos ? text.size() : newline);
                    if (end < text.size() && end > start && end != newline) {
                        auto space = text.rfind(L' ', end); if (space != text.npos && space > start) end = space;
                        if (end > start && text[end] >= 0xDC00 && text[end] <= 0xDFFF) --end;
                    }
                    lines.push_back(text.substr(start, end - start)); start = end;
                    if (start < text.size() && (text[start] == L' ' || text[start] == L'\n')) ++start;
                }
            }
            const auto& lines = update_detail_lines;
            constexpr std::size_t shown = 16;
            const auto first = std::min(page.update_scroll, lines.size() > shown ? lines.size() - shown : 0);
            for (std::size_t n = 0; n < shown && first + n < lines.size(); ++n)
                Type(lines[first + n], TypeRole::Body, Margin, 116 + static_cast<float>(n) * 32, 1150, Palette::Text);
            DrawUpdatesFooter(false);
            return;
        }
        Type(Tr(T::UpdaterTitle), TypeRole::HeadlineLarge, Margin, 40, 700, Palette::Text);
        // The state card: what is happening, the versions and what comes next.
        constexpr float card_x = Margin, card_y = 112, card_w = 660, card_h = 236, inner = card_x + 28, inner_w = card_w - 56;
        Card(card_x, card_y, card_w, card_h);
        Type(Tr(Updates::PhaseText(state)), TypeRole::HeadlineMedium, inner, card_y + 24, inner_w, Palette::Text);
        const auto installed = winrt::to_hstring(Updates::FormatVersion(state.installed));
        Type(state.release ? I18n::Format(T::UpdaterVersions, {installed.c_str(), release_version})
                           : I18n::Format(T::UpdaterInstalled, {installed.c_str()}),
             TypeRole::BodyLarge, inner, card_y + 70, inner_w, Palette::TextHint);
        if (state.release) {
            const auto published = winrt::to_hstring(state.release->published.substr(0, 10));
            Type(I18n::Format(T::UpdaterReleaseInfo, {std::to_wstring(state.release->size / (1024 * 1024)), published.c_str()}),
                 TypeRole::Body, inner, card_y + 100, inner_w, Palette::TextSecondary);
        }
        const bool progress = state.received && state.total &&
            (state.phase == Updates::Phase::Downloading || state.phase == Updates::Phase::Paused ||
             state.phase == Updates::Phase::Verifying || state.phase == Updates::Phase::Failed);
        float body_y = card_y + 140;
        if (progress) {
            const auto pct = std::min<std::uint64_t>(100, state.received * 100 / state.total);
            Round(inner, body_y, inner_w, 10, 5, Palette::Graphite);
            if (pct) Round(inner, body_y, inner_w * static_cast<float>(pct) / 100, 10, 5, Palette::Accent);
            auto eta = std::wstring{Tr(T::UpdaterEta)};
            if (state.bytes_per_second > 0 && state.total >= state.received) {
                const auto seconds = static_cast<unsigned>(std::min(3599999.0, (state.total - state.received) / state.bytes_per_second));
                eta = std::to_wstring(seconds / 3600) + L"h " + std::to_wstring(seconds / 60 % 60) + L"m " + std::to_wstring(seconds % 60) + L"s";
            }
            const auto speed = std::to_wstring(static_cast<unsigned>(state.bytes_per_second * 10 / (1024 * 1024)));
            const auto speed_text = speed.size() > 1 ? speed.substr(0, speed.size() - 1) + L"." + speed.back() : L"0." + speed;
            const bool moving = state.phase == Updates::Phase::Downloading;
            Type(moving ? I18n::Format(T::UpdaterProgress, {std::to_wstring(pct), std::to_wstring(state.received / (1024 * 1024)),
                              std::to_wstring(state.total / (1024 * 1024)), speed_text, eta})
                        : std::to_wstring(pct) + L"% · " + std::to_wstring(state.received / (1024 * 1024)) + L" / " +
                              std::to_wstring(state.total / (1024 * 1024)) + L" MiB",
                 TypeRole::Body, inner, body_y + 16, inner_w, Palette::TextSecondary);
            body_y += 46;
        }
        // One line on what happens next, or what went wrong.
        std::optional<T> body;
        unsigned body_color = Palette::TextSecondary;
        if (state.error != Updates::Error::None && state.phase != Updates::Phase::Checking) {
            body = Updates::ErrorText(state.error); body_color = Palette::Warning;
        } else switch (state.phase) {
        case Updates::Phase::Idle: case Updates::Phase::Confirmed:
            body = state.release ? T::UpdaterAvailableBody : T::UpdaterIdleBody; break;
        case Updates::Phase::Available: body = T::UpdaterAvailableBody; break;
        case Updates::Phase::Paused: body = state.received ? T::UpdaterDownloadingBody : T::UpdaterAvailableBody; break;
        case Updates::Phase::Downloading: case Updates::Phase::Verifying: body = T::UpdaterDownloadingBody; break;
        case Updates::Phase::Ready: case Updates::Phase::Requested: body = T::UpdaterReadyBody; break;
        case Updates::Phase::Preparing: body = T::UpdaterInstallHint; break;
        case Updates::Phase::Assistance: body = T::UpdaterHelp; break;
        default: break;
        }
        if (body) Type(Tr(*body), TypeRole::Body, inner, body_y, inner_w, body_color, 1, TextAlign::Leading,
                       static_cast<unsigned>(std::max(1.0f, (card_y + card_h - 16 - body_y) / 22)));
        // The release notes, on the page: the full list is one row away.
        if (state.release && !state.release->notes.empty()) {
            Type(I18n::Format(T::UpdaterNotesTitle, {release_version}), TypeRole::HeadlineSmall, Margin, 376, card_w, Palette::Text);
            Type(winrt::to_hstring(state.release->notes).c_str(), TypeRole::Body, Margin, 414, card_w, Palette::TextHint, 1,
                 TextAlign::Leading, 9);
        }
        std::wstring checked = std::wstring{Tr(T::UpdaterNever)};
        if (state.last_check) {
            const std::time_t stamp = state.last_check; std::tm local{}; localtime_s(&local, &stamp);
            wchar_t date[64]{}; std::wcsftime(date, 64, L"%Y-%m-%d %H:%M", &local); checked = date;
        }
        Type(I18n::Format(T::UpdaterLastCheck, {checked}), TypeRole::Label, 1280 - Margin - 400, FooterTop + 20, 400,
             Palette::TextSecondary, 1, TextAlign::Trailing);
        // The rows: only what can be done now; the focused one explains itself underneath.
        const auto actions = Updates::Actions(state);
        constexpr float rows_x = 780, rows_w = 1280 - Margin - rows_x;
        for (std::size_t i = 0; i < actions.size(); ++i) {
            const bool focused = i == std::min(page.update_row, actions.size() - 1);
            const float y = card_y + static_cast<float>(i) * 64;
            Round(rows_x, y, rows_w, 54, 12, focused ? Palette::Accent : Palette::Surface);
            Type(Updates::ActionLabel(actions[i], state), TypeRole::BodyLarge, rows_x + 20, y + 14, rows_w - 40,
                 focused ? Palette::OnAccent : Palette::Text);
            AddHit(rows_x, y, rows_w, 54, LibraryHit::UpdateAction, i);
        }
        if (!actions.empty()) {
            const auto focused = actions[std::min(page.update_row, actions.size() - 1)];
            float y = card_y + static_cast<float>(actions.size()) * 64 + 8;
            y += Type(Tr(Updates::ActionHint(focused, state)), TypeRole::Body, rows_x + 4, y, rows_w - 8, Palette::TextSecondary, 1,
                      TextAlign::Leading, 5);
            if (focused == Updates::Action::Channel && state.channel == Updates::Channel::Preview)
                Type(Tr(T::UpdaterPreviewWarning), TypeRole::Body, rows_x + 4, y + 8, rows_w - 8, Palette::Warning, 1,
                     TextAlign::Leading, 3);
        }
        DrawUpdatesFooter(!actions.empty());
    }
    void InvalidateCovers() { avatar_source.reset(); avatar_bitmap.Reset(); covers.clear(); pictures.clear(); backdrops.clear(); backdrop_now.clear(); backdrop_before.clear(); }
    bool Animating() const {
        const auto since = Tween::Clock::now() - last_frame;
        return animating || (ambient && since >= AmbientFrame) || (online_pulse && since >= PulseFrame);
    }
    LibraryTarget HitAt(float x, float y) const {
        // Drawn last is on top: the header over the rows scrolling under it.
        for (auto hit = hits.rbegin(); hit != hits.rend(); ++hit)
            if (x >= hit->rect.left && x < hit->rect.right && y >= hit->rect.top && y < hit->rect.bottom)
                return hit->target;
        return {};
    }
private:
    std::uint64_t update_detail_revision{~std::uint64_t{0}};
    std::wstring update_detail_language;
    std::vector<std::wstring> update_detail_lines;
    bool manager_targets{};
    float manager_offset{};
    float manager_bottom{GameOptionsLayout::ListBottom};
    bool manager_clip{};
    void Target(UiTarget kind, std::size_t index, float x, float y, float w, float h) override {
        if (!manager_targets) return;
        const auto hit = kind == UiTarget::ManagerTab ? LibraryHit::ManagerTab :
                         kind == UiTarget::ManagerRow ? LibraryHit::ManagerRow : LibraryHit::ManagerCard;
        y -= manager_offset;
        if (manager_clip) {
            const float bottom = std::min(y + h, manager_bottom);
            y = std::max(y, GameOptionsLayout::BodyTop - manager_offset);
            h = bottom - y;
            if (h <= 0) return;
        }
        AddHit(x, y, w, h, hit, index);
    }
    void AddHit(float x, float y, float w, float h, LibraryHit hit, std::size_t index = 0) {
        hits.push_back({D2D1::RectF(x, y, x + w, y + h), {hit, index}});
    }
    /// A segment's place in a segmented control.
    struct Segment {
        float x, width;
    };
    static constexpr float SegmentPad = 18, SegmentInset = 4;
    float SegmentedWidth(const std::vector<std::wstring_view>& labels) {
        float width = 2 * SegmentInset;
        for (const auto label : labels) width += MeasureType(label, TypeRole::LabelLarge) + 2 * SegmentPad;
        return width;
    }
    /// Capsules with labels in a graphite track, the white one at `slide` (a fractional segment,
    /// from its tween) and ringed when `focused`. Each segment is a press target.
    void Segmented(const std::vector<std::wstring_view>& labels, float x, float y, float height, float slide,
                   std::size_t active, bool focused, LibraryHit hit) {
        std::vector<Segment> places;
        float cursor = x + SegmentInset;
        for (const auto label : labels) {
            const float width = MeasureType(label, TypeRole::LabelLarge) + 2 * SegmentPad;
            places.push_back({cursor, width});
            cursor += width;
        }
        const float total = cursor + SegmentInset - x;
        Round(x, y, total, height, height / 2, Palette::Graphite, 0.78f);
        Outline(x + 0.5f, y + 0.5f, total - 1, height - 1, height / 2 - 0.5f, 0xffffff, focused ? 0.85f : 0.12f,
                focused ? 1.5f : 1.0f);
        // The capsule between the two segments it is passing.
        const std::size_t from = std::min(static_cast<std::size_t>(std::max(slide, 0.0f)), places.size() - 1);
        const std::size_t to = std::min(from + 1, places.size() - 1);
        const float t = std::clamp(slide - static_cast<float>(from), 0.0f, 1.0f);
        const float capsule_x = places[from].x + (places[to].x - places[from].x) * t;
        const float capsule_w = places[from].width + (places[to].width - places[from].width) * t;
        constexpr float inset = SegmentInset;
        Round(capsule_x, y + inset, capsule_w, height - 2 * inset, (height - 2 * inset) / 2, Palette::Accent);
        for (std::size_t i = 0; i < labels.size(); ++i) {
            Type(labels[i], TypeRole::LabelLarge, places[i].x, y + (height - 20) / 2, places[i].width,
                 i == active ? Palette::OnAccent : Palette::TextSecondary, 1, TextAlign::Center);
            AddHit(places[i].x, y, places[i].width, height, hit, i);
        }
    }
    /// The Online tab's mark, so the room is not forgotten on the other tabs: a green dot that
    /// breathes beside its label while the console is in a room, white and blinking while it joins,
    /// amber when the room dropped it.
    void DrawOnlineMark(const LibraryView& view, const std::vector<std::wstring_view>& tabs, float left,
                        Tween::Clock::time_point now) {
        constexpr unsigned Live = 0x5ad08a;
        const auto& status = view.online.status;
        // In an Eden room, or on Nextendo with the account ready: the same live dot.
        const bool joined = status.phase == Online::Phase::Joined || NextendoLiveNow(view.online.nx);
        const bool joining = status.phase == Online::Phase::Joining;
        const bool dropped = status.phase == Online::Phase::Idle && (status.failure == Online::Failure::LostConnection ||
                                                                     status.failure == Online::Failure::Kicked);
        online_pulse = joined || joining;
        if (!joined && !joining && !dropped) return;
        const auto index = static_cast<std::size_t>(LibraryLayout::LibraryTab::Online);
        float x = left + SegmentInset;
        for (std::size_t i = 0; i < index; ++i) x += MeasureType(tabs[i], TypeRole::LabelLarge) + 2 * SegmentPad;
        const float label = MeasureType(tabs[index], TypeRole::LabelLarge);
        const float cx = x + SegmentPad + label + 8, cy = LibraryLayout::HeaderTop + LibraryLayout::HeaderButtonHeight / 2;
        const float seconds = std::chrono::duration<float>(now - ambient_epoch).count();
        constexpr float r = 3.5f;
        if (joined) {
            // A halo that grows and fades every 2.4 s, under a steady dot.
            const float t = std::fmod(seconds, 2.4f) / 2.4f;
            const float halo = r + 5 * t;
            Round(cx - halo, cy - halo, 2 * halo, 2 * halo, halo, Live, 0.45f * (1 - t));
            Round(cx - r, cy - r, 2 * r, 2 * r, r, Live);
        } else if (joining) {
            const float t = 0.5f + 0.5f * std::sin(6.2831853f * seconds);
            Round(cx - r, cy - r, 2 * r, 2 * r, r, Palette::Text, 0.3f + 0.7f * t);
        } else {
            Round(cx - r, cy - r, 2 * r, 2 * r, r, Palette::Warning);
        }
    }
    /// The wordmark; the tabs in the middle; the controller, the time and the user at the right.
    void DrawHeader(const LibraryView& view, Tween::Clock::time_point now) {
        using namespace LibraryLayout;
        Type(L"J A D Y X", TypeRole::HeadlineSmall, Margin, HeaderTop + 6, 200, Palette::Text);
        const float mark = Margin + MeasureType(L"J A D Y X", TypeRole::HeadlineSmall) + 14;
        Type(view.panel.xbox ? L"SERIES X|S" : L"PC", TypeRole::Caps, mark, HeaderTop + 13, 160, Palette::TextSecondary);
        // The tabs, with the bumpers that switch them at their ends.
        const std::vector<std::wstring_view> tabs{Tr(T::TabHome), Tr(T::TabLibrary), Tr(T::Online), Tr(T::TabSettings)};
        const auto active = static_cast<std::size_t>(view.tab);
        if (header_shown) tab_slide.Set(static_cast<float>(active), now);
        else tab_slide.Snap(static_cast<float>(active));
        header_shown = true;
        const float width = SegmentedWidth(tabs);
        const float left = (1280 - width) / 2;
        Segmented(tabs, left, HeaderTop, HeaderButtonHeight, tab_slide.Value(now), active, false, LibraryHit::Tab);
        DrawOnlineMark(view, tabs, left, now);
        const float middle = HeaderTop + HeaderButtonHeight / 2;
        const bool keyboard = prompt_family == PromptFamily::Keyboard;
        const bool nintendo = prompt_family == PromptFamily::Nintendo;
        const std::wstring_view previous = keyboard ? L"Q" : nintendo ? L"L" : L"LB";
        const std::wstring_view next = keyboard ? L"E" : nintendo ? L"R" : L"RB";
        // On a management page bumpers belong to its categories, as in the reference.
        if (!view.game_options.game && !view.game_options.content) {
            Badge(previous, left - 10 - BadgeWidth(previous) / 2, middle, Palette::TextSecondary);
            Badge(next, left + width + 10 + BadgeWidth(next) / 2, middle, Palette::TextSecondary);
        }
        // Right to left: the user, a hairline, the time and the controller (pressing it opens its panel).
        // On Nextendo with an account the user is that account: its name and picture.
        const auto& nx = view.online.nx;
        const bool nextendo_user = nx.preferences.use_nextendo && NextendoSignedIn(nx) &&
                                   !(nx.view.display_name.empty() && nx.view.username.empty());
        const std::wstring nextendo_name =
            nextendo_user ? OnlineWiden(!nx.view.display_name.empty() ? nx.view.display_name : nx.view.username)
                          : std::wstring{};
        const std::wstring_view name = nextendo_user                              ? std::wstring_view{nextendo_name}
                                       : view.system.settings.user_name.empty() ? DefaultUserName
                                                                                : std::wstring_view{view.system.settings.user_name};
        const float name_width = std::min(MeasureType(name, TypeRole::LabelLarge) + 2, 150.0f);
        float right = 1280 - Margin - name_width;
        Type(name, TypeRole::LabelLarge, right, middle - 10, name_width, Palette::Text);
        right -= 10 + 30;
        if (auto* picture = nextendo_user ? AvatarBitmap(nx.avatar) : nullptr) {
            const bool live = nx.view.phase == Network::Nextendo::Phase::Ready;
            RoundPicture(picture, right, middle - 15, 30);
            Outline(right + 0.5f, middle - 14.5f, 29, 29, 14.5f, live ? NextendoLive : 0xffffff, live ? 0.9f : 0.2f);
        } else {
            Round(right, middle - 15, 30, 30, 15, Palette::Graphite);
            Outline(right + 0.5f, middle - 14.5f, 29, 29, 14.5f, 0xffffff, 0.2f);
            Type(Upper(name.substr(0, 1)), TypeRole::LabelLarge, right, middle - 10, 30, Palette::Text, 1,
                 TextAlign::Center);
        }
        right -= 16;
        Round(right, middle - 11, 1, 22, 0, 0xffffff, 0.18f);
        SYSTEMTIME time_of_day{};
        GetLocalTime(&time_of_day);
        const auto clock = FormatClock(time_of_day.wHour, time_of_day.wMinute, view.system.settings.clock_24h);
        {
            const float clock_width = MeasureType(clock, TypeRole::LabelLarge) + 2;
            right -= 16 + clock_width;
            Type(clock, TypeRole::LabelLarge, right, middle - 10, clock_width, Palette::Text);
        }
        const float status_right = right - 16;
        if (view.battery.known) {
            right -= 16 + BatteryWidth;
            DrawBattery(view.battery, right, middle);
            right += 8; // The battery sits close to its controller.
        }
        right -= 16 + PadWidth;
        const bool connected = view.panel.xbox || !view.panel.devices.empty();
        DrawPadGlyph(right, middle, connected ? Palette::Text : Palette::TextSecondary, connected ? 1.0f : 0.7f);
        AddHit(right - 6, HeaderTop, status_right - right + 12, HeaderButtonHeight, LibraryHit::Controller);
    }
    /// The header's controller: an Xbox pad's silhouette, drawn as a line icon in a 32x22 box.
    static constexpr float PadWidth = 30;
    void DrawPadGlyph(float x, float middle, unsigned color, float alpha) {
        const float scale = PadWidth / 32;
        if (!pad_outline) {
            ComPtr<ID2D1Factory> factory;
            target->GetFactory(&factory);
            ComPtr<ID2D1GeometrySink> sink;
            if (FAILED(factory->CreatePathGeometry(&pad_outline)) || FAILED(pad_outline->Open(&sink))) {
                pad_outline.Reset();
                return;
            }
            const auto bezier = [&](float x1, float y1, float x2, float y2, float x3, float y3) {
                sink->AddBezier(D2D1::BezierSegment(D2D1::Point2F(x1, y1), D2D1::Point2F(x2, y2), D2D1::Point2F(x3, y3)));
            };
            sink->BeginFigure(D2D1::Point2F(9.5f, 1.6f), D2D1_FIGURE_BEGIN_FILLED);
            bezier(13, 0.9f, 19, 0.9f, 22.5f, 1.6f);             // The top edge, under the bumpers.
            bezier(26.5f, 1.6f, 29.2f, 3, 30.2f, 6.5f);          // The right shoulder.
            sink->AddLine(D2D1::Point2F(31.7f, 14));
            bezier(32.4f, 18, 31, 21.4f, 28.4f, 21.6f);          // The right grip's end.
            bezier(26.6f, 21.7f, 25.4f, 20.4f, 24, 18.4f);
            bezier(22.6f, 16.4f, 19.8f, 15.2f, 16, 15.2f);       // The arch between the grips.
            bezier(12.2f, 15.2f, 9.4f, 16.4f, 8, 18.4f);
            bezier(6.6f, 20.4f, 5.4f, 21.7f, 3.6f, 21.6f);       // The left grip's end.
            bezier(1, 21.4f, -0.4f, 18, 0.3f, 14);
            sink->AddLine(D2D1::Point2F(1.8f, 6.5f));
            bezier(2.8f, 3, 5.5f, 1.6f, 9.5f, 1.6f);             // The left shoulder.
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            if (FAILED(sink->Close())) {
                pad_outline.Reset();
                return;
            }
        }
        D2D1_MATRIX_3X2_F previous;
        target->GetTransform(&previous);
        target->SetTransform(D2D1::Matrix3x2F::Scale(scale, scale) *
                             D2D1::Matrix3x2F::Translation(x, middle - 11 * scale) * previous);
        brush->SetColor(D2D1::ColorF(color, 0.10f * alpha));
        target->FillGeometry(pad_outline.Get(), brush.Get());
        brush->SetColor(D2D1::ColorF(color, alpha));
        target->DrawGeometry(pad_outline.Get(), brush.Get(), 1.7f);
        // As on an Xbox Series pad: the left stick high and the face buttons' diamond across
        // from it, the d-pad and the right stick low and inward, the Xbox button between the
        // bumpers with View and Menu under it.
        target->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(8.4f, 7), 2.4f, 2.4f), brush.Get(), 1.4f);
        target->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(20, 11.8f), 2.1f, 2.1f), brush.Get(), 1.4f);
        target->DrawLine(D2D1::Point2F(10.3f, 11.8f), D2D1::Point2F(13.7f, 11.8f), brush.Get(), 1.4f);
        target->DrawLine(D2D1::Point2F(12, 10.1f), D2D1::Point2F(12, 13.5f), brush.Get(), 1.4f);
        constexpr D2D1_POINT_2F face[] = {{23.6f, 4.8f}, {23.6f, 9.2f}, {21.4f, 7}, {25.8f, 7}};
        for (const auto button : face) target->FillEllipse(D2D1::Ellipse(button, 1.05f, 1.05f), brush.Get());
        target->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(16, 4.4f), 1.7f, 1.7f), brush.Get(), 1.2f);
        target->FillEllipse(D2D1::Ellipse(D2D1::Point2F(16, 4.4f), 0.8f, 0.8f), brush.Get());
        for (const float side : {13.8f, 18.2f})
            target->FillEllipse(D2D1::Ellipse(D2D1::Point2F(side, 8), 0.6f, 0.6f), brush.Get());
        target->SetTransform(previous);
    }
    /// The battery: four bars inside a rounded case, amber when low, a bolt while charging.
    static constexpr float BatteryWidth = 24;
    void DrawBattery(const ControllerBattery& battery, float x, float middle) {
        const float height = 12, top = middle - height / 2, body = BatteryWidth - 3;
        const bool low = battery.level < 0.2f && !battery.charging;
        const unsigned color = low ? Palette::Warning : Palette::Text;
        Outline(x + 0.5f, top + 0.5f, body - 1, height - 1, 3, color, 0.75f, 1.2f);
        Round(x + body, middle - 2.5f, 2, 5, 1, color, 0.75f);
        // Bars from the level, at least one while there is charge left.
        const int bars = battery.level <= 0 ? 0 : std::clamp(static_cast<int>(std::ceil(battery.level * 4 - 0.01f)), 1, 4);
        const float inner = body - 6, gap = 1.5f, bar = (inner - 3 * gap) / 4;
        for (int i = 0; i < bars; ++i)
            Round(x + 3 + i * (bar + gap), top + 3, bar, height - 6, 0.8f, color);
        if (battery.charging) {
            // A bolt over the case, cut out of it with the canvas colour.
            const float cx = x + body / 2, cy = middle;
            ComPtr<ID2D1Factory> factory;
            target->GetFactory(&factory);
            ComPtr<ID2D1PathGeometry> bolt;
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(factory->CreatePathGeometry(&bolt)) && SUCCEEDED(bolt->Open(&sink))) {
                sink->BeginFigure(D2D1::Point2F(cx + 1.5f, cy - 7), D2D1_FIGURE_BEGIN_FILLED);
                const D2D1_POINT_2F points[] = {{cx - 3.5f, cy + 1}, {cx - 0.2f, cy + 1}, {cx - 1.5f, cy + 7},
                                                {cx + 3.5f, cy - 1}, {cx + 0.2f, cy - 1}};
                sink->AddLines(points, 5);
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                if (SUCCEEDED(sink->Close())) {
                    brush->SetColor(D2D1::ColorF(Palette::Canvas));
                    target->DrawGeometry(bolt.Get(), brush.Get(), 2.4f);
                    brush->SetColor(D2D1::ColorF(Palette::Text));
                    target->FillGeometry(bolt.Get(), brush.Get());
                }
            }
        }
    }
    static std::wstring TitlesCount(std::size_t count) {
        return I18n::Format(count == 1 ? T::TitlesCountOne : T::TitlesCountOther, {std::to_wstring(count)});
    }
    /// A tile: an entry, in the rail or in the collection.
    struct TileKey {
        std::size_t index{static_cast<std::size_t>(-1)};
        bool rail{};
        bool operator==(const TileKey&) const = default;
    };
    /// The focus moving to a tile: the one it leaves eases out while the new one eases in.
    void FocusTile(std::size_t index, bool rail, Tween::Clock::time_point now) {
        const TileKey key{index, rail};
        if (!rows_shown) {
            focused_tile = key;
            left_tile = {};
            focus_in.Snap(1);
            focus_out.Snap(0);
        } else if (key != focused_tile) {
            left_tile = focused_tile;
            focused_tile = key;
            focus_out.Snap(focus_in.Value(now));
            focus_out.Set(0, now);
            focus_in.Snap(0);
            focus_in.Set(1, now);
        }
    }
    float TileAmount(TileKey tile, Tween::Clock::time_point now) const {
        return tile == focused_tile ? focus_in.Value(now) : tile == left_tile ? focus_out.Value(now) : 0.0f;
    }
    /// The focused game, large: who makes it, its title, what is known about it, and its actions.
    void DrawHero(const LibraryView& view, const LibraryEntry& game, Tween::Clock::time_point now) {
        using namespace LibraryLayout;
        if (game.launch_path != hero_path) {
            hero_path = game.launch_path;
            hero.Snap(0);
            hero.Set(1, now);
        }
        const float shown = hero.Value(now);
        const float lift = (1 - shown) * 10;
        constexpr float width = 860;
        const unsigned lines = MeasureType(game.name, TypeRole::Hero) > width ? 2 : 1;
        const float title = 304 - 64.0f * lines + lift;
        std::wstring kicker{L"NINTENDO SWITCH"};
        if (!game.developer.empty()) kicker += L"  ·  " + Upper(game.developer);
        Type(kicker, TypeRole::Caps, Margin, title - 24, width, Palette::TextSecondary, shown);
        Type(game.name, TypeRole::Hero, Margin, title, width, Palette::Text, shown, TextAlign::Leading, lines);
        // Only what the game and the play history say; a chip that would not fit is left out.
        float x = Margin;
        const float y = 314 + lift;
        const auto chip = [&](std::wstring_view text, unsigned color = Palette::TextHint) {
            if (x + MeasureType(text, TypeRole::Label) + 24 > 1280 - Margin) return;
            x += Chip(text, x, y, color, shown) + 8;
        };
        if (!view.configuration.status.keys_ready) chip(Tr(T::ImportKeysFirst), Palette::Warning);
        if (!game.display_version.empty()) chip(L"v" + game.display_version);
        if (game.last_played > 0) {
            if (view.system.settings.track_play_time && game.play_seconds > 0)
                chip(FormatPlayTime(game.play_seconds));
            chip(I18n::Format(T::LastPlayed, {FormatLastPlayed(game.last_played, UnixNow(), LocalUtcOffset())}));
        }
        const auto extension = game.relative_path.extension().wstring();
        if (extension.size() > 1) chip(Upper(std::wstring_view{extension}.substr(1)));
        if (!game.source_name.empty()) chip(game.source_name);
        if (!game.pulse_saved.empty())
            chip(I18n::Format(T::PulseBadge, {game.pulse_saved}),
                 game.pulse_current ? Palette::Text : Palette::TextSecondary);
        const auto play = PromptKey(Navigation::Play);
        const auto menu = PromptKey(Navigation::Options);
        const float play_width = PillButton(Tr(T::Play), play.letters, play.color, Margin, PillTop, true, PillHeight);
        AddHit(Margin, PillTop, play_width, PillHeight, LibraryHit::Play);
        const float options_x = Margin + play_width + 14;
        const float options_width = PillButton(Tr(T::Options), menu.letters, menu.color, options_x, PillTop,
                                               false, PillHeight);
        AddHit(options_x, PillTop, options_width, PillHeight, LibraryHit::Options);
        if (!view.notice.empty()) {
            const float notice_x = options_x + options_width + 24;
            Type(view.notice, TypeRole::Body, notice_x, PillTop + 11, 1280 - Margin - notice_x, Palette::Warning);
        }
    }
    /// The rows of covers: the focused one where the hero ends, the rows above fading under it.
    void DrawRows(const LibraryView& view, Tween::Clock::time_point now) {
        using namespace LibraryLayout;
        const auto& entries = view.scan.entries;
        const std::size_t count = entries.size();
        const std::size_t rail = RailCount(entries);
        const Focus focus{view.selected, view.rail && view.selected < rail};
        const float settled = RowContentTop(RowOf(focus, rail), rail);
        if (rows_shown) scroll.Set(settled, now);
        else scroll.Snap(settled);
        FocusTile(focus.selected, focus.rail, now);
        rows_shown = true;
        const float offset = scroll.Value(now);
        const std::size_t rows = (rail ? 1 : 0) + (count + Columns - 1) / Columns;
        struct Lifted {
            const LibraryEntry* entry;
            float x, y, amount, alpha;
        };
        std::array<Lifted, 2> lifted{}; // The cover leaving focus, then the focused one.
        for (std::size_t row = 0; row < rows; ++row) {
            const float top = RowTop + RowContentTop(row, rail) - offset;
            if (top > 720 || top < RowTop - 2 * RowHeight) continue;
            const float alpha = RowAlpha(top);
            if (alpha <= 0) continue;
            const bool in_rail = rail && row == 0;
            const std::size_t first = in_rail ? 0 : (row - (rail ? 1 : 0)) * Columns;
            const std::size_t end = in_rail ? rail : std::min(count, first + Columns);
            if (in_rail || first == 0) {
                Type(Tr(in_rail ? T::RecentAndPinned : T::FullCollection), TypeRole::HeadlineSmall, Margin,
                     top - HeadingHeight, 700, Palette::Text, alpha);
                const auto kicker = in_rail ? Upper(TitlesCount(rail))
                                  : focus.rail ? TitlesCount(count)
                                               : std::to_wstring(focus.selected + 1) + L" / " + std::to_wstring(count);
                Type(kicker, in_rail ? TypeRole::Caps : TypeRole::Label, 1280 - Margin - 240,
                     top - HeadingHeight + 8, 240, Palette::TextSecondary, alpha, TextAlign::Trailing);
            }
            for (std::size_t i = first; i < end; ++i) {
                const float x = TileLeft(i - first);
                const TileKey tile{i, in_rail};
                const float amount = TileAmount(tile, now);
                if (amount > 0.001f) lifted[tile == focused_tile ? 1 : 0] = {&entries[i], x, top, amount, alpha};
                else DrawTile(view, entries[i], x, top, 0, alpha);
                // Rows fading under the hero do not take presses.
                if (alpha > 0.5f) AddHit(x, top, Tile, Tile + 44, in_rail ? LibraryHit::RailTile : LibraryHit::Tile, i);
            }
        }
        for (const auto& tile : lifted)
            if (tile.entry) DrawTile(view, *tile.entry, tile.x, tile.y, tile.amount, tile.alpha);
        // The last row's covers end under the prompts: say there is more down there.
        if (rows && RowTop + RowContentTop(rows - 1, rail) - offset + Tile > FooterTop)
            MoreBelow(1280 - Margin / 2, FooterTop - 20, 0.8f);
    }
    /// Rows settle at RowTop; above it they fade out before reaching the hero's actions.
    static float RowAlpha(float top) {
        return std::clamp((top - 330) / 144, 0.0f, 1.0f);
    }
    /// A cover, its title and its meta line; `amount` (0..1) of the way into focus: larger,
    /// lifted, ringed and with a brighter title.
    void DrawTile(const LibraryView& view, const LibraryEntry& entry, float x, float y, float amount, float alpha) {
        using LibraryLayout::Tile;
        const float size = Tile * (1 + 0.06f * amount);
        const float left = x + (Tile - size) / 2;
        const float top = y + (Tile - size) / 2 - 8 * amount;
        FocusGlow(left, top, size, size, 12, amount * alpha);
        Cover(entry, left, top, size, alpha);
        if (entry.pinned) {
            // A pin's head: a white dot in a graphite disc, at the top right.
            const float cx = left + size - 18, cy = top + 18;
            Round(cx - 10, cy - 10, 20, 20, 10, Palette::Graphite, 0.9f * alpha);
            Round(cx - 4, cy - 4, 8, 8, 4, Palette::Text, alpha);
        }
        const float text = y + Tile + 10 + 6 * amount;
        Type(entry.name, TypeRole::LabelLarge, x, text, Tile, amount > 0.5f ? Palette::Text : Palette::TextSecondary,
             alpha);
        std::wstring under = entry.display_version.empty() ? L"" : L"v" + entry.display_version;
        if (view.system.settings.track_play_time && entry.play_seconds >= 60) {
            if (!under.empty()) under += L" · ";
            under += FormatPlayTimeShort(entry.play_seconds);
        }
        if (!entry.pulse_saved.empty()) under += under.empty() ? L"Pulse" : L" · Pulse";
        if (!under.empty())
            Type(under, TypeRole::Label, x, text + 20, Tile, Palette::TextSecondary, alpha * (0.7f + 0.3f * amount));
    }
    /// The Library tab: the heading and the filter on one line, the filtered collection under them.
    void DrawShelf(const LibraryView& view, Tween::Clock::time_point now) {
        using namespace LibraryLayout;
        const auto& entries = view.scan.entries;
        static const std::vector<std::size_t> none;
        const auto& shelf = view.shelf ? *view.shelf : none;
        const bool import = HasImportTile(view.filter);
        const std::size_t count = shelf.size() + (import ? 1 : 0);
        Type(Tr(T::FullCollection), TypeRole::HeadlineLarge, Margin, ShelfHeadingTop - 6, 560, Palette::Text);
        const std::wstring titles = TitlesCount(shelf.size());
        Type(titles, TypeRole::Body, Margin, ShelfHeadingTop + 46, 400, Palette::TextSecondary);
        // Why a game did not start, as Home says next to its buttons.
        if (!view.notice.empty()) {
            const float notice_x = Margin + MeasureType(titles, TypeRole::Body) + 24;
            Type(view.notice, TypeRole::Body, notice_x, ShelfHeadingTop + 46, 1280 - Margin - notice_x, Palette::Warning);
        }
        const std::vector<std::wstring_view> filters{Tr(T::FilterAll),    Tr(T::FilterPlayed), Tr(T::FilterAlphabetical),
                                                     Tr(T::FilterPinned), Tr(T::FilterRecent), Tr(T::FilterPulse)};
        const auto active = static_cast<std::size_t>(view.filter);
        if (rows_shown) filter_slide.Set(static_cast<float>(active), now);
        else filter_slide.Snap(static_cast<float>(active));
        Segmented(filters, 1280 - Margin - SegmentedWidth(filters), FilterTop, FilterHeight, filter_slide.Value(now),
                  active, view.filter_focus, LibraryHit::Filter);
        const std::size_t focus = std::min(view.shelf_focus, count ? count - 1 : 0);
        const float settled = ShelfScroll(focus);
        if (rows_shown) scroll.Set(settled, now);
        else scroll.Snap(settled);
        // On the filter bar no cover is lifted.
        FocusTile(view.filter_focus ? static_cast<std::size_t>(-1) : focus, false, now);
        rows_shown = true;
        if (count == 0) {
            const auto message = view.filter == Filter::Pinned
                                     ? I18n::Format(T::FilterPinnedEmpty, {std::wstring{PromptKey(Navigation::Pin).letters}})
                                     : std::wstring{Tr(T::FilterEmpty)};
            Type(message, TypeRole::BodyLarge, Margin, ShelfTop + 20, 900, Palette::TextSecondary, 1,
                 TextAlign::Leading, 2);
            return;
        }
        const float offset = scroll.Value(now);
        struct Lifted {
            const LibraryEntry* entry;
            float x, y, amount, alpha;
        };
        std::array<Lifted, 2> lifted{}; // The cover leaving focus, then the focused one.
        for (std::size_t i = 0; i < count; ++i) {
            const float x = TileLeft(i % Columns);
            const float top = ShelfTop + static_cast<float>(i / Columns) * ShelfRowHeight - offset;
            if (top < ShelfTop - ShelfRowHeight || top > FooterTop) continue;
            // Rows fade out under the heading and into the prompts.
            const float alpha = std::clamp((top - (ShelfTop - 150)) / 150, 0.0f, 1.0f) *
                                std::clamp((FooterTop - 8 - top) / 130, 0.0f, 1.0f);
            if (alpha <= 0) continue;
            const TileKey tile{i, false};
            const float amount = TileAmount(tile, now);
            if (i == shelf.size()) DrawImportTile(x, top, amount, alpha);
            else if (amount > 0.001f) lifted[tile == focused_tile ? 1 : 0] = {&entries[shelf[i]], x, top, amount, alpha};
            else DrawTile(view, entries[shelf[i]], x, top, 0, alpha);
            if (alpha > 0.5f)
                AddHit(x, top, Tile, Tile + 44, i == shelf.size() ? LibraryHit::Import : LibraryHit::ShelfTile, i);
        }
        for (const auto& tile : lifted)
            if (tile.entry) DrawTile(view, *tile.entry, tile.x, tile.y, tile.amount, tile.alpha);
        // The last row's covers end under the prompts: say there is more down there.
        if (ShelfTop + static_cast<float>((count - 1) / Columns) * ShelfRowHeight - offset + Tile > FooterTop)
            MoreBelow(1280 - Margin / 2, FooterTop - 20, 0.8f);
    }
    /// The collection's last tile: opens the file manager to add games.
    void DrawImportTile(float x, float y, float amount, float alpha) {
        using LibraryLayout::Tile;
        const float size = Tile * (1 + 0.06f * amount);
        const float left = x + (Tile - size) / 2;
        const float top = y + (Tile - size) / 2 - 8 * amount;
        FocusGlow(left, top, size, size, 12, amount * alpha);
        Round(left, top, size, size, 12, Palette::Graphite, 0.55f * alpha);
        Outline(left + 0.5f, top + 0.5f, size - 1, size - 1, 11.5f, 0xffffff, 0.16f * alpha);
        const float cx = left + size / 2, cy = top + size / 2 - 8;
        Round(cx - 14, cy - 1.5f, 28, 3, 1.5f, Palette::Text, alpha);
        Round(cx - 1.5f, cy - 14, 3, 28, 1.5f, Palette::Text, alpha);
        Type(L"NSP · XCI", TypeRole::Caps, left, cy + 26, size, Palette::TextSecondary, alpha, TextAlign::Center);
        const float text = y + Tile + 10 + 6 * amount;
        Type(Tr(T::ImportTitle), TypeRole::LabelLarge, x, text, Tile,
             amount > 0.5f ? Palette::Text : Palette::TextSecondary, alpha);
        Type(Tr(T::ImportTitleHint), TypeRole::Label, x, text + 20, Tile, Palette::TextSecondary,
             alpha * (0.7f + 0.3f * amount));
    }
    /// What the tab's buttons do, along the bottom; the installed version at the right.
    void DrawFooter(const LibraryView& view) {
        using namespace LibraryLayout;
        const float y = FooterTop + 12;
        float x = Margin;
        const auto& entries = view.scan.entries;
        const bool game = !view.loading && view.selected < entries.size();
        // Only what a press does here: moving with the d-pad and the tabs' bumpers (shown on
        // the header) go without saying.
        if (view.tab == LibraryTab::Online) {
            DrawOnlineFooter(view, x, y);
            return;
        }
        if (view.tab == LibraryTab::Settings) {
            const auto& configuration = view.configuration;
            const bool change = view.system.open || view.graphics.open || view.controller_panel;
            // A section of the graphics page opens; only the rows inside it change.
            const bool sections = view.graphics.open && !view.graphics.cursor.section;
            x += ControlPrompt(Navigation::Play, Tr(change && !sections ? T::Change : T::Open), x, y);
            if (view.graphics.open) x += ControlPrompt(Navigation::Refresh, Tr(T::GraphicsReset), x, y);
            ControlPrompt(Navigation::Back, Tr(configuration.busy ? T::Cancel : T::Back), x, y);
            // The version is on the page's kicker; its notices take the corner.
            std::wstring notice;
            unsigned color = Palette::TextHint;
            if (configuration.busy && configuration.total == 0 && !configuration.notice.empty()) {
                notice = configuration.notice;
            } else if (configuration.busy) {
                notice = I18n::Format(T::Importing, {std::to_wstring(configuration.completed),
                                                     std::to_wstring(configuration.total)});
            } else if ((view.system.open || view.graphics.open) && !view.system.notice.empty()) {
                notice = view.system.notice;
            } else if (view.controller_panel && !view.panel.notice.empty()) {
                notice = view.panel.notice;
            } else if (!configuration.notice.empty()) {
                notice = configuration.notice;
                color = Palette::Warning;
            }
            Type(notice, TypeRole::Label, 1280 - Margin - 600, y + 8, 600, color, 1, TextAlign::Trailing);
            return;
        } else {
            const bool shelf = view.tab == LibraryTab::Library;
            const bool import = shelf && view.shelf && view.shelf_focus >= view.shelf->size();
            if (!(shelf && view.filter_focus)) {
                // On Home the hero's pills already show Play and Options with their buttons.
                if (import) x += ControlPrompt(Navigation::Play, Tr(T::Import), x, y);
                else if (game && shelf) x += ControlPrompt(Navigation::Play, Tr(T::Play), x, y);
                if (game && !import) {
                    if (shelf) x += ControlPrompt(Navigation::Options, Tr(T::Options), x, y);
                    x += ControlPrompt(Navigation::Pin, Tr(entries[view.selected].pinned ? T::Unpin : T::Pin), x, y);
                }
            }
            x += ControlPrompt(Navigation::Rescan, Tr(T::Refresh), x, y);
            ControlPrompt(Navigation::Back, Tr(shelf ? T::Back : T::Exit), x, y);
        }
        Type(version_text, TypeRole::Label, 1280 - Margin - 160, y + 8, 160, Palette::TextSecondary, 0.7f,
             TextAlign::Trailing);
    }
    void DrawControllerPanel(const LibraryView& view) {
        const auto& options = view.options;
        const auto& panel = view.panel;
        brush->SetColor(D2D1::ColorF(0, 0, 0, 0.72f));
        target->FillRectangle(D2D1::RectF(0, 0, 1280, 720), brush.Get());
        Round(620, 133, 586, 487, 24, Palette::Surface);
        Text(Tr(T::ControllerTitle), 658, 168, 34, Palette::Text, 490, 55, true);
        Text(Tr(T::ControllerSubtitle), 658, 227, 21, Palette::TextSecondary, 490);
        const auto active = SelectController(panel.devices, options.controller_id);
        const bool nintendo = active && panel.devices[*active].nintendo;
        const bool mapped = active && panel.devices[*active].bindings;
        for (unsigned row = 0; row < 4; ++row) {
            const float y = ControllerRowTop + row * ControllerRowHeight;
            Round(648, y, 530, 56, 14, row == view.controller_row ? Palette::RowActive : Palette::Row);
            const bool device = row == 0;
            const bool type = row == 1;
            const bool face = row == 2;
            Text(Tr(device ? T::ControllerDevice : type ? T::ControllerSeenAs :
                    face ? T::FaceButtons : T::DeadZone),
                 669, y + 2, 19, Palette::Text, 400, 28, true);
            if (device || type)
                Text(device ? L"v" : L"<  >", 1080, y + 2, 19, Palette::Text, 80, 28, true, false, false, true);
            std::wstring value;
            if (device) {
                const auto label = ControllerLabel(panel.devices, options.controller_id);
                value = options.controller_id.empty() ? I18n::Format(T::AutomaticValue, {label}) : label;
            } else if (type) {
                value = Tr(ControllerStyleText(options.style));
            } else if (face) {
                value = Tr(mapped ? T::FaceButtonsMapped : nintendo ? T::NintendoFaceButtons :
                           options.swap_face_buttons ? T::ByPosition : T::ByLetter);
            } else {
                value = std::to_wstring(static_cast<int>(options.deadzone * 100)) + L"%";
            }
            Text(value, 669, y + 28, 18, Palette::Accent, 460, 26);
        }
        Round(648, 510, 260, 34, 10, view.controller_row == 4 ? Palette::RowActive : Palette::Row);
        Text(std::wstring{Tr(T::SetUpKeyboard)} + L"   >", 662, 512, 17, Palette::Accent, 240, 30, true);
        Round(918, 510, 260, 34, 10, view.controller_row == 5 ? Palette::RowActive : Palette::Row);
        Text(std::wstring{Tr(T::SetUpPadMap)} + L"   >", 932, 512, 17, Palette::Accent, 240, 30, true);
        ControlPrompt(Navigation::Play, Tr(T::Change), 658, 551);
        ControlPrompt(Navigation::Back, Tr(T::Back), 1018, 551);
        if (!panel.notice.empty()) Text(panel.notice, 658, 594, 16, Palette::Accent, 515, 25);
        if (panel.expanded) DrawControllerChoices(view, false);
    }
    /// The controllers to choose from; `dim` darkens what is under it.
    void DrawControllerChoices(const LibraryView& view, bool dim) {
        const auto& panel = view.panel;
        if (dim) Round(0, 0, 1280, 720, 0, Palette::Canvas, 0.6f);
        {
            const size_t first = ControllerChoiceFirst(panel);
            const size_t count = panel.devices.size() + 2;
            const size_t end = std::min(count, first + ControllerVisibleChoices);
            Round(648, ControllerChoiceTop - 4, 530,
                  (end - first) * ControllerChoiceHeight + 8, 12, Palette::RowActive);
            for (size_t i = first; i < end; ++i) {
                const float y = ControllerChoiceTop + (i - first) * ControllerChoiceHeight;
                Round(652, y, 522, 40, 8, i == panel.choice ? Palette::RowActive : Palette::Row);
                const bool session = i >= 2 && panel.devices[i - 2].id.starts_with(L"session:");
                const bool supported = i < 2 || (bool(panel.devices[i - 2]) && !session);
                std::wstring label;
                if (i == 0) label = Tr(T::AutoFirstController);
                else if (i == 1) label = Tr(T::Keyboard);
                else label = panel.devices[i - 2].name + L" · " +
                    std::wstring{Tr(supported ? (panel.devices[i - 2].wireless ? T::Wireless : T::Usb) :
                                    session ? T::AutomaticOnly : T::NoCompatibleMapping)};
                Text(label, 665, y + 6, 18, supported ? Palette::Text : Palette::TextSecondary, 480, 30);
            }
            ScrollIndicator(1187, ControllerChoiceTop, ControllerVisibleChoices * ControllerChoiceHeight,
                            first, ControllerVisibleChoices, count);
        }
    }
    /// Built once: the editor draws it big, the picker's cards small.
    void BuildControllerShapes() {
        if (controller_outline) return;
        // One outline: the right half in curves from the top center, then the same way back mirrored.
        static constexpr std::array<D2D1_POINT_2F, 28> Half{{
            {0, 6}, {30, 6}, {55, 3}, {85, 3}, {115, 3}, {140, 10}, {155, 26}, {170, 42}, {176, 70}, {180, 100},
            {184, 135}, {192, 180}, {192, 222}, {192, 250}, {180, 272}, {160, 272}, {143, 272}, {132, 258},
            {122, 240}, {110, 218}, {98, 192}, {80, 180}, {68, 172}, {50, 170}, {35, 170}, {20, 170}, {10, 170},
            {0, 170}}};
        // The right side's: what the body doesn't cover shows above the shoulder.
        static constexpr std::array<D2D1_POINT_2F, 7> Bumper{{
            {50, 20}, {65, -6}, {100, -13}, {125, -10}, {145, -8}, {158, 8}, {158, 32}}};
        static constexpr std::array<D2D1_POINT_2F, 7> Trigger{{
            {62, 10}, {66, -12}, {85, -23}, {100, -23}, {115, -23}, {128, -14}, {132, 10}}};
        const auto at = [](D2D1_POINT_2F point, float side) {
            return D2D1::Point2F(360 + side * point.x, 272 + point.y);
        };
        ComPtr<ID2D1Factory> factory; target->GetFactory(&factory);
        const auto shoulder = [&](const auto& curve, float side, ComPtr<ID2D1PathGeometry>& geometry) {
            winrt::check_hresult(factory->CreatePathGeometry(&geometry));
            ComPtr<ID2D1GeometrySink> sink;
            winrt::check_hresult(geometry->Open(&sink));
            sink->BeginFigure(at(curve[0], side), D2D1_FIGURE_BEGIN_FILLED);
            for (size_t i = 1; i < curve.size(); i += 3)
                sink->AddBezier(D2D1::BezierSegment(at(curve[i], side), at(curve[i + 1], side), at(curve[i + 2], side)));
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            winrt::check_hresult(sink->Close());
        };
        shoulder(Bumper, -1, controller_shoulders[0]); shoulder(Bumper, 1, controller_shoulders[1]);
        shoulder(Trigger, -1, controller_shoulders[2]); shoulder(Trigger, 1, controller_shoulders[3]);
        winrt::check_hresult(factory->CreatePathGeometry(&controller_outline));
        ComPtr<ID2D1GeometrySink> sink;
        winrt::check_hresult(controller_outline->Open(&sink));
        sink->BeginFigure(at(Half[0], 1), D2D1_FIGURE_BEGIN_FILLED);
        for (size_t i = 1; i < Half.size(); i += 3)
            sink->AddBezier(D2D1::BezierSegment(at(Half[i], 1), at(Half[i + 1], 1), at(Half[i + 2], 1)));
        for (size_t i = Half.size() - 1; i >= 3; i -= 3)
            sink->AddBezier(D2D1::BezierSegment(at(Half[i - 1], -1), at(Half[i - 2], -1), at(Half[i - 3], -1)));
        sink->EndFigure(D2D1_FIGURE_END_CLOSED);
        winrt::check_hresult(sink->Close());
    }
    void DrawBindingClose() {
        const auto& close = BindingCloseButton;
        Round(close.x, close.y, close.w, close.h, 10, Palette::Graphite);
        brush->SetColor(D2D1::ColorF(Palette::TextHint));
        const float x = close.x + close.w / 2, y = close.y + close.h / 2;
        target->DrawLine(D2D1::Point2F(x - 7, y - 7), D2D1::Point2F(x + 7, y + 7), brush.Get(), 2);
        target->DrawLine(D2D1::Point2F(x + 7, y - 7), D2D1::Point2F(x - 7, y + 7), brush.Get(), 2);
    }
    /// The filled number that says which controller a screen is about.
    void DrawPadNumber(size_t number, float x, float y, float size, bool active) {
        Round(x, y, size, size, size / 2, active ? Palette::Accent : Palette::Graphite);
        Text(std::to_wstring(number), x, y, size * 0.5f, active ? Palette::OnAccent : Palette::Text, size, size, true, false, true);
    }
    /// A label in a pill, its right edge at `right`.
    void DrawCardChip(std::wstring_view label, float right, float y, unsigned fill, unsigned color) {
        const float width = MeasureText(label, 12, true) + 18;
        Round(right - width, y, width, 22, 11, fill);
        Text(label, right - width, y, 12, color, width, 22, true, false, true);
    }
    /// The same silhouette as the editor's, small; lit while its controller has an input held.
    void DrawCardSilhouette(float center_x, float center_y, float scale, bool lit) {
        BuildControllerShapes();
        D2D1_MATRIX_3X2_F base;
        target->GetTransform(&base);
        const auto place = D2D1::Matrix3x2F::Translation(-360, -396) * D2D1::Matrix3x2F::Scale(scale, scale) *
                           D2D1::Matrix3x2F::Translation(center_x, center_y);
        target->SetTransform(place * *D2D1::Matrix3x2F::ReinterpretBaseType(&base));
        const float edge = 1.5f / scale;
        const unsigned body = lit ? Palette::Accent : 0x2a2d32, part = lit ? Palette::OnAccent : 0x4d5157;
        brush->SetColor(D2D1::ColorF(lit ? Palette::TextHint : 0x3d4046));
        for (const auto& shape : controller_shoulders) target->FillGeometry(shape.Get(), brush.Get());
        brush->SetColor(D2D1::ColorF(body));
        target->FillGeometry(controller_outline.Get(), brush.Get());
        brush->SetColor(D2D1::ColorF(lit ? Palette::Accent : 0x4d5157));
        target->DrawGeometry(controller_outline.Get(), brush.Get(), edge);
        brush->SetColor(D2D1::ColorF(part));
        for (size_t i = 0; i < 6; ++i) {
            const auto tile = KeyboardDiagramTile(i);
            const float radius = i >= 4 ? tile.w / 2 - 6 : tile.w / 2 - 2;
            target->FillEllipse(D2D1::Ellipse(D2D1::Point2F(tile.x + tile.w / 2, tile.y + tile.h / 2), radius, radius), brush.Get());
        }
        target->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(291, 372, 311, 432), 4, 4), brush.Get());
        target->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(271, 392, 331, 412), 4, 4), brush.Get());
        target->SetTransform(base);
    }
    /// One card per controller; press something on any of them to see which card it is.
    void DrawPadPicker(const PadPicker& picker, std::wstring_view notice) {
        brush->SetColor(D2D1::ColorF(0, 0, 0, 0.86f));
        target->FillRectangle(D2D1::RectF(0, 0, 1280, 720), brush.Get());
        Round(80, 72, 1120, 616, 22, Palette::Surface);
        Text(Tr(T::PadPickerTitle), 120, 88, 28, Palette::Text, 960, 44, true);
        Text(Tr(T::PadPickerHint), 120, 132, 16, Palette::TextSecondary, 980, 28);
        DrawBindingClose();
        const size_t count = picker.cards.size();
        for (size_t i = 0; i < count; ++i) {
            const auto card = PadPickerCardFor(i, count);
            const auto& device = picker.cards[i];
            const bool focused = i == picker.selected, lit = picker.lit[i];
            Round(card.x, card.y, card.w, card.h, 16, focused ? Palette::RowActive : Palette::Row);
            if (focused) Outline(card.x + 1, card.y + 1, card.w - 2, card.h - 2, 15, Palette::Accent, 1, 2);
            const float badge = card.h > 250 ? 44.0f : 34.0f;
            DrawPadNumber(i + 1, card.x + 14, card.y + 14, badge, focused);
            if (device.id == picker.primary_id)
                DrawCardChip(Tr(T::PadPrimary), card.x + card.w - 14, card.y + 20, Palette::Graphite, Palette::TextHint);
            // Below the number's row, so the silhouette never covers it.
            const float top = card.y + 20 + badge, bottom = card.y + card.h - 72;
            const float scale = std::min((bottom - top) / 300.0f, (card.w - 80) / 390.0f);
            DrawCardSilhouette(card.x + card.w / 2, (top + bottom) / 2, scale, lit);
            Text(device.name, card.x + 16, card.y + card.h - 64, 16, Palette::Text, card.w - 32, 26, true);
            Text(Tr(device.wireless ? T::Wireless : T::Usb), card.x + 16, card.y + card.h - 34, 13, Palette::TextSecondary, card.w - 130, 22);
            DrawCardChip(Tr(device.custom_mapping ? T::PadCustomMapping : T::PadDefaultMapping),
                         card.x + card.w - 14, card.y + card.h - 34,
                         device.custom_mapping ? Palette::Accent : Palette::Graphite,
                         device.custom_mapping ? Palette::OnAccent : Palette::TextSecondary);
        }
        if (!notice.empty()) Text(notice, 120, 614, 14, Palette::Text, 1040, 24, true);
        Round(120, 644, 1040, 1, 0, Palette::Graphite);
        if (prompt_family == PromptFamily::Keyboard) {
            Text(Tr(T::KeyboardPickerHelp), 120, 654, 14, Palette::TextSecondary, 1040, 24);
            return;
        }
        ControlPrompt(Navigation::Play, Tr(T::PromptConfigure), 120, 650);
        const auto back = Tr(T::Back);
        ControlPrompt(Navigation::Back, back, 1160 - PromptWidth(Navigation::Back, back) + 28, 650);
    }
    /// The keyboard's and the controller's: `number` is the card it came from (0: none), `bound` names
    /// what drives an action and `missing` marks what leaving would stop at.
    void DrawBindingEditor(const BindingEditor& editor, size_t number, std::wstring_view title, std::wstring_view subtitle,
                           T press, T waiting, T back, const auto& bound, const auto& missing) {
        BuildControllerShapes();
        brush->SetColor(D2D1::ColorF(0, 0, 0, 0.86f));
        target->FillRectangle(D2D1::RectF(0, 0, 1280, 720), brush.Get());
        Round(80, 72, 1120, 616, 22, Palette::Surface);
        const float title_x = number ? 190.0f : 120.0f;
        if (number) DrawPadNumber(number, 120, 92, 56, true);
        Text(title, title_x, 86, 28, Palette::Text, 900, 44, true);
        Text(subtitle, title_x, 130, 16, Palette::TextSecondary, 900, 28);
        DrawBindingClose();
        Round(120, 196, 480, 360, 16, Palette::Row);
        const size_t action = editor.selected;
        constexpr unsigned BodyFill = 0x2a2d32, BodyEdge = 0x4d5157, PartFill = 0x3d4046;
        // Behind the body, so only their tops show: the triggers, then the bumpers over them.
        for (const size_t i : {size_t{8}, size_t{9}, size_t{6}, size_t{7}}) {
            const auto& shape = controller_shoulders[i - 6];
            brush->SetColor(D2D1::ColorF(action == i ? Palette::Accent : i < 8 ? PartFill : BodyFill));
            target->FillGeometry(shape.Get(), brush.Get());
            brush->SetColor(D2D1::ColorF(BodyEdge)); target->DrawGeometry(shape.Get(), brush.Get(), 1.2f);
        }
        brush->SetColor(D2D1::ColorF(BodyFill)); target->FillGeometry(controller_outline.Get(), brush.Get());
        brush->SetColor(D2D1::ColorF(BodyEdge)); target->DrawGeometry(controller_outline.Get(), brush.Get(), 1.5f);
        for (const size_t i : {size_t{8}, size_t{9}}) {
            const auto tile = KeyboardDiagramTile(i);
            Text(i == 8 ? L"ZL" : L"ZR", tile.x, tile.y, 11, action == i ? Palette::OnAccent : Palette::TextHint,
                 tile.w, tile.h, true, false, true);
        }
        for (const size_t i : {size_t{6}, size_t{7}}) {
            const auto tile = KeyboardDiagramTile(i);
            Text(i == 6 ? L"L" : L"R", tile.x, tile.y, 12, action == i ? Palette::OnAccent : Palette::TextHint,
                 tile.w, tile.h, true, false, true);
        }
        auto circle = [&](float x, float y, float radius, const wchar_t* label, bool active, float font, unsigned fill) {
            const auto shape = D2D1::Ellipse(D2D1::Point2F(x, y), radius, radius);
            brush->SetColor(D2D1::ColorF(active ? Palette::Accent : fill)); target->FillEllipse(shape, brush.Get());
            brush->SetColor(D2D1::ColorF(active ? Palette::Text : BodyEdge)); target->DrawEllipse(shape, brush.Get(), 1.2f);
            Text(label, x - radius, y - radius, font, active ? Palette::OnAccent : Palette::TextHint,
                 radius * 2, radius * 2, true, false, true);
        };
        // The diagram's tiles are its hit areas: each part is drawn on its own.
        auto button = [&](size_t i, const wchar_t* label, float font) {
            const auto tile = KeyboardDiagramTile(i);
            circle(tile.x + tile.w / 2, tile.y + tile.h / 2, tile.w / 2, label, action == i, font, Palette::Row);
        };
        auto stick = [&](size_t i, const wchar_t* label, bool active) {
            const auto tile = KeyboardDiagramTile(i);
            const float x = tile.x + tile.w / 2, y = tile.y + tile.h / 2;
            circle(x, y, tile.w / 2, L"", active, 12, Palette::Row);
            circle(x, y, tile.w / 2 - 9, label, false, 12, PartFill);
        };
        stick(4, L"L3", action == 4 || (action >= 20 && action < 24));
        stick(5, L"R3", action == 5 || (action >= 24 && action < KeyboardActionCount));
        button(0, L"A", 15); button(1, L"B", 15); button(2, L"X", 15); button(3, L"Y", 15);
        Round(291, 372, 20, 60, 4, Palette::Row); Round(271, 392, 60, 20, 4, Palette::Row);
        // Left, up, right, down: an arrowhead on each arm.
        static constexpr std::array<D2D1_POINT_2F, 4> Arms{{{-1, 0}, {0, -1}, {1, 0}, {0, 1}}};
        for (size_t i = 12; i <= 15; ++i) {
            const auto tile = KeyboardDiagramTile(i);
            if (action == i) Round(tile.x, tile.y, tile.w, tile.h, 4, Palette::Accent);
            const auto arm = Arms[i - 12];
            const float x = tile.x + tile.w / 2, y = tile.y + tile.h / 2;
            const auto tip = D2D1::Point2F(x + arm.x * 3, y + arm.y * 3);
            brush->SetColor(D2D1::ColorF(action == i ? Palette::OnAccent : Palette::TextSecondary));
            target->DrawLine(tip, D2D1::Point2F(x - arm.x + arm.y * 3, y - arm.y + arm.x * 3), brush.Get(), 1.4f);
            target->DrawLine(tip, D2D1::Point2F(x - arm.x - arm.y * 3, y - arm.y - arm.x * 3), brush.Get(), 1.4f);
        }
        button(11, L"-", 14); button(10, L"+", 14);
        button(18, L"", 12);
        const auto home = KeyboardDiagramTile(18);
        const float home_x = home.x + 9, home_y = home.y + 9;
        brush->SetColor(D2D1::ColorF(action == 18 ? Palette::OnAccent : Palette::TextHint));
        target->DrawLine(D2D1::Point2F(home_x - 5, home_y), D2D1::Point2F(home_x, home_y - 4), brush.Get(), 1.4f);
        target->DrawLine(D2D1::Point2F(home_x, home_y - 4), D2D1::Point2F(home_x + 5, home_y), brush.Get(), 1.4f);
        target->DrawRectangle(D2D1::RectF(home_x - 3, home_y, home_x + 3, home_y + 5), brush.Get(), 1.2f);
        const auto capture = KeyboardDiagramTile(19);
        Round(capture.x, capture.y, capture.w, capture.h, 3, action == 19 ? Palette::Accent : Palette::Row);
        brush->SetColor(D2D1::ColorF(action == 19 ? Palette::OnAccent : Palette::TextSecondary));
        target->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(capture.x + 8, capture.y + 8), 4, 4), brush.Get(), 1.2f);
        Round(120, 564, 480, 67, 12, editor.capturing ? Palette::Accent : Palette::RowActive);
        Text(Tr(T::SelectedBinding), 140, 574, 11, editor.capturing ? Palette::OnAccent : Palette::TextSecondary, 300, 19, true);
        Text(KeyboardActionName(action), 140, 594, 20, editor.capturing ? Palette::OnAccent : Palette::Text, 285, 30, true);
        Round(436, 579, 142, 38, 8, editor.capturing ? Palette::Canvas : Palette::Row);
        const std::wstring bound_now = editor.capturing ? std::wstring{Tr(press)} : bound(action);
        // A combination's name can be long for this box.
        Text(bound_now, 436, 579, bound_now.size() > 14 ? 11.0f : 16.0f, Palette::Accent, 142, 38, true, false, true);
        // The categories are one solid bar with the current one lit: nothing like the tiles below it.
        const std::array<std::wstring_view, 4> pages{Tr(T::KeyPageButtons), Tr(T::KeyPageSystem), Tr(T::KeyPageSticks), Tr(T::KeyPageHub)};
        const auto& bar = BindingTabBar;
        Round(bar.x, bar.y, bar.w, bar.h, bar.h / 2, Palette::Canvas);
        if (prompt_family != PromptFamily::Keyboard) {
            const bool xbox = prompt_family == PromptFamily::Xbox;
            Text(xbox ? L"LB" : L"L", bar.x, bar.y, 13, Palette::TextSecondary, 48, bar.h, true, false, true);
            Text(xbox ? L"RB" : L"R", bar.x + bar.w - 48, bar.y, 13, Palette::TextSecondary, 48, bar.h, true, false, true);
        }
        for (unsigned page = 0; page < editor.page_count; ++page) {
            const auto tab = BindingTabFor(editor, page);
            if (page == editor.page) Round(tab.x, tab.y, tab.w, tab.h, tab.h / 2, Palette::Accent);
            Text(pages[page], tab.x, tab.y, 14, page == editor.page ? Palette::OnAccent : Palette::TextSecondary,
                 tab.w, tab.h, true, false, true);
        }
        if (action == MenuShortcutAction) Text(Tr(T::MenuShortcutHelp), 649, 318, 15, Palette::TextSecondary, 486, 240, false, true);
        // The tile being edited is the brightest thing here; one the mapping can't do without shows it.
        const auto draw_tile = [&](size_t i) {
            const auto tile = KeyboardTileFor(i);
            const bool active = i == action;
            const float value_width = tile.w - 165;
            Round(tile.x, tile.y, tile.w, tile.h, 9, active ? Palette::Accent : Palette::Row);
            Text(KeyboardActionName(i), tile.x + 14, tile.y, 15, active ? Palette::OnAccent : Palette::TextHint, 136, tile.h, active, false, true);
            Round(tile.x + 153, tile.y + 9, value_width, 27, 6, active ? Palette::Canvas : Palette::Graphite);
            Text(active && editor.capturing ? std::wstring{L"..."} : bound(i), tile.x + 153, tile.y + 9, 14,
                 missing(i) ? Palette::Warning : active ? Palette::Accent : Palette::Text, value_width, 27, true, false, true);
        };
        for (const size_t i : KeyboardPageActions(editor.page)) {
            if (i != action) draw_tile(i);
        }
        // Waiting for an input: only the tile that gets it stays lit.
        if (editor.capturing) Round(635, 196, 514, 441, 12, Palette::Surface, 0.6f);
        if (KeyboardPageFor(action) == editor.page) draw_tile(action);
        const auto command = [&](const KeyboardTile& where, std::wstring_view label) {
            Round(where.x, where.y, where.w, where.h, 8, Palette::Graphite);
            Text(label, where.x, where.y, 15, Palette::TextHint, where.w, where.h, false, false, true);
        };
        command(BindingClearButton, Tr(T::ClearBinding));
        command(BindingRestoreButton, Tr(T::RestoreDefaults));
        if (!editor.notice.empty()) Text(editor.notice, 984, 592, 13, Palette::Text, 176, 44, true, true);
        Round(120, 644, 1040, 1, 0, Palette::Graphite);
        if (editor.capturing) {
            Text(Tr(waiting), 120, 654, 15, Palette::Text, 1040, 24, true);
        } else if (prompt_family == PromptFamily::Keyboard) {
            Text(Tr(T::KeyboardHelp), 120, 654, 14, Palette::TextSecondary, 1040, 24);
        } else {
            float x = 120;
            x += ControlPrompt(Navigation::Play, Tr(T::PromptAssign), x, 650);
            x += ControlPrompt(Navigation::Tabs, Tr(T::PromptCategory), x, 650);
            x += ControlPrompt(Navigation::AddFolder, Tr(T::PromptClear), x, 650);
            ControlPrompt(Navigation::Refresh, Tr(T::PromptRestore), x, 650);
            const auto leave = Tr(back);
            ControlPrompt(Navigation::Back, leave, 1160 - PromptWidth(Navigation::Back, leave) + 28, 650);
        }
    }
    ComPtr<ID2D1Bitmap1> LoadAssetBitmap(const std::filesystem::path& relative) {
        ComPtr<ID2D1Bitmap1> bitmap;
        if (asset_root.empty()) return bitmap;
        try {
            ComPtr<IWICBitmapDecoder> decoder;
            const auto path = asset_root / relative;
            winrt::check_hresult(wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                WICDecodeMetadataCacheOnDemand, &decoder));
            ComPtr<IWICBitmapFrameDecode> frame;
            winrt::check_hresult(decoder->GetFrame(0, &frame));
            ComPtr<IWICFormatConverter> converter;
            winrt::check_hresult(wic->CreateFormatConverter(&converter));
            winrt::check_hresult(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA,
                WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom));
            winrt::check_hresult(target->CreateBitmapFromWicBitmap(converter.Get(), nullptr, &bitmap));
        } catch (const winrt::hresult_error&) {}
        return bitmap;
    }
    enum class PromptFamily : unsigned { Keyboard, Xbox, Nintendo };
    /// Space is Y on a pad; it has no packaged glyph and is drawn natively like AddFolder (X).
    /// The first five have packaged glyphs; the others are drawn natively (UiPainter::ButtonGlyph).
    /// Pin and Rescan are the library's Y and X (Refresh and AddFolder elsewhere).
    enum class Navigation : unsigned { Play, Explore, Settings, Options, Back, AddFolder, Space, Refresh, Tabs, Pin, Rescan,
                                       Triggers }; ///< Triggers: LT/RT (PgUp/PgDn), a page's own views.
    using ConfigurationIcon = UiIcon;
    /// One row of a settings category, as the right side of the Settings tab shows it.
    struct SettingsRow {
        enum class Kind { Open, Choice, Toggle, Segments, Value } kind{};
        std::wstring title, hint, value;
        bool on{};                          ///< Toggle.
        std::vector<std::wstring> segments; ///< Segments, with `on_segment` the chosen one.
        std::size_t on_segment{};
        bool warning{};                     ///< The value needs the player's attention.
    };
    /// The category the Settings tab shows: the open one, or the focused one in the list.
    static std::size_t SettingsCategory(const LibraryView& view) {
        if (view.system.open) return HomeSystem;
        if (view.graphics.open) return HomeGraphics;
        if (view.configuration.files) return HomeFiles;
        if (view.controller_panel) return HomeControllers;
        return std::min<std::size_t>(view.configuration.selected, HomeRowCount - 1);
    }
    std::vector<SettingsRow> SettingsRows(const LibraryView& view, std::size_t category) {
        using Kind = SettingsRow::Kind;
        std::vector<SettingsRow> rows;
        if (category == HomeSystem && view.system.stats_open) {
            // Performance statistics' own rows (system_page.h).
            const auto& settings = view.system.settings;
            for (const StatsRow row : StatsRows(settings.stats)) {
                SettingsRow item{Kind::Toggle, std::wstring{Tr(StatsRowTitle(row))}, StatsRowHint(settings, row),
                                 StatsRowValue(settings, row)};
                if (row == StatsRow::Profile || row == StatsRow::TextSize) item.kind = Kind::Choice;
                else item.on = StatsRowOn(settings, row);
                rows.push_back(std::move(item));
            }
        } else if (category == HomeSystem) {
            for (std::size_t i = 0; i < SystemPage::RowCount; ++i) {
                const auto row = static_cast<SystemPage::Row>(i);
                const auto& settings = view.system.settings;
                SettingsRow item{Kind::Choice, std::wstring{Tr(SystemRowTitle(row))},
                                 std::wstring{Tr(SystemRowHint(row))}, SystemRowValue(view.system, row)};
                switch (row) {
                case SystemPage::UserName: item.kind = Kind::Open; break;
                case SystemPage::Updates: item.kind = Kind::Open; break;
                case SystemPage::ClearCache: item.kind = Kind::Open; break;
                case SystemPage::MiiEditor: item.kind = Kind::Open; break;
                case SystemPage::SurroundSound: item.kind = Kind::Toggle; item.on = settings.surround_sound; break;
                case SystemPage::AdultMods: item.kind = Kind::Toggle; item.on = settings.show_adult_mods; break;
                case SystemPage::PerformanceStats: item.kind = Kind::Open; break;
                case SystemPage::PulseSessions: item.kind = Kind::Toggle; item.on = settings.pulse_sessions; break;
                case SystemPage::PlayTime: item.kind = Kind::Toggle; item.on = settings.track_play_time; break;
                case SystemPage::OfflineMode: item.kind = Kind::Toggle; item.on = settings.offline_mode; break;
                case SystemPage::UsbGames: item.kind = Kind::Toggle; item.on = settings.find_usb_games; break;
                default: break;
                }
                rows.push_back(std::move(item));
            }
        } else if (category == HomeGraphics) {
            // The sections, or the open one's rows (graphics_page.h).
            const auto section = view.graphics.open ? view.graphics.cursor.section : std::nullopt;
            if (!section) {
                for (const GraphicsSection entry : GraphicsSections(false))
                    rows.push_back({Kind::Open, std::wstring{Tr(GraphicsSectionTitle(entry))},
                                    std::wstring{Tr(GraphicsSectionHint(entry))}, {}});
                return rows;
            }
            for (const GraphicsRow row : GraphicsSectionRows(*section, false)) {
                const auto& settings = view.graphics.settings;
                SettingsRow item{Kind::Choice, std::wstring{Tr(GraphicsRowTitle(row))}, GraphicsRowHint(row),
                                 GraphicsRowValue(settings, row)};
                if (row == GraphicsRow::FrameGen) { item.kind = Kind::Toggle; item.on = settings.frame_gen; }
                if (row == GraphicsRow::AsyncRecord) { item.kind = Kind::Toggle; item.on = settings.async_record; }
                if (row == GraphicsRow::CpuWriteQueue) { item.kind = Kind::Toggle; item.on = settings.cpu_write_queue; }
                if (row == GraphicsRow::GpuFastPaths) { item.kind = Kind::Toggle; item.on = settings.gpu_fast_paths; }
                if (row == GraphicsRow::FixedCoreMap) { item.kind = Kind::Toggle; item.on = settings.fixed_core_map; }
                rows.push_back(std::move(item));
            }
        } else if (category == HomeControllers) {
            if (view.controller_section == 0) {
                // As the controller panel: device, type, A/B/X/Y, dead zone, keyboard, controller mapping,
                // then the entries of the sections.
                const auto& options = view.options;
                const auto& panel = view.panel;
                const auto label = ControllerLabel(panel.devices, options.controller_id);
                rows.push_back({Kind::Open, std::wstring{Tr(T::ControllerDevice)}, {},
                                options.controller_id.empty() ? I18n::Format(T::AutomaticValue, {label}) : label});
                rows.push_back({Kind::Choice, std::wstring{Tr(T::ControllerSeenAs)}, {},
                                std::wstring{Tr(ControllerStyleText(options.style))}});
                const auto active = SelectController(panel.devices, options.controller_id);
                if (active && panel.devices[*active].bindings) {
                    rows.push_back({Kind::Value, std::wstring{Tr(T::FaceButtons)}, {},
                                    std::wstring{Tr(T::FaceButtonsMapped)}});
                } else if (active && panel.devices[*active].nintendo) {
                    rows.push_back({Kind::Value, std::wstring{Tr(T::FaceButtons)}, {},
                                    std::wstring{Tr(T::NintendoFaceButtons)}});
                } else {
                    SettingsRow face{Kind::Segments, std::wstring{Tr(T::FaceButtons)}};
                    face.segments = {std::wstring{Tr(T::ByLetter)}, std::wstring{Tr(T::ByPosition)}};
                    face.on_segment = options.swap_face_buttons ? 1 : 0;
                    rows.push_back(std::move(face));
                }
                // The dead zone's three steps (library_session_pages.cpp, Zone).
                SettingsRow zone{Kind::Segments, std::wstring{Tr(T::DeadZone)}};
                zone.segments = {L"8%", L"12%", L"18%"};
                zone.on_segment = options.deadzone < 0.10f ? 0 : options.deadzone < 0.15f ? 1 : 2;
                rows.push_back(std::move(zone));
                rows.push_back({Kind::Open, std::wstring{Tr(T::SetUpKeyboard)}});
                rows.push_back({Kind::Open, std::wstring{Tr(T::SetUpPadMap)}});
            }
            // The sections' entries on the main page, or one section's rows (controller_sections.h);
            // every section but the gyro's can also be a game's own from its in-game menu.
            const auto& options = view.options;
            const auto& stick = options.right_stick;
            const bool mouse = MousePresent();
            const auto mouse_use = MouseUseOf(options.motion_source, stick.mouse);
            const auto percent = [](int value) { return std::to_wstring(value) + L"%"; };
            const auto toggle = [&](T title, bool on) {
                SettingsRow row{Kind::Toggle, std::wstring{Tr(title)}};
                row.on = on;
                row.value = std::wstring{Tr(on ? T::Yes : T::No)};
                rows.push_back(std::move(row));
            };
            const auto choice = [&](T title, std::wstring value) {
                rows.push_back({Kind::Choice, std::wstring{Tr(title)}, {}, std::move(value)});
            };
            switch (view.controller_section) {
            case 0: {
                // The sections' entries, each with what it holds now.
                std::wstring right = percent(stick.stick_sensitivity);
                if (stick.invert_x) right += L" · " + std::wstring{Tr(T::InvertedXShort)};
                if (stick.invert_y) right += L" · " + std::wstring{Tr(T::InvertedYShort)};
                rows.push_back({Kind::Open, std::wstring{Tr(T::RightStickPage)}, {}, std::move(right)});
                rows.push_back({Kind::Open, std::wstring{Tr(T::MousePage)},
                                mouse ? std::wstring{} : std::wstring{Tr(T::MouseNotConnected)},
                                std::wstring{Tr(MouseUseName(mouse_use))}});
                rows.push_back({Kind::Open, std::wstring{Tr(T::RumbleRow)}, {},
                                options.rumble.on ? percent(options.rumble.strength) : std::wstring{Tr(T::No)}});
                rows.push_back({Kind::Open, std::wstring{Tr(T::GyroPage)}, std::wstring{Tr(T::GyroTurnOnInGame)},
                                GyroSourceName(options.motion_source)});
                rows.push_back({Kind::Open, std::wstring{Tr(T::DsuPage)}, {}, DsuSummaryText(DsuClient::Status())});
                break;
            }
            case SectionDsu: {
                // Search and Add, then each server with its pads under it (controller_sections.h).
                const DsuStatus dsu = DsuClient::Status();
                rows.push_back({Kind::Open, std::wstring{Tr(T::DsuSearchRow)}, DsuSearchHint(dsu), DsuSearchValue(dsu)});
                rows.push_back({Kind::Open, std::wstring{Tr(T::DsuAddRow)}, std::wstring{Tr(T::DsuAddHint)}});
                for (const DsuRowRef& ref : DsuRows(dsu)) {
                    const DsuServerStatus& server = dsu.servers[ref.server];
                    if (!ref.pad) {
                        SettingsRow row{Kind::Value, server.address, DsuServerHint(server), DsuServerStateText(server)};
                        row.warning = server.state == DsuServerState::Lost;
                        rows.push_back(std::move(row));
                        continue;
                    }
                    const DsuPadStatus& pad = server.pads[*ref.pad];
                    rows.push_back({Kind::Choice, L"    " + DsuPadName(pad), DsuPadHint(pad), DsuAssignText(pad)});
                }
                break;
            }
            case SectionRightStick:
                toggle(T::RightStickInvertX, stick.invert_x);
                toggle(T::RightStickInvertY, stick.invert_y);
                choice(T::RightStickSensitivity, percent(stick.stick_sensitivity));
                break;
            case SectionMouse: {
                SettingsRow use{Kind::Segments, std::wstring{Tr(T::MouseUseTitle)},
                                std::wstring{!mouse ? Tr(T::MouseNotConnected) :
                                             mouse_use == MouseUse::Gyro ? Tr(T::MouseUseGyroHint) : std::wstring_view{}}};
                use.segments = {std::wstring{Tr(T::MouseUseOff)}, std::wstring{Tr(T::GyroStickRight)},
                                std::wstring{Tr(T::GyroPage)}};
                use.on_segment = static_cast<std::size_t>(mouse_use);
                rows.push_back(std::move(use));
                choice(T::MouseSensitivity, percent(stick.mouse_sensitivity));
                break;
            }
            case SectionRumble:
                toggle(T::RumbleRow, options.rumble.on);
                rows.back().hint = std::wstring{Tr(T::RumbleHint)};
                choice(T::RumbleStrengthRow, percent(options.rumble.strength));
                break;
            default: {
                const bool mouse_gyro = options.motion_source == MotionSource::Mouse;
                const bool phone_gyro = options.motion_source == MotionSource::Phone;
                SettingsRow source{Kind::Segments, std::wstring{Tr(T::GyroStickRow)},
                                   std::wstring{Tr(phone_gyro  ? T::GyroSourcePhoneHint :
                                                   !mouse_gyro ? T::GyroStickHint :
                                                   mouse ? T::GyroSourceMouseHint : T::MouseNotConnected)}};
                source.segments = {std::wstring{Tr(T::GyroStickRight)}, std::wstring{Tr(T::GyroStickLeft)},
                                   std::wstring{Tr(T::MousePage)}, std::wstring{Tr(T::GyroPhone)}};
                source.on_segment = static_cast<std::size_t>(options.motion_source);
                rows.push_back(std::move(source));
                if (phone_gyro) {
                    // Which DSU pad moves it, live.
                    const DsuStatus dsu = DsuClient::Status();
                    rows.push_back({Kind::Choice, std::wstring{Tr(T::GyroDsuPadRow)}, GyroDsuPadHint(dsu),
                                    GyroDsuPadText(dsu)});
                    break;
                }
                rows.push_back({Kind::Choice, std::wstring{Tr(T::GyroShakeRow)}, std::wstring{Tr(T::GyroShakeHint)},
                                ShakeButtonName(options.motion_shake, options.motion_source)});
                if (mouse_gyro) choice(T::MouseSensitivity, percent(stick.mouse_sensitivity));
                break;
            }
            }
        } else {
            const auto& status = view.configuration.status;
            rows.push_back({Kind::Open, std::wstring{Tr(T::AddGamesFolder)}});
            SettingsRow keys{Kind::Open, std::wstring{Tr(T::ImportKeys)}, {}, KeysValue(status)};
            keys.warning = !status.keys_ready;
            rows.push_back(std::move(keys));
            rows.push_back({Kind::Open, std::wstring{Tr(T::ImportFirmware)}, {}, FirmwareValue(status)});
            rows.push_back({Kind::Open, std::wstring{Tr(T::ContentUpdates)}});
            rows.push_back({Kind::Open, std::wstring{Tr(T::ContentDlc)}});
            rows.push_back({Kind::Open, std::wstring{Tr(T::AddNetworkFolder)}, std::wstring{Tr(T::AddNetworkFolderHint)}});
            const auto& network = view.configuration.network;
            rows.push_back({Kind::Open, std::wstring{Tr(T::NetworkConnection)},
                network.running ? std::wstring{winrt::to_hstring(network.url)} : std::wstring{Tr(T::NetworkStopped)},
                std::wstring{Tr(network.running ? T::Open : T::NetworkStart)}});
            const auto& addresses = view.configuration.network_addresses;
            const auto adapter = view.configuration.network_selected;
            // A 169.254 address means the router gave none: phones cannot reach it, so it warns.
            const bool link_local = !addresses.empty() && addresses[adapter].link_local;
            SettingsRow address{Kind::Open, std::wstring{Tr(T::NetworkAdapter)},
                addresses.empty() ? std::wstring{Tr(T::NetworkUnavailable)} :
                    std::wstring{winrt::to_hstring(addresses[adapter].name)} +
                    (link_local ? L" · " + std::wstring{Tr(T::NetworkLinkLocal)} : std::wstring{}),
                addresses.empty() ? std::wstring{} : std::wstring{winrt::to_hstring(addresses[adapter].ipv4)}};
            address.warning = addresses.empty() || link_local;
            rows.push_back(std::move(address));
            rows.push_back({Kind::Open, std::wstring{Tr(T::NetworkCode)},
                std::wstring{Tr(!network.running ? T::NetworkStopped : network.paired ? T::NetworkPaired :
                    network.code_expired ? T::NetworkCodeExpired : T::NetworkCodeHint)},
                network.running && !network.code_expired ? std::wstring{winrt::to_hstring(network.code)} : std::wstring{L"—"}});
            for (const auto& source : status.sources)
                rows.push_back({Kind::Open, I18n::Format(T::RemoveFolder, {source.name})});
        }
        return rows;
    }
    static constexpr float SettingsListX = LibraryLayout::Margin, SettingsListWidth = 360;
    static constexpr float SettingsListTop = 132, SettingsListStride = 66, SettingsListHeight = 58;
    static constexpr float SettingsPaneX = SettingsListX + SettingsListWidth + 40;
    static constexpr float SettingsPaneWidth = 1280 - LibraryLayout::Margin - SettingsPaneX;
    static constexpr float SettingsRowsTop = 226, SettingsRowStride = 58, SettingsRowHeight = 52;
    static constexpr std::size_t SettingsVisibleRows = 7;
    /// The code spaced out so it reads at a distance, as the browser asks for it.
    static std::wstring PortalDigits(const std::string& code) {
        std::wstring digits;
        for (const char c : code) { if (!digits.empty()) digits += L"  "; digits += static_cast<wchar_t>(c); }
        return digits;
    }
    /// The portal screen, laid out like the update page: the address and the code in the card at
    /// the left, the two actions as rows at the right with the focused one explained underneath.
    void DrawNetworkConnection(const ConfigurationPanel& configuration) {
        using namespace LibraryLayout;
        const auto& network = configuration.network;
        Type(Tr(T::NetworkConnection), TypeRole::HeadlineLarge, Margin, 40, 700, Palette::Text);
        constexpr float card_x = Margin, card_y = 112, card_w = 660, card_h = 330, inner = card_x + 28, inner_w = card_w - 56;
        Card(card_x, card_y, card_w, card_h);
        Type(Upper(Tr(T::UpdateGuideAddress)), TypeRole::Caps, inner, card_y + 24, inner_w, Palette::TextSecondary);
        Type(winrt::to_hstring(network.url).c_str(), TypeRole::HeadlineMedium, inner, card_y + 50, inner_w, Palette::Text);
        Round(inner, card_y + 106, inner_w, 1, 0.5f, Palette::Graphite);
        Type(Upper(Tr(T::NetworkCodeLabel)), TypeRole::Caps, inner, card_y + 128, inner_w, Palette::TextSecondary);
        if (network.running && !network.code_expired && network.code.size() == 4) {
            D2D1_MATRIX_3X2_F transform;
            target->GetTransform(&transform);
            // Hero is 56px at the reference resolution: 84px here, centred in the card.
            const float center = card_x + card_w / 2, top = card_y + 156;
            target->SetTransform(D2D1::Matrix3x2F::Scale(1.5f, 1.5f, D2D1::Point2F(center, top)) * transform);
            Type(PortalDigits(network.code), TypeRole::Hero, inner, top, inner_w, Palette::Text, 1, TextAlign::Center);
            target->SetTransform(transform);
        } else {
            Type(Tr(network.paired ? T::NetworkPaired : T::NetworkCodeExpired), TypeRole::HeadlineMedium, inner,
                 card_y + 180, inner_w, Palette::Text, 1, TextAlign::Center);
        }
        const bool problem = !configuration.notice.empty();
        Type(problem ? std::wstring_view{configuration.notice} : Tr(T::NetworkCodeHint), TypeRole::Body, inner,
             card_y + 270, inner_w, problem ? Palette::Warning : Palette::TextSecondary, 1, TextAlign::Center, 2);
        // Under the card: what the browser is sending, with its bar.
        std::wstring progress;
        float fraction = 0;
        const auto& transfer = network.transfer;
        const auto& system = network.system;
        if (system.busy) {
            const auto& file = system.file;
            // Keys and firmware have their own phases; the NSP wording does not apply here.
            progress = system.phase == "receiving" && file.busy ? I18n::Format(T::NetworkUploading,
                {winrt::to_hstring(file.name).c_str(), std::to_wstring(file.received >> 20), std::to_wstring(file.length >> 20)}) :
                std::wstring{Tr(system.phase == "receiving" ? T::SystemWaiting :
                                system.phase == "review" ? T::SystemReviewReady :
                                system.phase == "failed" ? T::ImportFailedKept :
                                system.phase == "commit_pending" || system.phase == "publishing" ? T::SystemInstalling :
                                T::SystemValidating)};
            progress += L" · " + std::to_wstring(system.completed) + L" / " + std::to_wstring(system.count);
            fraction = file.length ? static_cast<float>(static_cast<double>(file.received) / file.length) : 0;
        } else if (transfer.busy) {
            progress = transfer.phase == "receiving" ? I18n::Format(T::NetworkUploading,
                {winrt::to_hstring(transfer.name).c_str(), std::to_wstring(transfer.received >> 20), std::to_wstring(transfer.length >> 20)}) :
                std::wstring{Tr(T::NetworkValidating)};
            fraction = transfer.length ? static_cast<float>(static_cast<double>(transfer.received) / transfer.length) : 0;
        }
        if (!progress.empty()) {
            const float y = card_y + card_h + 32;
            Round(card_x, y, card_w, 10, 5, Palette::Graphite);
            if (fraction > 0) Round(card_x, y, card_w * std::clamp(fraction, 0.0f, 1.0f), 10, 5, Palette::Accent);
            Type(progress, TypeRole::Body, card_x, y + 20, card_w, Palette::TextSecondary, 1, TextAlign::Leading, 2);
        } else {
            Type(Tr(T::NetworkOpenHint), TypeRole::Body, card_x, card_y + card_h + 28, card_w, Palette::TextHint, 1,
                 TextAlign::Leading, 2);
        }
        if (network.paired) {
            const auto paired = Tr(T::NetworkPaired);
            const float width = MeasureType(paired, TypeRole::Label);
            Round(1280 - Margin - width - 18, FooterTop + 26, 8, 8, 4, Palette::Accent);
            Type(paired, TypeRole::Label, 1280 - Margin - 400, FooterTop + 20, 400, Palette::TextSecondary, 1,
                 TextAlign::Trailing);
        }
        // The rows (network_action 1 and 2; 0 is going back).
        const std::array<std::pair<T, T>, 2> rows{{{T::NetworkCode, T::NetworkCodeRowHint}, {T::NetworkStop, T::NetworkStopRowHint}}};
        constexpr float rows_x = 780, rows_w = 1280 - Margin - rows_x;
        for (std::size_t i = 0; i < rows.size(); ++i) {
            const bool focused = configuration.network_action == i + 1;
            const float y = card_y + static_cast<float>(i) * 64;
            Round(rows_x, y, rows_w, 54, 12, focused ? Palette::Accent : Palette::Surface);
            Type(Tr(rows[i].first), TypeRole::BodyLarge, rows_x + 20, y + 14, rows_w - 40, focused ? Palette::OnAccent : Palette::Text);
            AddHit(rows_x, y, rows_w, 54, LibraryHit::NetworkAction, i + 1);
        }
        if (configuration.network_action >= 1 && configuration.network_action <= rows.size())
            Type(Tr(rows[configuration.network_action - 1].second), TypeRole::Body, rows_x + 4,
                 card_y + static_cast<float>(rows.size()) * 64 + 8, rows_w - 8, Palette::TextSecondary, 1, TextAlign::Leading, 5);
        const float y = FooterTop + 12;
        float x = Margin;
        x += ControlPrompt(Navigation::Play, Tr(T::Select), x, y);
        const auto back = Tr(T::UpdaterBack);
        AddHit(x - 4, y - 6, PromptWidth(Navigation::Back, back) - 20, 44, LibraryHit::NetworkAction, 0);
        ControlPrompt(Navigation::Back, back, x, y);
    }
    /// The guided app update: where to point a browser and its code at the left, the three steps
    /// at the right over the warning that keeps the user's data. Laid out like the portal screen.
    void DrawUpdateGuide(const ConfigurationPanel& configuration, const Updates::Snapshot& update) {
        const auto& network = configuration.network;
        const bool code = network.running && !network.code_expired && network.code.size() == 4;
        Type(L"J A D Y X", TypeRole::HeadlineSmall, 80, 44, 400, Palette::Text);
        const std::wstring installed{winrt::to_hstring(Updates::FormatVersion(update.installed))};
        const std::wstring incoming = update.release ?
            std::wstring{winrt::to_hstring(Updates::FormatVersion(update.release->version))} : installed;
        if (network.paired) {
            const float width = MeasureType(Tr(T::NetworkPaired), TypeRole::LabelLarge);
            Round(1200 - width - 18, 58, 8, 8, 4, Palette::Accent);
            Type(Tr(T::NetworkPaired), TypeRole::LabelLarge, 720, 52, 480, Palette::TextHint, 1, TextAlign::Trailing);
        } else {
            Type(installed + L"  \u2192  " + incoming, TypeRole::LabelLarge, 720, 52, 480, Palette::TextHint, 1,
                 TextAlign::Trailing);
        }
        Type(I18n::Format(T::UpdateGuideTitle, {incoming}), TypeRole::HeadlineLarge, 80, 96, 1120, Palette::Text);
        Type(Tr(T::UpdateGuideIntro), TypeRole::BodyLarge, 80, 150, 1120, Palette::TextSecondary);
        // The address and the code, drawn as large as the portal screen draws them.
        constexpr float card_x = 80, card_y = 200, card_w = 560, card_h = 330, inner = card_x + 28, inner_w = card_w - 56;
        Card(card_x, card_y, card_w, card_h, 20);
        Type(Upper(Tr(T::UpdateGuideAddress)), TypeRole::Caps, inner, card_y + 24, inner_w, Palette::TextSecondary);
        const std::wstring url = network.running ? std::wstring{winrt::to_hstring(network.url)} : std::wstring{L"\u2014"};
        Type(url, TypeRole::HeadlineMedium, inner, card_y + 50, inner_w, Palette::Text);
        Round(inner, card_y + 106, inner_w, 1, 0.5f, Palette::Graphite);
        Type(Upper(Tr(T::NetworkCodeLabel)), TypeRole::Caps, inner, card_y + 128, inner_w, Palette::TextSecondary);
        if (code) {
            D2D1_MATRIX_3X2_F transform;
            target->GetTransform(&transform);
            // Hero is 56px at the reference resolution: 84px here, centred in the card.
            const float center = card_x + card_w / 2, top = card_y + 156;
            target->SetTransform(D2D1::Matrix3x2F::Scale(1.5f, 1.5f, D2D1::Point2F(center, top)) * transform);
            Type(PortalDigits(network.code), TypeRole::Hero, inner, top, inner_w, Palette::Text, 1, TextAlign::Center);
            target->SetTransform(transform);
        } else {
            Type(Tr(network.paired ? T::NetworkPaired : network.running ? T::NetworkCodeExpired : T::NetworkStopped),
                 TypeRole::HeadlineMedium, inner, card_y + 180, inner_w, Palette::Text, 1, TextAlign::Center);
        }
        const bool problem = !configuration.notice.empty();
        Type(problem ? std::wstring_view{configuration.notice} : Tr(T::NetworkCodeHint), TypeRole::Body, inner,
             card_y + 270, inner_w, problem ? Palette::Warning : Palette::TextSecondary, 1, TextAlign::Center, 2);
        // The steps: the done and current ones lit, the rest waiting.
        constexpr float steps_x = 680, steps_w = 520;
        const std::array<std::pair<T, T>, 3> steps{{{T::UpdateGuideConnect, T::UpdateGuideConnectBody},
            {T::UpdateGuideDownload, T::UpdateGuideDownloadBody}, {T::UpdateGuidePortal, T::UpdateGuidePortalBody}}};
        const std::size_t current = network.paired ? 1 : 0;
        for (std::size_t i = 0; i < steps.size(); ++i) {
            const float y = card_y + 8 + static_cast<float>(i) * 84;
            const bool lit = i <= current;
            if (i + 1 < steps.size())
                Round(steps_x + 17, y + 44, 2, 36, 1, i < current ? Palette::Accent : Palette::Graphite);
            if (i == current) FocusGlow(steps_x, y, 36, 36, 18, 1);
            Round(steps_x, y, 36, 36, 18, lit ? Palette::Accent : Palette::Surface);
            Type(std::to_wstring(i + 1), TypeRole::LabelLarge, steps_x, y + 8, 36,
                 lit ? Palette::OnAccent : Palette::TextSecondary, 1, TextAlign::Center);
            Type(Tr(steps[i].first), TypeRole::LabelLarge, steps_x + 56, y + 2, steps_w - 56,
                 lit ? Palette::Text : Palette::TextHint);
            Type(Tr(steps[i].second), TypeRole::Body, steps_x + 56, y + 28, steps_w - 56, Palette::TextSecondary, 1,
                 TextAlign::Leading, 2);
        }
        Round(steps_x, card_y + card_h - 66, steps_w, 66, 14, Palette::Warning, 0.12f);
        Type(Tr(T::UpdateGuideWarning), TypeRole::Body, steps_x + 20, card_y + card_h - 56, steps_w - 40,
             Palette::Warning, 1, TextAlign::Leading, 2);
        const std::array<T, 3> labels{T::UpdaterBack, T::NetworkCode, T::NetworkStop};
        for (size_t i = 0; i < labels.size(); ++i) {
            const float x = 80 + static_cast<float>(i) * 380;
            const bool focused = configuration.network_action == i;
            if (focused) FocusGlow(x, 594, 360, 60, 14, 1);
            Round(x, 594, 360, 60, 14, focused ? Palette::Accent : Palette::Surface);
            Type(Tr(labels[i]), TypeRole::LabelLarge, x + 14, 614, 332,
                 focused ? Palette::OnAccent : Palette::Text, 1, TextAlign::Center);
            AddHit(x, 594, 360, 60, LibraryHit::NetworkAction, i);
        }
        ControlPrompt(Navigation::Play, Tr(T::Select), 80, 676);
        ControlPrompt(Navigation::Back, Tr(T::Back), 400, 676);
    }
    /// The Online tab, in two columns. At the left, what concerns this console: the connection
    /// (its state, the room's people and the nickname they see) over a card with two modes (Y, or a
    /// press on its switch): the direct join (address, port, password and the join/leave button) or
    /// the hosted room (name, players and port, password and the create/close button). At the
    /// right, the public rooms to pick from, or how friends reach the hosted room.
    static constexpr float OnlineLeftX = LibraryLayout::Margin, OnlineLeftWidth = 500;
    static constexpr float OnlineRightX = OnlineLeftX + OnlineLeftWidth + 28;
    static constexpr float OnlineRightWidth = 1280 - LibraryLayout::Margin - OnlineRightX;
    static constexpr float OnlineTop = 104, OnlineBottom = 644;
    static constexpr float OnlineListTop = 168, OnlineRoomStride = 66, OnlineRoomHeight = 60;
    static constexpr std::size_t OnlineVisibleRooms = 7;
    void DrawOnline(const LibraryView& view, Tween::Clock::time_point now) {
        (void)now;
        const auto& page = view.online;
        if (page.nextendo) {
            DrawNextendo(view);
            return;
        }
        const auto& status = page.status;
        const bool in_rooms = OnlineInRooms(page);
        const auto user = view.system.settings.user_name.empty() ? std::wstring_view{DefaultUserName}
                                                                  : std::wstring_view{view.system.settings.user_name};
        // A row of the left column, and the card's main button (OnlineField, OnlineButton).
        const auto field = [&](std::size_t row, UiIcon icon, T label, const std::wstring& value, bool placeholder,
                               float x, float y, float w) {
            const bool focused = page.host ? page.host_selected == row : !in_rooms && page.selected == row;
            OnlineField(focused, icon, Tr(label), value, placeholder, x, y, w,
                        page.host ? LibraryHit::OnlineHostRow : LibraryHit::OnlineRow, row);
        };
        const auto button = [&](bool focused, T label, float bx, float by, float bw, LibraryHit hit, std::size_t row) {
            OnlineButton(focused, Tr(label), bx, by, bw, hit, row);
        };
        const bool hosting = OnlineHosting(status);
        const float lx = OnlineLeftX, lw = OnlineLeftWidth;
        // The connection.
        {
            const float y = OnlineTop, h = 212;
            Round(lx, y, lw, h, 18, Palette::Surface, 0.86f);
            Outline(lx + 0.5f, y + 0.5f, lw - 1, h - 1, 18, 0xffffff, 0.06f);
            if (Network::Nextendo::ServiceAvailable)
                DrawNetworkSwitch(page, lx + 16, y + 14);
            else
                Type(Upper(Tr(T::NetRooms)), TypeRole::Caps, lx + 24, y + 22, 260, Palette::TextSecondary);
            // The state as a lit dot and a word, top right: white inside a room, amber when the
            // last attempt failed, grey otherwise.
            const bool joined = status.phase == Online::Phase::Joined;
            const bool failed = status.phase == Online::Phase::Idle && status.failure != Online::Failure::None;
            const bool busy = status.phase == Online::Phase::Joining || status.phase == Online::Phase::Leaving;
            const unsigned state_color = joined ? Palette::Text : failed ? Palette::Warning : Palette::TextSecondary;
            const std::wstring state{Tr(joined ? (hosting ? T::OnlineHosting : T::OnlineConnected) : busy ? (status.phase == Online::Phase::Joining
                                                                                  ? T::OnlineConnecting : T::OnlineLeaving)
                                                                    : T::OnlineNotConnected)};
            const float state_w = MeasureType(state, TypeRole::Label) + 2;
            const float state_x = lx + lw - 24 - state_w;
            Type(state, TypeRole::Label, state_x, y + 22, state_w, state_color);
            Round(state_x - 16, y + 26, 8, 8, 4, state_color, joined || failed ? 1.0f : 0.6f);
            // The headline: where the console is, or is going.
            std::wstring headline;
            if (joined || status.phase == Online::Phase::Leaving)
                headline = OnlineWiden(status.room_name.empty() ? status.address : status.room_name);
            else if (status.phase == Online::Phase::Joining && hosting)
                headline = OnlineWiden(OnlineRoomName(page, user));
            else if (status.phase == Online::Phase::Joining)
                headline = OnlineWiden(status.address) + L":" + std::to_wstring(status.port);
            else
                headline = std::wstring{Tr(T::OnlineNotConnected)};
            Type(headline, TypeRole::HeadlineMedium, lx + 24, y + 46, lw - 48, Palette::Text);
            // Under it, who is there; or why the last attempt failed; or what this tab is for.
            if (joined) {
                std::wstring people = I18n::Format(T::OnlinePlayers, {std::to_wstring(status.members.size()),
                                                                      status.slots ? std::to_wstring(status.slots)
                                                                                   : std::wstring{L"—"}});
                std::wstring names;
                for (const auto& member : status.members) {
                    if (!names.empty()) names += L", ";
                    names += OnlineWiden(member.nickname);
                }
                if (!names.empty()) people += L"  ·  " + names;
                Type(people, TypeRole::Body, lx + 24, y + 88, lw - 48, Palette::TextHint, 1, TextAlign::Leading, 2);
            } else if (failed) {
                Type(Tr(OnlineFailureText(status.failure)), TypeRole::Body, lx + 24, y + 88, lw - 48, Palette::Warning,
                     1, TextAlign::Leading, 2);
            } else if (page.nx.preferences.use_nextendo) {
                // Nextendo is the network in use: say why joining and hosting are refused.
                Type(Tr(T::NxRoomsPaused), TypeRole::Body, lx + 24, y + 88, lw - 48, Palette::Warning, 1,
                     TextAlign::Leading, 2);
            } else {
                Type(Tr(T::OnlineSubtitle), TypeRole::Label, lx + 24, y + 86, lw - 48, Palette::TextSecondary, 1,
                     TextAlign::Leading, 3);
            }
            const bool own = !page.fields.nickname.empty();
            field(page.host ? OnlinePage::HostNickname : OnlinePage::Nickname, UiIcon::User, T::OnlineNickname,
                  OnlineWiden(OnlineNickname(page, user)), !own, lx + 12, y + h - 64, lw - 24);
        }
        // The second card: its caption, and at its right the switch between joining and hosting.
        const float card_y = OnlineTop + 212 + 16;
        {
            const float y = card_y, h = OnlineBottom - y;
            Round(lx, y, lw, h, 18, Palette::Surface, 0.86f);
            Outline(lx + 0.5f, y + 0.5f, lw - 1, h - 1, 18, 0xffffff, 0.06f);
            Type(Upper(Tr(page.host ? T::OnlineHostCaption : T::OnlineDirect)), TypeRole::Caps, lx + 24, y + 22, 260,
                 Palette::TextSecondary);
            const auto join_label = Tr(T::OnlineModeJoin), host_label = Tr(T::OnlineModeHost);
            const float join_w = MeasureType(join_label, TypeRole::Label) + 24;
            const float host_w = MeasureType(host_label, TypeRole::Label) + 24;
            const float sh = 30, sy = y + 14, sx = lx + lw - 16 - join_w - host_w - 8;
            Round(sx, sy, join_w + host_w + 8, sh, sh / 2, Palette::Canvas, 0.7f);
            const auto segment = [&](std::wstring_view label, float x, float w, bool active, std::size_t index) {
                if (active) Round(x, sy + 3, w, sh - 6, (sh - 6) / 2, 0xffffff, 0.16f);
                Type(std::wstring{label}, TypeRole::Label, x, sy + 6, w, active ? Palette::Text : Palette::TextSecondary,
                     1, TextAlign::Center);
                AddHit(x, sy, w, sh, LibraryHit::OnlineMode, index);
            };
            segment(join_label, sx + 4, join_w, !page.host, 0);
            segment(host_label, sx + 4 + join_w, host_w, page.host, 1);
        }
        if (page.host) {
            // The hosted room: its name, the players and the port side by side, the password.
            const float y = card_y;
            const auto& fields = page.fields;
            field(OnlinePage::HostName, UiIcon::Game, T::OnlineRoomName, OnlineWiden(OnlineRoomName(page, user)),
                  fields.room_name.empty(), lx + 12, y + 50, lw - 24);
            const float half = (lw - 24 - 8) / 2;
            field(OnlinePage::HostSlots, UiIcon::User, T::OnlineSlots, std::to_wstring(fields.slots), false, lx + 12,
                  y + 108, half);
            field(OnlinePage::HostPort, UiIcon::Settings, T::OnlinePort, std::to_wstring(fields.host_port), false,
                  lx + 12 + half + 8, y + 108, half);
            const bool no_password = page.host_password.empty();
            field(OnlinePage::HostPassword, UiIcon::Key, T::OnlinePassword,
                  no_password ? std::wstring{Tr(T::OnlinePasswordNone)} : std::wstring(page.host_password.size(), L'•'),
                  no_password, lx + 12, y + 166, lw - 24);
            button(page.host_selected == OnlinePage::HostCreate, hosting ? T::OnlineClose : T::OnlineCreate, lx + 12,
                   y + 232, lw - 24, LibraryHit::OnlineHostRow, OnlinePage::HostCreate);
            DrawOnlineShare(view, user);
            return;
        }
        // The direct join.
        {
            const float y = card_y;
            const auto& fields = page.fields;
            const bool no_address = fields.address.empty();
            field(OnlinePage::Address, UiIcon::Globe, T::OnlineAddress,
                  no_address ? std::wstring{Tr(T::OnlineAddressNone)} : fields.address, no_address, lx + 12, y + 50, lw - 24);
            // The port and the password side by side would ask for left and right; they stack.
            field(OnlinePage::Port, UiIcon::Settings, T::OnlinePort, std::to_wstring(fields.port), false, lx + 12,
                  y + 108, lw - 24);
            const bool no_password = page.password.empty();
            field(OnlinePage::Password, UiIcon::Key, T::OnlinePassword,
                  no_password ? std::wstring{Tr(T::OnlinePasswordNone)} : std::wstring(page.password.size(), L'•'),
                  no_password, lx + 12, y + 166, lw - 24);
            const bool leave = status.phase == Online::Phase::Joined || status.phase == Online::Phase::Joining;
            button(!in_rooms && page.selected == OnlinePage::Connect, leave ? T::OnlineLeave : T::OnlineJoin, lx + 12,
                   y + 232, lw - 24, LibraryHit::OnlineRow, OnlinePage::Connect);
        }
        if (OnlineChatShows(page)) {
            DrawOnlineChat(view);
            return;
        }
        // The public rooms.
        const float rx = OnlineRightX, rw = OnlineRightWidth;
        const auto& lobby = page.lobby;
        Type(Tr(T::OnlinePublicRooms), TypeRole::HeadlineMedium, rx, OnlineTop - 2, rw - 260, Palette::Text);
        std::wstring count;
        if (lobby.state == Online::LobbyState::Loading) count = Tr(T::OnlineLoading);
        else if (lobby.state == Online::LobbyState::Failed) count = Tr(T::OnlineListFailed);
        else if (lobby.state == Online::LobbyState::Ready) count = I18n::Format(T::OnlineRoomCount, {std::to_wstring(lobby.rooms.size())});
        if (lobby.state != Online::LobbyState::Loading && lobby.other_versions)
            count += (count.empty() ? L"" : L"  ·  ") +
                     I18n::Format(T::OnlineOtherVersions, {std::to_wstring(lobby.other_versions)});
        Type(count, TypeRole::Label, rx, OnlineTop + 36, rw - 260,
             lobby.state == Online::LobbyState::Failed ? Palette::Warning : Palette::TextSecondary);
        {
            // The refresh button, with the button that presses it.
            const auto label = Tr(T::OnlineRefresh);
            const auto key = PromptKey(Navigation::Rescan);
            const float bw = PillWidth(label, key.letters), bh = 40;
            const float bx = rx + rw - bw, by = OnlineTop + 2;
            PillButton(label, key.letters, key.color, bx, by, false, bh);
            AddHit(bx, by, bw, bh, LibraryHit::OnlineRefresh);
        }
        const float top = OnlineListTop, card_h = OnlineBottom - top;
        Round(rx, top, rw, card_h, 18, Palette::Surface, 0.86f);
        Outline(rx + 0.5f, top + 0.5f, rw - 1, card_h - 1, 18, 0xffffff, 0.06f);
        if (lobby.rooms.empty()) {
            // Nothing to list: one centered message, amber when the download failed.
            const bool loading = lobby.state == Online::LobbyState::Loading || lobby.state == Online::LobbyState::Empty;
            const bool failed = lobby.state == Online::LobbyState::Failed;
            const float middle = top + card_h / 2;
            Icon(UiIcon::Globe, rx + rw / 2 - 20, middle - 72, failed ? Palette::Warning : Palette::TextSecondary, 40);
            Type(Tr(loading ? T::OnlineLoading : failed ? T::OnlineListFailed : T::OnlineNoRooms), TypeRole::BodyLarge,
                 rx + 40, middle - 16, rw - 80, failed ? Palette::Warning : Palette::Text, 1, TextAlign::Center);
            if (failed)
                Type(Tr(T::OnlineRetry), TypeRole::Body, rx + 40, middle + 16, rw - 80, Palette::TextSecondary, 1,
                     TextAlign::Center, 2);
            return;
        }
        const std::size_t rooms = lobby.rooms.size();
        const std::size_t visible = std::min(rooms, OnlineVisibleRooms);
        // The list scrolls only when the focus would leave it.
        const std::size_t focus = in_rooms ? page.selected - OnlinePage::FixedRows : page.last_room;
        if (focus < online_first) online_first = focus;
        if (focus >= online_first + visible) online_first = focus - visible + 1;
        online_first = std::min(online_first, rooms - visible);
        for (std::size_t i = online_first; i < online_first + visible; ++i) {
            const auto& room = lobby.rooms[i];
            const float x = rx + 12, y = top + 12 + static_cast<float>(i - online_first) * OnlineRoomStride;
            const float w = rw - 24, h = OnlineRoomHeight;
            const bool focused = in_rooms && i == focus;
            const bool here = OnlineIsCurrentRoom(status, room);
            const bool full = room.max_players && room.players >= room.max_players;
            if (focused) {
                FocusGlow(x, y, w, h, 12, 1);
                Round(x, y, w, h, 12, 0x333537);
            } else {
                Round(x, y, w, h, 12, Palette::Canvas, here ? 0.85f : 0.55f);
            }
            if (here) Round(x, y + 14, 3, h - 28, 1.5f, Palette::Accent);
            const float alpha = in_rooms || here ? 1.0f : 0.8f;
            // The right side first: how full the room is, or that the console is in it.
            float right = x + w - 16;
            const std::wstring players = std::to_wstring(room.players) + L"/" + std::to_wstring(room.max_players);
            const std::wstring badge = here ? std::wstring{Tr(T::OnlineHere)}
                                     : full ? std::wstring{Tr(T::OnlineFull)} + L"  " + players
                                            : players;
            const float chip = MeasureType(badge, TypeRole::Label) + 24;
            right -= chip;
            Chip(badge, right, y + (h - 26) / 2, here ? Palette::Text : full ? Palette::Warning : Palette::TextHint, alpha);
            Icon(UiIcon::User, right - 26, y + (h - 18) / 2, Palette::TextSecondary, 18);
            right -= 40;
            // The ping to the room's host, coloured by how well it plays; a dash when it ignores pings.
            if (const auto ping = Online::PingLabel(room); !ping.empty()) {
                const unsigned tone = !room.ping_ms ? Palette::TextSecondary
                                    : Online::PingToneFor(*room.ping_ms) == Online::PingTone::Good ? PingGood
                                    : Online::PingToneFor(*room.ping_ms) == Online::PingTone::Fair ? Palette::Warning
                                                                                                    : PingPoor;
                const float pw = MeasureType(ping, TypeRole::Label) + 4;
                right -= pw;
                Type(ping, TypeRole::Label, right, y + (h - 16) / 2, pw, tone, alpha);
                right -= 14;
            }
            Icon(room.password ? UiIcon::Key : UiIcon::Game, x + 16, y + (h - 22) / 2,
                 focused ? Palette::Text : Palette::TextSecondary, 22);
            const float text_x = x + 54, text_w = right - text_x - 8;
            // Hosts pad names with spaces to stand out; here that only breaks the column.
            std::wstring name = Trimmed(OnlineWiden(room.name));
            Type(name, TypeRole::LabelLarge, text_x, y + 10, text_w, Palette::Text, alpha);
            std::wstring detail = Trimmed(OnlineWiden(room.game.empty() ? room.description : room.game));
            if (!room.owner.empty()) detail += (detail.empty() ? L"" : L"  ·  ") + OnlineWiden(room.owner);
            if (room.password) detail = std::wstring{Tr(T::OnlineRoomLocked)} + (detail.empty() ? L"" : L"  ·  ") + detail;
            Type(detail, TypeRole::Label, text_x, y + 33, text_w, focused ? Palette::TextHint : Palette::TextSecondary,
                 alpha);
            AddHit(x, y, w, h, LibraryHit::OnlineRow, OnlinePage::FixedRows + i);
        }
        ScrollIndicator(rx + rw + 8, top + 12, card_h - 24, online_first, visible, rooms);
    }
    /// The text without the blanks at its ends, the invisible kinds included.
    static std::wstring Trimmed(std::wstring text) {
        const auto blank = [](wchar_t c) { return std::iswspace(c) || c == L'\u200b' || c == L'\u3164' || c == L'\u2800'; };
        const auto first = std::find_if_not(text.begin(), text.end(), blank);
        const auto last = std::find_if_not(text.rbegin(), std::make_reverse_iterator(first), blank).base();
        return {first, last};
    }
    /// The first card's switch between the two networks the tab shows. The view follows the
    /// switch; a green dot marks the network play actually uses (the Nextendo view's first row).
    void DrawNetworkSwitch(const OnlinePage& page, float x, float y) {
        constexpr float sh = 30, dot = 7, dot_gap = 8;
        const bool live_nextendo = page.nx.preferences.use_nextendo;
        const std::array<std::wstring_view, 2> labels{Tr(T::NetRooms), Tr(T::NetNextendo)};
        std::array<float, 2> widths{};
        for (std::size_t i = 0; i < labels.size(); ++i)
            widths[i] = MeasureType(labels[i], TypeRole::Label) + 28 + dot + dot_gap;
        Round(x, y, widths[0] + widths[1] + 8, sh, sh / 2, Palette::Canvas, 0.7f);
        float sx = x + 4;
        for (std::size_t i = 0; i < labels.size(); ++i) {
            const bool shown = page.nextendo == (i == 1);
            const bool live = live_nextendo == (i == 1);
            if (shown) Round(sx, y + 3, widths[i], sh - 6, (sh - 6) / 2, 0xffffff, 0.16f);
            const float text_w = widths[i] - 28 - dot - dot_gap;
            const float dot_x = sx + 14;
            Round(dot_x, y + (sh - dot) / 2, dot, dot, dot / 2, live ? NextendoLive : Palette::TextSecondary,
                  live ? 1.0f : 0.35f);
            Type(std::wstring{labels[i]}, TypeRole::Label, dot_x + dot + dot_gap, y + 6, text_w + 2,
                 shown ? Palette::Text : Palette::TextSecondary);
            AddHit(sx, y, widths[i], sh, LibraryHit::OnlineNetwork, i);
            sx += widths[i];
        }
    }
    static constexpr unsigned NextendoLive = 0x5ad08a;
    static constexpr unsigned PingGood = 0x5ad08a, PingPoor = 0xe8746b;
    /// The Nextendo account card: the profile, its chips, then the button (52) under them.
    static constexpr float NextendoAccountHeight = 220;
    /// A row of the Online tab's left column: its icon, a small label over the value, and at the
    /// right the chevron that says A edits it, or the switch it flips.
    void OnlineField(bool focused, UiIcon icon, std::wstring_view label, const std::wstring& value, bool placeholder,
                     float x, float y, float w, LibraryHit hit, std::size_t row, std::optional<bool> toggle = {}) {
        constexpr float h = 52;
        if (focused) {
            FocusGlow(x, y, w, h, 12, 1);
            Round(x, y, w, h, 12, 0x333537);
        } else {
            Round(x, y, w, h, 12, Palette::Canvas, 0.55f);
        }
        Icon(icon, x + 16, y + 15, focused ? Palette::Text : Palette::TextSecondary, 22);
        const float text_w = w - (toggle ? 140.0f : 100.0f);
        Type(label, TypeRole::Label, x + 54, y + 8, text_w, Palette::TextSecondary);
        Type(value, TypeRole::LabelLarge, x + 54, y + 25, text_w, placeholder ? Palette::TextSecondary : Palette::Text,
             placeholder ? 0.8f : 1.0f);
        if (toggle) Switch(x + w - 52 - 14, y + (h - 28) / 2, *toggle, focused);
        else Chevron(x + w - 22, y + h / 2, focused ? Palette::Text : Palette::TextSecondary);
        AddHit(x, y, w, h, hit, row);
    }
    /// A card's main button: white when focused, as the primary action of the column.
    void OnlineButton(bool focused, std::wstring_view label, float bx, float by, float bw, LibraryHit hit,
                      std::size_t row) {
        constexpr float bh = 52;
        if (focused) {
            FocusGlow(bx, by, bw, bh, bh / 2, 1);
            Round(bx, by, bw, bh, bh / 2, Palette::Accent);
        } else {
            Round(bx, by, bw, bh, bh / 2, 0xffffff, 0.10f);
            Outline(bx + 0.5f, by + 0.5f, bw - 1, bh - 1, bh / 2 - 0.5f, 0xffffff, 0.08f);
        }
        Type(label, TypeRole::BodyLarge, bx, by + 13, bw, focused ? Palette::OnAccent : Palette::Text, 1,
             TextAlign::Center);
        AddHit(bx, by, bw, bh, hit, row);
    }
    /// The Online tab's Nextendo view, laid out as the rooms view. At the left the account (the
    /// welcome and the sign-in button, or the profile with its state) over the card that sets up
    /// play; at the right the games Nextendo serves, crossed with this library.
    void DrawNextendo(const LibraryView& view) {
        using Network::Nextendo::Phase;
        const auto& online = view.online;
        const auto& page = online.nx;
        const auto& session = page.view;
        const auto& prefs = page.preferences;
        const float lx = OnlineLeftX, lw = OnlineLeftWidth;
        const bool signed_in = NextendoSignedIn(page);
        const auto focused_row = [&](std::size_t row) { return !page.in_games && page.selected == row; };
        // The account.
        {
            const float y = OnlineTop, h = NextendoAccountHeight;
            Round(lx, y, lw, h, 18, Palette::Surface, 0.86f);
            Outline(lx + 0.5f, y + 0.5f, lw - 1, h - 1, 18, 0xffffff, 0.06f);
            DrawNetworkSwitch(online, lx + 16, y + 14);
            // The state, top right: green once the game pass is in hand, amber on a problem.
            const bool problem = session.problem != Network::Nextendo::Problem::None;
            T state_text = T::NxSignedOut;
            unsigned state_color = Palette::TextSecondary;
            switch (session.phase) {
            case Phase::SignedOut: break;
            case Phase::SigningIn: state_text = T::NxSigningIn; state_color = Palette::Text; break;
            case Phase::Connecting: state_text = T::NxConnecting; state_color = Palette::Text; break;
            case Phase::Ready: state_text = T::NxReady; state_color = NextendoLive; break;
            }
            if (problem && session.phase != Phase::Ready) state_color = Palette::Warning;
            const std::wstring state{Tr(state_text)};
            const float state_w = MeasureType(state, TypeRole::Label) + 2;
            const float state_x = lx + lw - 24 - state_w;
            Type(state, TypeRole::Label, state_x, y + 22, state_w, state_color);
            Round(state_x - 16, y + 26, 8, 8, 4, state_color, session.phase == Phase::SignedOut ? 0.6f : 1.0f);
            const float body_x = lx + 24, body_w = lw - 48;
            if (signed_in) {
                // The profile: an avatar with the initial, the name, the handle and friend code.
                const std::wstring display = OnlineWiden(!session.display_name.empty() ? session.display_name
                                                                                      : session.username);
                constexpr float avatar = 56;
                const float ay = y + 52;
                auto* picture = AvatarBitmap(page.avatar);
                if (picture) RoundPicture(picture, body_x, ay, avatar);
                else Round(body_x, ay, avatar, avatar, avatar / 2, 0xffffff, 0.12f);
                Outline(body_x + 0.5f, ay + 0.5f, avatar - 1, avatar - 1, avatar / 2 - 0.5f,
                        session.phase == Phase::Ready ? NextendoLive : 0xffffff,
                        session.phase == Phase::Ready ? 0.9f : 0.2f, 2);
                if (picture) {
                    // The picture says who it is.
                } else if (display.empty()) {
                    Icon(UiIcon::User, body_x + 16, ay + 16, Palette::Text, 24);
                } else {
                    Type(display.substr(0, 1), TypeRole::HeadlineSmall, body_x, ay + 13, avatar, Palette::Text, 1,
                         TextAlign::Center);
                }
                const float tx = body_x + avatar + 16, tw = body_w - avatar - 16;
                Type(display.empty() ? std::wstring{Tr(T::NxConnecting)} : display, TypeRole::HeadlineSmall, tx,
                     ay + 2, tw, Palette::Text);
                std::wstring handle = session.username.empty() ? std::wstring{} : L"@" + OnlineWiden(session.username);
                if (!session.friend_code.empty())
                    handle += (handle.empty() ? L"" : L"  ·  ") +
                              I18n::Format(T::NxFriendCode, {OnlineWiden(session.friend_code)});
                Type(handle.empty() ? std::wstring{Tr(T::NxConnectingBody)} : handle, TypeRole::Label, tx, ay + 34, tw,
                     Palette::TextSecondary);
                // Under it the problem, or what the account may do, clear of the button.
                const float cy = y + 118;
                if (problem) {
                    Type(I18n::Format(NextendoProblemText(session.problem), {std::to_wstring(session.retry_after)}),
                         TypeRole::Body, body_x, cy, body_w, Palette::Warning, 1, TextAlign::Leading, 1);
                } else if (!session.username.empty()) {
                    float cx = body_x;
                    cx += Chip(Tr(session.email_verified ? T::NxEmailVerified : T::NxEmailUnverified), cx, cy,
                               session.email_verified ? Palette::TextHint : Palette::Warning) + 8;
                    if (session.status_known) {
                        const bool allowed = session.online_allowed;
                        Chip(Tr(allowed ? T::NxOnlineAllowed : NextendoBlockText(session.block)), cx, cy,
                             allowed ? NextendoLive : Palette::Warning);
                    }
                }
            } else {
                const bool waiting = session.phase == Phase::SigningIn;
                Type(Tr(waiting ? T::NxWaitingTitle : T::NxWelcomeTitle), TypeRole::HeadlineMedium, body_x, y + 46,
                     body_w, Palette::Text);
                const auto& portal = view.configuration.network;
                if (problem && !waiting) {
                    Type(Tr(NextendoProblemText(session.problem)), TypeRole::Body, body_x, y + 88, body_w,
                         Palette::Warning, 1, TextAlign::Leading, 2);
                } else if (waiting && !portal.running) {
                    Type(Tr(T::NxPhoneNoPortal), TypeRole::Body, body_x, y + 88, body_w, Palette::Warning, 1,
                         TextAlign::Leading, 2);
                } else {
                    Type(Tr(waiting ? T::NxWaitingBody : T::NxWelcomeBody), TypeRole::Body, body_x, y + 88, body_w,
                         Palette::TextSecondary, 1, TextAlign::Leading, 2);
                }
            }
            if (session.phase != Phase::SigningIn) {
                OnlineButton(focused_row(NextendoPage::Account), Tr(signed_in ? T::NxSignOut : T::NxSignIn), lx + 12,
                             y + h - 64, lw - 24, LibraryHit::NextendoRow, NextendoPage::Account);
            }
        }
        // Play: the switch that chooses Nextendo, the servers' addresses, the certificate check.
        {
            const float y = OnlineTop + NextendoAccountHeight + 16, h = OnlineBottom - y;
            Round(lx, y, lw, h, 18, Palette::Surface, 0.86f);
            Outline(lx + 0.5f, y + 0.5f, lw - 1, h - 1, 18, 0xffffff, 0.06f);
            Type(Upper(Tr(T::NxPlayCaption)), TypeRole::Caps, lx + 24, y + 22, lw - 48, Palette::TextSecondary);
            const float x = lx + 12, w = lw - 24;
            OnlineField(focused_row(NextendoPage::UseNextendo), UiIcon::Globe, Tr(T::NxUse),
                        std::wstring{Tr(prefs.use_nextendo ? T::NxUseOn : T::NxUseOff)}, false, x, y + 50, w,
                        LibraryHit::NextendoRow, NextendoPage::UseNextendo, prefs.use_nextendo);
            // The addresses as dots until Y shows them (a stream or a screenshot must not leak a
            // private server), with whether they are the project's own.
            const auto address = [&](const std::string& value, std::size_t row) {
                const T kind = value == DefaultAddress(row) ? T::NxAddressDefault : T::NxAddressCustom;
                return ShownAddress(value, page.show_addresses) + L"  \u00b7  " + std::wstring{Tr(kind)};
            };
            const bool no_server = prefs.server_ip.empty();
            OnlineField(focused_row(NextendoPage::ServerIp), UiIcon::Settings, Tr(T::NxServer),
                        no_server ? std::wstring{Tr(T::NxAddressPending)} : address(prefs.server_ip, NextendoPage::ServerIp),
                        no_server, x, y + 108, w, LibraryHit::NextendoRow, NextendoPage::ServerIp);
            const bool no_nat = prefs.nat_ip.empty();
            OnlineField(focused_row(NextendoPage::NatIp), UiIcon::Settings, Tr(T::NxNat),
                        no_nat ? std::wstring{Tr(T::NxNatSame)} : address(prefs.nat_ip, NextendoPage::NatIp), no_nat,
                        x, y + 166, w, LibraryHit::NextendoRow, NextendoPage::NatIp);
            OnlineField(focused_row(NextendoPage::TlsMode), UiIcon::Key, Tr(T::NxTls),
                        std::wstring{Tr(TlsModeText(prefs.tls_mode))}, false, x, y + 224, w, LibraryHit::NextendoRow,
                        NextendoPage::TlsMode);
        }
        DrawNextendoGames(view);
    }
    /// The Nextendo view's right column while a sign-in waits: the phone's way in. A QR code that
    /// opens the portal already paired on its Nextendo tab, the steps, and the address and code
    /// for a device without a camera.
    void DrawNextendoPhone(const LibraryView& view) {
        const auto& portal = view.configuration.network;
        const float rx = OnlineRightX, rw = OnlineRightWidth;
        Type(Tr(T::NxPhoneTitle), TypeRole::HeadlineMedium, rx, OnlineTop - 2, rw, Palette::Text);
        Type(Tr(T::NxPhoneSubtitle), TypeRole::Label, rx, OnlineTop + 36, rw, Palette::TextSecondary);
        const float top = OnlineListTop, card_h = OnlineBottom - top;
        Round(rx, top, rw, card_h, 18, Palette::Surface, 0.86f);
        Outline(rx + 0.5f, top + 0.5f, rw - 1, card_h - 1, 18, 0xffffff, 0.06f);
        if (!portal.running) {
            const float middle = top + card_h / 2;
            Icon(UiIcon::Globe, rx + rw / 2 - 20, middle - 72, Palette::Warning, 40);
            Type(Tr(T::NxPhoneNoPortal), TypeRole::BodyLarge, rx + 48, middle - 16, rw - 96, Palette::Warning, 1,
                 TextAlign::Center, 3);
            return;
        }
        // The code is made again only when the link changes (a new pairing code).
        const std::string link = PortalPairingLink(portal, "nextendo");
        if (link != nextendo_qr_link) {
            nextendo_qr_link = link;
            // Level H: the Jadyx logo over the centre still leaves it readable.
            nextendo_qr = link.empty() ? std::nullopt : Ui::EncodeQr(link, Ui::QrLevel::H);
        }
        constexpr float side = 264;
        const float qx = rx + 28, qy = top + 28;
        if (nextendo_qr) {
            const auto hole = Qr(*nextendo_qr, qx, qy, side, true);
            if (!jadyx_logo_tried) {
                jadyx_logo_tried = true;
                jadyx_logo = LoadAssetBitmap(L"JadyxLogo.png");
            }
            if (jadyx_logo && hole.right > hole.left) {
                const float inset = (hole.right - hole.left) * 0.04f;
                target->DrawBitmap(jadyx_logo.Get(),
                                   D2D1::RectF(hole.left + inset, hole.top + inset, hole.right - inset,
                                               hole.bottom - inset),
                                   1, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
            }
        } else {
            // A browser holds the portal while an upload runs: no new code until it ends.
            Round(qx, qy, side, side, 14, Palette::Canvas, 0.6f);
            Icon(UiIcon::Globe, qx + side / 2 - 20, qy + side / 2 - 40, Palette::TextSecondary, 40);
        }
        // The steps beside the code.
        const float sx = qx + side + 28, sw = rx + rw - 28 - sx;
        float sy = qy + 2;
        const std::array steps{T::NxPhoneStep1, T::NxPhoneStep2, T::NxPhoneStep3};
        for (std::size_t i = 0; i < steps.size(); ++i) {
            constexpr float dot = 28;
            Round(sx, sy, dot, dot, dot / 2, 0xffffff, 0.12f);
            Type(std::to_wstring(i + 1), TypeRole::Label, sx, sy + 5, dot, Palette::Text, 1, TextAlign::Center);
            const float used = Type(Tr(steps[i]), TypeRole::Body, sx + dot + 12, sy + 3, sw - dot - 12,
                                    Palette::TextSecondary, 1, TextAlign::Leading, 4);
            sy += std::max(dot, used + 3) + 20;
        }
        // Without a camera: the address and the code, or who holds the portal.
        const float my = qy + side + 24, mw = rw - 56;
        Type(Tr(T::NxPhoneManual), TypeRole::Label, qx, my, mw, Palette::TextSecondary);
        Type(winrt::to_hstring(portal.url).c_str(), TypeRole::HeadlineSmall, qx, my + 24, mw, Palette::Text);
        const bool has_code = !portal.code_expired && !portal.code.empty();
        const std::wstring code =
            has_code ? I18n::Format(T::NxPhoneCode, {std::wstring{winrt::to_hstring(portal.code)}})
                     : std::wstring{Tr(portal.paired ? T::NxPhonePaired : T::NetworkCodeExpired)};
        Type(code, TypeRole::BodyLarge, qx, my + 62, mw, has_code ? Palette::Text : Palette::TextSecondary);
        if (has_code && portal.paired) {
            Type(Tr(T::NxPhonePaired), TypeRole::Label, qx, my + 92, mw, Palette::TextSecondary);
        }
    }
    /// The Nextendo view's right column: the catalog's games, installed and playable first.
    void DrawNextendoGames(const LibraryView& view) {
        using Network::Nextendo::CatalogState;
        using Network::Nextendo::RowVerdict;
        const auto& page = view.online.nx;
        const auto& session = page.view;
        if (session.phase == Network::Nextendo::Phase::SigningIn) {
            DrawNextendoPhone(view);
            return;
        }
        const float rx = OnlineRightX, rw = OnlineRightWidth;
        Type(Tr(T::NxGamesTitle), TypeRole::HeadlineMedium, rx, OnlineTop - 2, rw - 260, Palette::Text);
        std::wstring count;
        const bool failed = session.catalog_state == CatalogState::Failed;
        if (session.catalog_state == CatalogState::Loading) count = Tr(T::NxCatalogLoading);
        else if (failed) count = Tr(T::NxCatalogFailed);
        if (!page.games.empty()) {
            const std::wstring listed = I18n::Format(T::NxCatalogCount, {std::to_wstring(session.catalog_revision),
                                                                         std::to_wstring(page.games.size())});
            count = count.empty() ? listed : listed + L"  ·  " + count;
        }
        Type(count, TypeRole::Label, rx, OnlineTop + 36, rw - 260, failed ? Palette::Warning : Palette::TextSecondary);
        {
            const auto label = Tr(T::NxCatalogRefresh);
            const auto key = PromptKey(Navigation::Rescan);
            const float bw = PillWidth(label, key.letters), bh = 40;
            const float bx = rx + rw - bw, by = OnlineTop + 2;
            PillButton(label, key.letters, key.color, bx, by, false, bh);
            AddHit(bx, by, bw, bh, LibraryHit::OnlineRefresh);
        }
        const float top = OnlineListTop, card_h = OnlineBottom - top;
        Round(rx, top, rw, card_h, 18, Palette::Surface, 0.86f);
        Outline(rx + 0.5f, top + 0.5f, rw - 1, card_h - 1, 18, 0xffffff, page.in_games ? 0.5f : 0.06f);
        const auto& games = page.games;
        if (games.empty()) {
            const float middle = top + card_h / 2;
            Icon(UiIcon::Game, rx + rw / 2 - 20, middle - 72, failed ? Palette::Warning : Palette::TextSecondary, 40);
            const T message = session.catalog_state == CatalogState::Loading ? T::NxCatalogLoading
                              : failed                                       ? T::NxCatalogFailed
                                                                             : T::NxCatalogEmpty;
            Type(Tr(message), TypeRole::BodyLarge, rx + 48, middle - 16, rw - 96,
                 failed ? Palette::Warning : Palette::Text, 1, TextAlign::Center, 3);
            return;
        }
        const std::size_t visible = std::min(games.size(), OnlineVisibleRooms);
        const std::size_t focus = std::min(page.game, games.size() - 1);
        if (focus < nextendo_first) nextendo_first = focus;
        if (focus >= nextendo_first + visible) nextendo_first = focus - visible + 1;
        nextendo_first = std::min(nextendo_first, games.size() - visible);
        for (std::size_t i = nextendo_first; i < nextendo_first + visible; ++i) {
            const auto& game = games[i];
            const float x = rx + 12, y = top + 12 + static_cast<float>(i - nextendo_first) * OnlineRoomStride;
            const float w = rw - 24, h = OnlineRoomHeight;
            const bool focused = page.in_games && i == focus;
            const bool ready = game.verdict == RowVerdict::Ready;
            if (focused) {
                FocusGlow(x, y, w, h, 12, 1);
                Round(x, y, w, h, 12, 0x333537);
            } else {
                Round(x, y, w, h, 12, Palette::Canvas, game.installed ? 0.85f : 0.55f);
            }
            if (ready) Round(x, y + 14, 3, h - 28, 1.5f, NextendoLive);
            const float alpha = game.installed || focused ? 1.0f : 0.75f;
            // The verdict, at the right.
            unsigned color = Palette::TextHint;
            if (ready) color = NextendoLive;
            else if (game.verdict == RowVerdict::WrongVersion || game.verdict == RowVerdict::NeedsUpdate)
                color = Palette::Warning;
            const std::wstring verdict{Tr(NextendoVerdictText(game.verdict))};
            const float chip = MeasureType(verdict, TypeRole::Label) + 24;
            const float right = x + w - 16 - chip;
            Chip(verdict, right, y + (h - 26) / 2, color, alpha);
            // The library's cover when the game is here; the game glyph otherwise.
            const auto entry = NextendoRowEntry(page, i, view.scan.entries);
            float text_x = x + 54;
            if (entry != NextendoPage::NoEntry) {
                constexpr float cover = 44;
                Cover(view.scan.entries[entry], x + 12, y + (h - cover) / 2, cover);
                text_x = x + 12 + cover + 14;
            } else {
                Icon(UiIcon::Game, x + 16, y + (h - 22) / 2, focused ? Palette::Text : Palette::TextSecondary, 22);
            }
            const float text_w = right - text_x - 12;
            Type(OnlineWiden(game.name), TypeRole::LabelLarge, text_x, y + 10, text_w, Palette::Text, alpha);
            // Under the name: the version here and the one the catalog recommends.
            std::wstring detail;
            if (game.installed)
                detail = I18n::Format(T::NxGameInstalled, {OnlineWiden(game.installed_version)});
            if (!game.recommended_version.empty() &&
                (!game.installed || game.recommended_version != game.installed_version))
                detail += (detail.empty() ? L"" : L"  ·  ") +
                          I18n::Format(T::NxGameRecommended, {OnlineWiden(game.recommended_version)});
            if (detail.empty()) detail = OnlineWiden(Network::Nextendo::TitleIdText(game.title_id));
            Type(detail, TypeRole::Label, text_x, y + 33, text_w, focused ? Palette::TextHint : Palette::TextSecondary,
                 alpha);
            AddHit(x, y, w, h, LibraryHit::NextendoGame, i);
        }
        ScrollIndicator(rx + rw + 8, top + 12, card_h - 24, nextendo_first, visible, games.size());
    }
    /// Host mode's right column: before the room opens, what hosting means; once open, the
    /// addresses friends type (on the same network and over the internet) and who is in it.
    /// In a room, Join mode's right column: the room's chat, its history or the quick phrases.
    void DrawOnlineChat(const LibraryView& view) {
        const auto& page = view.online;
        const auto& status = page.status;
        const float rx = OnlineRightX, rw = OnlineRightWidth;
        Type(Tr(T::ChatTitle), TypeRole::HeadlineMedium, rx, OnlineTop - 2, rw, Palette::Text);
        Type(I18n::Format(T::OnlinePlayers, {std::to_wstring(status.members.size()), std::to_wstring(status.slots)}),
             TypeRole::Label, rx, OnlineTop + 36, rw, Palette::TextSecondary);
        const float top = OnlineListTop, card_h = OnlineBottom - top;
        Round(rx, top, rw, card_h, 18, Palette::Surface, 0.86f);
        Outline(rx + 0.5f, top + 0.5f, rw - 1, card_h - 1, 18, 0xffffff, page.in_chat ? 0.5f : 0.06f);
        const float x = rx + 20, w = rw - 40;
        if (page.chat.picking) {
            Type(Upper(Tr(T::ChatQuick)), TypeRole::Caps, x, top + 18, w, Palette::TextSecondary);
            for (std::size_t i = 0; i < Online::QuickPhrases.size(); ++i) {
                const float y = top + 46 + static_cast<float>(i) * 50;
                const bool active = i == page.chat.phrase;
                if (active) FocusGlow(x, y, w, 44, 12, 1);
                Round(x, y, w, 44, 12, active ? 0x333537 : Palette::Canvas, active ? 1.0f : 0.55f);
                Type(Tr(QuickPhraseText(Online::QuickPhrases[i])), TypeRole::Body, x + 18, y + 11, w - 36,
                     Palette::Text);
            }
            return;
        }
        const float bottom = OnlineBottom - (page.chat_notice.empty() ? 24.0f : 52.0f);
        if (page.chat_lines.empty()) {
            const float middle = top + card_h / 2;
            Icon(UiIcon::Globe, rx + rw / 2 - 20, middle - 72, Palette::TextSecondary, 40);
            Type(Tr(T::ChatEmpty), TypeRole::BodyLarge, rx + 48, middle - 16, rw - 96, Palette::Text, 1,
                 TextAlign::Center, 3);
        } else {
            ChatHistory(page.chat_lines, page.chat.scroll, x, top + 16, w, bottom);
        }
        if (!page.chat_notice.empty())
            Type(page.chat_notice, TypeRole::Label, x, bottom + 14, w, Palette::Warning, 1, TextAlign::Center);
    }
    void DrawOnlineShare(const LibraryView& view, std::wstring_view user) {
        const auto& page = view.online;
        const auto& status = page.status;
        const float rx = OnlineRightX, rw = OnlineRightWidth;
        Type(Tr(T::OnlineShareTitle), TypeRole::HeadlineMedium, rx, OnlineTop - 2, rw, Palette::Text);
        Type(Tr(T::OnlineNotListed), TypeRole::Label, rx, OnlineTop + 36, rw, Palette::TextSecondary);
        const float top = OnlineListTop, card_h = OnlineBottom - top;
        Round(rx, top, rw, card_h, 18, Palette::Surface, 0.86f);
        Outline(rx + 0.5f, top + 0.5f, rw - 1, card_h - 1, 18, 0xffffff, 0.06f);
        if (!OnlineHosting(status)) {
            const float middle = top + card_h / 2;
            Icon(UiIcon::Globe, rx + rw / 2 - 20, middle - 72, Palette::TextSecondary, 40);
            Type(Tr(T::OnlineHostIntro), TypeRole::BodyLarge, rx + 48, middle - 16, rw - 96, Palette::Text, 1,
                 TextAlign::Center, 3);
            return;
        }
        const float x = rx + 28, w = rw - 56;
        const std::wstring port = std::to_wstring(status.port);
        const std::wstring local = status.local_address.empty() ? std::wstring{} : OnlineWiden(status.local_address);
        float y = top + 24;
        // On the same network: the console's own address.
        Type(Upper(Tr(T::OnlineShareLocal)), TypeRole::Caps, x, y, w, Palette::TextSecondary);
        Type(local.empty() ? std::wstring{Tr(T::OnlineThisConsole)} + L" : " + port : local + L" : " + port,
             TypeRole::HeadlineMedium, x, y + 22, w, Palette::Text);
        Type(Tr(T::OnlineShareLocalHow), TypeRole::Body, x, y + 62, w, Palette::TextHint);
        // Over the internet: the router has to send the port to this console.
        y += 112;
        Type(Upper(Tr(T::OnlineShareInternet)), TypeRole::Caps, x, y, w, Palette::TextSecondary);
        Type(I18n::Format(T::OnlineShareInternetHow,
                          {port, local.empty() ? std::wstring{Tr(T::OnlineThisConsole)} : local}),
             TypeRole::Body, x, y + 24, w, Palette::TextHint, 1, TextAlign::Leading, 3);
        // Who is in the room.
        y += 120;
        Round(x, y - 12, w, 1, 0.5f, 0xffffff, 0.08f);
        Type(Upper(I18n::Format(T::OnlinePlayers, {std::to_wstring(status.members.size()),
                                                    std::to_wstring(status.slots ? status.slots : page.fields.slots)})),
             TypeRole::Caps, x, y + 4, w, Palette::TextSecondary);
        const std::string own = OnlineNickname(page, user);
        y += 30;
        for (const auto& member : status.members) {
            if (y + 28 > OnlineBottom - 12) break;
            std::wstring name = OnlineWiden(member.nickname);
            if (member.nickname == own) name += L"  (" + std::wstring{Tr(T::OnlineYouHost)} + L")";
            Icon(UiIcon::User, x, y + 3, Palette::TextSecondary, 18);
            Type(name, TypeRole::LabelLarge, x + 28, y, w - 28, Palette::Text);
            y += 30;
        }
    }
    /// The Online tab's prompts: what A does on the focused row, the mode switch, the list's
    /// refresh and Back; the page's notice at the right.
    void DrawOnlineFooter(const LibraryView& view, float x, float y) {
        const auto& page = view.online;
        const auto phase = page.status.phase;
        if (page.nextendo) {
            DrawNextendoFooter(view, x, y);
            return;
        }
        if (page.in_chat) {
            const bool picking = page.chat.picking;
            x += ControlPrompt(Navigation::Play, Tr(picking ? T::ChatSend : T::ChatWrite), x, y);
            if (!picking) x += ControlPrompt(Navigation::Rescan, Tr(T::ChatQuick), x, y);
            ControlPrompt(Navigation::Back, Tr(T::Back), x, y);
            return;
        }
        T play = T::Change;
        if (page.host) {
            if (page.host_selected == OnlinePage::HostCreate)
                play = OnlineHosting(page.status) ? T::OnlineClose : T::OnlineCreate;
        } else if (OnlineInRooms(page)) {
            play = T::OnlineJoin;
        } else if (page.selected == OnlinePage::Connect) {
            play = phase == Online::Phase::Joined || phase == Online::Phase::Joining ? T::OnlineLeave : T::OnlineJoin;
        }
        x += ControlPrompt(Navigation::Play, Tr(play), x, y);
        x += ControlPrompt(Navigation::Pin, Tr(page.host ? T::OnlineModeJoin : T::OnlineModeHost), x, y);
        if (!page.host) x += ControlPrompt(Navigation::Rescan, Tr(T::OnlineRefresh), x, y);
        if (Network::Nextendo::ServiceAvailable) x += ControlPrompt(Navigation::Triggers, Tr(T::NetNextendo), x, y);
        x += ControlPrompt(Navigation::Back, Tr(T::Back), x, y);
        OnlineFooterNotice(view, x, y);
    }
    /// The page's notice, at the right of the prompts.
    void OnlineFooterNotice(const LibraryView& view, float x, float y) {
        const float right = 1280 - LibraryLayout::Margin;
        if (view.system.notice.empty() || x + 120 > right) return;
        Type(view.system.notice, TypeRole::Label, x, y + 8, right - x, Palette::TextHint, 1, TextAlign::Trailing);
    }
    void DrawNextendoFooter(const LibraryView& view, float x, float y) {
        using Network::Nextendo::Phase;
        const auto& page = view.online.nx;
        std::optional<T> play;
        if (page.in_games) {
            if (NextendoRowEntry(page, page.game, view.scan.entries) != NextendoPage::NoEntry) play = T::Play;
        } else {
            switch (page.selected) {
            case NextendoPage::Account:
                if (page.view.phase != Phase::SigningIn) play = NextendoSignedIn(page) ? T::NxSignOut : T::NxSignIn;
                break;
            default: play = T::Change; break;
            }
        }
        if (play) x += ControlPrompt(Navigation::Play, Tr(*play), x, y);
        if (!page.in_games && !DefaultAddress(page.selected).empty()) {
            x += ControlPrompt(Navigation::Pin, Tr(page.show_addresses ? T::NxAddressHide : T::NxAddressShow), x, y);
            x += ControlPrompt(Navigation::Options, Tr(T::NxAddressRestore), x, y);
        }
        x += ControlPrompt(Navigation::Rescan, Tr(T::NxCatalogRefresh), x, y);
        x += ControlPrompt(Navigation::Triggers, Tr(T::NetRooms), x, y);
        x += ControlPrompt(Navigation::Back, Tr(page.view.phase == Phase::SigningIn ? T::NxCancelSignIn : T::Back), x, y);
        OnlineFooterNotice(view, x, y);
    }
    /// The Settings tab: the categories at the left with the emulator's data under them, and the
    /// rows of the focused category at the right, live while the list has the focus.
    void DrawSettings(const LibraryView& view) {
        using namespace LibraryLayout;
        const auto& configuration = view.configuration;
        const auto& status = configuration.status;
        const std::size_t category = SettingsCategory(view);
        const bool in_pane = view.system.open || view.graphics.open || configuration.files || view.controller_panel;
        // The page's kicker: what it is and which build is installed.
        const auto kicker = Upper(Tr(T::SettingsTitle));
        const float kicker_width = MeasureType(kicker, TypeRole::Caps);
        Type(kicker, TypeRole::Caps, Margin, 92, kicker_width + 4, Palette::TextSecondary);
        Type(L"·", TypeRole::Label, Margin + kicker_width + 12, 92, 12, Palette::TextSecondary, 0.6f);
        Type(L"Jadyx " + version_text, TypeRole::Label, Margin + kicker_width + 28, 92, 300, Palette::TextHint);
        // The categories.
        static constexpr std::array<ConfigurationIcon, HomeRowCount> icons{
            ConfigurationIcon::Settings, ConfigurationIcon::Display, ConfigurationIcon::Controller,
            ConfigurationIcon::Folder};
        static constexpr std::array<T, HomeRowCount> titles{T::System, T::Graphics, T::ControllersAndKeyboard,
                                                            T::FileManager};
        for (std::size_t i = 0; i < HomeRowCount; ++i) {
            const float x = SettingsListX, y = SettingsListTop + i * SettingsListStride;
            const float w = SettingsListWidth, h = SettingsListHeight;
            const bool chosen = i == category;
            if (chosen && !in_pane) {
                FocusGlow(x, y, w, h, 14, 1);
                Round(x, y, w, h, 14, 0x333537);
            } else if (chosen) {
                Round(x, y, w, h, 14, Palette::RowActive, 0.9f);
            }
            std::wstring summary;
            if (i == HomeSystem) {
                summary = SystemRowValue(view.system, SystemPage::UserName) + L" · " +
                          SystemRowValue(view.system, SystemPage::InterfaceLanguage);
            } else if (i == HomeGraphics) {
                const auto& settings = view.graphics.settings;
                summary = (settings.frame_gen ? std::wstring{Tr(T::FrameGen)}
                                              : GraphicsRowValue(settings, GraphicsRow::Upscaling)) +
                          L" · " + std::wstring{Tr(T::ShaderBuild)} + L": " +
                          GraphicsRowValue(settings, GraphicsRow::Shaders);
            } else if (i == HomeControllers) {
                const auto label = ControllerLabel(view.panel.devices, view.options.controller_id);
                summary = view.options.controller_id.empty() ? I18n::Format(T::AutomaticValue, {label}) : label;
            } else {
                // Firmware newer than the keys: the version first, then the warning in place of the keys.
                summary = status.keys_ready && status.versions.KeysOlderThanFirmware() ?
                    FirmwareValue(status) + L" · " + std::wstring{Tr(T::KeysOutdated)} :
                    KeysValue(status) + L" · " + FirmwareValue(status);
            }
            const unsigned color = chosen ? Palette::Text : Palette::TextSecondary;
            Icon(icons[i], x + 18, y + (h - 22) / 2, color, 22);
            // Focus only brightens the entry: its text keeps its size and place.
            Type(Tr(titles[i]), TypeRole::LabelLarge, x + 56, y + 10, w - 92, chosen ? Palette::Text : Palette::TextHint);
            Type(summary, TypeRole::Label, x + 56, y + 31, w - 92, chosen ? Palette::TextHint : Palette::TextSecondary,
                 chosen ? 0.85f : 0.7f);
            Chevron(x + w - 22, y + h / 2, color);
            AddHit(x, y, w, h, LibraryHit::Category, i);
        }
        // The emulator's data: what the files on the console add up to.
        {
            const float x = SettingsListX, w = SettingsListWidth;
            const float y = SettingsListTop + static_cast<float>(HomeRowCount) * SettingsListStride + 18;
            Round(x, y, w, 204, 18, Palette::Surface, 0.82f);
            Outline(x + 0.5f, y + 0.5f, w - 1, 203, 18, 0xffffff, 0.06f);
            Type(Tr(T::EmulatorData), TypeRole::Caps, x + 20, y + 20, 200, Palette::TextSecondary);
            // Keys older than the firmware still run games, but part of the firmware stays sealed.
            const bool outdated = status.keys_ready && status.versions.KeysOlderThanFirmware();
            const auto keys = Tr(!status.keys_ready ? T::KeysMissing : outdated ? T::KeysOutdated : T::KeysReady);
            const float chip = MeasureType(keys, TypeRole::Label) + 24;
            Chip(keys, x + w - 20 - chip, y + 15, status.keys_ready && !outdated ? Palette::Text : Palette::Warning);
            const float tile_w = (w - 40 - 12) / 2;
            const auto tile = [&](float tx, std::wstring_view label, const std::wstring& value) {
                Round(tx, y + 54, tile_w, 68, 12, Palette::Canvas, 0.7f);
                Type(label, TypeRole::Label, tx + 12, y + 64, tile_w - 24, Palette::TextSecondary);
                Type(value, TypeRole::HeadlineSmall, tx + 12, y + 84, tile_w - 24, Palette::Text);
            };
            // The version once it has been read; until then (or when unreadable) the file count.
            const auto& firmware = status.versions.firmware;
            tile(x + 20, Tr(firmware.empty() ? T::SettingsFirmwareFiles : T::SettingsFirmwareVersion),
                 firmware.empty() ? std::to_wstring(status.firmware_files) : std::wstring{winrt::to_hstring(firmware)});
            const int generation = status.keys_ready ? status.versions.key_generation : -1;
            tile(x + 20 + tile_w + 12, Tr(T::SettingsKeyGeneration), generation < 0 ? std::wstring{L"—"} : std::to_wstring(generation));
            const auto line = [&](float ly, std::wstring_view label, const std::wstring& value) {
                Type(label, TypeRole::Label, x + 20, ly, w - 120, Palette::TextSecondary);
                Type(value, TypeRole::Label, x + w - 120, ly, 100, Palette::Text, 1, TextAlign::Trailing);
            };
            line(y + 140, Tr(T::SettingsGameFolders), std::to_wstring(status.sources.size()));
            line(y + 168, Tr(T::SettingsLibraryGames),
                 view.loading ? std::wstring{L"…"} : std::to_wstring(view.scan.entries.size()));
        }
        // The category's page.
        static constexpr std::array<T, HomeRowCount> pages{T::SystemTitle, T::Graphics, T::ControllersAndKeyboard,
                                                           T::FileManager};
        static constexpr std::array<T, HomeRowCount> about{T::SystemSubtitle, T::GraphicsSubtitle, T::ControllerSubtitle,
                                                           T::FilesSubtitle};
        const float px = SettingsPaneX, pw = SettingsPaneWidth;
        // A controller section's own title replaces the page's (controller_sections.h).
        T page_title = pages[category], page_about = about[category];
        if (category == HomeControllers && view.controller_panel) {
            switch (view.controller_section) {
            case SectionRightStick: page_title = T::RightStickPage; page_about = T::ControllerSectionSubtitle; break;
            case SectionMouse: page_title = T::MousePage; page_about = T::ControllerSectionSubtitle; break;
            case SectionRumble: page_title = T::RumbleRow; page_about = T::ControllerSectionSubtitle; break;
            case SectionGyro: page_title = T::GyroPage; page_about = T::GyroTurnOnInGame; break;
            case SectionDsu: page_title = T::DsuPage; page_about = T::DsuPageSubtitle; break;
            default: break;
            }
        }
        // As a graphics section's (graphics_page.h).
        if (category == HomeGraphics && view.graphics.open && view.graphics.cursor.section) {
            page_title = GraphicsSectionTitle(*view.graphics.cursor.section);
            page_about = GraphicsSectionHint(*view.graphics.cursor.section);
        }
        if (category == HomeSystem && view.system.stats_open) {
            page_title = T::PerformanceStats;
            page_about = T::StatsPageHint;
        }
        Type(Tr(page_title), TypeRole::HeadlineLarge, px, 122, pw, Palette::Text);
        Type(Tr(page_about), TypeRole::Body, px, 176, pw, Palette::TextSecondary);
        const auto rows = SettingsRows(view, category);
        if (rows.empty()) return;
        std::size_t selected = !in_pane ? SIZE_MAX :
            category == HomeSystem ? (view.system.stats_open ? view.system.stats_selected : view.system.selected) :
            category == HomeGraphics ? view.graphics.cursor.selected :
            category == HomeFiles ? configuration.selected : view.controller_row;
        // A live list (the DSU page's) can shrink between the session's step and this draw.
        if (selected != SIZE_MAX && selected >= rows.size()) selected = rows.size() - 1;
        const std::size_t visible = std::min(rows.size(), SettingsVisibleRows);
        const std::size_t first = selected != SIZE_MAX && selected >= visible ? selected - visible + 1 : 0;
        const float card_h = visible * SettingsRowStride - (SettingsRowStride - SettingsRowHeight) + 24;
        Round(px, SettingsRowsTop - 12, pw, card_h, 18, Palette::Surface, 0.82f);
        Outline(px + 0.5f, SettingsRowsTop - 11.5f, pw - 1, card_h - 1, 18, 0xffffff, 0.06f);
        for (std::size_t i = first; i < first + visible; ++i) {
            const float y = SettingsRowsTop + (i - first) * SettingsRowStride;
            DrawSettingsRow(rows[i], px + 12, y, pw - 24, SettingsRowHeight, i == selected, in_pane ? 1.0f : 0.75f);
            AddHit(px + 12, y, pw - 24, SettingsRowHeight, LibraryHit::SettingRow, i);
        }
        ScrollIndicator(px + pw + 8, SettingsRowsTop, card_h - 24, first, visible, rows.size());
    }
    void DrawSettingsRow(const SettingsRow& row, float x, float y, float w, float h, bool focused, float alpha) {
        using Kind = SettingsRow::Kind;
        if (focused) {
            FocusGlow(x, y, w, h, 12, 1);
            Round(x, y, w, h, 12, 0x333537);
        } else {
            Round(x, y, w, h, 12, Palette::Canvas, 0.55f);
        }
        const float middle = y + h / 2;
        float right = x + w - 16;
        // The control at the right, drawn first: the texts take the room it leaves.
        switch (row.kind) {
        case Kind::Toggle:
            right -= 52;
            Switch(right, middle - 14, row.on, focused);
            break;
        case Kind::Segments: {
            constexpr float pad = 14, inset = 3, height = 32;
            float width = 2 * inset;
            for (const auto& label : row.segments) width += MeasureType(label, TypeRole::LabelLarge) + 2 * pad;
            right -= width;
            Round(right, middle - height / 2, width, height, 9, Palette::Graphite, 0.9f);
            float cursor = right + inset;
            for (std::size_t i = 0; i < row.segments.size(); ++i) {
                const float segment = MeasureType(row.segments[i], TypeRole::LabelLarge) + 2 * pad;
                const bool on = i == row.on_segment;
                if (on) Round(cursor, middle - height / 2 + inset, segment, height - 2 * inset, 7, Palette::Accent);
                Type(row.segments[i], TypeRole::LabelLarge, cursor, middle - 10, segment,
                     on ? Palette::OnAccent : Palette::TextSecondary, alpha, TextAlign::Center);
                cursor += segment;
            }
            break;
        }
        case Kind::Choice: {
            // A capsule with the value; the arrows say left and right change it.
            const float text = std::min(MeasureType(row.value, TypeRole::LabelLarge) + 4, w * 0.45f);
            const float width = text + 2 * 30;
            right -= width;
            Round(right, middle - 16, width, 32, 9, Palette::Graphite, 0.9f);
            Type(row.value, TypeRole::LabelLarge, right + 30, middle - 10, text, Palette::Text, alpha);
            const unsigned arrows = focused ? Palette::Text : Palette::TextSecondary;
            Chevron(right + 16, middle, arrows, true);
            Chevron(right + width - 14, middle, arrows);
            break;
        }
        case Kind::Open:
        case Kind::Value: {
            if (row.kind == Kind::Open) {
                Chevron(right - 4, middle, focused ? Palette::Text : Palette::TextSecondary);
                right -= 22;
            }
            if (!row.value.empty()) {
                const float text = std::min(MeasureType(row.value, TypeRole::LabelLarge) + 4, w * 0.5f);
                right -= text;
                Type(row.value, TypeRole::LabelLarge, right, middle - 10, text,
                     row.warning ? Palette::Warning : focused ? Palette::Text : Palette::TextHint, alpha);
            }
            break;
        }
        }
        const float text_w = right - (x + 18) - 20;
        if (row.hint.empty()) {
            Type(row.title, TypeRole::LabelLarge, x + 18, middle - 10, text_w, Palette::Text, alpha);
        } else {
            Type(row.title, TypeRole::LabelLarge, x + 18, y + 7, text_w, Palette::Text, alpha);
            Type(row.hint, TypeRole::Label, x + 18, y + 28, text_w, focused ? Palette::TextHint : Palette::TextSecondary,
                 alpha);
        }
    }
    void DrawNameEditor(const SystemPage& page) {
        using L = SystemPageLayout;
        using K = TextEntryPanelLayout;
        brush->SetColor(D2D1::ColorF(0, 0, 0, 0.86f));
        target->FillRectangle(D2D1::RectF(0, 0, 1280, 720), brush.Get());
        Round(L::EditorX, L::EditorY, K::Width, K::Height, 22, Palette::Surface);
        T title = T::UserName, hint = T::NameEditorHint;
        switch (page.editor_purpose) {
        case EditorPurpose::OnlineNickname: title = T::OnlineNickname; hint = T::OnlineNicknameEditorHint; break;
        case EditorPurpose::OnlineAddress: title = T::OnlineAddress; hint = T::OnlineAddressEditorHint; break;
        case EditorPurpose::OnlinePort: title = T::OnlinePort; hint = T::OnlinePortEditorHint; break;
        case EditorPurpose::OnlinePassword: title = T::OnlinePassword; hint = T::OnlinePasswordEditorHint; break;
        case EditorPurpose::RoomPassword: title = T::OnlineRoomPassword; hint = T::OnlinePasswordEditorHint; break;
        case EditorPurpose::HostName: title = T::OnlineRoomName; hint = T::OnlineRoomNameEditorHint; break;
        case EditorPurpose::HostSlots: title = T::OnlineSlots; hint = T::OnlineSlotsEditorHint; break;
        case EditorPurpose::HostPort: title = T::OnlinePort; hint = T::OnlinePortEditorHint; break;
        case EditorPurpose::HostPassword: title = T::OnlinePassword; hint = T::OnlinePasswordEditorHint; break;
        case EditorPurpose::ChatMessage: title = T::ChatMessageTitle; hint = T::ChatEditorHint; break;
        case EditorPurpose::DsuAddress: title = T::DsuAddTitle; hint = T::DsuPageSubtitle; break;
        case EditorPurpose::NextendoServer: title = T::NxServer; hint = T::NxServerEditorHint; break;
        case EditorPurpose::NextendoNat: title = T::NxNat; hint = T::NxNatEditorHint; break;
        case EditorPurpose::NetworkFolder: title = T::NetworkFolderTitle; hint = T::NetworkFolderHint; break;
        case EditorPurpose::NetworkFolderUser: title = T::NetworkFolderUser; hint = T::NetworkFolderUserHint; break;
        case EditorPurpose::NetworkFolderPassword: title = T::OnlinePassword; hint = T::NetworkFolderPasswordHint; break;
        case EditorPurpose::UserName: break;
        }
        DrawTextEntryPanel(*this, {*page.name_editor, Tr(title), Tr(hint), page.editor_notice,
                                   page.editor_purpose == EditorPurpose::NetworkFolderPassword},
                           L::EditorX, L::EditorY);
        const float left = L::EditorX + K::Left;
        const float footer = L::EditorY + K::Footer;
        if (prompt_family == PromptFamily::Keyboard) {
            Text(Tr(T::NameEditorKeyboardHelp), left, footer + 6, 15, Palette::TextSecondary, K::BoxWidth, 24);
        } else {
            ControlPrompt(Navigation::Play, Tr(T::TypeKey), left, footer);
            ControlPrompt(Navigation::AddFolder, Tr(T::DeleteKey), left + 190, footer);
            ControlPrompt(Navigation::Space, Tr(T::SpaceKey), left + 380, footer);
            ControlPrompt(Navigation::Options, Tr(T::DoneKey), left + 570, footer);
            ControlPrompt(Navigation::Back, Tr(T::Cancel), left + 760, footer);
        }
    }
    struct KeyFace {
        std::wstring_view letters;
        unsigned color;
    };
    /// The key or button that does `action` for the controller in use, and its letter's color.
    KeyFace PromptKey(Navigation action) const {
        if (prompt_family == PromptFamily::Keyboard) {
            switch (action) {
            case Navigation::Play: return {L"Enter", Palette::Text};
            case Navigation::Settings: return {L"F1", Palette::Text};
            case Navigation::Options: return {L"F2", Palette::Text};
            case Navigation::Back: return {L"Esc", Palette::Text};
            case Navigation::AddFolder: return {L"O", Palette::Text};
            case Navigation::Space: return {L"Y", Palette::Text};
            case Navigation::Refresh:
            case Navigation::Rescan: return {L"R", Palette::Text};
            case Navigation::Pin: return {L"F", Palette::Text};
            default: return {L"Q", Palette::Text};
            }
        }
        // Xbox letters keep their colors; Nintendo's are monochrome, and its A/B never swap.
        const bool xbox = prompt_family == PromptFamily::Xbox;
        const auto face = [&](std::wstring_view letter, unsigned color) {
            return KeyFace{letter, xbox ? color : ButtonColor::Neutral};
        };
        const bool swap = swap_prompt_faces;
        switch (action) {
        case Navigation::Play:
            return xbox && swap ? face(L"B", ButtonColor::B) : face(L"A", ButtonColor::A);
        case Navigation::Back:
            return xbox && swap ? face(L"A", ButtonColor::A) : face(L"B", ButtonColor::B);
        case Navigation::Settings: return {xbox ? L"View" : L"−", ButtonColor::Neutral};
        case Navigation::Options: return {xbox ? L"Menu" : L"+", ButtonColor::Neutral};
        case Navigation::AddFolder:
        case Navigation::Rescan: return swap ? face(L"Y", ButtonColor::Y) : face(L"X", ButtonColor::X);
        case Navigation::Space:
        case Navigation::Pin:
        case Navigation::Refresh: return swap ? face(L"X", ButtonColor::X) : face(L"Y", ButtonColor::Y);
        default: return {xbox ? L"LB" : L"L", ButtonColor::Neutral};
        }
    }
    Content::Keys ContentKeys() const {
        const auto key = [&](Navigation action) {
            const auto face = PromptKey(action);
            return Content::Key{face.letters, face.color};
        };
        return {key(Navigation::Play), key(Navigation::Back), key(Navigation::AddFolder), key(Navigation::Refresh)};
    }
    /// A prompt's label after its badges; returns the label's width.
    float PromptLabel(std::wstring_view label, float x, float y) {
        const float width = MeasureType(label, TypeRole::LabelLarge);
        Type(label, TypeRole::LabelLarge, x, y + 6, width + 4, Palette::TextSecondary);
        return width;
    }
    /// The badge of the button that does `action`, and its label, on a 32 px line; returns the
    /// width it took with the gap to the next prompt.
    float ControlPrompt(Navigation action, std::wstring_view label, float x, float y) {
        if (action == Navigation::Explore) {
            // The d-pad (the arrow keys on a keyboard): a cross in the badge.
            Round(x, y + 5, 22, 22, 11, Palette::Graphite);
            Outline(x + 0.5f, y + 5.5f, 21, 21, 10.5f, 0xffffff, 0.15f);
            Round(x + 9, y + 10, 4, 12, 1, Palette::Text);
            Round(x + 5, y + 14, 12, 4, 1, Palette::Text);
            return 30 + PromptLabel(label, x + 30, y) + 28;
        }
        if (action == Navigation::Tabs || action == Navigation::Triggers) {
            const bool keyboard = prompt_family == PromptFamily::Keyboard;
            const bool nintendo = prompt_family == PromptFamily::Nintendo;
            const bool triggers = action == Navigation::Triggers;
            const std::wstring_view previous = triggers ? (keyboard ? L"PgUp" : nintendo ? L"ZL" : L"LT")
                                                        : (keyboard ? L"Q" : nintendo ? L"L" : L"LB");
            const std::wstring_view next = triggers ? (keyboard ? L"PgDn" : nintendo ? L"ZR" : L"RT")
                                                    : (keyboard ? L"E" : nintendo ? L"R" : L"RB");
            const float first = BadgeWidth(previous), second = BadgeWidth(next);
            Badge(previous, x + first / 2, y + 16, Palette::Text);
            Badge(next, x + first + 6 + second / 2, y + 16, Palette::Text);
            const float badges = first + 6 + second + 8;
            return badges + PromptLabel(label, x + badges, y) + 28;
        }
        const auto key = PromptKey(action);
        return Prompt(key.letters, key.color, label, x, y);
    }
    /// The width ControlPrompt takes for a one-badge prompt, to lay it out before drawing it.
    float PromptWidth(Navigation action, std::wstring_view label) {
        return BadgeWidth(PromptKey(action).letters) + 8 + MeasureType(label, TypeRole::LabelLarge) + 28;
    }
    /// Eases `tween` toward the row `first`; a jump of more than a page (a new tab) lands at once.
    static float FollowRow(Tween& tween, std::size_t first, float page, Tween::Clock::time_point now) {
        const float target = static_cast<float>(first);
        if (std::abs(target - tween.Value(now)) > page) tween.Snap(target);
        else tween.Set(target, now);
        return tween.Value(now);
    }
    /// The game's options, and the option page open over them.
    void DrawGameOptions(const GameOptionsView& view) {
        hits.clear();
        manager_targets = (view.page.page == GameOption::Cheats && view.cheats) ||
            (view.page.page == GameOption::Mods && view.mods && view.mods_page &&
            view.mods_page->screen == Mods::ModsScreen::List && !view.mods->Busy());
        if (view.content && !view.game) {
            Content::DrawContentPanel(*this, *view.content, Tr(T::ContentOverview), ContentKeys());
            return;
        }
        const LibraryEntry& game = *view.game;
        const bool modal = view.page.page == GameOption::Mods && view.mods_page &&
                           view.mods_page->screen != Mods::ModsScreen::List;
        const bool expandable = view.page.page == GameOption::Mods || view.page.page == GameOption::Cheats;
        const float body_bottom = view.page.page == GameOption::Mods && view.mods_page &&
            view.mods_page->tab == Mods::ModsTab::Explore ? GameOptionsLayout::GridBottom : GameOptionsLayout::ListBottom;
        const auto now = Tween::Clock::now();
        management_collapse.Set(expandable && view.page.focus == GameOptionsFocus::Content ? GameOptionsLayout::HeroCollapse : 0.0f, now);
        const float offset = expandable && !modal ? management_collapse.Value(now) : 0;
        const bool keyboard = prompt_family == PromptFamily::Keyboard;
        const bool nintendo = prompt_family == PromptFamily::Nintendo;
        const std::wstring_view previous_tab = keyboard ? L"PgUp" : nintendo ? L"ZL" : L"LT";
        const std::wstring_view next_tab = keyboard ? L"PgDn" : nintendo ? L"ZR" : L"RT";
        constexpr float footer = GameOptionsLayout::Footer;
        // B, the way out, always ends the bar at the right margin.
        const auto back_prompt = [&](std::wstring_view label) {
            const float width = BadgeWidth(PromptKey(Navigation::Back).letters) + 8 +
                                MeasureType(label, TypeRole::LabelLarge);
            ControlPrompt(Navigation::Back, label, 1224 - width, footer);
        };
        D2D1_MATRIX_3X2_F base_transform;
        target->GetTransform(&base_transform);
        const auto begin_body = [&] {
            if (modal) return;
            target->PushAxisAlignedClip(D2D1::RectF(0, GameOptionsLayout::BodyTop - offset, 1280, body_bottom), D2D1_ANTIALIAS_MODE_ALIASED);
            target->SetTransform(D2D1::Matrix3x2F::Translation(0, -offset) * base_transform);
            manager_offset = offset;
            manager_bottom = body_bottom;
            manager_clip = true;
        };
        const auto end_body = [&] {
            if (modal) return;
            target->SetTransform(base_transform);
            target->PopAxisAlignedClip();
            manager_offset = 0;
            manager_clip = false;
        };
        // The triggers move between the page's own tabs; the bumpers between the game's options.
        const auto internal_prompt = [&](std::wstring_view label, float left) {
            const float first = BadgeWidth(previous_tab);
            Badge(previous_tab, left + first / 2, footer + 16, Palette::Text);
            return first + 6 + Prompt(next_tab, Palette::Text, label, left + first + 6, footer);
        };

        Round(0, 0, 1280, 720, 0, Palette::Canvas, 0.86f);
        if (view.page.page == GameOption::Cheats && view.cheats) {
            using L = Cheats::CheatsLayout;
            constexpr float x = (1280 - L::Width) / 2, y = (720 - L::Height) / 2;
            const Cheats::CheatsView manager{*view.cheats, view.cheats_page, game.name, view.notice, false,
                view.page.focus == GameOptionsFocus::Content, view.page.focus == GameOptionsFocus::ManagerTabs,
                previous_tab, next_tab, FollowRow(list_scroll, view.cheats_page.first, L::VisibleRows, now)};
            begin_body();
            Cheats::DrawCheatsPanel(*this, manager, x, y);
            end_body();
            Round(0, body_bottom, 1280, 720 - body_bottom, 0, Palette::Canvas);
            Round(40, GameOptionsLayout::FooterLine, 1200, 1, 0, Palette::Graphite);
            Cheats::DrawCheatsStatus(*this, manager, x, y);
            if (view.page.focus == GameOptionsFocus::Content) {
                float next = 56;
                next += ControlPrompt(Navigation::Play, Tr(T::ToggleCheat), next, footer);
                next += ControlPrompt(Navigation::AddFolder, Tr(T::AllCheats), next, footer);
                if (Cheats::CheatTabCount(view.cheats->Catalog()) > 1)
                    next += internal_prompt(Tr(T::Category), next);
                ControlPrompt(Navigation::Refresh, Tr(T::Refresh), next, footer);
                back_prompt(Tr(T::Back));
            }
        } else if (view.page.page == GameOption::Mods && view.mods && view.mods_page) {
            using L = Mods::ModsLayout;
            using Button = Mods::ModsPrompt::Button;
            constexpr float x = (1280 - L::Width) / 2, y = (720 - L::Height) / 2;
            const Mods::ModsView manager{*view.mods, *view.mods_page, game.name, view.notice,
                view.page.focus == GameOptionsFocus::Content, view.page.focus == GameOptionsFocus::ManagerTabs,
                previous_tab, next_tab, PromptKey(Navigation::Play).letters, PromptKey(Navigation::Play).color,
                FollowRow(list_scroll, view.mods_page->first, L::VisibleRows, now),
                FollowRow(grid_scroll, view.mods_page->card_first / L::Columns, 2, now), body_bottom + offset};
            begin_body();
            Mods::DrawModsPanel(*this, manager, x, y);
            end_body();
            if (!modal) {
                Round(0, body_bottom, 1280, 720 - body_bottom, 0, Palette::Canvas);
                Round(40, GameOptionsLayout::FooterLine, 1200, 1, 0, Palette::Graphite);
                Mods::DrawModsStatus(*this, manager, x, y);
            }
            float next = 56;
            for (const auto& prompt : Mods::ModsPrompts(*view.mods, *view.mods_page)) {
                // On the tab bars, the bars' own prompts below speak instead.
                if (!modal && view.page.focus != GameOptionsFocus::Content) break;
                const auto label = Tr(prompt.label);
                if (prompt.button == Button::B) {
                    back_prompt(label);
                    continue;
                }
                const Navigation action = prompt.button == Button::A      ? Navigation::Play
                                          : prompt.button == Button::X    ? Navigation::AddFolder
                                          : prompt.button == Button::Y    ? Navigation::Refresh
                                          : prompt.button == Button::Menu ? Navigation::Options
                                                                          : Navigation::Tabs;
                next += action == Navigation::Tabs ? internal_prompt(label, next) :
                    ControlPrompt(action, label, next, footer);
            }
        } else if (view.content) {
            Content::DrawContentPanel(*this, *view.content, game.name, ContentKeys());
        } else {
            ManagementSurface(0, 0, 1280, 720, GameOptionsLayout::Footer);
            // The panes that act in place: what A does, explained, and A once more confirms it.
            const auto in_place = [&](GameOption option, std::wstring_view body, std::wstring_view action) {
                Card(56, 214, 1168, 264, 24);
                Icon(GameOptionIcon(option), 80, 240, Palette::Text);
                Type(Tr(GameOptionTitle(option)), TypeRole::HeadlineMedium, 132, 234, 1056, Palette::Text);
                Type(body, TypeRole::BodyLarge, 80, 298, 1120, Palette::TextHint, 1, TextAlign::Leading, 3);
                if (!action.empty()) Prompt(PromptKey(Navigation::Play).letters, Palette::Text, action, 80, 404);
            };
            const auto option = GameOptions()[view.page.selected];
            if (option == GameOption::Pulse) {
                const auto pulse = game.pulse_saved.empty() ? std::wstring{Tr(T::PulseNone)} :
                    I18n::Format(game.pulse_current ? T::PulseSavedOn : T::PulseSavedOther, {game.pulse_saved});
                const auto discard = I18n::Format(T::PulseDiscardConfirm, {PromptKey(Navigation::Play).letters});
                in_place(option, pulse, game.pulse_saved.empty() ? std::wstring_view{} : std::wstring_view{discard});
            } else if (option == GameOption::Graphics && view.graphics && view.global_graphics) {
                // The graphics sections and the reset row, or the open section's rows: each one the
                // game's own or what it follows. They may not all fit: the window follows the focus.
                const auto& cursor = view.graphics_cursor;
                const auto focused_row = GraphicsCursorRow(cursor, true);
                const bool advanced = focused_row && IsAdvancedRow(*focused_row) && *focused_row != GraphicsRow::ResetAdvanced;
                std::wstring header{Tr(advanced ? T::GameGraphicsAdvancedHint : T::GameGraphicsHint)};
                if (cursor.section) header = std::wstring{Tr(GraphicsSectionTitle(*cursor.section))} + L" · " + header;
                Type(header, TypeRole::Body, 56, 222, 1168, Palette::TextSecondary);
                std::vector<SettingsRow> items;
                if (!cursor.section) {
                    for (const GraphicsSection section : GraphicsSections(true))
                        items.push_back({SettingsRow::Kind::Open, std::wstring{Tr(GraphicsSectionTitle(section))},
                                         std::wstring{Tr(GraphicsSectionHint(section))}, {}});
                    items.push_back({SettingsRow::Kind::Open, std::wstring{Tr(GraphicsRowTitle(GraphicsRow::ResetAdvanced))},
                                     GraphicsRowHint(GraphicsRow::ResetAdvanced), {}});
                } else {
                    for (const GraphicsRow row : GraphicsSectionRows(*cursor.section, true))
                        items.push_back({SettingsRow::Kind::Choice, std::wstring{Tr(GraphicsRowTitle(row))},
                                         GraphicsRowHint(row),
                                         GameGraphicsRowValue(*view.global_graphics, *view.graphics, row)});
                }
                const bool focused = view.page.focus == GameOptionsFocus::Content;
                static constexpr std::size_t Visible = 6;
                const std::size_t shown = std::min(items.size(), Visible);
                const std::size_t first = cursor.selected >= Visible ? cursor.selected - Visible + 1 : 0;
                for (std::size_t i = first; i < first + shown && i < items.size(); ++i) {
                    const float y = 262 + static_cast<float>(i - first) * SettingsRowStride;
                    DrawSettingsRow(items[i], 56, y, 1168, SettingsRowHeight, focused && i == cursor.selected, 1.0f);
                }
                ScrollIndicator(1232, 262, Visible * SettingsRowStride - (SettingsRowStride - SettingsRowHeight), first,
                                Visible, items.size());
                if (focused) {
                    float next = 56;
                    next += ControlPrompt(Navigation::Play, Tr(cursor.section ? T::Change : T::Open), next, footer);
                    ControlPrompt(Navigation::Refresh, Tr(T::GameGraphicsSync), next, footer);
                    back_prompt(Tr(T::Back));
                }
            } else if (option == GameOption::Remove) {
                const bool external = IsStoragePath(game.launch_path);
                in_place(option, Tr(external ? T::GameRemoveExternal :
                                    view.other_copies ? T::GameRemoveCopyWarning : T::GameRemoveWarning),
                         external ? std::wstring_view{} : Tr(T::GameRemove));
            } else {
                // No pane to show: the game's title is on its way, or this game cannot have one.
                const T waiting = game.title_loaded && !view.page.activate ? T::GameOptionUnavailable : T::CheatsUnavailable;
                Type(view.notice.empty() ? Tr(waiting) : view.notice, TypeRole::BodyLarge, 56, 230, 1168, Palette::TextHint,
                     1, TextAlign::Leading, 3);
            }
        }
        if (view.mods_page && view.page.page == GameOption::Mods &&
            view.mods_page->screen != Mods::ModsScreen::List) return; // A modal covers the game content.
        // The global header stays fixed; the game's line folds up behind it.
        using G = GameOptionsLayout;
        Round(0, G::GlobalHeaderBottom, 1280, G::BodyTop - G::GlobalHeaderBottom - offset, 0, Palette::Canvas);
        if (offset < G::HeroCollapse) {
            target->PushAxisAlignedClip(D2D1::RectF(0, G::GlobalHeaderBottom, 1280, G::HeroClipBottom - offset),
                                        D2D1_ANTIALIAS_MODE_ALIASED);
            const float top = G::HeroTop - offset;
            Cover(game, 56, top, G::HeroHeight);
            const float title_left = 56 + G::HeroHeight + 16;
            const float title_width = std::min(MeasureType(game.name, TypeRole::HeadlineMedium), 640.0f);
            Type(game.name, TypeRole::HeadlineMedium, title_left, top + 6, title_width + 4, Palette::Text);
            // Who made it, its version and its build, on the title's line.
            std::wstring about = game.developer;
            const auto add = [&](std::wstring_view part) {
                if (part.empty()) return;
                if (!about.empty()) about += L"  \u00b7  ";
                about += part;
            };
            add(game.display_version);
            if (std::any_of(game.build_id.begin(), game.build_id.end(), [](auto byte) { return byte != 0; })) {
                std::wstring build = L"Build ";
                constexpr wchar_t hex[] = L"0123456789ABCDEF";
                for (auto byte : game.build_id) { build += hex[byte >> 4]; build += hex[byte & 15]; }
                add(build);
            }
            const float about_left = title_left + title_width + 20;
            Type(about, TypeRole::Label, about_left, top + 17, 1224 - about_left, Palette::TextHint);
            target->PopAxisAlignedClip();
        }
        const auto options = GameOptions();
        const float sections = G::SectionsTop - offset;
        Round(56, sections, 1168, G::SectionsHeight, G::SectionsHeight / 2, Palette::Surface);
        Badge(keyboard ? L"Q" : nintendo ? L"L" : L"LB", 80, sections + G::SectionsHeight / 2, Palette::Text);
        Badge(keyboard ? L"E" : nintendo ? L"R" : L"RB", 1200, sections + G::SectionsHeight / 2, Palette::Text);
        // The bar spans the bumpers' gap: each option takes the width of its name, and all share
        // what is left over (or give up the same part of it when a language needs more).
        float names = 0;
        for (const auto option : options) names += MeasureType(Tr(GameOptionTitle(option)), TypeRole::LabelLarge) + 20;
        const float spare = (1080.0f - names) / static_cast<float>(options.size());
        float next_left = 100;
        for (std::size_t i = 0; i < options.size(); ++i) {
            const float left = next_left;
            const float tab_width = MeasureType(Tr(GameOptionTitle(options[i])), TypeRole::LabelLarge) + 20 + spare;
            next_left += tab_width;
            const bool active = i == view.page.selected;
            if (active) Round(left, sections + 4, tab_width - 4, 36, 18,
                (view.page.focus == GameOptionsFocus::Sections) ? Palette::Accent : Palette::RowActive);
            Type(Tr(GameOptionTitle(options[i])), TypeRole::LabelLarge, left + 6, sections + 12,
                tab_width - 16, active && (view.page.focus == GameOptionsFocus::Sections) ? Palette::OnAccent :
                active ? Palette::Text : Palette::TextHint, 1, TextAlign::Center);
            AddHit(left, sections + 4, tab_width - 4, 36, LibraryHit::GameOptionSelect, i);
        }
        // A confirmation names the key that confirms on this controller ("{0}").
        if (!view.notice.empty() && view.page.page != GameOption::Mods && view.page.page != GameOption::Cheats)
            Type(I18n::Format(view.notice, {PromptKey(Navigation::Play).letters}), TypeRole::Label, 56, G::Status,
                 1168, Palette::Warning);
        // The panes that act in place have no prompts of their own; on the manager's tabs (a
        // pointer put the focus there), the bar's prompts speak over the pane's.
        if (view.page.focus != GameOptionsFocus::Content || !view.page.page) {
            Round(0, G::FooterLine + 1, 1280, 720 - G::FooterLine - 1, 0, Palette::Canvas);
            float next = 56;
            next += view.page.focus == GameOptionsFocus::ManagerTabs ? internal_prompt(Tr(T::Category), next) :
                ControlPrompt(Navigation::Tabs, Tr(T::Category), next, footer);
            if (view.page.focus == GameOptionsFocus::ManagerTabs)
                Prompt(L"\u2193", Palette::Text, Tr(T::Select), next, footer);
            back_prompt(Tr(T::Back));
        }

    }
    /// A picture file in memory (PNG, JPEG...) decoded to side x side; null when it is not one.
    ComPtr<ID2D1Bitmap1> DecodeSquare(const void* data, std::size_t size, UINT side) {
        ComPtr<ID2D1Bitmap1> bitmap;
        if (size == 0 || size > 0xffffffffu) return bitmap;
        try {
            ComPtr<IWICStream> stream;
            winrt::check_hresult(wic->CreateStream(&stream));
            winrt::check_hresult(stream->InitializeFromMemory(static_cast<BYTE*>(const_cast<void*>(data)),
                                                             static_cast<DWORD>(size)));
            ComPtr<IWICBitmapDecoder> decoder;
            winrt::check_hresult(wic->CreateDecoderFromStream(stream.Get(), nullptr,
                WICDecodeMetadataCacheOnDemand, &decoder));
            ComPtr<IWICBitmapFrameDecode> frame;
            winrt::check_hresult(decoder->GetFrame(0, &frame));
            UINT w, h;
            winrt::check_hresult(frame->GetSize(&w, &h));
            if (w == 0 || h == 0 || w > 4096 || h > 4096)
                winrt::throw_hresult(E_INVALIDARG);
            ComPtr<IWICBitmapScaler> scaler;
            winrt::check_hresult(wic->CreateBitmapScaler(&scaler));
            winrt::check_hresult(scaler->Initialize(frame.Get(), side, side, WICBitmapInterpolationModeFant));
            ComPtr<IWICFormatConverter> converter;
            winrt::check_hresult(wic->CreateFormatConverter(&converter));
            winrt::check_hresult(converter->Initialize(scaler.Get(), GUID_WICPixelFormat32bppPBGRA,
                WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom));
            winrt::check_hresult(target->CreateBitmapFromWicBitmap(converter.Get(), nullptr, &bitmap));
        } catch (const winrt::hresult_error&) {
            bitmap.Reset();
        }
        return bitmap;
    }
    /// The entry's icon decoded to 256x256, or nullptr while it is not read (or not a picture).
    ID2D1Bitmap1* CoverBitmap(const LibraryEntry& entry) {
        // The launch path is unique; relative paths repeat across internal and USB sources.
        auto found = covers.find(entry.launch_path);
        if (found == covers.end()) {
            if (entry.icon.empty()) return nullptr;
            auto bitmap = DecodeSquare(entry.icon.data(), entry.icon.size(), 256);
            // The rail and four rows of the collection: 256x256 BGRA, 256 KiB each.
            if (covers.size() >= MaxCovers) covers.clear();
            found = covers.emplace(entry.launch_path, std::move(bitmap)).first;
        }
        return found->second.Get();
    }
    /// The Nextendo account picture (128x128), decoded once per download; null: draw the initial.
    ID2D1Bitmap1* AvatarBitmap(const std::shared_ptr<const std::string>& bytes) {
        if (bytes != avatar_source) {
            avatar_source = bytes;
            avatar_bitmap = bytes ? DecodeSquare(bytes->data(), bytes->size(), 128) : ComPtr<ID2D1Bitmap1>{};
        }
        return avatar_bitmap.Get();
    }
    /// A round picture at (x, y), size across, under a hairline ring.
    void RoundPicture(ID2D1Bitmap1* bitmap, float x, float y, float size) {
        if (!circle_mask) {
            ComPtr<ID2D1Factory> factory;
            target->GetFactory(&factory);
            winrt::check_hresult(factory->CreateEllipseGeometry(D2D1::Ellipse(D2D1::Point2F(0.5f, 0.5f), 0.5f, 0.5f),
                                                                &circle_mask));
        }
        D2D1_LAYER_PARAMETERS1 layer{};
        layer.contentBounds = D2D1::RectF(x, y, x + size, y + size);
        layer.geometricMask = circle_mask.Get();
        layer.maskAntialiasMode = D2D1_ANTIALIAS_MODE_PER_PRIMITIVE;
        layer.maskTransform = D2D1::Matrix3x2F::Scale(size, size) * D2D1::Matrix3x2F::Translation(x, y);
        layer.opacity = 1;
        target->PushLayer(&layer, nullptr);
        target->DrawBitmap(bitmap, D2D1::RectF(x, y, x + size, y + size), 1, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
        target->PopLayer();
    }
    void Cover(const LibraryEntry& entry, float x, float y, float size, float alpha = 1) {
        Round(x, y, size, size, 12, Palette::Graphite, alpha);
        if (auto* bitmap = CoverBitmap(entry)) {
            // One unit mask for every size: the layer's transform places and scales it, so a
            // cover growing into focus allocates nothing.
            if (!cover_mask) {
                ComPtr<ID2D1Factory> factory;
                target->GetFactory(&factory);
                winrt::check_hresult(factory->CreateRoundedRectangleGeometry(
                    D2D1::RoundedRect(D2D1::RectF(0, 0, 1, 1), 1 / 12.0f, 1 / 12.0f), &cover_mask));
            }
            D2D1_LAYER_PARAMETERS1 layer{};
            layer.contentBounds = D2D1::RectF(x, y, x + size, y + size);
            layer.geometricMask = cover_mask.Get();
            layer.maskAntialiasMode = D2D1_ANTIALIAS_MODE_PER_PRIMITIVE;
            layer.maskTransform = D2D1::Matrix3x2F::Scale(size, size) * D2D1::Matrix3x2F::Translation(x, y);
            layer.opacity = alpha;
            target->PushLayer(&layer, nullptr);
            target->DrawBitmap(bitmap, D2D1::RectF(x, y, x + size, y + size), 1, D2D1_INTERPOLATION_MODE_LINEAR);
            target->PopLayer();
        } else {
            Outline(x + 0.5f, y + 0.5f, size - 1, size - 1, 11.5f, 0xffffff, 0.08f * alpha);
            const auto extension = entry.relative_path.extension().wstring();
            if (extension.size() > 1)
                Type(Upper(std::wstring_view{extension}.substr(1)), TypeRole::Caps, x, y + size / 2 - 8, size,
                     Palette::TextSecondary, alpha, TextAlign::Center);
        }
    }
    /// The focused game's cover behind the screen: blurred, a touch more saturated, cropped to
    /// 16:9. Shown only once its bitmap exists, so a game whose icon is still being read fades in
    /// when it arrives instead of leaving the previous one up.
    void UpdateBackdrop(const LibraryEntry* game, Tween::Clock::time_point now) {
        std::string shown;
        if (game && BackdropOf(*game)) shown = game->launch_path;
        if (shown == backdrop_now) return;
        backdrop_before = std::move(backdrop_now);
        backdrop_now = std::move(shown);
        backdrop_fade.Snap(0);
        backdrop_fade.Set(1, now);
    }
    ID2D1Bitmap1* FindBackdrop(const std::string& key) {
        for (auto& [path, bitmap] : backdrops)
            if (path == key) return bitmap.Get();
        return nullptr;
    }
    /// A recently used backdrop, or a new one when the cover is decoded (least recent dropped).
    ID2D1Bitmap1* BackdropOf(const LibraryEntry& entry) {
        const auto found = std::find_if(backdrops.begin(), backdrops.end(),
                                        [&](const auto& backdrop) { return backdrop.first == entry.launch_path; });
        if (found != backdrops.end()) {
            std::rotate(found, found + 1, backdrops.end());
            return backdrops.back().second.Get();
        }
        auto* cover = CoverBitmap(entry);
        if (!cover) return nullptr;
        auto bitmap = RenderBackdrop(cover);
        if (!bitmap) return nullptr;
        if (backdrops.size() >= MaxBackdrops) backdrops.erase(backdrops.begin());
        backdrops.emplace_back(entry.launch_path, std::move(bitmap));
        return backdrops.back().second.Get();
    }
    static D2D1_MATRIX_5X4_F Saturation(float amount) {
        // Rec. 709 luma stays; chroma scales by `amount`.
        constexpr float r = 0.2126f, g = 0.7152f, b = 0.0722f;
        const float k = 1 - amount;
        return D2D1::Matrix5x4F(r * k + amount, r * k, r * k, 0,
                                g * k, g * k + amount, g * k, 0,
                                b * k, b * k, b * k + amount, 0,
                                0, 0, 0, 1,
                                0, 0, 0, 0);
    }
    /// Renders once, small: shown 4x larger, the blur hides the scaling. Costs one 320x180 pass
    /// per game focused, then a single bitmap draw per frame.
    ComPtr<ID2D1Bitmap1> RenderBackdrop(ID2D1Bitmap1* cover) {
        if (!backdrop_color) {
            // Edges clamp, so the blur does not darken toward the borders.
            if (FAILED(target->CreateEffect(CLSID_D2D1Border, &backdrop_border)) ||
                FAILED(target->CreateEffect(CLSID_D2D1GaussianBlur, &backdrop_blur)) ||
                FAILED(target->CreateEffect(CLSID_D2D1ColorMatrix, &backdrop_color))) {
                backdrop_border.Reset();
                backdrop_blur.Reset();
                backdrop_color.Reset();
                return {};
            }
            backdrop_border->SetValue(D2D1_BORDER_PROP_EDGE_MODE_X, D2D1_BORDER_EDGE_MODE_CLAMP);
            backdrop_border->SetValue(D2D1_BORDER_PROP_EDGE_MODE_Y, D2D1_BORDER_EDGE_MODE_CLAMP);
            backdrop_blur->SetInputEffect(0, backdrop_border.Get());
            backdrop_blur->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, 12.0f);
            backdrop_blur->SetValue(D2D1_GAUSSIANBLUR_PROP_OPTIMIZATION, D2D1_GAUSSIANBLUR_OPTIMIZATION_QUALITY);
            backdrop_color->SetInputEffect(0, backdrop_blur.Get());
            backdrop_color->SetValue(D2D1_COLORMATRIX_PROP_COLOR_MATRIX, Saturation(1.18f));
        }
        ComPtr<ID2D1Bitmap1> bitmap;
        const auto properties = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        if (FAILED(target->CreateBitmap(D2D1::SizeU(BackdropWidth, BackdropHeight), nullptr, 0, properties, &bitmap)))
            return {};
        ComPtr<ID2D1Image> screen;
        target->GetTarget(&screen);
        D2D1_MATRIX_3X2_F transform;
        target->GetTransform(&transform);
        backdrop_border->SetInput(0, cover);
        target->SetTarget(bitmap.Get());
        target->BeginDraw();
        target->Clear(D2D1::ColorF(0, 0, 0, 0));
        // The square cover fills the width; its middle band shows.
        const auto size = cover->GetSize();
        const float scale = BackdropWidth / size.width;
        target->SetTransform(D2D1::Matrix3x2F::Scale(scale, scale) *
                             D2D1::Matrix3x2F::Translation(0, (BackdropHeight - size.height * scale) / 2));
        target->DrawImage(backdrop_color.Get());
        const HRESULT drawn = target->EndDraw();
        target->SetTarget(screen.Get());
        target->SetTransform(transform);
        backdrop_border->SetInput(0, nullptr);
        if (FAILED(drawn)) return {};
        return bitmap;
    }
    /// The backdrops (crossfading), then the scrims that keep text legible over any art.
    void DrawBackdrop(Tween::Clock::time_point now) {
        const float t = backdrop_fade.Value(now);
        // A slow drift: the art breathes and wanders, and a larger, fainter copy of it flows the
        // other way. The periods share no factor, so the motion never visibly repeats; each copy
        // is scaled enough that its edges stay off screen. Two quads of the cached bitmap a frame.
        constexpr float Tau = 6.2831853f;
        const float s = std::chrono::duration<float>(now - ambient_epoch).count();
        const auto rect = [](float scale, float dx, float dy) {
            const float w = 640 * scale, h = 360 * scale;
            return D2D1::RectF(640 - w + dx, 360 - h + dy, 640 + w + dx, 360 + h + dy);
        };
        const auto art = rect(1.2f + 0.08f * std::sin(Tau * s / 17), 60 * std::sin(Tau * s / 19),
                              36 * std::sin(Tau * s / 13 + 1.3f));
        const auto glow = rect(1.7f + 0.15f * std::sin(Tau * s / 23 + 2), -100 * std::sin(Tau * s / 17 + 0.7f),
                               60 * std::sin(Tau * s / 11));
        // The flowing copy also swells and fades, as light passing over the art.
        const float shine = 0.3f + 0.2f * std::sin(Tau * s / 9 + 0.4f);
        const auto layer = [&](const std::string& key, float opacity) {
            if (key.empty() || opacity <= 0.002f) return;
            if (auto* bitmap = FindBackdrop(key)) {
                target->DrawBitmap(bitmap, art, opacity, D2D1_INTERPOLATION_MODE_LINEAR);
                target->DrawBitmap(bitmap, glow, opacity * shine, D2D1_INTERPOLATION_MODE_LINEAR);
            }
        };
        layer(backdrop_before, BackdropOpacity * (1 - t));
        layer(backdrop_now, BackdropOpacity * t);
        if (!scrims[0]) MakeScrims();
        for (const auto& scrim : scrims)
            if (scrim) target->FillRectangle(D2D1::RectF(0, 0, 1280, 720), scrim.Get());
    }
    void MakeScrims() {
        const auto canvas = [](float alpha) { return D2D1::ColorF(Palette::Canvas, alpha); };
        const auto stops = [&](std::initializer_list<D2D1_GRADIENT_STOP> list) {
            ComPtr<ID2D1GradientStopCollection> collection;
            winrt::check_hresult(target->CreateGradientStopCollection(list.begin(), static_cast<UINT32>(list.size()),
                                                                      &collection));
            return collection;
        };
        const auto linear = [&](D2D1_POINT_2F from, D2D1_POINT_2F to, std::initializer_list<D2D1_GRADIENT_STOP> list) {
            ComPtr<ID2D1LinearGradientBrush> brush;
            winrt::check_hresult(target->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(from, to),
                                                                   stops(list).Get(), &brush));
            return ComPtr<ID2D1Brush>{brush};
        };
        // The hero's side, the header and the bottom with the rows and the prompts.
        scrims[0] = linear({0, 0}, {820, 0}, {{0, canvas(0.85f)}, {0.5f, canvas(0.55f)}, {1, canvas(0)}});
        scrims[1] = linear({0, 0}, {0, 160}, {{0, canvas(0.7f)}, {1, canvas(0)}});
        scrims[2] = linear({0, 380}, {0, 720}, {{0, canvas(0)}, {0.5f, canvas(0.7f)}, {1, canvas(0.92f)}});
        ComPtr<ID2D1RadialGradientBrush> vignette;
        winrt::check_hresult(target->CreateRadialGradientBrush(
            D2D1::RadialGradientBrushProperties({640, 320}, {0, 0}, 860, 520),
            stops({{0.6f, canvas(0)}, {1, canvas(0.55f)}}).Get(), &vignette));
        scrims[3] = vignette;
    }
    /// `text` in capitals by the user's locale (unchanged when that would change its length).
    static std::wstring Upper(std::wstring_view text) {
        std::wstring upper(text);
        if (!text.empty() &&
            LCMapStringEx(LOCALE_NAME_USER_DEFAULT, LCMAP_UPPERCASE | LCMAP_LINGUISTIC_CASING, text.data(),
                          static_cast<int>(text.size()), upper.data(), static_cast<int>(upper.size()), nullptr,
                          nullptr, 0) == 0)
            upper = text;
        return upper;
    }
    /// The mods store's pictures (UiPainter::Picture): decoded once, at most 640 px wide.
    bool Picture(const std::filesystem::path& file, float x, float y, float w, float h) override {
        if (file.empty() || w < 1 || h < 1) return false;
        auto found = pictures.find(file.native());
        if (found == pictures.end()) {
            if (pictures.size() >= MaxPictures) pictures.clear();
            found = pictures.emplace(file.native(), DecodePicture(file, 640)).first;
        }
        const auto& bitmap = found->second;
        if (!bitmap) return false;
        // Cropped around the middle to the rectangle's shape.
        const auto size = bitmap->GetSize();
        float crop_w = size.width, crop_h = size.height;
        if (crop_w / crop_h > w / h) crop_w = crop_h * w / h;
        else crop_h = crop_w * h / w;
        const auto source = D2D1::RectF((size.width - crop_w) / 2, (size.height - crop_h) / 2,
                                        (size.width + crop_w) / 2, (size.height + crop_h) / 2);
        auto& mask = picture_masks[(static_cast<unsigned>(w) << 16) | static_cast<unsigned>(h)];
        if (!mask) {
            ComPtr<ID2D1Factory> factory;
            target->GetFactory(&factory);
            if (FAILED(factory->CreateRoundedRectangleGeometry(
                    D2D1::RoundedRect(D2D1::RectF(0, 0, w, h), 12, 12), &mask)))
                return false;
        }
        D2D1_LAYER_PARAMETERS1 layer{};
        layer.contentBounds = D2D1::RectF(x, y, x + w, y + h);
        layer.geometricMask = mask.Get();
        layer.maskAntialiasMode = D2D1_ANTIALIAS_MODE_PER_PRIMITIVE;
        layer.maskTransform = D2D1::Matrix3x2F::Translation(x, y);
        layer.opacity = 1;
        target->PushLayer(&layer, nullptr);
        target->DrawBitmap(bitmap.Get(), D2D1::RectF(x, y, x + w, y + h), 1, D2D1_INTERPOLATION_MODE_LINEAR,
                           &source);
        target->PopLayer();
        return true;
    }
    ComPtr<ID2D1Bitmap1> DecodePicture(const std::filesystem::path& file, unsigned max_width) {
        ComPtr<ID2D1Bitmap1> bitmap;
        try {
            ComPtr<IWICBitmapDecoder> decoder;
            winrt::check_hresult(wic->CreateDecoderFromFilename(file.c_str(), nullptr, GENERIC_READ,
                WICDecodeMetadataCacheOnDemand, &decoder));
            ComPtr<IWICBitmapFrameDecode> frame;
            winrt::check_hresult(decoder->GetFrame(0, &frame));
            UINT w, h;
            winrt::check_hresult(frame->GetSize(&w, &h));
            if (w == 0 || h == 0 || w > 8192 || h > 8192) winrt::throw_hresult(E_INVALIDARG);
            const UINT width = std::min(w, max_width);
            const UINT height = std::max(1U, static_cast<UINT>(static_cast<unsigned long long>(h) * width / w));
            ComPtr<IWICBitmapScaler> scaler;
            winrt::check_hresult(wic->CreateBitmapScaler(&scaler));
            winrt::check_hresult(scaler->Initialize(frame.Get(), width, height, WICBitmapInterpolationModeFant));
            ComPtr<IWICFormatConverter> converter;
            winrt::check_hresult(wic->CreateFormatConverter(&converter));
            winrt::check_hresult(converter->Initialize(scaler.Get(), GUID_WICPixelFormat32bppPBGRA,
                WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom));
            winrt::check_hresult(target->CreateBitmapFromWicBitmap(converter.Get(), nullptr, &bitmap));
        } catch (const winrt::hresult_error&) {
            bitmap.Reset(); // Not a picture WIC reads: the placeholder stays.
        }
        return bitmap;
    }
    static constexpr size_t MaxCovers = 48;
    static constexpr size_t MaxBackdrops = 8;
    static constexpr unsigned BackdropWidth = 320, BackdropHeight = 180;
    static constexpr float BackdropOpacity = 0.58f;
    /// The backdrop's drift moves a pixel or so a frame over blurred art: 30 frames a second show
    /// it as smooth as 60, at half the redraws of an idle library. Presses still draw at once.
    static constexpr auto AmbientFrame = std::chrono::milliseconds{30};
    /// The online mark breathes slowly: 20 frames a second are enough.
    static constexpr auto PulseFrame = std::chrono::milliseconds{50};
    bool online_pulse{};
    /// Two screens of the grid and a mod's gallery: 640 px wide at most, ~0.6 MiB each.
    static constexpr size_t MaxPictures = 48;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<IDXGISwapChain1> swapchain;
    ComPtr<ID2D1DeviceContext> target;
    ComPtr<IWICImagingFactory> wic;
    ComPtr<ID2D1PathGeometry> controller_outline;
    /// L, R, ZL, ZR.
    std::array<ComPtr<ID2D1PathGeometry>, 4> controller_shoulders;
    ComPtr<ID2D1PathGeometry> pad_outline; ///< The header's controller (DrawPadGlyph).
    PromptFamily prompt_family{PromptFamily::Keyboard};
    HRESULT last_draw_error{S_OK}; ///< Logged once, not every frame.
    bool swap_prompt_faces{};
    std::filesystem::path asset_root;
    std::wstring version_text;
    /// Where the pointer can press, as last drawn.
    struct Hit {
        D2D1_RECT_F rect;
        LibraryTarget target;
    };
    std::vector<Hit> hits;
    LibraryLayout::LibraryTab shown_tab{LibraryLayout::LibraryTab::Count};
    bool header_shown{};
    TileKey focused_tile, left_tile;
    bool rows_shown{};
    std::size_t online_first{}; ///< The first public room the Online tab shows.
    std::size_t nextendo_first{}; ///< The first catalog game the Nextendo view shows.
    std::string nextendo_qr_link;          ///< What nextendo_qr encodes.
    std::optional<Ui::QrCode> nextendo_qr; ///< The sign-in's pairing link as a QR code.
    ComPtr<ID2D1Bitmap1> jadyx_logo;       ///< Assets/JadyxLogo.png, over the QR code's centre.
    bool jadyx_logo_tried{};               ///< Loaded once; a missing file leaves a white centre.
    bool animating{};
    bool ambient{}; ///< The backdrop shows, so it drifts.
    Tween::Clock::time_point ambient_epoch{Tween::Clock::now()}, last_frame{};
    std::string hero_path;
    Tween management_collapse{0, std::chrono::milliseconds{180}, EaseFocus};
    /// The first row of a manager's list and of the store's grid, gliding between rows.
    Tween list_scroll{0, std::chrono::milliseconds{160}, EaseFocus};
    Tween grid_scroll{0, std::chrono::milliseconds{220}, EaseFocus};
    Tween scroll{0, std::chrono::milliseconds{320}, EaseFocus};
    Tween focus_in{1, std::chrono::milliseconds{220}, EaseFocus};
    Tween focus_out{0, std::chrono::milliseconds{220}, EaseFocus};
    Tween hero{1, std::chrono::milliseconds{360}, EaseHero};
    Tween backdrop_fade{1, std::chrono::milliseconds{400}, EaseHero};
    Tween tab_slide{0, std::chrono::milliseconds{260}, EaseFocus};
    Tween filter_slide{0, std::chrono::milliseconds{260}, EaseFocus};
    ComPtr<ID2D1RoundedRectangleGeometry> cover_mask;
    ComPtr<ID2D1EllipseGeometry> circle_mask;   ///< Unit circle: the round account pictures.
    std::shared_ptr<const std::string> avatar_source; ///< The bytes avatar_bitmap was decoded from.
    ComPtr<ID2D1Bitmap1> avatar_bitmap;         ///< The Nextendo account picture.
    /// Blurred covers, least recently used first.
    std::vector<std::pair<std::string, ComPtr<ID2D1Bitmap1>>> backdrops;
    std::string backdrop_now, backdrop_before;
    ComPtr<ID2D1Effect> backdrop_border, backdrop_blur, backdrop_color;
    std::array<ComPtr<ID2D1Brush>, 4> scrims;
    std::unordered_map<std::string, ComPtr<ID2D1Bitmap1>> covers;
    std::unordered_map<std::wstring, ComPtr<ID2D1Bitmap1>> pictures;
    std::unordered_map<unsigned, ComPtr<ID2D1RoundedRectangleGeometry>> picture_masks;
};
LibraryCanvas::LibraryCanvas(void* window, unsigned width, unsigned height)
    : impl{std::make_unique<Impl>(window, width, height)} {}
LibraryCanvas::~LibraryCanvas() = default;
void LibraryCanvas::InvalidateCovers() { impl->InvalidateCovers(); }
void LibraryCanvas::Draw(const LibraryView& view) { impl->Draw(view); }
bool LibraryCanvas::Animating() const { return impl->Animating(); }
LibraryTarget LibraryCanvas::HitAt(float x, float y) const { return impl->HitAt(x, y); }
} // namespace Jadyx

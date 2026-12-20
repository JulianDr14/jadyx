// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/file_sys/sd_overlay.h"

#include <algorithm>
#include <array>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "common/logging.h"
#include "core/file_sys/vfs/vfs.h"

namespace FileSys {
namespace {

constexpr std::string_view ModsFolder = "ultimate/mods";

/// Guest paths are matched like Windows matches them: without case.
std::string Lowered(std::string_view text) {
    std::string out{text};
    std::transform(out.begin(), out.end(), out.begin(),
                   [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; });
    return out;
}

/// `path` with '/' between its steps and none at its ends.
std::string Normalized(std::string_view path) {
    std::string out;
    for (const char c : path) {
        const char step = c == '\\' ? '/' : c;
        if (step == '/' && (out.empty() || out.back() == '/')) continue;
        out += step;
    }
    if (!out.empty() && out.back() == '/') out.pop_back();
    return out == "." ? std::string{} : out;
}

std::string Join(std::string_view folder, std::string_view name) {
    const auto tail = Normalized(name);
    if (folder.empty()) return tail;
    return tail.empty() ? std::string{folder} : std::string{folder} + '/' + tail;
}

/// False for a path that climbs: creating and deleting must stay on the card.
bool Inside(std::string_view path) {
    for (std::size_t at = 0; at <= path.size();) {
        const auto end = std::min(path.find('/', at), path.size());
        if (path.substr(at, end - at) == "..") return false;
        at = end + 1;
    }
    return true;
}

/// Files every mod has its own of (its settings, its code) or that the loader merges: never a
/// conflict between mods.
bool PerMod(std::string_view lowered) {
    const auto name = lowered.substr(lowered.rfind('/') + 1);
    if (name == "config.json" || name == "plugin.nro" || name == "bgm_property.bin") return true;
    static constexpr std::array merged{".prcx",   ".prcxml",   ".stdatx", ".stdatxml", ".stprmx", ".stprmxml",
                                       ".xmsbt", ".patch3audio", ".motdiff", ".yml"};
    return std::any_of(merged.begin(), merged.end(),
                       [&](std::string_view extension) { return name.ends_with(extension); });
}

struct Layers {
    VirtualDir sd;
    std::vector<VirtualDir> mods;
    std::unordered_set<std::string> hidden; ///< Lowered paths a more important mod wins.
};

/// Visits every file under `dir` with its lowered path relative to it.
template <typename Visit>
void ForEachFile(const VirtualDir& dir, const std::string& prefix, const Visit& visit) {
    for (const auto& file : dir->GetFiles()) visit(prefix + Lowered(file->GetName()));
    for (const auto& folder : dir->GetSubdirectories())
        ForEachFile(folder, prefix + Lowered(folder->GetName()) + '/', visit);
}

/// Finds the files several mods replace; the first owner keeps each.
void HideLosers(Layers& layers) {
    std::unordered_map<std::string, std::string> owners; // game path -> mod folder
    const auto claim = [&](const VirtualDir& layer, bool hide) {
        const auto mods = layer->GetDirectoryRelative(ModsFolder);
        if (!mods) return;
        for (const auto& mod : mods->GetSubdirectories()) {
            const auto name = Lowered(mod->GetName());
            if (name.starts_with('.')) continue; // The loader skips it.
            ForEachFile(mod, {}, [&](const std::string& file) {
                if (file.find('/') == std::string::npos || PerMod(file)) return;
                const auto [owner, first] = owners.try_emplace(file, name);
                if (!first && owner->second != name && hide)
                    layers.hidden.insert(std::string{ModsFolder} + '/' + name + '/' + file);
            });
        }
    };
    claim(layers.sd, false); // Copied by hand: never hidden, and it wins.
    for (const auto& mod : layers.mods) claim(mod, true);
}

class SdOverlay final : public VfsDirectory {
public:
    SdOverlay(std::shared_ptr<const Layers> layers_, std::string path_)
        : layers{std::move(layers_)}, path{std::move(path_)} {}

    VirtualFile GetFileRelative(std::string_view name) const override {
        const auto full = Join(path, name);
        if (full.empty()) return nullptr;
        if (auto file = layers->sd->GetFileRelative(full)) return file;
        return ModFile(full);
    }

    VirtualDir GetDirectoryRelative(std::string_view name) const override {
        auto full = Join(path, name);
        if (!full.empty() && Folders(full).empty()) return nullptr;
        return std::make_shared<SdOverlay>(layers, std::move(full));
    }

    VirtualFile GetFile(std::string_view name) const override {
        return GetFileRelative(name);
    }

    VirtualDir GetSubdirectory(std::string_view name) const override {
        return GetDirectoryRelative(name);
    }

    std::vector<VirtualFile> GetFiles() const override {
        std::vector<VirtualFile> out;
        std::set<std::string> seen;
        for (const auto& folder : Folders(path)) {
            for (auto& file : folder->GetFiles()) {
                auto name = Lowered(file->GetName());
                if (!layers->hidden.empty() && layers->hidden.contains(Lowered(Join(path, name)))) continue;
                if (seen.insert(std::move(name)).second) out.push_back(std::move(file));
            }
        }
        return out;
    }

    std::vector<VirtualDir> GetSubdirectories() const override {
        std::vector<VirtualDir> out;
        std::set<std::string> seen;
        for (const auto& folder : Folders(path)) {
            for (const auto& child : folder->GetSubdirectories()) {
                const auto name = child->GetName();
                if (seen.insert(Lowered(name)).second)
                    out.push_back(std::make_shared<SdOverlay>(layers, Join(path, name)));
            }
        }
        return out;
    }

    FileTimeStampRaw GetFileTimeStamp(std::string_view name) const override {
        const auto full = Join(path, name);
        if (layers->sd->GetFileRelative(full) || layers->sd->GetDirectoryRelative(full))
            return layers->sd->GetFileTimeStamp(full);
        for (const auto& mod : layers->mods)
            if (mod->GetFileRelative(full)) return mod->GetFileTimeStamp(full);
        return {};
    }

    bool IsWritable() const override {
        return true;
    }
    bool IsReadable() const override {
        return true;
    }
    bool IsRoot() const override {
        return path.empty();
    }
    std::string GetName() const override {
        return path.empty() ? layers->sd->GetName() : path.substr(path.rfind('/') + 1);
    }
    std::string GetFullPath() const override {
        const auto root = layers->sd->GetFullPath();
        return path.empty() ? root : root + '/' + path;
    }
    VirtualDir GetParentDirectory() const override {
        if (path.empty()) return nullptr;
        const auto slash = path.rfind('/');
        return std::make_shared<SdOverlay>(layers, slash == std::string::npos ? std::string{} : path.substr(0, slash));
    }

    VirtualDir CreateSubdirectory(std::string_view name) override {
        auto full = Join(path, name);
        if (!CreateOnCard(full)) return nullptr;
        return std::make_shared<SdOverlay>(layers, std::move(full));
    }

    VirtualFile CreateFile(std::string_view name) override {
        const auto full = Join(path, name);
        if (full.empty() || !Inside(full)) return nullptr;
        const auto slash = full.rfind('/');
        if (slash != std::string::npos && !CreateOnCard(full.substr(0, slash))) return nullptr;
        return layers->sd->CreateFile(full);
    }
    VirtualFile CreateFileRelative(std::string_view name) override {
        return CreateFile(name);
    }
    VirtualDir CreateDirectoryRelative(std::string_view name) override {
        return CreateSubdirectory(name);
    }

    // Deleting only reaches the real card: a mod's files come and go with the mod.
    bool DeleteSubdirectory(std::string_view name) override {
        const auto full = Join(path, name);
        return !full.empty() && Inside(full) && layers->sd->DeleteSubdirectory(full);
    }
    bool DeleteSubdirectoryRecursive(std::string_view name) override {
        const auto full = Join(path, name);
        return !full.empty() && Inside(full) && layers->sd->DeleteSubdirectoryRecursive(full);
    }
    bool CleanSubdirectoryRecursive(std::string_view name) override {
        const auto full = Join(path, name);
        if (full.empty() || !Inside(full)) return false;
        if (!layers->sd->GetDirectoryRelative(full)) return true;
        return layers->sd->DeleteSubdirectoryRecursive(full) && CreateOnCard(full);
    }
    bool DeleteFile(std::string_view name) override {
        const auto full = Join(path, name);
        return Inside(full) && layers->sd->GetFileRelative(full) != nullptr && layers->sd->DeleteFile(full);
    }
    bool Rename(std::string_view) override {
        return false;
    }

    VirtualFile CopyForWriting(std::string_view name) override {
        const auto full = Join(path, name);
        if (full.empty() || layers->sd->GetFileRelative(full)) return nullptr;
        const auto source = ModFile(full);
        if (!source) return nullptr;
        auto copy = CreateFile(name);
        if (!copy || !VfsRawCopy(source, copy)) return nullptr;
        return copy;
    }

private:
    VirtualFile ModFile(const std::string& full) const {
        if (!layers->hidden.empty() && layers->hidden.contains(Lowered(full))) return nullptr;
        for (const auto& mod : layers->mods)
            if (auto file = mod->GetFileRelative(full)) return file;
        return nullptr;
    }

    /// The folder `full` of every layer that has it, the card's first.
    std::vector<VirtualDir> Folders(const std::string& full) const {
        std::vector<VirtualDir> out;
        const auto add = [&](const VirtualDir& layer) {
            if (auto folder = full.empty() ? layer : layer->GetDirectoryRelative(full)) out.push_back(std::move(folder));
        };
        add(layers->sd);
        for (const auto& mod : layers->mods) add(mod);
        return out;
    }

    /// Creates `full` on the card with its parents, which may only exist in a mod.
    bool CreateOnCard(const std::string& full) const {
        if (!Inside(full)) return false;
        for (std::size_t end = 0; end != std::string::npos;) {
            end = full.find('/', end + 1);
            const auto step = full.substr(0, end);
            if (!layers->sd->GetDirectoryRelative(step) && !layers->sd->CreateSubdirectory(step)) return false;
        }
        return true;
    }

    std::shared_ptr<const Layers> layers;
    std::string path; ///< Relative to the card's root; empty for the root.
};

} // namespace

VirtualDir MakeSdOverlay(VirtualDir sd, std::vector<VirtualDir> mods) {
    std::erase(mods, nullptr);
    if (!sd || mods.empty()) return sd;
    auto layers = std::make_shared<Layers>(Layers{std::move(sd), std::move(mods), {}});
    HideLosers(*layers);
    LOG_INFO(Service_FS, "SD card: {} mods add files to it, {} files hidden by a more important mod",
             layers->mods.size(), layers->hidden.size());
    return std::make_shared<SdOverlay>(std::move(layers), std::string{});
}

} // namespace FileSys

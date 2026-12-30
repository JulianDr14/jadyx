// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#include "jadyx/mods/mod_layout.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <iterator>
#include <map>
#include <optional>
#include <set>

#include "jadyx/mods/mod_model.h"

namespace Jadyx::Mods {
namespace {

char Lower(char c) {
    return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
}

std::string Lowered(std::string_view text) {
    std::string out{text};
    std::transform(out.begin(), out.end(), out.begin(), Lower);
    return out;
}

bool SameName(std::string_view a, std::string_view b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(),
                                              [](char x, char y) { return Lower(x) == Lower(y); });
}

std::vector<std::string_view> Steps(std::string_view path) {
    std::vector<std::string_view> steps;
    std::size_t start = 0;
    while (start <= path.size()) {
        const std::size_t end = std::min(path.find('/', start), path.size());
        steps.push_back(path.substr(start, end - start));
        start = end + 1;
    }
    return steps;
}

std::string Join(const std::vector<std::string_view>& steps, std::size_t from, std::size_t to) {
    std::string out;
    for (std::size_t i = from; i < to; ++i) {
        if (!out.empty()) out += '/';
        out += steps[i];
    }
    return out;
}

bool IsTitleId(std::string_view text) {
    return text.size() == 16 && std::all_of(text.begin(), text.end(), [](char c) {
        return (c >= '0' && c <= '9') || (Lower(c) >= 'a' && Lower(c) <= 'f');
    });
}

std::string_view Extension(std::string_view name) {
    const auto dot = name.rfind('.');
    return dot == std::string_view::npos ? std::string_view{} : name.substr(dot);
}

std::string_view Stem(std::string_view name) {
    const auto dot = name.rfind('.');
    return dot == std::string_view::npos ? name : name.substr(0, dot);
}

bool IsPatchFile(std::string_view name) {
    return SameName(Extension(name), ".ips") || SameName(Extension(name), ".pchtxt");
}

/// The folders the loader reads in a mod, by the name it gives them on disk.
struct KindFolder {
    std::string_view name;
    std::uint8_t part;
};
constexpr std::array KindFolders{
    KindFolder{"romfs", RomFs},       KindFolder{"romfslite", RomFs},
    KindFolder{"romfs_ext", RomFsExt}, KindFolder{"exefs", ExeFs},
    KindFolder{"cheats", Cheats},     KindFolder{"sdmc", SdCard},
};

std::optional<KindFolder> FindKind(std::string_view step) {
    for (const auto& kind : KindFolders)
        if (SameName(step, kind.name)) return kind;
    return std::nullopt;
}

/// Where one archive file goes, when it belongs to a mod.
struct Placement {
    std::string root; ///< The mod's folder in the archive.
    std::string to;   ///< Its path inside the mod.
    std::uint8_t part{};
    bool other_title{};
    bool save{};
};

/// Atmosphere packs a mod as <...>/atmosphere/contents/<id>/... and <...>/atmosphere/exefs_patches/:
/// both halves are one mod, rooted at the atmosphere folder.
std::size_t AtmosphereRoot(const std::vector<std::string_view>& steps, std::size_t before) {
    for (std::size_t i = 0; i < before; ++i)
        if (SameName(steps[i], "atmosphere")) return i + 1;
    return std::string_view::npos;
}

bool OtherTitle(const std::vector<std::string_view>& steps, std::size_t before, std::string_view title_id) {
    for (std::size_t i = 0; i + 1 < before; ++i)
        if (SameName(steps[i], "contents") && IsTitleId(steps[i + 1]))
            return !SameName(steps[i + 1], title_id);
    // <title id>/romfs/... as fan translation packs lay a game out.
    if (before >= 1 && IsTitleId(steps[before - 1])) return !SameName(steps[before - 1], title_id);
    return false;
}

std::optional<Placement> Place(const std::vector<std::string_view>& steps, std::string_view title_id) {
    const std::size_t file = steps.size() - 1;
    // Atmosphere's exefs_patches/<name>/<build id>.ips: the loader reads them from exefs/.
    if (file >= 2 && SameName(steps[file - 2], "exefs_patches") && IsPatchFile(steps[file])) {
        const auto atmosphere = AtmosphereRoot(steps, file - 2);
        const std::size_t root = atmosphere != std::string_view::npos ? atmosphere : file;
        return Placement{Join(steps, 0, root), "exefs/" + std::string{steps[file]}, Patch};
    }
    for (std::size_t i = 0; i < file; ++i) {
        const auto kind = FindKind(steps[i]);
        if (!kind) continue;
        const auto atmosphere = AtmosphereRoot(steps, i);
        const std::size_t root = atmosphere != std::string_view::npos ? atmosphere : i;
        std::uint8_t part = kind->part;
        if (part == ExeFs && IsPatchFile(steps[file])) part = Patch;
        return Placement{Join(steps, 0, root),
                         std::string{kind->name} + '/' + Join(steps, i + 1, steps.size()), part,
                         OtherTitle(steps, i, title_id)};
    }
    return std::nullopt;
}

/// Archives with no mod folders at all: loose patches go to exefs/ and cheats named after a build
/// id to cheats/, one mod per folder they sit in (variants are often just folders of patches).
std::optional<Placement> PlaceLoose(const std::vector<std::string_view>& steps) {
    const auto name = steps.back();
    const std::string parent = Join(steps, 0, steps.size() - 1);
    if (IsPatchFile(name)) return Placement{parent, "exefs/" + std::string{name}, Patch};
    if (SameName(Extension(name), ".txt") && IsTitleId(Stem(name)))
        return Placement{parent, "cheats/" + std::string{name}, Cheats};
    return std::nullopt;
}

/// Saves packed as save_data/... (or savedata/, save/): what is under that folder is the save's root.
std::optional<Placement> PlaceSave(const std::vector<std::string_view>& steps) {
    for (std::size_t i = 0; i + 1 < steps.size(); ++i)
        if (SameName(steps[i], "save_data") || SameName(steps[i], "savedata") || SameName(steps[i], "save"))
            return Placement{Join(steps, 0, i + 1), Join(steps, i + 1, steps.size()), 0, false, true};
    return std::nullopt;
}

/// A Skyline plugin: <...>/skyline/plugins/<name>.nro.
bool IsSkylinePlugin(const std::vector<std::string_view>& steps) {
    return steps.size() >= 3 && SameName(steps[steps.size() - 3], "skyline") &&
           SameName(steps[steps.size() - 2], "plugins") && SameName(Extension(steps.back()), ".nro");
}

/// A plugin with no romfs/skyline/plugins/ around it (the folders it does come in stay out of the
/// mod's root). Not one under switch/: that is where homebrew programs go, which are .nro too.
std::optional<Placement> PlaceLoosePlugin(const std::vector<std::string_view>& steps) {
    if (!SameName(Extension(steps.back()), ".nro") || steps.back().starts_with('.')) return std::nullopt;
    std::size_t folder = steps.size() - 1;
    for (std::size_t i = 0; i < folder; ++i)
        if (SameName(steps[i], "switch")) return std::nullopt;
    if (folder > 0 && SameName(steps[folder - 1], "plugins")) --folder;
    if (folder > 0 && SameName(steps[folder - 1], "skyline")) --folder;
    return Placement{Join(steps, 0, folder), "romfs/skyline/plugins/" + std::string{steps.back()}, Plugin};
}

/// Made for ARCropolis: its mods folder (ultimate/mods/<mod>/...), its own config, or the formats
/// packed in data.arc, which no RomFS has loose and so only ARCropolis can put in the game.
bool ForArcropolis(const std::vector<std::string_view>& steps) {
    for (std::size_t i = 0; i + 1 < steps.size(); ++i)
        if (SameName(steps[i], "arcropolis") || (SameName(steps[i], "ultimate") && SameName(steps[i + 1], "mods")))
            return true;
    static constexpr std::array packed{".nutexb", ".numdlb", ".numshb", ".numatb", ".nuanmb", ".nusktb",
                                       ".nuhlpb", ".numshexb", ".nus3audio", ".nus3bank", ".prcxml", ".prcx"};
    const auto extension = Extension(steps.back());
    return std::any_of(packed.begin(), packed.end(), [&](std::string_view p) { return SameName(extension, p); });
}

/// The folders at the top of the game's data.arc: where a mod for ARCropolis starts when it is
/// shipped without ultimate/mods/ around it.
bool IsArcFolder(std::string_view step) {
    static constexpr std::array folders{
        "append",   "assist",      "boss",      "camera",    "campaign", "common",  "effect",  "enemy",
        "fighter",  "finalsmash",  "item",      "minigame",  "miihat",   "param",   "pokemon", "prebuilt;",
        "render",   "snapshot",    "sound",     "spirits",   "stage",    "standard", "stream", "stream;",
        "system",   "ui"};
    return std::any_of(folders.begin(), folders.end(), [&](std::string_view f) { return SameName(step, f); });
}

/// The first data.arc folder of a path that has a file under it.
std::optional<std::size_t> ArcStart(const std::vector<std::string_view>& steps) {
    for (std::size_t i = 0; i + 1 < steps.size(); ++i)
        if (IsArcFolder(steps[i])) return i;
    return std::nullopt;
}

/// <...>/ultimate/<mods, arcropolis or a plugin's own folder>/...: the SD card's folder itself.
std::optional<std::size_t> SdStart(const std::vector<std::string_view>& steps) {
    for (std::size_t i = 0; i + 2 < steps.size(); ++i)
        if (SameName(steps[i], "ultimate") && !IsArcFolder(steps[i + 1])) return i;
    return std::nullopt;
}

/// Files authors put beside a mod for people, not for the game: readmes, previews, links.
bool IsDocument(std::string_view name) {
    static constexpr std::array documents{".txt", ".md",  ".pdf", ".url", ".nfo", ".htm", ".html", ".rtf",
                                          ".doc", ".docx", ".jpg", ".jpeg", ".png", ".gif", ".webp", ".bmp",
                                          ".mp4", ".webm"};
    const auto extension = Extension(name);
    return std::any_of(documents.begin(), documents.end(),
                       [&](std::string_view document) { return SameName(extension, document); });
}

/// An archive inside the archive, by its name.
bool IsArchiveFile(std::string_view name) {
    static constexpr std::array archives{".zip", ".rar", ".7z"};
    const auto extension = Extension(name);
    return std::any_of(archives.begin(), archives.end(),
                       [&](std::string_view archive) { return SameName(extension, archive); });
}

/// Made for the game's PC version: a Windows program or library, or a folder or file name that
/// game engines give only to what they build for Windows.
bool ForPc(const std::vector<std::string_view>& steps) {
    static constexpr std::array programs{".dll", ".exe", ".asi"};
    const auto extension = Extension(steps.back());
    if (std::any_of(programs.begin(), programs.end(), [&](std::string_view p) { return SameName(extension, p); }))
        return true;
    static constexpr std::array builds{"windowsnoeditor", "standalonewindows", "data_win32"};
    return std::any_of(steps.begin(), steps.end(), [](std::string_view step) {
        const auto name = Lowered(step);
        return std::any_of(builds.begin(), builds.end(),
                           [&](std::string_view build) { return name.find(build) != std::string::npos; });
    });
}

/// Why there is no mod in an archive, when its files tell.
ModNeed WhyNothing(const std::vector<ArchiveItem>& items) {
    if (items.empty()) return ModNeed::None;
    if (std::any_of(items.begin(), items.end(), [](const ArchiveItem& item) { return ForPc(Steps(item.path)); }))
        return ModNeed::PcVersion;
    const bool documents = std::all_of(items.begin(), items.end(), [](const ArchiveItem& item) {
        const auto name = Steps(item.path).back();
        return IsDocument(name) || name.starts_with('.');
    });
    return documents ? ModNeed::Documents : ModNeed::None;
}

/// What a save manager leaves in each backup it makes: the folder it is in is the save's root.
constexpr std::string_view SaveManagerFile = "edizon_save_metadata.json";

/// Saves with no save_data/ folder around them, known by their files: any .sav, the .dat and .bin
/// names of games that have none, or what a save manager leaves beside them. The folder holding
/// them is the save's root, unless it is one of the save's slots (slot_00/, 0/), which sit in the root. A slot's files without its folder say
/// nothing of where they go and are left out. All that is under the root belongs to the save,
/// pictures too, but the documents beside its files.
class SavePlacer {
public:
    explicit SavePlacer(const std::vector<ArchiveItem>& items) {
        std::set<std::string> slots; ///< Folders with a slot's caption, lower-cased.
        for (const auto& item : items) {
            const auto steps = Steps(item.path);
            if (SameName(steps.back(), "caption.sav") || SameName(steps.back(), "caption.jpg"))
                slots.insert(Lowered(Join(steps, 0, steps.size() - 1)));
        }
        for (const auto& item : items) {
            if (!SafeRelativePath(item.path)) continue;
            const auto steps = Steps(item.path);
            if (SameName(steps.back(), SaveManagerFile)) {
                roots.insert(Join(steps, 0, steps.size() - 1));
                backup = true;
                continue;
            }
            if (!IsSaveFile(steps.back())) continue;
            std::size_t folder = steps.size() - 1;
            const bool captioned = slots.contains(Lowered(Join(steps, 0, folder)));
            const auto name = folder > 0 ? steps[folder - 1] : std::string_view{};
            if (IsNumbered(name, "slot_", 2) || (captioned && IsNumbered(name, "", 1))) --folder;
            else if (captioned) continue;
            roots.insert(Join(steps, 0, folder));
        }
    }

    std::optional<Placement> operator()(const std::vector<std::string_view>& steps) const {
        if (steps.back().starts_with('.')) return std::nullopt; // what a Mac leaves in archives
        if (SameName(steps.back(), SaveManagerFile)) return std::nullopt;
        for (std::size_t i = 0; i < steps.size(); ++i) {
            auto root = Join(steps, 0, i);
            if (!roots.contains(root)) continue;
            if (i + 1 == steps.size() && IsDocument(steps.back())) return std::nullopt;
            return Placement{std::move(root), Join(steps, i, steps.size()), 0, false, true};
        }
        return std::nullopt;
    }

    /// A save manager made it, so it is a save for certain.
    bool IsBackup() const {
        return backup;
    }

private:
    /// `prefix` and then exactly `digits` digits.
    static bool IsNumbered(std::string_view name, std::string_view prefix, std::size_t digits) {
        return name.size() == prefix.size() + digits && SameName(name.substr(0, prefix.size()), prefix) &&
               std::all_of(name.begin() + static_cast<std::ptrdiff_t>(prefix.size()), name.end(),
                           [](char c) { return c >= '0' && c <= '9'; });
    }

    static bool IsSaveFile(std::string_view name) {
        if (name.starts_with('.')) return false;
        return SameName(Extension(name), ".sav") || SameName(name, "userdata.dat") ||
               (SameName(Extension(name), ".dat") && IsNumbered(Stem(name), "sg", 2)) ||
               (SameName(Extension(name), ".bin") && IsNumbered(Stem(name), "file", 1));
    }

    std::set<std::string> roots;
    bool backup{};
};

/// The folders right under `root` (a "" root is the top) and whether files other than documents
/// sit in `root` itself.
struct Level {
    std::map<std::string, std::vector<std::string>> folders; ///< Folder -> the paths under it.
    bool own_files{};
};

Level LevelOf(const std::vector<std::string>& paths, const std::string& root) {
    Level level;
    for (const auto& path : paths) {
        const std::string_view rest = std::string_view{path}.substr(root.empty() ? 0 : root.size() + 1);
        const auto slash = rest.find('/');
        if (slash == std::string_view::npos) {
            if (!IsDocument(rest)) level.own_files = true;
        } else {
            level.folders[std::string{rest.substr(0, slash)}].push_back(path);
        }
    }
    return level;
}

/// Goes down a folder that wraps everything else ("Mod v2/Audio, Chara..."): only one that holds
/// nothing but two folders or more, so a lone game folder ("Chara/x.szs") is never taken for one.
std::string Unwrap(const std::vector<std::string>& paths, std::string root) {
    while (true) {
        const auto level = LevelOf(paths, root);
        if (level.own_files || level.folders.size() != 1) return root;
        const auto inner = root.empty() ? level.folders.begin()->first : root + '/' + level.folders.begin()->first;
        const auto below = LevelOf(paths, inner);
        if (below.own_files || below.folders.size() < 2) return root;
        root = inner;
    }
}

/// The folders under a level, lower-cased.
std::vector<std::string> Children(const std::vector<std::string>& paths, const std::string& root) {
    std::vector<std::string> names;
    for (const auto& [name, _] : LevelOf(paths, root).folders) names.push_back(Lowered(name));
    return names;
}

/// A bare mod: its folder in the archive and its files, all of them romfs.
using BareMod = std::pair<std::string, std::vector<std::string>>;

/// With the game's top RomFS folders known, a mod starts at the first of them in each path; mods
/// side by side ("Red/Chara", "Blue/Chara") are variants. Paths that reach none are left out.
std::vector<BareMod> MatchRomFs(const std::vector<std::string>& paths, const std::vector<std::string>& romfs_top) {
    std::map<std::string, std::vector<std::string>> by_root;
    for (const auto& path : paths) {
        const auto steps = Steps(path);
        for (std::size_t i = 0; i + 1 < steps.size(); ++i) {
            if (std::find(romfs_top.begin(), romfs_top.end(), Lowered(steps[i])) == romfs_top.end()) continue;
            by_root[Join(steps, 0, i)].push_back(path);
            break;
        }
    }
    return {by_root.begin(), by_root.end()};
}

/// Without them, from the archive's shape: what is under the wrapping folders is romfs, and
/// folders side by side holding the same folders are variants.
std::vector<BareMod> GuessRomFs(const std::vector<std::string>& paths) {
    const std::string root = Unwrap(paths, {});
    const auto level = LevelOf(paths, root);
    std::vector<std::string> variants;
    if (!level.own_files && level.folders.size() >= 2) {
        std::vector<std::vector<std::string>> shapes;
        for (const auto& [name, _] : level.folders)
            shapes.push_back(Children(paths, root.empty() ? name : root + '/' + name));
        bool all_share = true;
        for (std::size_t i = 0; i < shapes.size() && all_share; ++i) {
            bool shares = false;
            for (std::size_t j = 0; j < shapes.size() && !shares; ++j)
                if (i != j)
                    shares = std::any_of(shapes[i].begin(), shapes[i].end(), [&](const std::string& n) {
                        return std::find(shapes[j].begin(), shapes[j].end(), n) != shapes[j].end();
                    });
            all_share = shares;
        }
        if (all_share)
            for (const auto& [name, _] : level.folders)
                variants.push_back(Unwrap(paths, root.empty() ? name : root + '/' + name));
    }
    if (variants.empty()) variants.push_back(root);

    std::vector<BareMod> mods;
    for (const auto& mod_root : variants) {
        std::vector<std::string> files;
        for (const auto& path : paths)
            if (mod_root.empty() || (path.starts_with(mod_root) && path.size() > mod_root.size() &&
                                     path[mod_root.size()] == '/'))
                files.push_back(path);
        mods.emplace_back(mod_root, std::move(files));
    }
    return mods;
}

/// Archives with the game's own folders and no romfs/ around them, as many games' mods ship.
/// Documents beside a mod's folders stay out (inside them they are the game's files), and a mod
/// needs something that is not a document, so an archive of screenshots and readmes is no mod; nor
/// is, when its start is guessed, one of other archives.
std::vector<BareMod> BareRomFs(const std::vector<std::string>& all, const std::vector<std::string>& romfs_top) {
    std::vector<std::string> paths;
    for (const auto& path : all)
        if (path.find('/') != std::string::npos || !IsDocument(path)) paths.push_back(path);
    auto mods = romfs_top.empty() ? GuessRomFs(paths) : MatchRomFs(paths, romfs_top);
    std::erase_if(mods, [guessed = romfs_top.empty()](BareMod& mod) {
        auto& [root, files] = mod;
        std::erase_if(files, [&](const std::string& path) {
            const auto inside = std::string_view{path}.substr(root.empty() ? 0 : root.size() + 1);
            return inside.find('/') == std::string_view::npos && IsDocument(inside);
        });
        return std::none_of(files.begin(), files.end(), [&](const std::string& path) {
            return !IsDocument(path) && !(guessed && IsArchiveFile(path));
        });
    });
    return mods;
}

/// The folder under ultimate/mods/ for a mod shipped without it: the author's, as some mods look
/// for themselves by name, or the archive's. Not a hidden one: ARCropolis skips those.
std::string ArcModFolder(std::string_view root, std::string_view archive_name) {
    std::string_view name = root.empty() ? Stem(archive_name) : root.substr(root.rfind('/') + 1);
    while (name.starts_with('.')) name.remove_prefix(1);
    return FolderName(name, {});
}

/// Where the files of an archive for ARCropolis' game go: what is laid out for the SD card
/// (ultimate/, atmosphere/) as it is, as one mod; loose mods under sdmc/ultimate/mods/<folder>/,
/// one mod per folder (variants side by side); loose plugins with the other plugins.
class ArcropolisPlacer {
public:
    ArcropolisPlacer(const std::vector<ArchiveItem>& items, std::string_view title_id_, std::string_view archive_name_)
        : title_id{title_id_}, archive_name{archive_name_} {
        for (const auto& item : items) {
            if (!SafeRelativePath(item.path)) continue;
            const auto steps = Steps(item.path);
            if (SdStart(steps) || Place(steps, title_id)) continue;
            if (const auto arc = ArcStart(steps)) loose.insert(Join(steps, 0, *arc));
            else if (SameName(steps.back(), "plugin.nro")) loose.insert(Join(steps, 0, steps.size() - 1));
        }
    }

    std::optional<Placement> operator()(const std::vector<std::string_view>& steps) const {
        if (const auto sd = SdStart(steps))
            return Placement{Join(steps, 0, *sd), "sdmc/ultimate/" + Join(steps, *sd + 1, steps.size()), SdCard};
        if (auto placed = Place(steps, title_id)) {
            // Beside an ultimate/ folder, atmosphere/ is the same mod's other half.
            for (std::size_t i = 0; i + 1 < steps.size(); ++i) {
                if (!SameName(steps[i], "atmosphere")) continue;
                placed->root = Join(steps, 0, i);
                break;
            }
            if (IsSkylinePlugin(steps)) placed->part = Plugin;
            return placed;
        }
        if (const auto arc = ArcStart(steps)) return Loose(steps, *arc);
        // Beside a loose mod's folders: its settings, code and description, not its readme.
        if (const std::size_t folder = steps.size() - 1; loose.contains(Join(steps, 0, folder))) {
            if (IsDocument(steps.back()) && !SameName(steps.back(), "preview.webp")) return std::nullopt;
            return Loose(steps, folder);
        }
        return PlaceLoosePlugin(steps);
    }

private:
    Placement Loose(const std::vector<std::string_view>& steps, std::size_t start) const {
        auto root = Join(steps, 0, start);
        auto to = "sdmc/ultimate/mods/" + ArcModFolder(root, archive_name) + '/' + Join(steps, start, steps.size());
        return {std::move(root), std::move(to), SdCard};
    }

    std::string_view title_id;
    std::string_view archive_name;
    std::set<std::string> loose; ///< The folders loose mods start at.
};

/// The name an author gave a mod: the innermost folder of its root that is not part of a layout.
std::string CandidateName(std::string_view root, std::string_view archive_name) {
    const auto steps = Steps(root);
    for (auto it = steps.rbegin(); it != steps.rend(); ++it) {
        if (it->empty() || IsTitleId(*it)) continue;
        if (SameName(*it, "contents") || SameName(*it, "atmosphere") ||
            SameName(*it, "exefs_patches") || SameName(*it, "switch") || SameName(*it, "save_data") ||
            SameName(*it, "savedata") || SameName(*it, "save"))
            continue;
        return std::string{*it};
    }
    return std::string{Stem(archive_name)};
}

} // namespace

bool SafeRelativePath(std::string_view path) {
    if (path.empty() || path.front() == '/' || path.find('\\') != std::string_view::npos ||
        path.find(':') != std::string_view::npos)
        return false;
    for (const auto step : Steps(path)) {
        if (step.empty() || step == "." || step == "..") return false;
        if (std::any_of(step.begin(), step.end(), [](char c) { return static_cast<unsigned char>(c) < 0x20; }))
            return false;
    }
    return true;
}

LayoutPlan PlanLayout(const std::vector<ArchiveItem>& items, std::string_view title_id,
                      std::string_view archive_name, const std::vector<std::string>& romfs_top,
                      bool has_loader) {
    const auto plan = [&](auto place) {
        std::map<std::string, ModCandidate> by_root;
        for (const auto& item : items) {
            if (!SafeRelativePath(item.path)) continue;
            const auto placement = place(Steps(item.path));
            if (!placement) continue;
            auto& candidate = by_root[placement->root];
            candidate.root = placement->root;
            const bool taken = std::any_of(candidate.files.begin(), candidate.files.end(),
                                           [&](const LayoutFile& f) { return SameName(f.to, placement->to); });
            if (taken) continue;
            candidate.files.push_back({item.path, placement->to, item.size});
            candidate.parts |= placement->part;
            candidate.bytes += item.size;
            candidate.other_title |= placement->other_title;
            candidate.save |= placement->save;
        }
        LayoutPlan result;
        for (auto& [root, candidate] : by_root) {
            candidate.name = CandidateName(root, archive_name);
            std::sort(candidate.files.begin(), candidate.files.end(),
                      [](const LayoutFile& a, const LayoutFile& b) { return a.to < b.to; });
            result.candidates.push_back(std::move(candidate));
        }
        return result;
    };
    const SavePlacer saves{items};
    char arcropolis[17];
    std::snprintf(arcropolis, sizeof(arcropolis), "%016llX", static_cast<unsigned long long>(ArcropolisTitle));
    if (SameName(title_id, arcropolis)) {
        auto result = plan(ArcropolisPlacer{items, title_id, archive_name});
        if (result.candidates.empty() && saves.IsBackup()) result = plan(saves);
        if (result.candidates.empty()) result = plan(PlaceLoose);
        if (result.candidates.empty()) result = plan(PlaceSave);
        if (result.candidates.empty()) result = plan(saves);
        if (result.candidates.empty()) result.need = WhyNothing(items);
        return result; // The game has no other files loose in its RomFS.
    }
    if (std::any_of(items.begin(), items.end(), [](const ArchiveItem& item) {
            return SafeRelativePath(item.path) && ForArcropolis(Steps(item.path));
        }))
        return {{}, ModNeed::Arcropolis};
    auto result = plan([&](const std::vector<std::string_view>& steps) {
        auto placed = Place(steps, title_id);
        if (placed && IsSkylinePlugin(steps)) placed->part = Plugin;
        return placed;
    });
    // Plugins need a loader: one installed before, or one that comes with them. Without it they are
    // left out; false when nothing else is left.
    const auto drop_plugins = [&] {
        const auto is_plugin = [](const LayoutFile& file) { return IsSkylinePlugin(Steps(file.to)); };
        const bool brings_loader =
            std::any_of(result.candidates.begin(), result.candidates.end(), [](const ModCandidate& candidate) {
                return std::any_of(candidate.files.begin(), candidate.files.end(),
                                   [](const LayoutFile& file) { return SameName(file.to, "exefs/subsdk9"); });
            });
        if (has_loader || brings_loader) return true;
        bool plugins = false;
        std::erase_if(result.candidates, [&](ModCandidate& candidate) {
            if (!(candidate.parts & Plugin)) return false;
            plugins = true;
            candidate.parts &= static_cast<std::uint8_t>(~Plugin);
            for (const auto& file : candidate.files)
                if (is_plugin(file)) candidate.bytes -= file.size;
            std::erase_if(candidate.files, is_plugin);
            return candidate.files.empty();
        });
        return !plugins || !result.candidates.empty();
    };
    if (!drop_plugins()) return {{}, ModNeed::Skyline};
    if (result.candidates.empty() && saves.IsBackup()) result = plan(saves);
    if (result.candidates.empty()) {
        result = plan([](const std::vector<std::string_view>& steps) {
            auto placed = PlaceLoose(steps);
            return placed ? placed : PlaceLoosePlugin(steps);
        });
        if (!drop_plugins()) return {{}, ModNeed::Skyline};
    }
    if (result.candidates.empty()) result = plan(PlaceSave);
    if (result.candidates.empty()) {
        std::vector<std::string> paths;
        std::map<std::string, std::uint64_t> sizes;
        for (const auto& item : items) {
            if (!SafeRelativePath(item.path)) continue;
            paths.push_back(item.path);
            sizes[item.path] = item.size;
        }
        auto bare = BareRomFs(paths, romfs_top);
        // Files in the game's own folders are a mod for certain; a mod guessed from the archive's
        // shape is not, so files known to be a save go first.
        if (romfs_top.empty() || bare.empty()) result = plan(saves);
        if (!result.candidates.empty()) return result;
        const auto why = WhyNothing(items);
        if (bare.empty() || (romfs_top.empty() && why == ModNeed::PcVersion)) return {{}, why};
        for (auto& [root, files] : bare) {
            ModCandidate candidate;
            candidate.root = root;
            candidate.name = CandidateName(root, archive_name);
            candidate.parts = RomFs;
            for (const auto& path : files) {
                const auto inside = std::string_view{path}.substr(root.empty() ? 0 : root.size() + 1);
                candidate.files.push_back({path, "romfs/" + std::string{inside}, sizes[path]});
                candidate.bytes += sizes[path];
            }
            std::sort(candidate.files.begin(), candidate.files.end(),
                      [](const LayoutFile& a, const LayoutFile& b) { return a.to < b.to; });
            result.candidates.push_back(std::move(candidate));
        }
    }
    return result;
}

LayoutPlan PlanByName(const std::vector<ArchiveItem>& items, std::string_view archive_name,
                      const std::vector<std::string>& romfs_files) {
    // Only the names the archive has are looked up: a game can have hundreds of thousands of files.
    std::map<std::string, std::vector<const std::string*>> places;
    for (const auto& item : items) {
        const auto name = Steps(item.path).back();
        if (SafeRelativePath(item.path) && !IsDocument(name) && !name.starts_with('.')) places[Lowered(name)];
    }
    if (places.empty()) return {};
    for (const auto& file : romfs_files) {
        const auto it = places.find(Lowered(std::string_view{file}.substr(file.rfind('/') + 1)));
        if (it != places.end()) it->second.push_back(&file);
    }

    std::map<std::string, ModCandidate> by_root;
    for (const auto& item : items) {
        const auto steps = Steps(item.path);
        const auto name = steps.back();
        if (IsDocument(name) || name.starts_with('.')) continue;
        if (!SafeRelativePath(item.path)) return {};
        auto found = places[Lowered(name)];
        // The folder it comes in, then the one around it, until one place is left.
        for (std::size_t up = 1; found.size() > 1 && up < steps.size(); ++up) {
            const auto folder = steps[steps.size() - 1 - up];
            std::erase_if(found, [&](const std::string* file) {
                const auto there = Steps(*file);
                return there.size() <= up || !SameName(there[there.size() - 1 - up], folder);
            });
        }
        if (found.size() != 1) return {};
        auto& candidate = by_root[Join(steps, 0, steps.size() - 1)];
        candidate.files.push_back({item.path, "romfs/" + *found.front(), item.size});
    }

    // Folders with the same files are variants, one mod each; with none in common they are one mod.
    std::set<std::string> targets;
    bool variants = false;
    for (const auto& [_, candidate] : by_root)
        for (const auto& file : candidate.files) variants |= !targets.insert(Lowered(file.to)).second;
    if (!variants && by_root.size() > 1) {
        ModCandidate whole;
        for (auto& [_, candidate] : by_root)
            std::move(candidate.files.begin(), candidate.files.end(), std::back_inserter(whole.files));
        by_root.clear();
        by_root.emplace(std::string{}, std::move(whole));
    }
    LayoutPlan result;
    for (auto& [root, candidate] : by_root) {
        candidate.root = root;
        candidate.name = CandidateName(root, archive_name);
        candidate.parts = RomFs;
        for (const auto& file : candidate.files) candidate.bytes += file.size;
        std::sort(candidate.files.begin(), candidate.files.end(),
                  [](const LayoutFile& a, const LayoutFile& b) { return a.to < b.to; });
        result.candidates.push_back(std::move(candidate));
    }
    return result;
}

std::string FolderName(std::string_view name, const std::vector<std::string>& taken, std::size_t max_bytes) {
    std::string base;
    for (const char c : name) {
        const bool refused = static_cast<unsigned char>(c) < 0x20 ||
                             std::string_view{"<>:\"/\\|?*"}.find(c) != std::string_view::npos;
        base += refused ? '_' : c;
    }
    const auto first = base.find_first_not_of(' ');
    base.erase(0, first == std::string::npos ? base.size() : first);
    // At most max_bytes, cut on a UTF-8 character boundary.
    if (base.size() > max_bytes) {
        std::size_t cut = max_bytes;
        while (cut > 0 && (static_cast<unsigned char>(base[cut]) & 0xC0) == 0x80) --cut;
        base.resize(cut);
    }
    while (!base.empty() && (base.back() == ' ' || base.back() == '.')) base.pop_back();
    if (base.empty()) base = "Mod";
    // Device names Windows reserves, and SDMC, which the loader uses for the SD card's mods.
    static constexpr std::array reserved{"con", "prn", "aux", "nul", "sdmc"};
    const std::string stem = Lowered(Stem(base));
    const bool device = std::find(reserved.begin(), reserved.end(), stem) != reserved.end() ||
                        (stem.size() == 4 && (stem.starts_with("com") || stem.starts_with("lpt")) &&
                         stem[3] >= '1' && stem[3] <= '9');
    if (device) base += '_';

    const auto used = [&](const std::string& candidate) {
        return std::any_of(taken.begin(), taken.end(),
                           [&](const std::string& t) { return SameName(t, candidate); });
    };
    std::string result = base;
    for (int n = 2; used(result); ++n) result = base + " (" + std::to_string(n) + ")";
    return result;
}

} // namespace Jadyx::Mods

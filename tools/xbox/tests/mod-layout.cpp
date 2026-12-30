// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
// Build with src/jadyx/mods/mod_layout.cpp.
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>
#include "jadyx/mods/mod_layout.h"
#include "jadyx/mods/mod_model.h"

namespace {
using namespace Jadyx::Mods;

constexpr const char* Game = "0100AAAABBBB0000";

void Check(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        std::fflush(stdout);
        std::abort();
    }
}

LayoutPlan Plan(std::vector<std::string> paths, const char* archive = "Pack.zip") {
    std::vector<ArchiveItem> items;
    for (auto& path : paths) items.push_back({std::move(path), 10});
    return PlanLayout(items, Game, archive);
}

std::vector<std::string> Targets(const ModCandidate& candidate) {
    std::vector<std::string> out;
    for (const auto& file : candidate.files) out.push_back(file.to);
    return out;
}
} // namespace

int main() {
    using V = std::vector<std::string>;
    {
        // A named mod folder, with a readme beside its parts that is left out.
        const auto plan = Plan({"Better Water/romfs/Model/sea.bfres", "Better Water/exefs/main",
                                "Better Water/readme.txt"});
        Check(plan.candidates.size() == 1, "one mod");
        const auto& mod = plan.candidates[0];
        Check(mod.name == "Better Water", "folder name");
        Check(Targets(mod) == V{"exefs/main", "romfs/Model/sea.bfres"}, "files");
        Check(mod.parts == (RomFs | ExeFs) && mod.bytes == 20, "parts and size");
    }
    {
        // Atmosphere layout: the contents and exefs_patches halves are one mod, named after the
        // archive; the parts' folders are matched without case.
        const auto plan = Plan({"atmosphere/contents/0100AAAABBBB0000/RomFS/a.bin",
                                "atmosphere/exefs_patches/fps/0123456789ABCDEF0000.ips"},
                               "60 FPS.7z");
        Check(plan.candidates.size() == 1, "atmosphere is one mod");
        Check(plan.candidates[0].name == "60 FPS", "archive name");
        Check(Targets(plan.candidates[0]) == V{"exefs/0123456789ABCDEF0000.ips", "romfs/a.bin"},
              "atmosphere files");
        Check(plan.candidates[0].parts == (RomFs | Patch), "patch part");
        Check(!plan.candidates[0].other_title, "own title");
    }
    {
        // Variants side by side, each with the Atmosphere layout inside.
        const auto plan = Plan({"30fps/atmosphere/contents/0100AAAABBBB0000/exefs/x.pchtxt",
                                "60fps/atmosphere/contents/0100AAAABBBB0000/exefs/x.pchtxt"});
        Check(plan.candidates.size() == 2, "two variants");
        Check(plan.candidates[0].name == "30fps" && plan.candidates[1].name == "60fps", "variant names");
    }
    {
        // Another title's folder is still a mod, but flagged.
        const auto plan = Plan({"atmosphere/contents/0100AAAABBBB0800/romfs/a"});
        Check(plan.candidates.size() == 1 && plan.candidates[0].other_title, "other title");
    }
    {
        // Translation packs: <title id>/romfs/..., the game's own or another's.
        Check(!Plan({"0100AAAABBBB0000/romfs/a"}).candidates[0].other_title, "own title folder");
        Check(Plan({"0100AAAABBBB0800/romfs/a"}).candidates[0].other_title, "other title folder");
    }
    {
        // exefs_patches on its own: the patch set's folder names it.
        const auto plan = Plan({"exefs_patches/Uncapped/ABCDEF.ips"});
        Check(plan.candidates.size() == 1 && plan.candidates[0].name == "Uncapped", "exefs_patches name");
        Check(Targets(plan.candidates[0]) == V{"exefs/ABCDEF.ips"}, "exefs_patches target");
    }
    {
        // No mod folders: loose patches and cheats, one mod per folder they are in.
        const auto plan = Plan({"v1.2/aa.pchtxt", "v1.3/bb.pchtxt", "0123456789ABCDEF.txt", "notes.txt"});
        Check(plan.candidates.size() == 3, "loose groups");
        Check(plan.candidates[0].name == "Pack" && Targets(plan.candidates[0]) == V{"cheats/0123456789ABCDEF.txt"},
              "loose cheats");
        Check(plan.candidates[1].name == "v1.2" && Targets(plan.candidates[1]) == V{"exefs/aa.pchtxt"},
              "loose patch");
    }
    {
        // Unsafe paths never reach a plan, and the same target twice keeps the first.
        const auto plan = Plan({"m/romfs/../../evil", "/m/romfs/abs", "m/romfs/C:x", "m/romfs/a",
                                "m/ROMFS/a"});
        Check(plan.candidates.size() == 1 && Targets(plan.candidates[0]) == V{"romfs/a"}, "unsafe");
        Check(Plan({"readme.md", "images/shot.png"}).candidates.empty(), "not a mod");
    }
    {
        // The game's own folders with no romfs/ around them (a real store archive): all of it is
        // romfs but the readme beside them, and the archive names the mod.
        const V bare{"Audio/Chara/Chara_X.bars", "Chara/X.szs", "Vehicle/Body/Body_X.szs",
                     "readme.txt", "UI/cmn/tc_Chara_X.png"};
        const V romfs{"romfs/Audio/Chara/Chara_X.bars", "romfs/Chara/X.szs", "romfs/UI/cmn/tc_Chara_X.png",
                      "romfs/Vehicle/Body/Body_X.szs"};
        const std::vector<std::string> top{"audio", "chara", "vehicle", "ui", "stage"};
        const auto plan_with = [&](V paths) {
            std::vector<ArchiveItem> items;
            for (auto& path : paths) items.push_back({std::move(path), 10});
            return PlanLayout(items, Game, "skin_343b2.zip", top);
        };
        for (const auto& plan : {plan_with(bare), Plan(bare, "skin_343b2.zip")}) {
            Check(plan.candidates.size() == 1 && Targets(plan.candidates[0]) == romfs &&
                      plan.candidates[0].parts == RomFs && plan.candidates[0].name == "skin_343b2",
                  "bare romfs");
        }
        // A wrapping folder, found by the game's folders or by the archive's shape.
        V wrapped;
        for (const auto& path : bare) wrapped.push_back("Skin v2/" + path);
        for (const auto& plan : {plan_with(wrapped), Plan(wrapped)})
            Check(plan.candidates.size() == 1 && Targets(plan.candidates[0]) == romfs &&
                      plan.candidates[0].name == "Skin v2",
                  "wrapped bare romfs");
        // A lone game folder is no wrapper; a deep one is found with the game's folders.
        Check(Targets(Plan({"Chara/X.szs"}).candidates.at(0)) == V{"romfs/Chara/X.szs"}, "lone folder");
        const auto deep = plan_with({"Skin/UI/cmn/a.png", "Skin/UI/cmn/b.bflim"});
        Check(deep.candidates.size() == 1 && Targets(deep.candidates[0]) == V{"romfs/UI/cmn/a.png", "romfs/UI/cmn/b.bflim"},
              "deep folder");
        // Variants: folders side by side holding the same game folders.
        const V variants{"Red/Chara/X.szs", "Red/UI/x.bflim", "Blue/Chara/X.szs", "Blue/UI/x.bflim"};
        for (const auto& plan : {plan_with(variants), Plan(variants)}) {
            Check(plan.candidates.size() == 2 && plan.candidates[0].name == "Blue" &&
                      Targets(plan.candidates[1]) == V{"romfs/Chara/X.szs", "romfs/UI/x.bflim"},
                  "bare variants");
        }
        // Known folders and nothing of the game's: no mod for this game.
        Check(plan_with({"Other/thing.bin"}).candidates.empty(), "not this game's");
    }
    {
        // A save pack: what is under save_data/ is the save's root, named after the archive.
        const auto plan = Plan({"save_data/system_data.bin", "save_data/mii/mii_0.bin", "readme.txt"}, "Full Save.7z");
        Check(plan.candidates.size() == 1 && plan.candidates[0].save && plan.need == ModNeed::None, "save");
        Check(Targets(plan.candidates[0]) == V{"mii/mii_0.bin", "system_data.bin"}, "save root");
        Check(plan.candidates[0].name == "Full Save", "save name");
        // Saves known by their files, in the author's folder or loose; variants side by side.
        auto found = Plan({"100 Save/game_data.sav", "100 Save/option_data.sav", "100 Save/read me.txt",
                           "__MACOSX/100 Save/._game_data.sav"}).candidates;
        Check(found.size() == 1 && found[0].save && found[0].name == "100 Save" &&
                  Targets(found[0]) == V{"game_data.sav", "option_data.sav"}, "save by its files");
        found = Plan({"All/A/game_data.sav", "All/B/game_data.sav"}).candidates;
        Check(found.size() == 2 && found[0].save && found[1].save && found[1].name == "B", "save variants");
        // Slot folders sit in the save's root, beside its other folders, pictures included.
        found = Plan({"Full/slot_01/progress.sav", "Full/slot_01/caption.sav", "Full/album/000_Photo.jpg",
                      "Full/storage/key.dat", "Full/cover.png"}).candidates;
        Check(found.size() == 1 && found[0].save && found[0].name == "Full" &&
                  Targets(found[0]) == V{"album/000_Photo.jpg", "slot_01/caption.sav", "slot_01/progress.sav",
                                         "storage/key.dat"}, "save slots");
        found = Plan({"slot_00/progress.sav"}, "Slot.zip").candidates;
        Check(found.size() == 1 && Targets(found[0]) == V{"slot_00/progress.sav"}, "save slot alone");
        found = Plan({"0/game_data.sav", "0/caption.jpg"}).candidates;
        Check(found.size() == 1 && Targets(found[0]) == V{"0/caption.jpg", "0/game_data.sav"}, "numbered slot");
        // A slot's files without its folder: no telling which slot they are.
        for (const auto& c : Plan({"progress.sav", "caption.sav"}).candidates) Check(!c.save, "slot without folder");
        // The save that has no .sav, with what is beside its folder left out.
        found = Plan({"100% save/amiibo.jpg", "100% save/mk/sg00.dat", "100% save/mk/rp0011.dat",
                      "100% save/mk/ghostlist.dat"}).candidates;
        Check(found.size() == 1 && found[0].save && Targets(found[0]) == V{"ghostlist.dat", "rp0011.dat", "sg00.dat"},
              "dat save");
        found = Plan({"userdata.dat"}).candidates;
        Check(found.size() == 1 && found[0].save && Targets(found[0]) == V{"userdata.dat"}, "lone dat save");
        // A .sav among the game's own folders is the mod's.
        Check(!PlanLayout({{"Chara/a.sav", 10}, {"Chara/b.szs", 10}}, Game, "x.zip", {"chara"}).candidates.at(0).save,
              "sav inside a mod");
        // Mods with a save/ folder of the game's stay mods.
        Check(!Plan({"Mod/romfs/save/a.bin"}).candidates[0].save, "romfs save folder");
    }
    {
        // Plugins alone, with nothing to run them: the player is told why they do not install.
        const std::vector<std::string> lone{"x/atmosphere/contents/0100AAAABBBB0000/romfs/skyline/plugins/libx.nro",
                                            "x/Script/tool.py", "x/README.txt"};
        Check(Plan(lone).candidates.empty() && Plan(lone).need == ModNeed::Skyline, "plugin without loader");
        const auto with = PlanLayout({{lone[0], 10}}, Game, "x.zip", {}, true);
        Check(with.candidates.size() == 1 && with.candidates[0].parts == Plugin, "plugin with a loader installed");
        const auto brings = Plan({lone[0], "x/atmosphere/contents/0100AAAABBBB0000/exefs/subsdk9"});
        Check(brings.candidates.size() == 1 && brings.candidates[0].parts == (Plugin | ExeFs), "brings its loader");
        // Beside a mod, the plugin is left out and the mod installs.
        const auto beside = Plan({"m/romfs/skyline/plugins/libx.nro", "m/romfs/Model/a.bfres", "m/exefs/a.ips"});
        Check(beside.candidates.size() == 1 && Targets(beside.candidates[0]) == V{"exefs/a.ips", "romfs/Model/a.bfres"} &&
                  beside.candidates[0].parts == (RomFs | Patch) && beside.candidates[0].bytes == 20,
              "plugin dropped");
        // ARCropolis does not run in this game.
        const auto arc = Plan({"atmosphere/contents/0100AAAABBBB0000/romfs/skyline/plugins/liby.nro",
                               "ultimate/mods/Pack/ui/a.bntx"});
        Check(arc.candidates.empty() && arc.need == ModNeed::Arcropolis, "arcropolis folder");
        const auto bare = Plan({"Skin/fighter/x/model/body/c04/def.nutexb", "Skin/ui/replace/a.bntx"});
        Check(bare.candidates.empty() && bare.need == ModNeed::Arcropolis, "arcropolis files");
    }
    {
        // The game ARCropolis runs in.
        char title[17];
        std::snprintf(title, sizeof(title), "%016llX", static_cast<unsigned long long>(ArcropolisTitle));
        const std::string contents = std::string{"atmosphere/contents/"} + title;
        const auto arc = [&](std::vector<std::string> paths, const char* archive = "Pack.zip") {
            std::vector<ArchiveItem> items;
            for (auto& path : paths) items.push_back({std::move(path), 10});
            return PlanLayout(items, title, archive).candidates;
        };
        // Laid out for the SD card: both halves are one mod.
        auto mods = arc({contents + "/romfs/skyline/plugins/liby.nro", "ultimate/mods/Pack/ui/a.bntx",
                         "ultimate/liby/settings.toml", "README.txt"});
        Check(mods.size() == 1 && Targets(mods[0]) == V{"romfs/skyline/plugins/liby.nro",
                  "sdmc/ultimate/liby/settings.toml", "sdmc/ultimate/mods/Pack/ui/a.bntx"} &&
                  mods[0].parts == (Plugin | SdCard), "sd card layout");
        // A loose mod keeps its folder's name, settings and code; its readme and pictures stay out.
        mods = arc({"Skin/fighter/x/model/body/c04/def.nutexb", "Skin/config.json", "Skin/plugin.nro",
                    "Skin/preview.webp", "Skin/readme.txt", "Skin/shot.png"});
        Check(mods.size() == 1 && mods[0].name == "Skin" &&
                  Targets(mods[0]) == V{"sdmc/ultimate/mods/Skin/config.json",
                      "sdmc/ultimate/mods/Skin/fighter/x/model/body/c04/def.nutexb",
                      "sdmc/ultimate/mods/Skin/plugin.nro", "sdmc/ultimate/mods/Skin/preview.webp"},
              "loose mod");
        // At the archive's top it is named after the archive; a hidden name would not load.
        mods = arc({"stream;/sound/bgm/a.nus3audio", "ui/message/m.xmsbt"}, ".Music.zip");
        Check(mods.size() == 1 && Targets(mods[0])[0] == "sdmc/ultimate/mods/Music/stream;/sound/bgm/a.nus3audio",
              "loose at the top");
        mods = arc({"Red/fighter/a.nutexb", "Blue/fighter/a.nutexb"});
        Check(mods.size() == 2 && mods[0].name == "Blue" && mods[1].name == "Red", "variants");
        // A plugin on its own, and a mod that is only code.
        mods = arc({"libz.nro", "notes.md"});
        Check(mods.size() == 1 && Targets(mods[0]) == V{"romfs/skyline/plugins/libz.nro"}, "loose plugin");
        mods = arc({"Moveset/plugin.nro"});
        Check(mods.size() == 1 && Targets(mods[0]) == V{"sdmc/ultimate/mods/Moveset/plugin.nro"}, "code mod");
        // The loader's release.
        mods = arc({"exefs/main.npdm", "exefs/subsdk9"}, "ozone.zip");
        Check(mods.size() == 1 && mods[0].parts == ExeFs, "loader");
        // Anything else is still no mod.
        Check(arc({"readme.txt", "shots/a.png"}).empty(), "not a mod");
    }
    {
        // Saves known by a numbered .bin, and backups of a save manager, whatever their files are.
        auto found = Plan({"My save/File1.bin", "My save/Common.bin"}).candidates;
        Check(found.size() == 1 && found[0].save && Targets(found[0]) == V{"Common.bin", "File1.bin"}, "numbered bin");
        found = Plan({"Game/B/GameData.bin", "Game/B/edizon_save_metadata.json"}).candidates;
        Check(found.size() == 1 && found[0].save && found[0].name == "B" && Targets(found[0]) == V{"GameData.bin"},
              "save manager backup");
    }
    {
        // A plugin alone goes with the plugins when something runs it; a homebrew program never does.
        const auto lone = [](std::vector<std::string> paths, bool loader) {
            std::vector<ArchiveItem> items;
            for (auto& path : paths) items.push_back({std::move(path), 10});
            return PlanLayout(items, Game, "Pack.zip", {"model"}, loader);
        };
        const auto plan = lone({"Codes v2/libcodes.nro", "Codes v2/readme.txt"}, true);
        Check(plan.candidates.size() == 1 && plan.candidates[0].parts == Plugin && !plan.candidates[0].save &&
                  Targets(plan.candidates[0]) == V{"romfs/skyline/plugins/libcodes.nro"},
              "lone plugin");
        const auto refused = lone({"Codes v2/libcodes.nro"}, false);
        Check(refused.candidates.empty() && refused.need == ModNeed::Skyline, "lone plugin without a loader");
        const auto homebrew = lone({"switch/app.nro"}, true);
        Check(homebrew.candidates.empty() && homebrew.need == ModNeed::None, "homebrew");
    }
    {
        // Why there is nothing to install.
        Check(Plan({"readme.txt", "shots/a.png"}).need == ModNeed::Documents, "documents");
        Check(Plan({"Content/WindowsNoEditor/a_P.pak"}).need == ModNeed::PcVersion &&
                  Plan({"x/mod.dll", "x/a.dat"}).candidates.empty(),
              "PC version");
        const auto nested = Plan({"30.rar", "60.rar", "readme.txt"});
        Check(nested.candidates.empty() && nested.need == ModNeed::None, "archives are no romfs");
        Check(!Plan({"Model/a.zip", "Model/b.bin", "UI/c.bin"}).candidates.empty(), "archives beside files");
    }
    {
        // Loose files over the game's of the same name: all of them certain, or none.
        const V game{"Kart/Red/kart.szs", "Kart/Blue/kart.szs", "Kart/Common/Parts.bin", "Audio/song.bars"};
        const auto by_name = [&](std::vector<std::string> paths) {
            std::vector<ArchiveItem> items;
            for (auto& path : paths) items.push_back({std::move(path), 10});
            return PlanByName(items, "Pack.zip", game).candidates;
        };
        auto found = by_name({"Mod/parts.bin", "Mod/readme.txt", "Mod/music/song.bars"});
        Check(found.size() == 1 && found[0].name == "Pack" && found[0].bytes == 20 && found[0].parts == RomFs &&
                  Targets(found[0]) == V{"romfs/Audio/song.bars", "romfs/Kart/Common/Parts.bin"},
              "by name");
        Check(by_name({"kart.szs"}).empty() && by_name({"Green/kart.szs"}).empty(), "two places");
        found = by_name({"Mod/blue/kart.szs"});
        Check(found.size() == 1 && Targets(found[0]) == V{"romfs/Kart/Blue/kart.szs"}, "told apart by folder");
        Check(by_name({"song.bars", "other.bin"}).empty() && by_name({"readme.txt"}).empty(), "one unknown file");
        found = by_name({"Loud/song.bars", "Quiet/song.bars"});
        Check(found.size() == 2 && found[0].name == "Loud" && found[1].name == "Quiet", "variants by name");
    }
    {
        Check(SafeRelativePath("a/b.txt"), "safe");
        Check(!SafeRelativePath("a//b") && !SafeRelativePath("./a") && !SafeRelativePath("a\\b") &&
                  !SafeRelativePath(""),
              "unsafe forms");
    }
    {
        Check(FolderName("Better Water", {}) == "Better Water", "plain");
        Check(FolderName("a<b>:c?", {}) == "a_b__c_", "refused characters");
        Check(FolderName("  Mod. . ", {}) == "Mod", "trimmed");
        Check(FolderName("CON", {}) == "CON_" && FolderName("com1.txt", {}) == "com1.txt_" &&
                  FolderName("SDMC", {}) == "SDMC_",
              "reserved");
        Check(FolderName("Mod", {"mod", "Mod (2)"}) == "Mod (3)", "unique");
        Check(FolderName("", {}) == "Mod", "empty");
        Check(FolderName("Crash Bandicoot - Definitive Edition", {}, 16) == "Crash Bandicoot" &&
                  FolderName("Crash Bandicoot - Definitive Edition", {"crash bandicoot"}, 16) == "Crash Bandicoot (2)",
              "short folder");
        const std::string accents = "Ñandú ";
        std::string long_name;
        for (int i = 0; i < 20; ++i) long_name += accents; // 7 bytes each with the space.
        const auto cut = FolderName(long_name, {});
        Check(cut.size() <= 64 && (static_cast<unsigned char>(cut.back()) & 0xC0) != 0xC0, "utf-8 cut");
    }
    std::puts("mod-layout PASS");
}

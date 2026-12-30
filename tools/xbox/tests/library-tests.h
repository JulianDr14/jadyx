// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <atomic>
#include <filesystem>
#include <string>
#include "jadyx/storage/storage_location.h"

// Included by the native TCP harness. The library view and the jobs it runs are synthetic: this
// covers the portal's routes, admission and job lifecycle, not the console's content store.
void LibraryTests(int port) {
    namespace fs=std::filesystem;
    const auto parent=fs::absolute("build-uwp/test-results/network-portal");
    const auto fixture=parent/("library-"+std::to_string(GetCurrentProcessId()));
    Check(fixture.parent_path()==parent && !fs::exists(fixture),"isolated library fixture path");
    fs::create_directories(fixture/"games");
    constexpr std::uint64_t application=0x0100000000010000ULL;
    const std::string game="0100000000010000",item(64,'d');
    std::atomic<std::uint64_t> covers{};
    std::atomic<bool> no_save{};
    {
    Jadyx::NetworkPortal portal{fixture/"games"};
    portal.SetLibrary({
        .games=[] { return std::pair{std::uint64_t{7},std::vector<Jadyx::PortalGame>{{.program_id=application,.name="Game",.version="1.0.0",.removable=true,.internal_bytes=12,.developer_bytes=5}}}; },
        .cover=[&](std::uint64_t id) { ++covers; return id==application ? std::optional<std::string>{"jpeg"} : std::nullopt; },
        .contents=[&](std::uint64_t) { return std::vector<Jadyx::PortalContent>{{.id=item,.kind="update",.name="Update",.version="1.0.1",.bytes=5,.internal=true}}; },
        .progress=[] { return std::pair{std::uint64_t{3},std::uint64_t{9}}; },
        .save_export=[&](std::uint64_t id,std::string& zip) -> std::string {
            if (id!=application) return "game";
            if (no_save) return "no_save";
            zip="PK"; return {};
        },
        .shaders_export=[&](std::uint64_t) { return fixture/"shaders.bin"; },
    });
    Check(portal.Start("127.0.0.1",static_cast<unsigned short>(port)),"library listener");
    portal.SetUploadsAvailable(true);
    httplib::Client client("127.0.0.1",port);client.set_read_timeout(10);
    const auto origin="http://127.0.0.1:"+std::to_string(port);
    const auto pairing=client.Post("/api/v1/pair",{{"Origin",origin}},Json{{"code",portal.Status().code}}.dump(),"application/json");
    Check(Status(pairing)==200,"library test pairing");
    const auto token=Json::parse(pairing->body).at("session").get<std::string>();
    const httplib::Headers headers{{"Authorization","Bearer "+token},{"Tus-Resumable","1.0.0"},{"Origin",origin}};

    // Read-only views: ids are parsed by the routes and never reach the view as text.
    Check(Status(client.Get("/api/v1/library"))==401 && Status(client.Delete("/api/v1/library/"+game))==401,"library requires the session");
    const auto library=client.Get("/api/v1/library",headers);
    Check(Status(library)==200,"library listing");
    const auto listed=Json::parse(library->body);
    Check(listed.at("revision")==7 && listed.at("games").size()==1 && listed.at("games")[0].at("id")==game &&
          listed.at("games")[0].at("removable")==true,"library JSON carries id, revision and removable");
    Check(listed.at("games")[0].at("internal_bytes")==12 && listed.at("games")[0].at("developer_bytes")==5,"library JSON says where the game is");
    const auto cover=client.Get("/api/v1/library/"+game+"/cover",headers);
    Check(Status(cover)==200 && cover->body=="jpeg" && cover->get_header_value("Content-Type")=="image/jpeg","cover bytes");
    Check(Status(client.Get("/api/v1/library/0100000000020000/cover",headers))==404,"unknown cover");
    Check(Status(client.Get("/api/v1/library/0100000000010000X/cover",headers))==404 && covers==2,"malformed id never reaches the view");
    const auto contents=client.Get("/api/v1/library/"+game+"/content",headers);
    Check(Status(contents)==200 && Json::parse(contents->body).at("contents")[0].at("id")==item,"content listing");
    Check(Json::parse(client.Get("/api/v1/status",headers)->body).at("install")==Json{{"done",3},{"total",9}},"install progress in status");

    // A content upload names its kind and game; both are checked before anything is created.
    const auto create=[&](const std::string& kind,const std::string& target,const std::string& file="patch.nsp",
                          const std::string& length="4",const std::string& where="") {
        auto request=headers;
        request.emplace("Upload-Length",length);
        request.emplace("Upload-Metadata","filename "+httplib::detail::base64_encode(file)+",fingerprint "+
            httplib::detail::base64_encode(std::string(64,'a'))+",kind "+httplib::detail::base64_encode(kind)+
            ",application "+httplib::detail::base64_encode(target)+
            (where.empty() ? std::string{} : ",destination "+httplib::detail::base64_encode(where)));
        return client.Post("/api/v1/content/uploads",request);
    };
    Check(Status(create("firmware",game))==400,"content kind is update or dlc");
    Check(Status(create("update","0100000000020000"))==404,"content targets a known game");
    const auto created=create("update",game);
    Check(Status(created)==201,"content upload created");
    const auto url=created->get_header_value("Location");
    Check(url.starts_with("/api/v1/content/uploads/"),"content upload location");
    Check(Status(client.Delete("/api/v1/library/"+game,headers))==409,"no deletion while an upload is open");
    auto patch=headers;patch.emplace("Upload-Offset","0");
    Check(Status(client.Patch(url,patch,"data","application/offset+octet-stream"))==204,"content bytes");
    Check(Status(client.Post(url+"/finish",headers))==204,"content ready");
    std::string seen;
    bool to_developer=true;
    Check(portal.FinalizeContent([&](const fs::path& path,const std::string& tag,bool developer,std::stop_token) {
        seen=tag; to_developer=developer; return fs::file_size(path)==4 ? std::string{} : std::string{"disk"};
    }).empty() && seen=="update:"+game && !to_developer,"the installer receives the validated tag, internal by default");
    Check(portal.Status().content.phase=="complete","content consumed");

    // A save is a game's archive: only .zip/.7z/.rar, never a package, and not a huge file.
    const auto refused=[&](const auto& reply,int code,const char* error) {
        return Status(reply)==code && Json::parse(reply->body).at("error")==error;
    };
    Check(refused(create("save",game),400,"save_file"),"a save is not a package");
    Check(Status(create("save",game,"save.zip","4","developer"))==400,"a save never goes to D:");
    Check(Status(create("dlc",game,"patch.nsp","4","usb"))==400,"content goes to internal or developer only");
    Check(refused(create("save",game,"save.zip",std::to_string((1ull<<30)+1)),413,"save_limit"),"a save is small");
    Check(refused(create("save","0100000000020000","save.zip"),404,"game"),"a save targets a known game");
    Check(Status(create("update",game,"save.zip"))==400,"an update is not an archive");
    const auto save_created=create("save",game,"Save.ZIP");
    Check(Status(save_created)==201,"save upload created");
    const auto save_url=save_created->get_header_value("Location");
    Check(Status(client.Patch(save_url,patch,"PK","application/offset+octet-stream"))==204,"save bytes");
    Check(Status(client.Post(save_url+"/finish",headers))==204,"save ready");
    Check(portal.FinalizeContent([&](const fs::path&,const std::string& tag,bool,std::stop_token) {
        seen=tag; return std::string{"wrong_game:0100FFFF00000000"};
    })=="wrong_game:0100FFFF00000000" && seen=="save:"+game,"the save loader receives the save tag");
    Check(portal.Status().content.error=="wrong_game:0100FFFF00000000","the save's refusal reaches the page");
    Check(Status(client.Delete(save_url,headers))==204,"a refused save is discarded");

    // The download is the console's zip, named after the game.
    Check(Status(client.Get("/api/v1/library/"+game+"/save"))==401,"save download requires the session");
    const auto save=client.Get("/api/v1/library/"+game+"/save",headers);
    Check(Status(save)==200 && save->body=="PK" && save->get_header_value("Content-Type")=="application/zip" &&
          save->get_header_value("Content-Disposition")=="attachment; filename=\"0100000000010000-save.zip\"","save download");
    Check(refused(client.Get("/api/v1/library/0100000000020000/save",headers),404,"game"),"unknown game has no save");
    no_save=true;
    Check(refused(client.Get("/api/v1/library/"+game+"/save",headers),404,"no_save"),"a game never saved");

    // A shader list goes in as one .bin and comes back byte for byte, longer than one send chunk.
    Check(refused(create("shaders",game,"list.zip"),400,"shaders_file"),"a shader list is a .bin");
    Check(Status(create("shaders",game,"list.bin","4","developer"))==400,"a shader list never goes to D:");
    Check(refused(create("shaders","0100000000020000","list.bin"),404,"game"),"a shader list targets a known game");
    Check(Status(create("update",game,"list.bin"))==400,"an update is not a shader list");
    const auto list_created=create("shaders",game,"list.bin");
    Check(Status(list_created)==201,"shader upload created");
    const auto list_url=list_created->get_header_value("Location");
    Check(Status(client.Patch(list_url,patch,"yuzu","application/offset+octet-stream"))==204,"shader bytes");
    Check(Status(client.Post(list_url+"/finish",headers))==204,"shader list ready");
    Check(portal.FinalizeContent([&](const fs::path&,const std::string& tag,bool,std::stop_token) {
        seen=tag; return std::string{"shaders_file"};
    })=="shaders_file" && seen=="shaders:"+game,"the shader loader receives its tag");
    Check(Status(client.Delete(list_url,headers))==204,"a refused shader list is discarded");
    Check(Status(client.Get("/api/v1/library/"+game+"/shaders"))==401,"shader download requires the session");
    Check(refused(client.Get("/api/v1/library/"+game+"/shaders",headers),404,"no_shaders"),"a game with no shader list");
    std::string list(200001,'\0');
    for (std::size_t i=0;i<list.size();++i) list[i]=static_cast<char>(i*31>>3);
    { std::ofstream out(fixture/"shaders.bin",std::ios::binary);out.write(list.data(),static_cast<std::streamsize>(list.size())); }
    const auto shaders=client.Get("/api/v1/library/"+game+"/shaders",headers);
    Check(Status(shaders)==200 && shaders->body==list,"shader download");
    Check(refused(client.Get("/api/v1/library/0100000000020000/shaders",headers),404,"game"),"unknown game has no shaders");

    // Deletions queue one job; uploads stay closed from the request until the job has run.
    Check(Status(client.Delete("/api/v1/library/0100000000020000",headers))==404,"unknown game cannot be deleted");
    Check(Status(client.Delete("/api/v1/library/"+game+"/content/abc",headers))==404,"malformed content id");
    const auto queued=client.Delete("/api/v1/library/"+game,headers);
    Check(Status(queued)==202,"game deletion queued");
    const auto removal=Json::parse(queued->body).at("removal");
    Check(removal.at("phase")=="pending" && removal.at("game")==game && removal.at("content")=="","pending game deletion");
    Check(Status(client.Delete("/api/v1/library/"+game+"/content/"+item,headers))==409,"one deletion at a time");
    Check(Status(create("dlc",game))==409,"uploads closed during a deletion");
    Check(!portal.BlockForLocalOperation(),"local operations wait for the deletion");
    Jadyx::PortalRemoval ran;
    Check(portal.RunRemoval([&](const Jadyx::PortalRemoval& job) { ran=job; return std::string{}; }).empty(),"deletion runs");
    Check(ran.application==application && ran.content.empty() && ran.phase=="running" && ran.serial==removal.at("serial"),"runner receives the queued job");
    auto status=Json::parse(client.Get("/api/v1/status",headers)->body);
    Check(status.at("removal").at("phase")=="complete" && status.at("content").at("available")==true,"deletion completes and reopens uploads");
    Check(portal.RunRemoval([](const auto&) { return std::string{}; })=="unavailable","nothing runs twice");
    const auto second=client.Delete("/api/v1/library/"+game+"/content/"+item,headers);
    Check(Status(second)==202 && Json::parse(second->body).at("removal").at("content")==item,"content deletion queued");
    Check(portal.RunRemoval([](const auto&) { return std::string{"content"}; })=="content","failed deletion reports its error");
    status=Json::parse(client.Get("/api/v1/status",headers)->body);
    Check(status.at("removal").at("phase")=="failed" && status.at("removal").at("error")=="content" &&
          status.at("removal").at("serial")==removal.at("serial").get<std::uint64_t>()+1,"failure is visible to the page");

    // A move is the same job with a destination: the runner and the page both see where it goes.
    const auto content_url="/api/v1/library/"+game+"/content/"+item;
    Check(Status(client.Post(content_url+"/internal"))==401,"moves require the session");
    Check(Status(client.Post(content_url+"/usb",headers))==404,"a move goes to internal or developer only");
    const auto move=client.Post(content_url+"/internal",headers);
    Check(Status(move)==202 && Json::parse(move->body).at("removal").at("destination")=="internal","move queued");
    Check(Status(create("update",game))==409,"uploads closed during a move");
    Check(portal.RunRemoval([&](const Jadyx::PortalRemoval& job) { ran=job; return std::string{}; }).empty(),"move runs");
    Check(ran.content==item && ran.destination=="internal","runner receives the move's destination");
    status=Json::parse(client.Get("/api/v1/status",headers)->body);
    Check(status.at("removal").at("phase")=="complete" && status.at("removal").at("destination")=="internal","move visible to the page");
    const auto to_dev=client.Post(content_url+"/developer",headers);
    if (Jadyx::DeveloperStorageAvailable()) {
        Check(Status(to_dev)==202,"move to D: queued");
        Check(portal.RunRemoval([](const auto&) { return std::string{"space"}; })=="space","a failed move reports its error");
    } else {
        Check(refused(to_dev,409,"destination"),"no move to D: without Dev storage");
    }
    // The game itself moves the same way: no content id, but a destination, so it is never a deletion.
    const auto game_url="/api/v1/library/"+game;
    Check(Status(client.Post(game_url+"/internal"))==401,"game moves require the session");
    Check(Status(client.Post(game_url+"/usb",headers))==404,"a game moves to internal or developer only");
    Check(refused(client.Post("/api/v1/library/0100000000020000/internal",headers),404,"game"),"an unknown game does not move");
    const auto game_move=client.Post(game_url+"/internal",headers);
    Check(Status(game_move)==202 && Json::parse(game_move->body).at("removal").at("destination")=="internal" &&
          Json::parse(game_move->body).at("removal").at("content")=="","game move queued");
    Check(portal.RunRemoval([&](const Jadyx::PortalRemoval& job) { ran=job; return std::string{"pulse"}; })=="pulse","game move runs");
    Check(ran.application==application && ran.content.empty() && ran.destination=="internal","runner receives the game's destination");
    portal.Stop();
    }
    std::error_code ignored;fs::remove_all(fixture,ignored);
    std::puts("PASS: library listing/cover/content views, update/save upload kind+game admission, save and shader list download, queued deletions and moves with their destination, upload exclusion (synthetic view)");
}

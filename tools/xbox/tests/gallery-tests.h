// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <map>
#include <string>

// Included by the native TCP harness. The gallery is synthetic: this covers the routes, their
// session and what they answer, not the folder nor the pictures.
void GalleryTests(int port) {
    namespace fs=std::filesystem;
    const auto parent=fs::absolute("build-uwp/test-results/network-portal");
    const auto fixture=parent/("gallery-"+std::to_string(GetCurrentProcessId()));
    Check(fixture.parent_path()==parent && !fs::exists(fixture),"isolated gallery fixture path");
    fs::create_directories(fixture/"games");
    const std::string first="jadyx_2026-01-02_03-04-05.png",second="jadyx_2026-01-02_03-04-05_2.png",base="/api/v1/gallery";
    // A picture larger than one send, with every byte value: it must arrive whole.
    std::string picture(3*1048576+7,'\0');
    for (std::size_t i=0;i<picture.size();++i) picture[i]=static_cast<char>(i*31);
    std::map<std::string,std::string,std::greater<>> files{{first,picture},{second,"small"}};
    bool broken{};
    const auto word=[](const auto& result) { return Json::parse(result->body).at("error").get<std::string>(); };
    {
    Jadyx::NetworkPortal portal{fixture/"games"};
    const auto find=[&](const std::string& name) -> std::optional<std::string> {
        if (broken) throw std::runtime_error{"disk"};
        const auto found=files.find(name);
        return found==files.end() ? std::nullopt : std::optional{found->second};
    };
    portal.SetGallery({
        .list=[&] { std::vector<Jadyx::PortalCapture> list; for (const auto& [name,bytes]:files) list.push_back({name,bytes.size()}); return list; },
        .thumbnail=[&](const std::string& name) { auto bytes=find(name); if (bytes) *bytes="thumbnail"; return bytes; },
        .read=find,
        .remove=[&](const std::string& name) -> std::string { return name.empty() ? "name" : files.erase(name) ? "" : "missing"; },
    });
    Check(portal.Start("127.0.0.1",static_cast<unsigned short>(port)),"gallery listener");
    httplib::Client client("127.0.0.1",port);client.set_read_timeout(10);
    const auto origin="http://127.0.0.1:"+std::to_string(port);
    const auto pairing=client.Post("/api/v1/pair",{{"Origin",origin}},Json{{"code",portal.Status().code}}.dump(),"application/json");
    Check(Status(pairing)==200,"gallery test pairing");
    const httplib::Headers headers{{"Authorization","Bearer "+Json::parse(pairing->body).at("session").get<std::string>()},{"Origin",origin}};

    Check(Status(client.Get(base))==401 && Status(client.Get(base+"/file?name="+first))==401 &&
          Status(client.Get(base+"/thumbnail?name="+first))==401 && Status(client.Delete(base+"/file?name="+first))==401 &&
          files.size()==2,"gallery routes require the session");
    Check(Json::parse(client.Get("/api/v1/status",headers)->body).at("gallery")==true,"status offers the gallery");
    const auto listed=Json::parse(client.Get(base,headers)->body).at("captures");
    Check(listed.size()==2 && listed[0].size()==2 && listed[1].at("name")==first && listed[1].at("bytes")==picture.size(),"listing: name and size, in the gallery's order");

    const auto whole=client.Get(base+"/file?name="+first,headers);
    Check(Status(whole)==200 && whole->body==picture && whole->get_header_value("Content-Type")=="image/png","the PNG arrives whole");
    const auto thumbnail=client.Get(base+"/thumbnail?name="+first,headers);
    Check(Status(thumbnail)==200 && thumbnail->body=="thumbnail" && thumbnail->get_header_value("Content-Type")=="image/jpeg","thumbnail");
    const auto unknown=client.Get(base+"/file?name=nope.png",headers);
    Check(Status(unknown)==404 && word(unknown)=="missing" && Status(client.Get(base+"/thumbnail",headers))==404,"unknown screenshot");
    broken=true;
    const auto failed=client.Get(base+"/file?name="+first,headers);
    Check(Status(failed)==500 && word(failed)=="disk","a failed read is an answer");
    broken=false;

    Check(Status(client.Delete(base+"/file?name="+first,headers))==204 && files.size()==1 && files.contains(second),"only that screenshot removed");
    const auto again=client.Delete(base+"/file?name="+first,headers);
    Check(Status(again)==404 && word(again)=="missing","already removed");
    Check(Status(client.Delete(base+"/file",headers))==400 && files.size()==1,"name required");
    portal.Stop();
    }
    // Without a gallery the routes say so.
    {
    Jadyx::NetworkPortal portal{fixture/"games"};
    Check(portal.Start("127.0.0.1",static_cast<unsigned short>(port)),"plain listener");
    httplib::Client client("127.0.0.1",port);client.set_read_timeout(10);
    const auto origin="http://127.0.0.1:"+std::to_string(port);
    const auto pairing=client.Post("/api/v1/pair",{{"Origin",origin}},Json{{"code",portal.Status().code}}.dump(),"application/json");
    const httplib::Headers headers{{"Authorization","Bearer "+Json::parse(pairing->body).at("session").get<std::string>()},{"Origin",origin}};
    Check(Status(client.Get(base,headers))==503 && Status(client.Get(base+"/file?name="+first,headers))==503 &&
          Status(client.Delete(base+"/file?name="+first,headers))==503,"no gallery: 503");
    Check(Json::parse(client.Get("/api/v1/status",headers)->body).at("gallery")==false,"status does not offer the gallery");
    portal.Stop();
    }
    fs::remove_all(fixture);
    std::puts("PASS: gallery routes: session required, listing, whole PNG, thumbnail, single removal, 503 without a gallery (synthetic gallery)");
}

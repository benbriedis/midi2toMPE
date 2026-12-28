// SPDX-FileCopyrightText: Ben Briedis
// SPDX-License-Identifier: Apache-2.0

#include "nsmClient.hpp"

#include <lo/lo.h>

#include <cstdio>
#include <cstdlib>
#include <unistd.h>

struct NsmHandlers {
    static int open(const char*, const char*, lo_arg** arg, int, lo_message, void* self)
    {
        auto* me = static_cast<NsmClient*>(self);
        // path, display name, client id
        me->reply("/nsm/client/open", me->onOpen_(&arg[0]->s, &arg[2]->s));
        return 0;
    }
    static int save(const char*, const char*, lo_arg**, int, lo_message, void* self)
    {
        auto* me = static_cast<NsmClient*>(self);
        me->reply("/nsm/client/save", me->onSave_());
        return 0;
    }
    static int reply(const char*, const char*, lo_arg** arg, int argc, lo_message, void*)
    {
        if (argc >= 2 && std::string(&arg[0]->s) == "/nsm/server/announce")
            std::printf("NSM: joined the session (%s)\n", &arg[1]->s);
        return 0;
    }
};

NsmClient::~NsmClient()
{
    if (server_) lo_server_free(static_cast<lo_server>(server_));
    if (nsm_) lo_address_free(static_cast<lo_address>(nsm_));
}

bool NsmClient::announce(const char* appName, const char* exe, OpenFn onOpen, SaveFn onSave)
{
    const char* url = std::getenv("NSM_URL");
    if (!url || !*url) return false;

    onOpen_ = std::move(onOpen);
    onSave_ = std::move(onSave);
    lo_server srv = lo_server_new(nullptr, [](int num, const char* msg, const char* path) {
        std::fprintf(stderr, "NSM: liblo error %d in %s: %s\n", num, path ? path : "?", msg ? msg : "");
    });
    lo_address addr = lo_address_new_from_url(url);
    if (!srv || !addr) {
        std::fprintf(stderr, "NSM: cannot reach the session manager at %s\n", url);
        if (srv) lo_server_free(srv);
        if (addr) lo_address_free(addr);
        return false;
    }
    server_ = srv;
    nsm_    = addr;
    fd_     = lo_server_get_socket_fd(srv);

    lo_server_add_method(srv, "/nsm/client/open", "sss", NsmHandlers::open, this);
    lo_server_add_method(srv, "/nsm/client/save", "", NsmHandlers::save, this);
    lo_server_add_method(srv, "/reply", nullptr, NsmHandlers::reply, this);
    lo_send_from(addr, srv, LO_TT_IMMEDIATE, "/nsm/server/announce", "sssiii",
                 appName, "", exe, 1, 2, int(getpid()));
    return true;
}

void NsmClient::handle()
{
    while (lo_server_recv_noblock(static_cast<lo_server>(server_), 0) > 0) {}
}

void NsmClient::reply(const char* to, const std::string& error)
{
    auto srv  = static_cast<lo_server>(server_);
    auto addr = static_cast<lo_address>(nsm_);
    if (error.empty())
        lo_send_from(addr, srv, LO_TT_IMMEDIATE, "/reply", "ss", to, "OK");
    else
        lo_send_from(addr, srv, LO_TT_IMMEDIATE, "/error", "sis", to, -1, error.c_str());
}


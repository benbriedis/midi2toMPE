// SPDX-FileCopyrightText: Ben Briedis
// SPDX-License-Identifier: Apache-2.0

#ifndef MIDI2TOMPE_NSM_CLIENT_HPP
#define MIDI2TOMPE_NSM_CLIENT_HPP

#include <functional>
#include <string>

// A Non Session Manager client (NSM, as RaySession and Agordejo speak it): announces
// itself to the server named by $NSM_URL, then answers its open and save requests.
// It has no thread of its own: the owner polls fd() and calls handle() when it is
// readable, so every callback runs on the owner's thread.
class NsmClient {
public:
    // Each returns "" on success, or what went wrong.
    using OpenFn = std::function<std::string(const std::string& path, const std::string& clientId)>;
    using SaveFn = std::function<std::string()>;

    ~NsmClient();

    // False if there is no session manager ($NSM_URL unset) or it cannot be reached.
    bool announce(const char* appName, const char* exe, OpenFn onOpen, SaveFn onSave);
    int  fd() const { return fd_; }
    void handle();

private:
    friend struct NsmHandlers;   // liblo's message handlers, in the .cpp
    void reply(const char* to, const std::string& error);

    void*  server_ = nullptr;   // lo_server
    void*  nsm_    = nullptr;   // lo_address
    int    fd_     = -1;
    OpenFn onOpen_;
    SaveFn onSave_;
};

#endif

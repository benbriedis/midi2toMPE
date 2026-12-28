// SPDX-FileCopyrightText: Ben Briedis
// SPDX-License-Identifier: Apache-2.0

#include "alsaSeq.hpp"
#include "ump.hpp"

#include <alsa/asoundlib.h>

#include <cerrno>
#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>
#include <vector>

AlsaSeq::~AlsaSeq()
{
    stop();
    if (seq_) snd_seq_close(seq_);
    if (wakeFd_ >= 0) close(wakeFd_);
}

bool AlsaSeq::open(const std::string& clientName, std::string& error)
{
    if (int err = snd_seq_open(&seq_, "default", SND_SEQ_OPEN_DUPLEX, SND_SEQ_NONBLOCK); err < 0) {
        error = std::string("no ALSA sequencer: ") + snd_strerror(err);
        seq_  = nullptr;
        return false;
    }
    if (snd_seq_set_client_midi_version(seq_, SND_SEQ_CLIENT_UMP_MIDI_2_0) < 0) {
        error = "this ALSA has no MIDI 2.0 sequencer (needs Linux 6.5+ and alsa-lib 1.2.10+)";
        return false;
    }
    snd_seq_set_client_name(seq_, clientName.c_str());
    inPort_ = snd_seq_create_simple_port(
        seq_, "in", SND_SEQ_PORT_CAP_WRITE | SND_SEQ_PORT_CAP_SUBS_WRITE,
        SND_SEQ_PORT_TYPE_MIDI_GENERIC | SND_SEQ_PORT_TYPE_APPLICATION);
    outPort_ = snd_seq_create_simple_port(
        seq_, "out", SND_SEQ_PORT_CAP_READ | SND_SEQ_PORT_CAP_SUBS_READ,
        SND_SEQ_PORT_TYPE_MIDI_GENERIC | SND_SEQ_PORT_TYPE_APPLICATION);
    // Not listed for connecting: only the system's announcements come here.
    notePort_ = snd_seq_create_simple_port(
        seq_, "notices", SND_SEQ_PORT_CAP_WRITE | SND_SEQ_PORT_CAP_NO_EXPORT,
        SND_SEQ_PORT_TYPE_APPLICATION);
    if (inPort_ < 0 || outPort_ < 0 || notePort_ < 0) {
        error = "could not create the ALSA ports";
        return false;
    }
    snd_seq_connect_from(seq_, notePort_, SND_SEQ_CLIENT_SYSTEM, SND_SEQ_PORT_SYSTEM_ANNOUNCE);
    wakeFd_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wakeFd_ < 0) {
        error = "could not create an eventfd";
        return false;
    }
    return true;
}

namespace {

// "client:port", where alsa-lib's own parser takes the client by name or number but
// the port only by number. So a port given by name ("luvie:inst1", "Surge XT:out")
// is looked up here, among the named client's ports.
bool resolve(snd_seq_t* seq, const std::string& name, snd_seq_addr_t& addr)
{
    const auto colon = name.rfind(':');
    if (colon == std::string::npos || colon + 1 == name.size())
        return snd_seq_parse_address(seq, &addr, name.c_str()) >= 0;
    const std::string port = name.substr(colon + 1);
    if (port.find_first_not_of("0123456789") == std::string::npos)
        return snd_seq_parse_address(seq, &addr, name.c_str()) >= 0;
    if (snd_seq_parse_address(seq, &addr, (name.substr(0, colon) + ":0").c_str()) < 0) return false;

    snd_seq_port_info_t* info;
    snd_seq_port_info_alloca(&info);
    snd_seq_port_info_set_client(info, addr.client);
    snd_seq_port_info_set_port(info, -1);
    while (snd_seq_query_next_port(seq, info) >= 0)
        if (port == snd_seq_port_info_get_name(info)) {
            addr.port = uint8_t(snd_seq_port_info_get_port(info));
            return true;
        }
    return false;
}

} // namespace

bool AlsaSeq::connectFrom(const std::string& source, std::string& error)
{
    snd_seq_addr_t addr;
    if (!resolve(seq_, source, addr)) {
        error = "no ALSA port " + source;
        return false;
    }
    if (int err = snd_seq_connect_from(seq_, inPort_, addr.client, addr.port); err < 0) {
        error = "could not connect " + source + ": " + snd_strerror(err);
        return false;
    }
    return true;
}

bool AlsaSeq::connectTo(const std::string& dest, std::string& error)
{
    snd_seq_addr_t addr;
    if (!resolve(seq_, dest, addr)) {
        error = "no ALSA port " + dest;
        return false;
    }
    if (int err = snd_seq_connect_to(seq_, outPort_, addr.client, addr.port); err < 0) {
        error = "could not connect to " + dest + ": " + snd_strerror(err);
        return false;
    }
    return true;
}

std::string AlsaSeq::inAddress() const
{
    return seq_ ? std::to_string(snd_seq_client_id(seq_)) + ":" + std::to_string(inPort_) : "";
}

std::string AlsaSeq::outAddress() const
{
    return seq_ ? std::to_string(snd_seq_client_id(seq_)) + ":" + std::to_string(outPort_) : "";
}

void AlsaSeq::start(PacketFn onPacket, ConnectedFn onConnected)
{
    onPacket_    = std::move(onPacket);
    onConnected_ = std::move(onConnected);
    quit_        = false;
    thread_      = std::thread([this] { run(); });
}

void AlsaSeq::stop()
{
    if (!thread_.joinable()) return;
    quit_ = true;
    wake();
    thread_.join();
}

bool AlsaSeq::queue(const uint8_t* msg, int len)
{
    const unsigned head = head_.load(std::memory_order_relaxed);
    if (head - tail_.load(std::memory_order_acquire) >= kQueueSize) {
        dropped_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    Msg& m = slots_[head % kQueueSize];
    for (int i = 0; i < 3; ++i) m.b[i] = i < len ? msg[i] : 0;
    m.len = uint8_t(len);
    head_.store(head + 1, std::memory_order_release);
    return true;
}

void AlsaSeq::wake()
{
    const uint64_t one = 1;
    if (write(wakeFd_, &one, sizeof one) < 0) {}   // only fails if the count is huge
}

void AlsaSeq::sendNow(const uint8_t* msg, int len)
{
    // A MIDI 1.0 channel voice message in one UMP word (message type 2, group 1).
    snd_seq_ump_event_t ev;
    snd_seq_ump_ev_clear(&ev);
    snd_seq_ev_set_source(&ev, outPort_);
    snd_seq_ev_set_subs(&ev);
    snd_seq_ev_set_direct(&ev);
    uint32_t w = 0x20000000u | uint32_t(msg[0]) << 16;
    if (len > 1) w |= uint32_t(msg[1]) << 8;
    if (len > 2) w |= msg[2];
    snd_seq_ev_set_ump_data(&ev, &w, sizeof w);
    if (snd_seq_ump_event_output_direct(seq_, &ev) < 0) dropped_.fetch_add(1, std::memory_order_relaxed);
}

void AlsaSeq::drainQueue()
{
    unsigned tail = tail_.load(std::memory_order_relaxed);
    while (tail != head_.load(std::memory_order_acquire)) {
        const Msg& m = slots_[tail % kQueueSize];
        sendNow(m.b, m.len);
        tail_.store(++tail, std::memory_order_release);
    }
}

void AlsaSeq::run()
{
    std::vector<pollfd> fds(size_t(snd_seq_poll_descriptors_count(seq_, POLLIN)) + 1);
    snd_seq_poll_descriptors(seq_, fds.data(), unsigned(fds.size() - 1), POLLIN);
    fds.back() = {wakeFd_, POLLIN, 0};
    const int me = snd_seq_client_id(seq_);

    for (;;) {
        if (poll(fds.data(), fds.size(), -1) < 0) {
            if (errno == EINTR) continue;
            return;
        }
        if (fds.back().revents) {
            uint64_t n;
            if (read(wakeFd_, &n, sizeof n) < 0) {}
            drainQueue();
            if (quit_) return;
        }
        // Everything waiting (non-blocking, so this ends at -EAGAIN), then back to poll().
        snd_seq_ump_event_t* ev = nullptr;
        while (snd_seq_ump_event_input(seq_, &ev) >= 0) {
            if (!ev) continue;
            if (snd_seq_ev_is_ump(ev)) {
                if (ev->dest.port != inPort_) continue;
                const int words = ump::packetWords(ev->ump[0]);
                onPacket_(ev->ump, words < 4 ? words : 4);
            } else if (ev->type == SND_SEQ_EVENT_PORT_SUBSCRIBED) {
                const snd_seq_connect_t& c = ev->data.connect;
                if (c.sender.client == me && c.sender.port == outPort_) onConnected_();
            }
        }
    }
}

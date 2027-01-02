// SPDX-FileCopyrightText: Ben Briedis
// SPDX-License-Identifier: Apache-2.0

// midi2toMPE: takes MIDI 2.0 notes carrying exact pitches (Pitch 7.9), e.g. Luvie's
// microtonal notes, and passes them on as MIDI 1.0 that synths without MIDI 2.0 can
// play in tune: MPE for polyphonic MPE synths such as Surge XT, or mono-bend (a
// pitch bend before each note, on one channel) for synths without MPE.
//
// In and out on one of Linux's MIDI systems, or both (the ports setting; JACK by
// default). Each has its own client, named for it, e.g. "midi2toMPE (Jack)" and
// "midi2toMPE (Native)", so a patchbay showing both makes clear which is which:
//   - JACK: a "32 bit raw UMP" input, which needs PipeWire's JACK (pipewire-jack 1.4
//     or later; jack2 has no such port type), and an ordinary JACK MIDI output.
//   - the ALSA sequencer: a MIDI 2.0 client (Linux 6.5+, alsa-lib 1.2.10+) with an
//     input and an output port.
//
// With JACK, the conversion runs in JACK's process callback: JACK input is converted
// in the same cycle at its own frame, ALSA input one period after it arrived. With no
// JACK, it runs on the ALSA thread. Under a Non Session Manager (RaySession and
// others) it saves its settings in the session and takes its client name from it.

#include "alsaSeq.hpp"
#include "converter.hpp"
#include "nsmClient.hpp"
#include "settings.hpp"
#include "ump.hpp"

#include <jack/jack.h>
#include <jack/midiport.h>

#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>
#include <poll.h>
#include <semaphore.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {

constexpr const char* kAppName     = "midi2toMPE";
constexpr const char* kUmpPortType = "32 bit raw UMP";

// Packets from the ALSA input on their way to the audio thread. Single producer
// (the ALSA thread), single consumer (process()), fixed size. Each is stamped with
// JACK's frame clock on arrival, so process() can pass it on a fixed period later
// rather than at whatever point of a cycle it happened to land.
class PacketQueue {
public:
    struct Packet { uint32_t w[4]; int n; jack_nframes_t stamp; };

    bool push(const uint32_t* words, int n, jack_nframes_t stamp) {
        const unsigned head = head_.load(std::memory_order_relaxed);
        if (head - tail_.load(std::memory_order_acquire) >= kSize) return false;
        Packet& p = slots_[head % kSize];
        std::memcpy(p.w, words, size_t(n) * 4);
        p.n = n;
        p.stamp = stamp;
        head_.store(head + 1, std::memory_order_release);
        return true;
    }
    const Packet* peek() const {
        const unsigned tail = tail_.load(std::memory_order_relaxed);
        return tail == head_.load(std::memory_order_acquire) ? nullptr : &slots_[tail % kSize];
    }
    void pop() { tail_.store(tail_.load(std::memory_order_relaxed) + 1, std::memory_order_release); }

private:
    static constexpr unsigned kSize = 4096;
    Packet slots_[kSize];
    std::atomic<unsigned> head_{0}, tail_{0};
};

struct Options {
    std::string name = kAppName;
    std::vector<std::pair<std::string, std::string>> settings;   // in the order given
    std::vector<std::string> jackFrom, jackTo, alsaFrom, alsaTo;
};

// Everything the running converter needs. One of it, made once the client name is
// known (at once, or when a session manager opens the session).
struct Engine {
    Settings                   settings;
    std::unique_ptr<Converter> conv;
    jack_client_t*             client = nullptr;
    jack_port_t*               in     = nullptr;
    jack_port_t*               out    = nullptr;
    AlsaSeq                    alsa;
    bool                       alsaOk = false;
    PacketQueue                alsaPackets;
    std::atomic<unsigned>      alsaInDropped{0}, jackOutDropped{0};
    std::atomic<bool>          resendSetup{true};   // first cycle, and each new connection
    std::atomic<bool>          releaseNow{false};
    std::atomic<bool>          jackGone{false};
    sem_t                      released;
    bool                       running = false;
};

Engine engine;
int wakePipe[2] = {-1, -1};   // signals and JACK going away wake the main thread

void wakeMain()
{
    const char c = 1;
    if (write(wakePipe[1], &c, 1) < 0) {}   // async-signal-safe
}

// The converter's output inside process(): the JACK output at the current frame,
// and the ALSA output's queue.
struct JackSink : MidiSink {
    void*          buf   = nullptr;
    jack_nframes_t frame = 0;
    AlsaSeq*       alsa  = nullptr;
    bool           queued = false;
    void send(const uint8_t* m, int len) override {
        if (buf && jack_midi_event_write(buf, frame, m, size_t(len)) != 0)
            engine.jackOutDropped.fetch_add(1, std::memory_order_relaxed);
        if (alsa) { alsa->queue(m, len); queued = true; }
    }
};

// The converter's output on the ALSA thread, when there is no JACK.
struct AlsaSink : MidiSink {
    void send(const uint8_t* m, int len) override { engine.alsa.sendNow(m, len); }
};
AlsaSink alsaSink;

int process(jack_nframes_t nframes, void*)
{
    Engine& e = engine;
    void* inBuf = e.in ? jack_port_get_buffer(e.in, nframes) : nullptr;
    JackSink sink;
    if (e.out) {
        sink.buf = jack_port_get_buffer(e.out, nframes);
        jack_midi_clear_buffer(sink.buf);
    }
    if (e.alsaOk) sink.alsa = &e.alsa;
    if (e.resendSetup.exchange(false)) e.conv->sendSetup(sink);

    const jack_nframes_t cycleStart = jack_last_frame_time(e.client);
    // An ALSA packet's frame in this cycle, or nframes if it belongs to a later one.
    auto alsaFrame = [&](const PacketQueue::Packet& p) -> jack_nframes_t {
        const int32_t off = int32_t(p.stamp + nframes - cycleStart);
        if (off < 0) return 0;
        return off < int32_t(nframes) ? jack_nframes_t(off) : nframes;
    };

    // The two inputs merged in time order, so the JACK output's events stay in order.
    const uint32_t count = inBuf ? jack_midi_get_event_count(inBuf) : 0;
    uint32_t i = 0;
    jack_midi_event_t ev{};
    bool haveJack = false;
    for (;;) {
        if (!haveJack && i < count) haveJack = jack_midi_event_get(&ev, inBuf, i++) == 0;
        const PacketQueue::Packet* p = e.alsaPackets.peek();
        const jack_nframes_t pAt = p ? alsaFrame(*p) : nframes;
        const jack_nframes_t jAt = haveJack ? (ev.time < nframes ? ev.time : nframes - 1) : nframes;
        if (pAt >= nframes && !haveJack) break;
        if (haveJack && jAt <= pAt) {
            sink.frame = jAt;
            // A UMP event is whole 32-bit words in native byte order, possibly more
            // than one packet. Copied out, as its bytes carry no alignment promise.
            uint32_t words[64];
            const int n = int(ev.size / 4) < 64 ? int(ev.size / 4) : 64;
            std::memcpy(words, ev.buffer, size_t(n) * 4);
            for (int at = 0; at < n;) {
                const int len = ump::packetWords(words[at]);
                if (at + len > n) break;
                e.conv->handle(words + at, len, sink);
                at += len;
            }
            haveJack = false;
        } else {
            sink.frame = pAt;
            e.conv->handle(p->w, p->n, sink);
            e.alsaPackets.pop();
        }
    }

    if (e.releaseNow.load(std::memory_order_acquire)) {
        sink.frame = nframes - 1;
        e.conv->releaseAll(sink);
        e.releaseNow = false;
        sem_post(&e.released);
    }
    if (sink.queued) e.alsa.wake();
    return 0;
}

void onPortConnect(jack_port_id_t a, jack_port_id_t b, int connect, void*)
{
    if (!connect || !engine.out) return;
    if (jack_port_by_id(engine.client, a) == engine.out || jack_port_by_id(engine.client, b) == engine.out)
        engine.resendSetup = true;
}

void onJackShutdown(void*)
{
    engine.jackGone = true;
    wakeMain();
}

// Opens the clients and starts converting. "" on success, or what went wrong.
std::string startEngine(const std::string& name, const Options& opt)
{
    Engine& e = engine;
    e.conv = std::make_unique<Converter>(e.settings);
    sem_init(&e.released, 0, 0);
    std::string err;

    // One system's ports unless asked for both: under PipeWire, ALSA ports show in
    // the JACK graph too, through its MIDI bridge, so both would list every port twice.
    // The " (...)" suffix is also a form RaySession recognises as the same client.
    const Ports ports = e.settings.ports;
    if (ports != Ports::Native) {
        jack_status_t status;
        e.client = jack_client_open((name + " (Jack)").c_str(), JackNoStartServer, &status);
        if (!e.client) return "no JACK server (for native ALSA ports alone, use --ports native)";
    }
    if (ports != Ports::Jack) {
        e.alsaOk = e.alsa.open(name + " (Native)", err);
        if (!e.alsaOk) {
            if (ports == Ports::Native) return "no ALSA MIDI 2.0 ports: " + err;
            std::fprintf(stderr, "No ALSA MIDI 2.0 ports: %s\n", err.c_str());
        }
    }
    if (!e.alsaOk && !(opt.alsaFrom.empty() && opt.alsaTo.empty()))
        std::fprintf(stderr, "ALSA connections ignored: no ALSA ports (see --ports)\n");
    if (!e.client && !(opt.jackFrom.empty() && opt.jackTo.empty()))
        std::fprintf(stderr, "JACK connections ignored: no JACK ports (see --ports)\n");
    if (e.client) {
        e.in = jack_port_register(e.client, "in", kUmpPortType, JackPortIsInput, 0);
        if (!e.in)
            std::fprintf(stderr, "Could not create a JACK MIDI 2.0 (\"%s\") input. That needs "
                                 "PipeWire's JACK (pipewire-jack 1.4+); jack2 cannot make one.\n",
                         kUmpPortType);
        e.out = jack_port_register(e.client, "out", JACK_DEFAULT_MIDI_TYPE, JackPortIsOutput, 0);
    }
    if (!e.in && !e.alsaOk) return "no MIDI 2.0 input could be made (see above)";

    if (e.client) {
        if (e.alsaOk)
            e.alsa.start(
                [](const uint32_t* w, int n) {
                    if (!engine.alsaPackets.push(w, n, jack_frame_time(engine.client)))
                        engine.alsaInDropped.fetch_add(1, std::memory_order_relaxed);
                },
                [] { engine.resendSetup = true; });
        jack_set_process_callback(e.client, process, nullptr);
        jack_set_port_connect_callback(e.client, onPortConnect, nullptr);
        jack_on_shutdown(e.client, onJackShutdown, nullptr);
        if (jack_activate(e.client) != 0) return "could not activate the JACK client";
        for (const auto& src : opt.jackFrom)
            if (!e.in || jack_connect(e.client, src.c_str(), jack_port_name(e.in)) != 0)
                std::fprintf(stderr, "Could not connect JACK %s to %s:in\n", src.c_str(), jack_get_client_name(e.client));
        for (const auto& dst : opt.jackTo)
            if (jack_connect(e.client, jack_port_name(e.out), dst.c_str()) != 0)
                std::fprintf(stderr, "Could not connect JACK %s:out to %s\n", jack_get_client_name(e.client), dst.c_str());
    } else {
        // ALSA alone: the conversion runs on the ALSA thread.
        e.alsa.start([](const uint32_t* w, int n) { engine.conv->handle(w, n, alsaSink); },
                     [] { engine.conv->sendSetup(alsaSink); });
    }
    if (e.alsaOk) {
        for (const auto& src : opt.alsaFrom)
            if (!e.alsa.connectFrom(src, err)) std::fprintf(stderr, "%s\n", err.c_str());
        for (const auto& dst : opt.alsaTo)
            if (!e.alsa.connectTo(dst, err)) std::fprintf(stderr, "%s\n", err.c_str());
    }
    e.running = true;

    std::printf("%s: %s\n", name.c_str(), e.settings.describe().c_str());
    if (e.client) {
        const char* j = jack_get_client_name(e.client);
        if (e.in) std::printf("  JACK    \"%s\": in, out\n", j);
        else      std::printf("  JACK    \"%s\": out only\n", j);
    }
    if (e.alsaOk)
        std::printf("  Native  \"%s (Native)\": in (%s), out (%s)\n", name.c_str(),
                    e.alsa.inAddress().c_str(), e.alsa.outAddress().c_str());
    std::fflush(stdout);
    return "";
}

void stopEngine()
{
    Engine& e = engine;
    if (!e.running) return;
    if (e.client && !e.jackGone) {
        // Note Offs for whatever is still sounding, written by process() itself.
        e.releaseNow.store(true, std::memory_order_release);
        timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_nsec += 500 * 1000000L;
        if (until.tv_nsec >= 1000000000L) { until.tv_sec += 1; until.tv_nsec -= 1000000000L; }
        while (sem_timedwait(&e.released, &until) != 0 && errno == EINTR) {}
        jack_deactivate(e.client);
        e.alsa.stop();   // sends what process() queued
    } else {
        e.alsa.stop();
        if (e.alsaOk) e.conv->releaseAll(alsaSink);   // the ALSA thread has ended
    }
    if (e.client) jack_client_close(e.client);
    if (unsigned d = e.alsaInDropped + e.jackOutDropped + e.alsa.takeDropped())
        std::fprintf(stderr, "%u MIDI messages were dropped (queues full)\n", d);
    e.running = false;
}

void usage(const char* exe)
{
    std::printf(
        "Usage: %s [options]\n"
        "\n"
        "Turns MIDI 2.0 notes with exact pitches (Pitch 7.9) into MPE or mono-bend\n"
        "MIDI 1.0, for synths without MIDI 2.0. JACK UMP and ALSA MIDI 2.0 in, JACK\n"
        "and ALSA MIDI out.\n"
        "\n"
        "Conversion:\n"
        "  -m, --mode mpe|mono   MPE (default), or one channel with a bend before each note\n"
        "      --members N       MPE member channels, 1-15 (default 15: channels 2-16)\n"
        "  -b, --bend-range N    the synth's bend range in semitones (default 48 for MPE,\n"
        "                        2 for mono); it must match the synth's own setting\n"
        "      --channel N       mono's output channel, 1-16 (default 1)\n"
        "      --in-channel N    only convert input channel N (default: every channel)\n"
        "      --no-send-ranges  don't send the MPE zone and bend range (MCM, RPN 0) to\n"
        "                        the synth when it is connected\n"
        "\n"
        "Ports:\n"
        "  -n, --name NAME       client name, before \" (Jack)\" or \" (Native)\" (default\n"
        "                        %s; a session manager chooses its own)\n"
        "  -c, --connect PORT    connect JACK port PORT to the input (e.g. -c luvie:inst1,\n"
        "                        a Luvie \"Jack MIDI 2\" port); may be repeated\n"
        "  -o, --output PORT     connect the JACK output to PORT; may be repeated\n"
        "  -s, --alsa-connect P  connect ALSA port P to the input (e.g. -s luvie:inst1, a\n"
        "                        Luvie \"Native MIDI 2\" port); may be repeated\n"
        "  -t, --alsa-output P   connect the ALSA output to P; may be repeated\n"
        "  -p, --ports WHICH     jack (default), native (ALSA) or both. PipeWire shows\n"
        "                        ALSA ports in the JACK graph too, so both lists every\n"
        "                        port twice\n"
        "  -h, --help            this text\n"
        "\n"
        "Under a Non Session Manager (e.g. RaySession) the settings are kept in the\n"
        "session, in a .conf file that can be edited; options given here override it.\n",
        exe, kAppName);
}

bool parseArgs(int argc, char** argv, Options& o)
{
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) { std::fprintf(stderr, "%s needs a value\n", a.c_str()); std::exit(2); }
            return argv[++i];
        };
        if (a == "-m" || a == "--mode")                o.settings.emplace_back("mode", next());
        else if (a == "--members")                     o.settings.emplace_back("members", next());
        else if (a == "-b" || a == "--bend-range")     o.settings.emplace_back("bend-range", next());
        else if (a == "--channel")                     o.settings.emplace_back("channel", next());
        else if (a == "--in-channel")                  o.settings.emplace_back("in-channel", next());
        else if (a == "--no-send-ranges")              o.settings.emplace_back("send-ranges", "no");
        else if (a == "-n" || a == "--name")           o.name = next();
        else if (a == "-c" || a == "--connect")        o.jackFrom.push_back(next());
        else if (a == "-o" || a == "--output")         o.jackTo.push_back(next());
        else if (a == "-s" || a == "--alsa-connect")   o.alsaFrom.push_back(next());
        else if (a == "-t" || a == "--alsa-output")    o.alsaTo.push_back(next());
        else if (a == "-p" || a == "--ports")          o.settings.emplace_back("ports", next());
        else if (a == "-h" || a == "--help")           { usage(argv[0]); std::exit(0); }
        else { std::fprintf(stderr, "unknown option %s\n\n", a.c_str()); usage(argv[0]); return false; }
    }
    return true;
}

// The command line's settings over whatever is already in `s`.
bool applyOptions(const Options& o, Settings& s, std::string& err)
{
    for (const auto& [k, v] : o.settings)
        if (!s.set(k, v, err)) {
            err = "--" + err;
            // -p is easily typed for -b, and a number can only have been meant for that.
            if (k == "ports" && !v.empty() && v.find_first_not_of("0123456789") == std::string::npos)
                err += " (did you mean -b " + v + "?)";
            return false;
        }
    return s.valid(err);
}

void onSignal(int) { wakeMain(); }

} // namespace

int main(int argc, char** argv)
{
    Options opt;
    if (!parseArgs(argc, argv, opt)) return 2;
    if (pipe(wakePipe) != 0) return 1;
    std::signal(SIGINT, onSignal);
    std::signal(SIGTERM, onSignal);   // how a session manager ends its clients

    NsmClient nsm;
    std::string confPath;
    const char* slash = std::strrchr(argv[0], '/');
    const bool underNsm = nsm.announce(
        kAppName, slash ? slash + 1 : argv[0],
        [&](const std::string& path, const std::string& clientId) -> std::string {
            if (engine.running) return "already open";
            confPath = path + ".conf";
            std::string err;
            struct stat st;
            Settings s;
            if (stat(confPath.c_str(), &st) == 0 && !s.load(confPath, err)) return err;
            if (!applyOptions(opt, s, err)) return err;
            engine.settings = s;
            if (!engine.settings.save(confPath, err)) return err;
            return startEngine(clientId, opt);
        },
        [&]() -> std::string {
            // Not open, because the settings were bad or there were no ports to be had:
            // nothing here is newer than the file, which may hold an edit to put right.
            if (!engine.running) return "";
            std::string err;
            return engine.settings.save(confPath, err) ? "" : err;
        });

    if (!underNsm) {
        std::string err;
        if (!applyOptions(opt, engine.settings, err)) { std::fprintf(stderr, "%s\n", err.c_str()); return 2; }
        err = startEngine(opt.name, opt);
        if (!err.empty()) { std::fprintf(stderr, "%s\n", err.c_str()); stopEngine(); return 1; }
        std::printf("Ctrl+C to quit.\n");
        std::fflush(stdout);
    }

    // Sleeps until a signal, JACK going away, or (under NSM) a session message.
    pollfd fds[2] = {{wakePipe[0], POLLIN, 0}, {nsm.fd(), POLLIN, 0}};
    const nfds_t nfds = underNsm ? 2 : 1;
    for (;;) {
        if (poll(fds, nfds, -1) < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (fds[0].revents) break;
        if (underNsm && fds[1].revents) nsm.handle();
    }
    if (engine.jackGone) std::fprintf(stderr, "JACK has gone away\n");
    stopEngine();
    return 0;
}

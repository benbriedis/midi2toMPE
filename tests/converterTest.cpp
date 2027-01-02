// SPDX-FileCopyrightText: Ben Briedis
// SPDX-License-Identifier: Apache-2.0

// Headless checks of the MIDI 2.0 to MPE / mono-bend conversion.

#include "converter.hpp"

#include <cstdio>
#include <string>
#include <vector>

namespace {

int failures = 0;

void check(bool ok, const char* what)
{
    std::printf("  [%s] %s\n", ok ? "ok" : "FAIL", what);
    if (!ok) ++failures;
}

struct Msg {
    uint8_t s, d1, d2;
    int len;
    bool operator==(const Msg& o) const { return s == o.s && d1 == o.d1 && d2 == o.d2 && len == o.len; }
};

struct Capture : MidiSink {
    std::vector<Msg> msgs;
    void send(const uint8_t* m, int len) override {
        msgs.push_back({m[0], len > 1 ? m[1] : uint8_t(0), len > 2 ? m[2] : uint8_t(0), len});
    }
    std::string dump() const {
        std::string s;
        char b[16];
        for (const auto& m : msgs) {
            std::snprintf(b, sizeof b, m.len == 3 ? "%02X %d %d | " : "%02X %d | ", m.s, m.d1, m.d2);
            s += b;
        }
        return s;
    }
};

// MIDI 2.0 Note On, with an exact pitch if pitch >= 0.
void on(Converter& c, Capture& out, int ch, int key, int vel16, double pitch = -1, int group = 0)
{
    uint32_t w[2];
    w[0] = 0x40000000u | uint32_t(group) << 24 | 0x90u << 16 | uint32_t(ch) << 16 | uint32_t(key) << 8;
    w[1] = uint32_t(vel16) << 16;
    if (pitch >= 0) {
        w[0] |= 3;
        w[1] |= uint32_t(pitch * 512.0 + 0.5) & 0xFFFF;
    }
    c.handle(w, 2, out);
}

void off(Converter& c, Capture& out, int ch, int key)
{
    const uint32_t w[2] = {0x40000000u | 0x80u << 16 | uint32_t(ch) << 16 | uint32_t(key) << 8, 0};
    c.handle(w, 2, out);
}

int bendOf(const Msg& m) { return m.d1 | m.d2 << 7; }

void mpeNotes()
{
    std::printf("MPE\n");
    Settings s;
    Converter c(s);
    Capture out;

    c.sendSetup(out);
    check(out.msgs.size() == 6 * 16, "setup: MCM plus a bend range for each of 15 members");
    check(out.msgs[2] == Msg{0xB0, 6, 15, 3}, "MCM: 15 members on master channel 1");
    check(out.msgs[6 + 2] == Msg{0xB1, 6, 48, 3}, "member bend range 48");
    out.msgs.clear();

    on(c, out, 0, 60, 0xFFFF, 60.25);
    check(out.msgs.size() == 2, "a note is a bend and a Note On");
    check(out.msgs[0].s == 0xE1 && bendOf(out.msgs[0]) == 8192 + int(0.25 / 48 * 8192 + 0.5),
          "bend of +25 cents on member channel 2");
    check(out.msgs[1] == Msg{0x91, 60, 127, 3}, "Note On at the nearest key");
    out.msgs.clear();

    on(c, out, 0, 61, 0x8000, 60.8);
    check(out.msgs.size() == 2 && out.msgs[0].s == 0xE2 && out.msgs[1] == Msg{0x92, 61, 64, 3},
          "a second note gets the next member channel, rounded up to its key");
    check(bendOf(out.msgs[0]) == 8192 - int(0.2 / 48 * 8192 + 0.5), "bend of -20 cents");
    out.msgs.clear();

    off(c, out, 0, 60);
    check(out.msgs.size() == 1 && out.msgs[0] == Msg{0x81, 60, 0, 3}, "Note Off on its member channel");
    out.msgs.clear();

    // Channel 2 was released, 3 is in use, so the next goes to 4 (never used, so
    // quiet the longest), not straight back to 2.
    on(c, out, 0, 64, 0x8000);
    check(out.msgs.size() == 2 && out.msgs[0].s == 0xE3 && bendOf(out.msgs[0]) == 8192,
          "a note with no exact pitch is centred, on a long-quiet channel");

    out.msgs.clear();
    const uint32_t cc[2] = {0x40B00000u | 7u << 8, 0x80000000u};
    c.handle(cc, 2, out);
    check(out.msgs.size() == 1 && out.msgs[0] == Msg{0xB0, 7, 64, 3}, "controllers go to the master channel");

    out.msgs.clear();
    const uint32_t allOff[2] = {0x40B00000u | 123u << 8, 0};
    c.handle(allOff, 2, out);
    check(c.notesSounding() == 0, "All Notes Off releases every note");
    check(out.msgs.size() == 3 && out.msgs.back() == Msg{0xB0, 123, 0, 3},
          "with this end's Note Offs, then the controller");
}

void mpeStealing()
{
    std::printf("MPE channel stealing\n");
    Settings s;
    s.members = 2;
    Converter c(s);
    Capture out;
    on(c, out, 0, 60, 0x8000);
    on(c, out, 0, 62, 0x8000);
    out.msgs.clear();
    on(c, out, 0, 64, 0x8000);
    check(out.msgs.size() == 3 && out.msgs[0] == Msg{0x81, 60, 64, 3},
          "with every member busy, the oldest note is ended");
    check(out.msgs[1].s == 0xE1 && out.msgs[2] == Msg{0x91, 64, 64, 3}, "and its channel reused");
    check(c.notesSounding() == 2, "two notes sounding");

    out.msgs.clear();
    off(c, out, 0, 60);
    check(out.msgs.empty(), "the stolen note's own Note Off sends nothing");
}

void monoBend()
{
    std::printf("mono-bend\n");
    Settings s;
    s.mode = Mode::MonoBend;
    s.channel = 3;
    Converter c(s);
    Capture out;

    c.sendSetup(out);
    check(out.msgs.size() == 6 && out.msgs[2] == Msg{0xB2, 6, 2, 3}, "bend range 2 on channel 3");
    out.msgs.clear();

    on(c, out, 0, 60, 0x8000, 59.75);
    check(out.msgs.size() == 2 && out.msgs[0].s == 0xE2 &&
          bendOf(out.msgs[0]) == 8192 - int(0.25 / 2 * 8192 + 0.5) && out.msgs[1] == Msg{0x92, 60, 64, 3},
          "bend before the Note On, all on channel 3");
    out.msgs.clear();

    on(c, out, 5, 62, 0x8000, 62.25);
    check(out.msgs.size() == 2 && bendOf(out.msgs[0]) == 8192 + 1024, "a newer note sets the bend");
    out.msgs.clear();

    off(c, out, 5, 62);
    check(out.msgs.size() == 2 && out.msgs[0] == Msg{0x82, 62, 0, 3} && out.msgs[1].s == 0xE2 &&
          bendOf(out.msgs[1]) == 8192 - 1024,
          "letting it go returns the bend to the note still held");
    out.msgs.clear();

    // Two pitches on one key: one Note On each, a Note Off only with the last.
    on(c, out, 0, 61, 0x8000, 60.1);
    out.msgs.clear();
    off(c, out, 0, 60);
    check(out.msgs.size() == 1 && out.msgs[0].s == 0xE2, "a shared key stays down while still held");
    out.msgs.clear();
    off(c, out, 0, 61);
    check(!out.msgs.empty() && out.msgs[0] == Msg{0x82, 60, 0, 3}, "and is let go with the last");

    // The input's bend adds to the note's.
    out.msgs.clear();
    on(c, out, 0, 60, 0x8000, 60.0);
    out.msgs.clear();
    const uint32_t bend[2] = {0x40E00000u, 0xC0000000u};   // half way up: +1 semitone
    c.handle(bend, 2, out);
    check(out.msgs.size() == 1 && bendOf(out.msgs[0]) == 8192 + 4096, "the input's bend is added in");
}

void midi1Input()
{
    std::printf("MIDI 1.0 in UMP\n");
    Settings s;
    Converter c(s);
    Capture out;
    const uint32_t on1 = 0x20000000u | 0x91u << 16 | 64u << 8 | 100u;
    const uint32_t off1 = 0x20000000u | 0x91u << 16 | 64u << 8 | 0u;
    c.handle(&on1, 1, out);
    check(out.msgs.size() == 2 && out.msgs[1] == Msg{0x91, 64, 100, 3}, "a MIDI 1.0 Note On converts");
    out.msgs.clear();
    c.handle(&off1, 1, out);
    check(out.msgs.size() == 1 && out.msgs[0].s == 0x81, "velocity 0 is a Note Off");
}

void settingsFile(const char* dir)
{
    std::printf("settings\n");
    Settings s;
    s.mode = Mode::MonoBend;
    s.bendRange = 24;
    s.channel = 4;
    s.sendRanges = false;
    s.ports = Ports::Native;
    std::string err;
    const std::string path = std::string(dir) + "/midi2toMPE-test.conf";
    check(s.save(path, err), "saves");
    Settings t;
    check(t.load(path, err) && t.mode == Mode::MonoBend && t.bendRange == 24 && t.channel == 4 &&
          !t.sendRanges && t.ports == Ports::Native, "loads what it saved");
    check(!t.set("members", "16", err) || !t.valid(err), "rejects 16 members");
    check(!t.set("ports", "2", err) && err == "ports must be jack, native or both, not \"2\"" &&
          t.ports == Ports::Native, "a bad value is refused, saying what would do");
    check(!t.set("bend-range", "two", err) && err == "bend-range must be a whole number, not \"two\"",
          "and so for a number");
    std::remove(path.c_str());
}

} // namespace

int main(int argc, char** argv)
{
    mpeNotes();
    mpeStealing();
    monoBend();
    midi1Input();
    settingsFile(argc > 1 ? argv[1] : ".");
    std::printf(failures ? "%d FAILED\n" : "all passed\n", failures);
    return failures ? 1 : 0;
}

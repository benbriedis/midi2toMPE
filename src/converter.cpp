// SPDX-FileCopyrightText: Ben Briedis
// SPDX-License-Identifier: Apache-2.0

#include "converter.hpp"
#include "ump.hpp"

#include <cmath>

namespace {

constexpr uint8_t kNoteOff = 0x80, kNoteOn = 0x90, kPolyPressure = 0xA0, kCC = 0xB0,
                  kProgram = 0xC0, kChanPressure = 0xD0, kBend = 0xE0;

int clamp(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

} // namespace

Converter::Converter(const Settings& s)
    : s_(s), range_(s.effectiveBendRange())
{
    for (auto& r : inRangeCents_) r = 200;
}

uint8_t Converter::common() const
{
    return s_.mode == Mode::Mpe ? 0 : uint8_t(s_.channel - 1);
}

void Converter::send3(uint8_t status, uint8_t d1, uint8_t d2, MidiSink& out)
{
    const uint8_t m[3] = {status, uint8_t(d1 & 0x7F), uint8_t(d2 & 0x7F)};
    out.send(m, 3);
}

void Converter::send2(uint8_t status, uint8_t d1, MidiSink& out)
{
    const uint8_t m[2] = {status, uint8_t(d1 & 0x7F)};
    out.send(m, 2);
}

void Converter::sendRpn(uint8_t ch, uint8_t msb, uint8_t lsb, uint8_t value, MidiSink& out)
{
    send3(kCC | ch, 101, msb, out);
    send3(kCC | ch, 100, lsb, out);
    send3(kCC | ch, 6, value, out);
    send3(kCC | ch, 38, 0, out);
    send3(kCC | ch, 101, 127, out);   // RPN null, so stray data entry changes nothing
    send3(kCC | ch, 100, 127, out);
}

void Converter::sendSetup(MidiSink& out)
{
    if (!s_.sendRanges) return;
    if (s_.mode == Mode::Mpe) {
        // The MPE Configuration Message (RPN 6) makes channel 1 a lower zone's master
        // with this many members; it also resets the members' bend range to 48, so
        // the range is sent after it.
        sendRpn(0, 0, 6, uint8_t(s_.members), out);
        for (int m = 1; m <= s_.members; ++m) sendRpn(uint8_t(m), 0, 0, uint8_t(range_), out);
    } else {
        sendRpn(common(), 0, 0, uint8_t(range_), out);
    }
}

int Converter::notesSounding() const
{
    int n = 0;
    for (const auto& note : notes_) n += note.on;
    return n;
}

int Converter::findNote(uint8_t group, uint8_t ch, uint8_t key) const
{
    for (int i = 0; i < kMaxNotes; ++i) {
        const Note& n = notes_[i];
        if (n.on && n.srcGroup == group && n.srcChannel == ch && n.srcKey == key) return i;
    }
    return -1;
}

int Converter::freeSlot() const
{
    for (int i = 0; i < kMaxNotes; ++i)
        if (!notes_[i].on) return i;
    return -1;
}

void Converter::endNote(int i, uint8_t vel7, MidiSink& out)
{
    Note& n = notes_[i];
    n.on = false;
    ++counter_;
    if (s_.mode == Mode::Mpe) {
        send3(kNoteOff | n.outChannel, n.outKey, vel7, out);
        releasedAt_[n.outChannel] = counter_;
        return;
    }
    // Mono-bend: two notes can share an output key, so it is let go with the last of
    // them. Then the bend returns to the newest note still held, which is the one a
    // mono synth falls back to.
    if (keyUse_[n.outKey] > 0 && --keyUse_[n.outKey] == 0)
        send3(kNoteOff | n.outChannel, n.outKey, vel7, out);
    int newest = -1;
    for (int j = 0; j < kMaxNotes; ++j)
        if (notes_[j].on && (newest < 0 || notes_[j].age > notes_[newest].age)) newest = j;
    if (newest >= 0) sendBend(notes_[newest], out);
}

int Converter::pickMember(MidiSink& out)
{
    // The member channel quiet the longest, so a note's release tail is least likely
    // to be cut by the next note's bend.
    bool busy[16] = {};
    for (const auto& n : notes_)
        if (n.on) busy[n.outChannel] = true;
    int best = -1;
    for (int m = 1; m <= s_.members; ++m)
        if (!busy[m] && (best < 0 || releasedAt_[m] < releasedAt_[best])) best = m;
    if (best >= 0) return best;

    // All in use: the oldest note gives up its channel.
    int oldest = -1;
    for (int i = 0; i < kMaxNotes; ++i)
        if (notes_[i].on && (oldest < 0 || notes_[i].age < notes_[oldest].age)) oldest = i;
    const int ch = notes_[oldest].outChannel;
    endNote(oldest, 64, out);
    return ch;
}

void Converter::sendBend(const Note& n, MidiSink& out)
{
    // The note's offset from its key, plus (mono-bend only, where the channel's bend
    // is the note's) the input channel's own bend, as a share of the synth's range.
    double semis = n.offset79 / 512.0;
    if (s_.mode == Mode::MonoBend)
        semis += inBend_[n.srcChannel] / 8192.0 * (inRangeCents_[n.srcChannel] / 100.0);
    const int v = clamp(8192 + int(std::lround(semis / range_ * 8192.0)), 0, 16383);
    send3(kBend | n.outChannel, uint8_t(v & 0x7F), uint8_t(v >> 7), out);
}

void Converter::noteOn(uint8_t group, uint8_t ch, uint8_t key, uint8_t vel7, int32_t pitch79,
                       MidiSink& out)
{
    // The same note again before its Note Off: end the first.
    if (const int prev = findNote(group, ch, key); prev >= 0) endNote(prev, 64, out);

    const uint8_t outCh = s_.mode == Mode::Mpe ? uint8_t(pickMember(out)) : common();
    const int i = freeSlot();
    if (i < 0) return;   // 128 notes held in mono-bend: no room to track another

    const int outKey = clamp((pitch79 + 256) >> 9, 0, 127);
    Note& n = notes_[i];
    n = Note{true, group, ch, key, outCh, uint8_t(outKey), pitch79 - outKey * 512, ++counter_};
    sendBend(n, out);
    if (s_.mode == Mode::MonoBend) ++keyUse_[outKey];
    send3(kNoteOn | outCh, uint8_t(outKey), vel7 ? vel7 : 1, out);
}

void Converter::noteOff(uint8_t group, uint8_t ch, uint8_t key, uint8_t vel7, MidiSink& out)
{
    if (const int i = findNote(group, ch, key); i >= 0) endNote(i, vel7, out);
}

void Converter::polyPressure(uint8_t group, uint8_t ch, uint8_t key, uint8_t value7, MidiSink& out)
{
    const int i = findNote(group, ch, key);
    if (i < 0) return;
    const Note& n = notes_[i];
    if (s_.mode == Mode::Mpe) send2(kChanPressure | n.outChannel, value7, out);
    else send3(kPolyPressure | n.outChannel, n.outKey, value7, out);
}

void Converter::controller(uint8_t ch, uint8_t num, uint8_t value7, MidiSink& out)
{
    // All Sound Off and All Notes Off: this end's own Note Offs first, as a synth may
    // not apply the master channel's to its member channels.
    if (num == 120 || num == 123)
        for (int i = 0; i < kMaxNotes; ++i)
            if (notes_[i].on && notes_[i].srcChannel == ch) endNote(i, 0, out);
    send3(kCC | common(), num, value7, out);
}

void Converter::channelBend(uint8_t ch, uint16_t value14, MidiSink& out)
{
    if (s_.mode == Mode::Mpe) {
        // The master channel's bend moves the whole zone, with the synth's master range.
        send3(kBend | common(), uint8_t(value14 & 0x7F), uint8_t(value14 >> 7), out);
        return;
    }
    inBend_[ch] = int32_t(value14) - 8192;
    int newest = -1;
    for (int j = 0; j < kMaxNotes; ++j)
        if (notes_[j].on && (newest < 0 || notes_[j].age > notes_[newest].age)) newest = j;
    if (newest >= 0 && notes_[newest].srcChannel == ch) sendBend(notes_[newest], out);
}

void Converter::registeredCtl(uint8_t ch, bool registered, uint8_t bank, uint8_t index,
                              uint32_t value, MidiSink& out)
{
    // Pitch Bend Sensitivity is the input's, for reading its bends. Mono-bend keeps it
    // to itself, as the synth's range is the converter's; in MPE it is the master
    // channel's range, so it is passed on.
    if (registered && bank == 0 && index == 0) {
        inRangeCents_[ch] = int32_t(value >> 25) * 100 + int32_t((value >> 18) & 0x7F);
        if (s_.mode == Mode::MonoBend) return;
    }
    const uint8_t c = common();
    send3(kCC | c, registered ? 101 : 99, bank, out);
    send3(kCC | c, registered ? 100 : 98, index, out);
    send3(kCC | c, 6, uint8_t(value >> 25), out);
    send3(kCC | c, 38, uint8_t((value >> 18) & 0x7F), out);
}

void Converter::releaseAll(MidiSink& out)
{
    for (int i = 0; i < kMaxNotes; ++i)
        if (notes_[i].on) endNote(i, 0, out);
}

void Converter::handle(const uint32_t* w, int words, MidiSink& out)
{
    if (words < 1) return;
    const uint8_t mt = ump::messageType(w[0]);
    const uint8_t g  = ump::group(w[0]);
    const uint8_t ch = ump::channel(w[0]);
    const uint8_t op = ump::opcode(w[0]);
    if (mt != ump::kMidi1Voice && mt != ump::kMidi2Voice) return;
    if (s_.inChannel && ch != s_.inChannel - 1) return;

    if (mt == ump::kMidi1Voice) {
        // A MIDI 1.0 message in a packet: no exact pitch, but still converted, so
        // MIDI 1.0 senders on an ALSA MIDI 2.0 port work too.
        const uint8_t d1 = ump::byte2(w[0]);
        const uint8_t d2 = uint8_t(w[0] & 0x7F);
        switch (op) {
        case 0x9:
            if (d2) noteOn(g, ch, d1, d2, int32_t(d1) << 9, out);
            else noteOff(g, ch, d1, 64, out);
            break;
        case 0x8: noteOff(g, ch, d1, d2, out); break;
        case 0xA: polyPressure(g, ch, d1, d2, out); break;
        case 0xB: controller(ch, d1, d2, out); break;
        case 0xC: send2(kProgram | common(), d1, out); break;
        case 0xD: send2(kChanPressure | common(), d1, out); break;
        case 0xE: channelBend(ch, uint16_t(d1 | (d2 << 7)), out); break;
        }
        return;
    }

    if (words < 2) return;
    const uint8_t idx = ump::byte2(w[0]);
    switch (op) {
    case ump::kNoteOn: {
        const uint8_t vel = ump::vel16to7(uint16_t(w[1] >> 16));
        const int32_t pitch = ump::byte3(w[0]) == ump::kAttrPitch79 ? int32_t(w[1] & 0xFFFF)
                                                                     : int32_t(idx) << 9;
        noteOn(g, ch, idx, vel, pitch, out);
        break;
    }
    case ump::kNoteOff:       noteOff(g, ch, idx, ump::vel16to7(uint16_t(w[1] >> 16)), out); break;
    case ump::kPolyPressure:  polyPressure(g, ch, idx, ump::to7(w[1]), out); break;
    case ump::kControlChange: controller(ch, idx, ump::to7(w[1]), out); break;
    case ump::kProgramChange:
        if (w[0] & 1) {   // bank valid
            send3(kCC | common(), 0, uint8_t((w[1] >> 8) & 0x7F), out);
            send3(kCC | common(), 32, uint8_t(w[1] & 0x7F), out);
        }
        send2(kProgram | common(), uint8_t((w[1] >> 24) & 0x7F), out);
        break;
    case ump::kChannelPressure: send2(kChanPressure | common(), ump::to7(w[1]), out); break;
    case ump::kPitchBend:       channelBend(ch, ump::to14(w[1]), out); break;
    case ump::kRegisteredCtl:
    case ump::kAssignableCtl:
        registeredCtl(ch, op == ump::kRegisteredCtl, idx, uint8_t(w[0] & 0x7F), w[1], out);
        break;
    default: break;   // per-note controllers, per-note bend, relative controllers
    }
}

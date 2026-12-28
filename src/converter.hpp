// SPDX-FileCopyrightText: Ben Briedis
// SPDX-License-Identifier: Apache-2.0

#ifndef MIDI2TOMPE_CONVERTER_HPP
#define MIDI2TOMPE_CONVERTER_HPP

#include "settings.hpp"

#include <cstdint>

// Where the converter's MIDI 1.0 messages go: whole messages of one to three bytes.
class MidiSink {
public:
    virtual void send(const uint8_t* msg, int len) = 0;
protected:
    ~MidiSink() = default;
};

// Turns MIDI 2.0 (UMP) into MIDI 1.0 that carries each note's exact pitch, as MPE or
// as mono-bend (see Mode). A note's exact pitch is its Note On's Pitch 7.9 attribute
// when it has one, otherwise its note number. It goes out as the nearest key plus a
// pitch bend on the note's channel, sent just before the Note On.
//
// Channel-wide messages (controllers, program changes, channel pressure, pitch bend)
// go to MPE's master channel, where they apply to the whole zone, or to mono-bend's
// one channel. Polyphonic pressure becomes a member channel's channel pressure in
// MPE. Per-note controllers, per-note pitch bend and anything that is not a channel
// voice message are dropped.
//
// It is called from the audio thread: it never allocates, locks or waits. Not thread
// safe: one thread feeds it.
class Converter {
public:
    explicit Converter(const Settings& s);

    // The zone and bend range, for a synth that has just been connected. MPE sends
    // the MPE Configuration Message and each member's bend range (RPN 0); mono-bend
    // sends its channel's bend range. Nothing if the settings say not to.
    void sendSetup(MidiSink& out);
    // One UMP packet of `words` words.
    void handle(const uint32_t* w, int words, MidiSink& out);
    // Note Offs for every note still sounding, e.g. on the way out.
    void releaseAll(MidiSink& out);

    int  notesSounding() const;

private:
    struct Note {
        bool     on = false;
        uint8_t  srcGroup = 0, srcChannel = 0, srcKey = 0;
        uint8_t  outChannel = 0, outKey = 0;
        int32_t  offset79 = 0;   // the exact pitch minus outKey, in 1/512 semitones
        uint32_t age = 0;        // when it started, from counter_
    };
    static constexpr int kMaxNotes = 128;

    void noteOn (uint8_t group, uint8_t ch, uint8_t key, uint8_t vel7, int32_t pitch79, MidiSink& out);
    void noteOff(uint8_t group, uint8_t ch, uint8_t key, uint8_t vel7, MidiSink& out);
    void polyPressure(uint8_t group, uint8_t ch, uint8_t key, uint8_t value7, MidiSink& out);
    void controller(uint8_t ch, uint8_t num, uint8_t value7, MidiSink& out);
    void channelBend(uint8_t ch, uint16_t value14, MidiSink& out);
    void registeredCtl(uint8_t ch, bool registered, uint8_t bank, uint8_t index, uint32_t value, MidiSink& out);

    int  findNote(uint8_t group, uint8_t ch, uint8_t key) const;
    int  freeSlot() const;
    int  pickMember(MidiSink& out);   // MPE: a free member channel, stealing if need be
    void endNote(int i, uint8_t vel7, MidiSink& out);
    void sendBend(const Note& n, MidiSink& out);
    void sendRpn(uint8_t ch, uint8_t msb, uint8_t lsb, uint8_t value, MidiSink& out);
    uint8_t common() const;           // the channel for channel-wide messages

    static void send3(uint8_t status, uint8_t d1, uint8_t d2, MidiSink& out);
    static void send2(uint8_t status, uint8_t d1, MidiSink& out);

    Settings s_;
    int      range_;                  // effective bend range, semitones
    Note     notes_[kMaxNotes];
    uint32_t counter_ = 0;            // counts note starts and ends, for ages
    uint32_t releasedAt_[16] = {};    // MPE: when each member channel last went quiet
    uint8_t  keyUse_[128] = {};       // mono-bend: notes holding each output key
    // Mono-bend adds the input's own channel bend to each note's, so it needs that
    // bend and its range (from RPN 0, MIDI's default of 2 semitones until then).
    int32_t  inBend_[16] = {};        // -8192..8191
    int32_t  inRangeCents_[16];
};

#endif

// SPDX-FileCopyrightText: Ben Briedis
// SPDX-License-Identifier: Apache-2.0

#ifndef MIDI2TOMPE_SETTINGS_HPP
#define MIDI2TOMPE_SETTINGS_HPP

#include <string>

// How the converter encodes each note's exact pitch in MIDI 1.0.
enum class Mode {
    // MPE, lower zone: channel 1 is the master channel and each sounding note gets a
    // member channel of its own (2 to 1 + members), carrying its own pitch bend. For
    // polyphonic MPE synths such as Surge XT.
    Mpe,
    // One channel, with the pitch bend set before each note. Every note sounding on
    // the channel shares that bend, so chords of mixed tunings are only right for
    // the newest note. For synths with no MPE, such as the Yamaha reface CS.
    MonoBend,
};

// Which of Linux's MIDI systems to make ports on: JACK, or the system's own ("native",
// the ALSA sequencer, as Luvie calls it), or both. Under PipeWire, ALSA ports also
// show in the JACK graph through its MIDI bridge, so both lists every port twice.
enum class Ports {
    Jack,
    Native,
    Both,
};

struct Settings {
    Mode mode       = Mode::Mpe;
    int  members    = 15;   // MPE member channels, 1 to 15
    int  bendRange  = 0;    // semitones each way the synth's bend spans; 0 = the mode's default
    int  channel    = 1;    // mono-bend's output channel, 1 to 16
    int  inChannel  = 0;    // only convert this input channel, 1 to 16; 0 = every channel
    bool sendRanges = true; // tell the synth its zone and bend range (MCM and RPN 0)
    Ports ports     = Ports::Jack;

    // The bend range in effect: MPE's standard 48 for member channels, or MIDI's
    // standard 2 for one channel.
    int effectiveBendRange() const { return bendRange > 0 ? bendRange : (mode == Mode::Mpe ? 48 : 2); }

    // Checks ranges; on failure `error` says what is wrong.
    bool valid(std::string& error) const;

    // A settings file is "key = value" lines; '#' starts a comment. Keys a file does
    // not have keep their current value.
    bool load(const std::string& path, std::string& error);
    bool save(const std::string& path, std::string& error) const;
    // One "key = value" setting, as in a file or from the command line.
    bool set(const std::string& key, const std::string& value, std::string& error);

    std::string describe() const;
};

const char* portsName(Ports p);

#endif

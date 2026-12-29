# midi2toMPE

Plays MIDI 2.0 microtonal notes on synths that only speak MIDI 1.0.

It takes MIDI 2.0 notes that carry their exact pitch (the Note On's Pitch 7.9
attribute), as Luvie's microtonal patterns send them. It passes them on as MIDI 1.0
in one of two forms:

- **MPE** (the default), for polyphonic MPE synths such as Surge XT. Each sounding
  note gets a channel of its own, and its exact pitch is the nearest key plus a
  pitch bend on that channel. The layout is MPE's lower zone: channel 1 is the
  master channel and channels 2–16 are the member channels. Bends span ±48
  semitones, which resolves pitch to about 0.6 cents.
- **Mono-bend**, for synths without MPE, such as the Yamaha reface CS. Everything
  goes on one channel, with the pitch bend sent before each note. The bend is the
  channel's, so every note sounding shares it. It suits single lines; in a chord
  of mixed tunings only the newest note is in tune. When the newest note is let
  go, the bend returns to the newest note still held.

## Inputs and outputs

On one of these, chosen with `--ports jack` (the default), `--ports native` or
`--ports both`. Each system's client is named for it, so a patchbay shows which
is which:

- **Jack** (PipeWire's JACK): client `midi2toMPE (Jack)`, with a `32 bit raw
  UMP` input `in` and an ordinary MIDI output `out`. Use a Luvie *Jack MIDI 2*
  port. JACK input is converted in the same cycle, at its own frame, so it adds
  no latency. jack2 cannot make UMP ports.
- **Native** (the ALSA sequencer): client `midi2toMPE (Native)`, a MIDI 2.0 client
  with ports `in` and `out`. Use a Luvie *Native MIDI 2* port, or connect
  hardware synths. This needs Linux 6.5+ and alsa-lib 1.2.10+. With JACK running
  too, ALSA input is passed on one JACK period after it arrives.

With both, every output gets the same stream.

Under PipeWire, ALSA MIDI ports also appear in the JACK graph, through PipeWire's
MIDI bridge. There they are listed as `Midi-Bridge` ports, e.g.
`midi2toMPE (Native):in (playback)`. So with `--ports both`, each midi2toMPE port
is listed twice in a JACK patchbay, once in each block. That is why the default
uses only one system.

## The synth's side

- **MPE:** whenever something connects to an output, the converter sends the
  synth its setup:
  - an MPE Configuration Message, which sets the zone and switches MPE on in synths
    that honour it;
  - each member channel's bend range, as RPN 0.

  `--no-send-ranges` turns this off.
- **Mono-bend:** the bend range is sent the same way. The synth's own bend range
  must match `--bend-range`. Synths that ignore RPN 0 need it set by hand. On the
  reface CS that means SysEx, or the panel's 12/2 choice.

## Building

Needs CMake, a C++17 compiler, and the JACK, ALSA (1.2.10+) and liblo development
packages.

    cmake -S . -B build -G Ninja
    ninja -C build
    ctest --test-dir build

## Installing

    cmake --install build --prefix ~/.local     # ~/.local/bin, no sudo
    sudo cmake --install build                  # or /usr/local/bin

This installs the program and a `.desktop` file. The `.desktop` file lets session
managers list the program; it is hidden from desktop menus, since the program has
no window. A session manager starts its clients from `PATH`, so the install must
be somewhere on it. Ubuntu's login profile adds `~/.local/bin`. If a session
manager cannot find the program there, install to `/usr/local` instead.

## Running

    midi2toMPE -c luvie:inst1                     # from Luvie's Jack MIDI 2 port
    midi2toMPE --ports native -s luvie:inst1      # from Luvie's Native MIDI 2 port
    midi2toMPE --ports native --mode mono --bend-range 24 -t "reface CS:0"   # to a hardware synth

Then connect `midi2toMPE (Jack):out` or `midi2toMPE (Native):out` to the synth,
from the synth's own MIDI input settings or a patchbay. ALSA ports can be given by number or
name (`client:port`).

With Surge XT, MPE must be on and its MPE bend range must match `--bend-range`,
which is 48 by default. Tested with surge-xt-cli on its default settings, where
notes played in tune to within a cent or two.

`midi2toMPE --help` lists every option.

Each instance drives one synth, since MPE uses all 16 channels for one instrument.
Run one instance per synth, each fed by its own Luvie output. `--in-channel`
converts a single input channel.

## Sessions (NSM) and RaySession

Under a Non Session Manager it takes its client name from the session, e.g.
`midi2toMPE.nABCD`, and its ports appear as `midi2toMPE.nABCD (Jack)` (or
`(Native)`). RaySession recognises that form as the same client. It keeps
its settings in a `.conf` file in the session folder. Options given on the
command line override the file, and are saved into it.

To use it in RaySession:

1. Install it (see above).
2. Open a session and add midi2toMPE from the list of applications. If it is not
   listed, restart RaySession so it rescans its applications, or add it as an
   executable named `midi2toMPE`.
3. Choose its settings. Either:
   - give options as the client's arguments in its properties, e.g.
     `-m mono -b 24` for a mono synth with a ±24 semitone bend; or
   - edit `midi2toMPE.nABCD.conf` in the session folder, then restart the client.
4. Connect it in the patchbay:
   - a Luvie *Jack MIDI 2* output to `midi2toMPE.nABCD (Jack):in`;
   - `midi2toMPE.nABCD (Jack):out` to the synth.

   RaySession saves the connections with the session.

To drive several synths, add one midi2toMPE per synth, e.g. one in MPE mode for
Surge XT and one in mono mode for a hardware synth.

By default midi2toMPE shows only its JACK ports. Programs that take MIDI only through ALSA, such as Surge XT's standalone app,
show up in the patchbay as PipeWire's bridged ports, marked "(playback)" or
"(capture)". midi2toMPE's JACK `out` can be connected to them.

Connect Luvie's *Jack MIDI 2* output to midi2toMPE's JACK `in`, not to a bridged
ALSA port. Linking a JACK MIDI 2.0 output to a bridged ALSA MIDI 2.0 input once
crashed PipeWire 1.6.2's MIDI bridge (in `libspa-alsa`). That took every JACK
client down with it.

Surge XT has no NSM support. RaySession can start and stop it with the session as
a "Ray-Hack" client, but it does not save Surge's patch. So set MPE on, with a
bend range of 48, in Surge's own default settings.

## What is converted

- Notes:
  - MIDI 2.0 Note On/Off, using Pitch 7.9 when present;
  - MIDI 1.0 notes in packets, used at their key's pitch.
- Polyphonic pressure: in MPE, the member channel's channel pressure.
- Channel-wide messages, sent to MPE's master channel or mono-bend's channel:
  - controllers, program changes (with bank), channel pressure, pitch bend;
  - registered and assignable controllers, as RPN/NRPN.
- All Sound Off and All Notes Off also release every note this end is holding.
- In mono-bend, the input's own pitch bend is added to each note's bend.
- Dropped: per-note controllers, per-note pitch bend, system messages.

## Licence

Apache-2.0

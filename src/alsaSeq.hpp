// SPDX-FileCopyrightText: Ben Briedis
// SPDX-License-Identifier: Apache-2.0

#ifndef MIDI2TOMPE_ALSA_SEQ_HPP
#define MIDI2TOMPE_ALSA_SEQ_HPP

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <thread>

typedef struct _snd_seq snd_seq_t;

// The ALSA sequencer side: one client that declares itself MIDI 2.0 (UMP), with
//   - "in", a MIDI 2.0 input, e.g. for a Luvie "Native MIDI 2" port. Senders that
//     only speak MIDI 1.0 still work: the kernel converts their events to packets.
//   - "out", the converted MIDI 1.0 (MPE or mono-bend). It is sent as MIDI 1.0
//     packets, which the kernel converts to ordinary events for MIDI 1.0 receivers
//     such as hardware synths and JUCE programs like Surge XT.
//
// One thread owns the client. It sleeps in poll() on the sequencer and on an
// eventfd, so it wakes only for incoming events, for output queued by the audio
// thread, or to stop. Incoming packets and new connections to "out" are reported
// from that thread through the callbacks given to start().
class AlsaSeq {
public:
    using PacketFn    = std::function<void(const uint32_t* words, int count)>;
    using ConnectedFn = std::function<void()>;

    AlsaSeq() = default;
    ~AlsaSeq();
    AlsaSeq(const AlsaSeq&)            = delete;
    AlsaSeq& operator=(const AlsaSeq&) = delete;

    // On failure `error` says why (most often a kernel before 6.5 or an alsa-lib
    // before 1.2.10).
    bool open(const std::string& clientName, std::string& error);
    // Connections, given as ALSA names them ("luvie:inst1", "Surge XT:0", "136:0").
    bool connectFrom(const std::string& source, std::string& error);
    bool connectTo(const std::string& dest, std::string& error);
    std::string inAddress() const;
    std::string outAddress() const;

    // onConnected runs whenever something subscribes to "out", so the synth can be
    // told its zone and bend range.
    void start(PacketFn onPacket, ConnectedFn onConnected);
    // Sends what is still queued, then ends the thread.
    void stop();

    // For one producer thread other than the ALSA one (the audio thread): queue a
    // MIDI 1.0 message for "out", then wake() once after a batch. Real-time safe:
    // copies into a fixed ring and writes an eventfd, never waits. False if full.
    bool queue(const uint8_t* msg, int len);
    void wake();
    // On the ALSA thread only (inside the callbacks, or once it has stopped): send
    // a MIDI 1.0 message now.
    void sendNow(const uint8_t* msg, int len);

    unsigned takeDropped() { return dropped_.exchange(0); }

private:
    void run();
    void drainQueue();

    struct Msg { uint8_t b[3]; uint8_t len; };
    static constexpr unsigned kQueueSize = 8192;

    snd_seq_t*  seq_       = nullptr;
    int         inPort_    = -1;
    int         outPort_   = -1;
    int         notePort_  = -1;   // private, for the system's subscription notices
    int         wakeFd_    = -1;
    std::atomic<bool> quit_{false};
    PacketFn    onPacket_;
    ConnectedFn onConnected_;
    std::thread thread_;

    Msg slots_[kQueueSize];
    std::atomic<unsigned> head_{0}, tail_{0}, dropped_{0};
};

#endif

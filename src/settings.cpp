// SPDX-FileCopyrightText: Ben Briedis
// SPDX-License-Identifier: Apache-2.0

#include "settings.hpp"

#include <cstdio>
#include <fstream>
#include <sstream>

namespace {

std::string trim(const std::string& s)
{
    const auto b = s.find_first_not_of(" \t\r");
    if (b == std::string::npos) return "";
    const auto e = s.find_last_not_of(" \t\r");
    return s.substr(b, e - b + 1);
}

bool toInt(const std::string& v, int& out)
{
    try {
        size_t used = 0;
        const int n = std::stoi(v, &used);
        if (used != v.size()) return false;
        out = n;
        return true;
    } catch (...) {
        return false;
    }
}

bool toBool(const std::string& v, bool& out)
{
    if (v == "yes" || v == "true" || v == "on" || v == "1")  { out = true;  return true; }
    if (v == "no" || v == "false" || v == "off" || v == "0") { out = false; return true; }
    return false;
}

} // namespace

const char* portsName(Ports p)
{
    switch (p) {
    case Ports::Native: return "native";
    case Ports::Both:   return "both";
    default:            return "jack";
    }
}

bool Settings::valid(std::string& error) const
{
    if (members < 1 || members > 15)     { error = "members must be 1 to 15"; return false; }
    if (bendRange < 0 || bendRange > 96) { error = "bend range must be 1 to 96 semitones"; return false; }
    if (channel < 1 || channel > 16)     { error = "channel must be 1 to 16"; return false; }
    if (inChannel < 0 || inChannel > 16) { error = "input channel must be 1 to 16, or 0 for all"; return false; }
    return true;
}

bool Settings::set(const std::string& key, const std::string& value, std::string& error)
{
    bool ok = true;
    const char* wants = "a whole number";
    if (key == "mode") {
        wants = "mpe or mono";
        if (value == "mpe")       mode = Mode::Mpe;
        else if (value == "mono") mode = Mode::MonoBend;
        else ok = false;
    }
    else if (key == "members")     ok = toInt(value, members);
    else if (key == "bend-range")  ok = toInt(value, bendRange);
    else if (key == "channel")     ok = toInt(value, channel);
    else if (key == "in-channel")  ok = toInt(value, inChannel);
    else if (key == "send-ranges") { wants = "yes or no"; ok = toBool(value, sendRanges); }
    else if (key == "ports") {
        wants = "jack, native or both";
        if (value == "jack")        ports = Ports::Jack;
        else if (value == "native") ports = Ports::Native;
        else if (value == "both")   ports = Ports::Both;
        else ok = false;
    }
    else { error = "unknown setting " + key; return false; }
    if (!ok) error = key + " must be " + wants + ", not \"" + value + "\"";
    return ok;
}

bool Settings::load(const std::string& path, std::string& error)
{
    std::ifstream in(path);
    if (!in) { error = "cannot read " + path; return false; }
    std::string line;
    int n = 0;
    while (std::getline(in, line)) {
        ++n;
        if (const auto hash = line.find('#'); hash != std::string::npos) line.resize(hash);
        line = trim(line);
        if (line.empty()) continue;
        const auto eq = line.find('=');
        if (eq == std::string::npos) { error = path + ":" + std::to_string(n) + ": no '='"; return false; }
        if (!set(trim(line.substr(0, eq)), trim(line.substr(eq + 1)), error)) {
            error = path + ":" + std::to_string(n) + ": " + error;
            return false;
        }
    }
    return valid(error);
}

bool Settings::save(const std::string& path, std::string& error) const
{
    std::ofstream out(path);
    out << "# midi2toMPE settings\n"
        << "mode = " << (mode == Mode::Mpe ? "mpe" : "mono") << "\n"
        << "members = " << members << "\n"
        << "bend-range = " << bendRange << "   # 0: 48 for mpe, 2 for mono\n"
        << "channel = " << channel << "   # mono's output channel\n"
        << "in-channel = " << inChannel << "   # 0: every input channel\n"
        << "send-ranges = " << (sendRanges ? "yes" : "no") << "\n"
        << "ports = " << portsName(ports) << "   # jack, native (ALSA) or both\n";
    if (!out) { error = "cannot write " + path; return false; }
    return true;
}

std::string Settings::describe() const
{
    std::ostringstream s;
    if (mode == Mode::Mpe)
        s << "MPE, lower zone: master channel 1, " << members << " member channel"
          << (members > 1 ? "s" : "") << " (2-" << members + 1 << ")";
    else
        s << "mono-bend on channel " << channel;
    s << ", bend range +/-" << effectiveBendRange() << " semitones";
    if (inChannel) s << ", input channel " << inChannel << " only";
    if (!sendRanges) s << ", not sent to the synth";
    return s.str();
}

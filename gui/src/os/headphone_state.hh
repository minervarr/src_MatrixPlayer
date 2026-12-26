#pragma once
// What the headphones last SAID about themselves, decoded from the Sony MDR link.
//
// Pure data and a pure decoder: no Bluetooth, no threads, no clock. The link
// worker (headphone_control.cc) feeds every received payload through
// applyPayload(); the settings panel reads a copy of State. Nothing here is
// ever guessed — a field stays at its "unknown" value until the headphones
// have reported it, and a setting is only shown as applied once the read-back
// after the write has matched (see HeadphoneControl).
#include <cstddef>
#include <cstdint>
#include <string>

namespace headphones {

enum class NoiseMode { Unknown = -1, Off = 0, NoiseCancelling = 1, Ambient = 2 };

struct State {
    bool        linked   = false;     // the RFCOMM session is up and answering
    std::string model;                // "WH-1000XM4"
    std::string firmware;             // "2.5.1"
    int         battery  = -1;        // percent, -1 unknown
    bool        charging = false;
    NoiseMode   noise    = NoiseMode::Unknown;
    int         ambientLevel = -1;    // 2..20 while Ambient
    int         eqPreset = -1;        // headphone preset id (0 = off/flat), -1 unknown
    int         codecIndicator = -1;  // the headphones' own view of the active codec
    int         multipoint = -1;      // 0/1, -1 unknown
    std::string error;                // last failure in words, empty when fine
};

// The payload ids this decoder understands (first byte of a frame payload).
// Returns true when the payload changed the state.
bool applyPayload(State& s, const uint8_t* p, size_t len);

// Frame payloads that ASK for the state (read requests only; nothing here writes).
struct Request { uint8_t bytes[2]; };
const Request* initialRequests(size_t* count);

// True for names of Sony headphones that speak this control protocol (WH-/WF- series, e.g.
// "WH-1000XM4"). Only the XM4 was measured; the rest of the series is assumed, not verified,
// and a link to a headphone that does not answer simply reports it in State.error.
inline bool isSonyHeadphoneName(const std::string& name) {
    return name.rfind("WH-", 0) == 0 || name.rfind("WF-", 0) == 0;
}

// "Codec" label for the headphones' codec indicator byte, "" when not known.
std::string codecIndicatorName(int value);

}  // namespace headphones

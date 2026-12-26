#include "os/headphone_state.hh"

extern "C" {
#include "sony/sony_v1.h"
}

namespace headphones {

bool applyPayload(State& s, const uint8_t* p, size_t len) {
    if (!p || len < 2) return false;
    switch (p[0]) {
    case 0x05: {  // device info: 05 type n text
        uint8_t kind = 0;
        char text[130];
        if (sony_v1_parse_device_info_string(p, len, &kind, text, sizeof text) != SONY_OK) return false;
        if (kind == 1) s.model = text;
        else if (kind == 2) s.firmware = text;
        else return false;
        return true;
    }
    case 0x11: {  // battery
        uint8_t level = 0, charging = 0;
        if (sony_v1_parse_battery(p, len, &level, &charging) != SONY_OK) return false;
        s.battery = level;
        s.charging = charging == 1;
        return true;
    }
    case 0x19: {  // audio codec indicator
        uint8_t c = 0;
        if (sony_v1_parse_audio_codec(p, len, &c) != SONY_OK) return false;
        s.codecIndicator = c;
        return true;
    }
    case 0x67: {  // noise cancelling + ambient sound parameter
        sony_v1_ncasm v;
        if (sony_v1_parse_ncasm_param(p, len, &v) != SONY_OK) return false;
        // Layouts measured on the XM4: off = 00 .., noise cancelling = 01 .., ambient = 11 .. with level.
        if (v.effect == 0x00) { s.noise = NoiseMode::Off; s.ambientLevel = -1; }
        else if (v.effect == 0x11) { s.noise = NoiseMode::Ambient; s.ambientLevel = v.asm_level; }
        else { s.noise = NoiseMode::NoiseCancelling; s.ambientLevel = -1; }
        return true;
    }
    case 0x57: {  // equaliser parameter
        sony_v1_eq e;
        if (sony_v1_parse_eq_param(p, len, &e) != SONY_OK) return false;
        s.eqPreset = e.preset;
        return true;
    }
    case 0xD7: {  // general setting: D7 D2 .. value (multipoint)
        uint8_t setting = 0, kind = 0, value = 0;
        if (sony_v1_parse_general_setting_bool(p, len, &setting, &kind, &value) != SONY_OK) return false;
        if (setting != 0xD2) return false;
        s.multipoint = value;
        return true;
    }
    default:
        return false;
    }
}

const Request* initialRequests(size_t* count) {
    static const Request r[] = {
        {{0x04, 0x01}},  // model name
        {{0x04, 0x02}},  // firmware
        {{0x10, 0x00}},  // battery
        {{0x18, 0x00}},  // codec indicator
        {{0x66, 0x02}},  // noise cancelling / ambient
        {{0x56, 0x01}},  // equaliser
        {{0xD6, 0xD2}},  // multipoint
    };
    *count = sizeof r / sizeof r[0];
    return r;
}

std::string codecIndicatorName(int v) {
    // Only the values observed on the XM4 are named; everything else stays unnamed, not guessed.
    switch (v) {
    case 0: return "no stream";
    default: return "";
    }
}

}  // namespace headphones

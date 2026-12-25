#pragma once
// Picking the best Bluetooth codec through PipeWire's own control messages.
//
// PipeWire's pulse protocol module answers three messages on a Bluetooth card object
// (`pactl send-message /card/bluez_card.<MAC>/bluez5 <message>`): list-codecs, get-codec and
// switch-codec. The module formats a list entry as {"name":"<id>","description":"<text>"}, where
// the id is whatever the plugin uses and is only ever taken from that same list. Nothing here
// invents an id: the codec is chosen by DESCRIPTION, switched by the id the list gave, and the
// result is confirmed by reading get-codec back. If the answer does not parse, or no entry
// matches, nothing is switched.
//
// This half is pure and header-only (no process, no PipeWire) so a test can pin it. NOT yet
// exercised against a real card: see doc-sony-headphones/MATRIX_PLAYER.tex.
#include <algorithm>
#include <cctype>
#include <string>
#include <vector>

namespace pwcodec {

struct Entry {
    std::string name;         // the id exactly as the list printed it
    std::string description;  // e.g. "LDAC", "SBC"
};

// "AA:BB:CC:DD:EE:FF" -> "bluez_card.AA_BB_CC_DD_EE_FF"; "" if it is not a MAC.
inline std::string cardNameFromMac(const std::string& mac) {
    if (mac.size() != 17) return {};
    std::string out = "bluez_card.";
    for (size_t i = 0; i < mac.size(); ++i) {
        char c = mac[i];
        if (i % 3 == 2) {
            if (c != ':') return {};
            out += '_';
        } else {
            if (!std::isxdigit(static_cast<unsigned char>(c))) return {};
            out += static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        }
    }
    return out;
}

namespace detail {
// The string value of `"key"` at or after `from`, or false. Handles optional spaces around ':'.
inline bool stringAfter(const std::string& s, const std::string& key, size_t from,
                        std::string& value, size_t& end) {
    size_t k = s.find("\"" + key + "\"", from);
    if (k == std::string::npos) return false;
    size_t colon = s.find(':', k + key.size() + 2);
    if (colon == std::string::npos) return false;
    size_t q1 = s.find('"', colon + 1);
    if (q1 == std::string::npos) return false;
    size_t q2 = s.find('"', q1 + 1);
    if (q2 == std::string::npos) return false;
    value = s.substr(q1 + 1, q2 - q1 - 1);
    end = q2 + 1;
    return true;
}
}  // namespace detail

// Every {"name":..,"description":..} pair, in order. Anything else yields an empty list.
inline std::vector<Entry> parseCodecList(const std::string& json) {
    std::vector<Entry> out;
    size_t pos = 0;
    for (;;) {
        Entry e;
        size_t after = 0;
        if (!detail::stringAfter(json, "name", pos, e.name, after)) break;
        size_t after2 = 0;
        if (!detail::stringAfter(json, "description", after, e.description, after2)) break;
        out.push_back(std::move(e));
        pos = after2;
    }
    return out;
}

inline std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// Higher is better; 0 means "not a codec we rank". Ordered by what the codec can carry.
inline int rank(const std::string& description) {
    const std::string d = lower(description);
    if (d.find("ldac") != std::string::npos) return 5;
    if (d.find("aptx") != std::string::npos && d.find("hd") != std::string::npos) return 4;
    if (d.find("aptx") != std::string::npos) return 3;
    if (d.find("aac") != std::string::npos) return 2;
    if (d.find("sbc") != std::string::npos) return 1;
    return 0;
}

// The best-ranked entry, or nullptr when none ranks.
inline const Entry* pickBest(const std::vector<Entry>& list) {
    const Entry* best = nullptr;
    int bestRank = 0;
    for (const Entry& e : list) {
        int r = rank(e.description);
        if (r > bestRank) { bestRank = r; best = &e; }
    }
    return best;
}

// get-codec answers a JSON string such as "3"; returns the text between the quotes (or the
// trimmed text when there are none).
inline std::string parseCurrent(const std::string& answer) {
    size_t a = answer.find('"');
    if (a != std::string::npos) {
        size_t b = answer.find('"', a + 1);
        if (b != std::string::npos) return answer.substr(a + 1, b - a - 1);
    }
    size_t s = answer.find_first_not_of(" \t\r\n");
    size_t e = answer.find_last_not_of(" \t\r\n");
    return s == std::string::npos ? std::string{} : answer.substr(s, e - s + 1);
}

// Probes the card, switches to the best offered codec, reads it back. Blocking (runs `pactl`,
// each call bounded to 4 s): call it from a worker thread, never the UI thread. Defined in
// pipewire_codec.cc, which tests do not link.
struct Result {
    bool ok = false;
    std::string codec;    // description of the codec now active, when ok
    std::string message;  // one sentence for the screen
};
Result selectBest(const std::string& mac);

}  // namespace pwcodec

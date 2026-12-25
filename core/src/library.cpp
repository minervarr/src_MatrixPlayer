#include "core/library.h"
#include "core/credits.h"
#include "core/variants.h"
#ifdef _WIN32
#include <windows.h>
#endif
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <system_error>
#include <map>
#include <cstdio>
#include <future>
#include <string_view>
#include <thread>
// Tag/stream-info reading uses libFLAC's metadata API — the same library that
// decodes playback (audio_engine's backends/flac), so the scan and the decoder
// can never disagree about a file. dr_wav stays for WAV, which libFLAC has no
// opinion about.
#include <FLAC/metadata.h>
#include "dr_wav.h"
// The storage vocabulary: a walk that cannot throw, and the stat that comes
// with it. See framework/archive_engine.
#include "arc/fs/walk.hh"
#include "arc/fs/media_index.hh"

namespace fs = std::filesystem;

// ASCII character classes, constexpr and locale-independent — same reasoning as
// the block at the top of variants.cpp. <cctype>'s versions read the global
// locale through a table pointer, and this file calls them once per byte of
// every tag in the library.
namespace {
constexpr bool asciiDigit(unsigned char c) { return c >= '0' && c <= '9'; }
constexpr bool asciiSpace(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\v' || c == '\f' || c == '\r';
}
constexpr char asciiLower(unsigned char c) {
    return (c >= 'A' && c <= 'Z') ? char(c + 32) : char(c);
}
constexpr char asciiUpper(unsigned char c) {
    return (c >= 'a' && c <= 'z') ? char(c - 32) : char(c);
}
constexpr bool iequalsUpper(std::string_view s, std::string_view upperLit) {
    if (s.size() != upperLit.size()) return false;
    for (size_t i = 0; i < s.size(); i++)
        if (asciiUpper((unsigned char)s[i]) != upperLit[i]) return false;
    return true;
}
void lowerAscii(std::string& s) {
    for (char& c : s) c = asciiLower((unsigned char)c);
}
} // namespace

// Release-type classification (Album/EP/Single/Remix) moved to
// core/src/variants.cpp — it is pure string/Track logic, and living beside
// the variant grouping that consumes it means core/tests/variants_test.cc
// links it directly. Declared in core/variants.h.

void computeAlbumQualityStats(const std::vector<Track>& tracks,
                              int& avgSampleRate, bool& hasDsd) {
    // Plain arithmetic mean, ported as-is from the Android reference's SQL
    // AVG(). A mixed-rate album (e.g. 44.1kHz + 96kHz tracks) can average
    // into a different tier than any single track actually has — this is a
    // known, deliberate property of the ported logic, not a rounding bug.
    long long sum = 0;
    int count = 0;
    for (auto& t : tracks) {
        if (t.sampleRate > 0) { sum += t.sampleRate; count++; }
    }
    avgSampleRate = count > 0 ? (int)(sum / count) : 0;
    hasDsd = false;  // no DSD/DSF decode yet — see the declaration's comment
}

static constexpr std::string_view COVER_NAMES[] = {
    "cover", "folder", "front", "albumart", "album" };
static constexpr std::string_view COVER_EXTS[] = { ".jpg", ".jpeg", ".png" };

std::string resolveArtPath(const std::string& folderPath) {
    const fs::path dir = fs::u8path(folderPath);
    // Pass 1: preferred names in priority order. One reused buffer and one
    // reused path across the 15 candidates, rather than building both afresh
    // each time — this runs once per album in the library.
    std::string leaf;
    fs::path candidate = dir / "x";
    for (const std::string_view name : COVER_NAMES) {
        for (const std::string_view ext : COVER_EXTS) {
            leaf.assign(name);
            leaf.append(ext);
            candidate.replace_filename(leaf);
            if (fs::exists(candidate)) return candidate.u8string();
        }
    }
    // Pass 2: pick the first image found (don't require exactly one)
    std::error_code ec;
    for (auto& entry : fs::directory_iterator(dir, ec)) {
        if (ec) break;
        if (!entry.is_regular_file()) continue;
        std::string ext = entry.path().extension().u8string();
        lowerAscii(ext);
        if (ext == ".jpg" || ext == ".jpeg" || ext == ".png")
            return entry.path().u8string();
    }
    return "";
}

static std::string deriveAlbumArtist(const std::vector<Track>& tracks) {
    std::string result;
    // Prefer ALBUMARTIST tags — check all tracks for consistency
    for (auto& t : tracks) {
        if (t.albumArtist.empty()) continue;
        if (result.empty()) result = t.albumArtist;
        else if (result != t.albumArtist) return "Various Artists";
    }
    if (!result.empty()) return result;
    // Fall back to ARTIST — if tracks disagree, it's a various-artists album
    for (auto& t : tracks) {
        if (t.artist.empty()) continue;
        if (result.empty()) result = t.artist;
        else if (result != t.artist) return "Various Artists";
    }
    return result;
}

void Album::sortTracks() {
    std::sort(tracks.begin(), tracks.end(), [](const Track& a, const Track& b) {
        // Disc first: every disc of a multi-disc release restarts its track
        // numbering at 1, so sorting by trackNumber alone interleaves them
        // (two "1"s, two "2"s, ...). Untagged files (discNumber 0) sort ahead
        // of disc 1, which for a single-disc album is every file — no change.
        if (a.discNumber != b.discNumber)   return a.discNumber < b.discNumber;
        if (a.trackNumber != b.trackNumber) return a.trackNumber < b.trackNumber;
        return a.title < b.title;
    });
}

// ── Folder-convention parsing ────────────────────────────────────────────────
// The library is laid out by the downloader tool in a fixed shape:
//   <root>[/<country>]/<Artist>/<Album> (<bit>-<rate>)/*.flac
//   <root>[/<country>]/<Artist>/Singles/<Title>/*.flac
// e.g. "Motor Y Motivo (24-48)", "Disco de Oro (16-44.1)". The suffix encodes
// the download quality; strip it for display and keep it as a structured
// field so SQL queries can filter on it.

// The trailing " (bit-rate)" quality suffix, e.g. " (24-96)" / " (16-44.1)".
// Returns the offset of the leading SPACE (so the caller can cut the display
// name there) and fills `quality` with the text between the parens, or npos.
//
// Replaces the regex ` \((\d{1,2}-\d{1,3}(?:\.\d)?)\)$` — the last <regex> use
// in this file, and worth removing on its own: <regex> compiled to hundreds of
// kilobytes of object code here and this is the only shape it ever matched.
//
// Scanning back to the LAST '(' is exact rather than a heuristic: the suffix's
// contents are digits, '-' and '.' only, so the '(' that opens a valid suffix
// is necessarily the final '(' in the string.
static size_t parseQualitySuffix(const std::string& s, std::string& quality) {
    const size_t n = s.size();
    if (n < 6 || s[n - 1] != ')') return std::string::npos;   // shortest is " (0-0)"
    const size_t open = s.rfind('(');
    if (open == std::string::npos || open == 0 || s[open - 1] != ' ')
        return std::string::npos;

    const size_t close = n - 1;
    size_t i = open + 1;
    const size_t bitStart = i;
    while (i < close && asciiDigit((unsigned char)s[i])) i++;
    const size_t bitLen = i - bitStart;                        // \d{1,2}
    if (bitLen < 1 || bitLen > 2) return std::string::npos;
    if (i >= close || s[i] != '-') return std::string::npos;
    i++;
    const size_t rateStart = i;
    while (i < close && asciiDigit((unsigned char)s[i])) i++;
    const size_t rateLen = i - rateStart;                      // \d{1,3}
    if (rateLen < 1 || rateLen > 3) return std::string::npos;
    if (i < close && s[i] == '.') {                            // (?:\.\d)?
        i++;
        if (i >= close || !asciiDigit((unsigned char)s[i])) return std::string::npos;
        i++;
    }
    if (i != close) return std::string::npos;                  // the '$' anchor

    quality.assign(s, open + 1, close - open - 1);
    return open - 1;
}

void parseAlbumFolder(const std::string& folderPath,
                      const std::string& rootPath, Album& album) {
    album.displayName = album.name;
    album.mode        = "album";

    std::string quality;
    const size_t at = parseQualitySuffix(album.name, quality);
    if (at != std::string::npos) {
        album.quality = std::move(quality);
        album.displayName.resize(at);
    }

    // Path components relative to the scan root: [country/]Artist[/Singles]/Album
    if (rootPath.empty()) return;  // no root known — suffix strip is all we can do
    std::error_code ec;
    fs::path rel = fs::relative(fs::u8path(folderPath), fs::u8path(rootPath), ec);
    if (ec || rel.empty()) return;
    std::vector<std::string> parts;
    for (const auto& p : rel) parts.push_back(p.u8string());
    if (parts.size() >= 2 && parts[parts.size() - 2] == "Singles")
        album.mode = "single";
    // country/Artist/Album (3 deep) or country/Artist/Singles/Title (4 deep)
    if (parts.size() == 3 || (parts.size() == 4 && album.mode == "single"))
        album.country = parts[0];
}

// Declared in core/library.h — the ALBUM-tag preference, in ONE place,
// because the scan and the DB restore both need it and must not drift.
void applyMetaAlbumName(Album& album) {
    std::string metaAlbum;
    for (const Track& t : album.tracks) {
        if (t.album.empty()) continue;
        if (metaAlbum.empty()) metaAlbum = t.album;
        else if (metaAlbum != t.album) { metaAlbum.clear(); break; }
    }
    if (!metaAlbum.empty()) album.displayName = metaAlbum;
}

// Shared tail of every scan flavor: fold the per-folder track lists into
// sorted Album entries. Was duplicated inline across scanLibrary /
// scanLibraryIncremental / scanLibraryParallel.
static std::vector<Album> buildAlbums(
    std::map<std::string, std::vector<Track>>& byFolder,
    const std::string& rootPath)
{
    std::vector<Album> albums;
    for (auto& [folder, tracks] : byFolder) {
        Album album;
        album.name   = fs::u8path(folder).filename().u8string();
        album.tracks = std::move(tracks);
        album.artPath = resolveArtPath(folder);
        album.artist = deriveAlbumArtist(album.tracks);
        parseAlbumFolder(folder, rootPath, album);
        applyMetaAlbumName(album);   // see its comment: two callers, one rule
        album.releaseType = classifyReleaseType(album.displayName, album.tracks);
        computeAlbumQualityStats(album.tracks, album.avgSampleRate, album.hasDsd);

        // The listening identity is computed HERE — the one place every scan
        // flavour funnels through, and the first point at which a thinly
        // tagged track can borrow the album's derived name and artist. Without
        // that fallback a folder of untagged files would hand every track the
        // same key and merge their histories into one.
        //
        // displayName, not name: the folder's "(24-96)" quality suffix has
        // already been stripped out of it, so re-ripping an album at a higher
        // rate does not mint a new identity for every track on it.
        //
        // The fallbacks are applied to the track ITSELF and then undone, rather
        // than to a copy: a Track holds seven std::strings, and copying every
        // one of them per file only to read four fields back was the single
        // largest allocation source in the scan. trackKey() reads no state this
        // touches, so the observable result is identical.
        for (Track& t : album.tracks) {
            const bool borrowedAlbum  = t.album.empty();
            const bool borrowedArtist = t.albumArtist.empty();
            if (borrowedAlbum)  t.album       = album.displayName;
            if (borrowedArtist) t.albumArtist = album.artist;
            t.trackKey = trackKey(t);
            if (borrowedAlbum)  t.album.clear();
            if (borrowedArtist) t.albumArtist.clear();
        }

        album.sortTracks();
        albums.push_back(std::move(album));
    }
    std::sort(albums.begin(), albums.end(),
        [](const Album& a, const Album& b){ return a.displayName < b.displayName; });
    return albums;
}

// ── FLAC metadata parsing ────────────────────────────────────────────────────

struct VorbisCtx {
    std::string title, artist, albumArtist, album, genre;
    int trackNumber = 0;
    int discNumber  = 0;
    int year        = 0;
};

// TRACKNUMBER/DISCNUMBER are both written either bare ("3") or as a
// position/total pair ("3/12") — take the part before the slash. Parsed in
// place; this used to build a substring per tag just to hand it to atoi.
// atoi's own semantics are kept exactly: leading whitespace, an optional sign,
// then digits, and 0 for anything unparseable.
static int parsePositionTag(std::string_view val) {
    const size_t slash = val.find('/');
    if (slash != std::string_view::npos) val = val.substr(0, slash);
    size_t i = 0;
    while (i < val.size() && asciiSpace((unsigned char)val[i])) i++;
    bool neg = false;
    if (i < val.size() && (val[i] == '+' || val[i] == '-')) neg = val[i++] == '-';
    long long v = 0;
    while (i < val.size() && asciiDigit((unsigned char)val[i])) {
        v = v * 10 + (val[i++] - '0');
        if (v > 1'000'000'000) break;      // tag junk; atoi would overflow anyway
    }
    return (int)(neg ? -v : v);
}

// DATE is written as a bare year ("1991"), a full ISO date ("1991-03-25"), or
// occasionally something looser. Take the first run of exactly four digits and
// accept it only as a plausible release year — a malformed tag should leave
// the field untagged (0) rather than poison a decade histogram.
static int parseYearTag(std::string_view val) {
    for (size_t i = 0; i + 4 <= val.size(); i++) {
        if (!asciiDigit((unsigned char)val[i])) continue;
        size_t run = 0;
        while (i + run < val.size() && asciiDigit((unsigned char)val[i + run])) run++;
        if (run == 4) {
            // Exactly four digits, so the value is direct arithmetic — no
            // substring and no atoi.
            const int y = (val[i]     - '0') * 1000 + (val[i + 1] - '0') * 100 +
                          (val[i + 2] - '0') * 10   + (val[i + 3] - '0');
            if (y >= 1000 && y <= 2999) return y;
        }
        i += run;   // -1 not needed: the loop's ++ lands past the digit run
    }
    return 0;
}

// One VORBIS_COMMENT entry, "KEY=value" with the key case-insensitive.
// The key is compared as a view against upper-case literals rather than being
// copied and upper-cased first, and only the values actually kept are
// materialised — this runs for every tag of every file in the library.
static void applyVorbisComment(VorbisCtx* ctx, const char* entry, unsigned length) {
    const std::string_view s(entry, length);
    const size_t eq = s.find('=');
    if (eq == std::string_view::npos) return;
    const std::string_view key = s.substr(0, eq);
    const std::string_view val = s.substr(eq + 1);
    if (iequalsUpper(key, "TITLE"))        ctx->title.assign(val);
    else if (iequalsUpper(key, "ARTIST"))  ctx->artist.assign(val);
    else if (iequalsUpper(key, "ALBUMARTIST") || iequalsUpper(key, "ALBUM ARTIST"))
                                           ctx->albumArtist.assign(val);
    else if (iequalsUpper(key, "ALBUM"))   ctx->album.assign(val);
    else if (iequalsUpper(key, "TRACKNUMBER")) ctx->trackNumber = parsePositionTag(val);
    else if (iequalsUpper(key, "DISCNUMBER"))  ctx->discNumber  = parsePositionTag(val);
    else if (iequalsUpper(key, "GENRE"))   ctx->genre.assign(val);
    // DATE is the standard field and ORIGINALDATE the reissue's original; YEAR
    // is non-standard but common. Prefer ORIGINALDATE when both are present —
    // "which year is this music from" is the question analytics asks, and on a
    // remaster DATE answers with the year of the reissue instead.
    else if (key == "ORIGINALDATE") ctx->year = parseYearTag(val);
    else if ((key == "DATE" || key == "YEAR") && ctx->year == 0)
                               ctx->year = parseYearTag(val);
}

static Track quickParseWAV(const std::string& path, int64_t size, int64_t mtime) {
    Track t;
    t.filePath = path;
    t.title = fs::path(fs::u8path(path)).stem().u8string();

    t.fileSize  = size;
    t.fileMtime = mtime;

    drwav wav;
#ifdef _WIN32
    int wl = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    std::wstring wpath(wl, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wpath.data(), wl);
    if (!wpath.empty() && wpath.back() == L'\0') wpath.pop_back();
    bool opened = drwav_init_file_w(&wav, wpath.c_str(), nullptr);
#else
    bool opened = drwav_init_file(&wav, path.c_str(), nullptr);
#endif
    if (opened) {
        t.sampleRate = (int)wav.sampleRate;
        t.channels   = (int)wav.channels;
        t.bitDepth   = (int)wav.bitsPerSample;
        if (wav.sampleRate > 0 && wav.totalPCMFrameCount > 0)
            t.durationMs = (int)(wav.totalPCMFrameCount * 1000 / wav.sampleRate);
        drwav_uninit(&wav);
    }
    return t;
}

static Track quickParseFLAC(const std::string& path, int64_t size, int64_t mtime) {
    Track t;
    t.filePath = path;
    t.title = fs::path(fs::u8path(path)).stem().u8string();

    t.fileSize  = size;
    t.fileMtime = mtime;

    VorbisCtx ctx;
    // One pass over the metadata blocks for both STREAMINFO and the tags —
    // the simple iterator opens the file once, where the two convenience
    // calls (FLAC__metadata_get_streaminfo + _get_tags) would open it twice.
    // That matters: this runs per file across the whole library.
    //
    // libFLAC takes the filename as UTF-8 on every platform (it converts to
    // wide internally on Windows), so no wpath dance here.
    FLAC__Metadata_SimpleIterator* it = FLAC__metadata_simple_iterator_new();
    if (it) {
        if (FLAC__metadata_simple_iterator_init(it, path.c_str(),
                                                /*read_only=*/true,
                                                /*preserve_file_stats=*/true)) {
            do {
                FLAC__MetadataType type = FLAC__metadata_simple_iterator_get_block_type(it);
                if (type != FLAC__METADATA_TYPE_STREAMINFO &&
                    type != FLAC__METADATA_TYPE_VORBIS_COMMENT) continue;
                FLAC__StreamMetadata* block = FLAC__metadata_simple_iterator_get_block(it);
                if (!block) continue;
                if (block->type == FLAC__METADATA_TYPE_STREAMINFO) {
                    const auto& si = block->data.stream_info;
                    t.sampleRate = (int)si.sample_rate;
                    t.channels   = (int)si.channels;
                    t.bitDepth   = (int)si.bits_per_sample;
                    if (si.sample_rate > 0 && si.total_samples > 0)
                        t.durationMs = (int)(si.total_samples * 1000 / si.sample_rate);
                } else {
                    const auto& vc = block->data.vorbis_comment;
                    for (unsigned i = 0; i < vc.num_comments; i++)
                        applyVorbisComment(&ctx, (const char*)vc.comments[i].entry,
                                           vc.comments[i].length);
                }
                FLAC__metadata_object_delete(block);
            } while (FLAC__metadata_simple_iterator_next(it));

            if (!ctx.title.empty())       t.title       = ctx.title;
            if (!ctx.artist.empty())      t.artist      = ctx.artist;
            if (!ctx.albumArtist.empty()) t.albumArtist = ctx.albumArtist;
            if (!ctx.album.empty())       t.album       = ctx.album;
            t.trackNumber = ctx.trackNumber;
            t.discNumber  = ctx.discNumber;
            t.genre       = ctx.genre;
            t.year        = ctx.year;
        }
        FLAC__metadata_simple_iterator_delete(it);
    }
    return t;
}

// ── MP3 (ID3v2.3/2.4, ID3v1, Xing/Info/VBRI) ─────────────────────────────────
//
// Every read is bounded: the tag is walked frame by frame (the ones we want are
// capped at kMaxTextFrame, everything else — APIC cover art above all — is
// seeked over, never read), and the audio side looks at one 64 KiB window past
// the tag. Nothing here trusts a size field without clamping it to the file.
namespace {

constexpr size_t kMaxTextFrame = 64 * 1024;
constexpr size_t kAudioWindow  = 64 * 1024;

void appendUtf8(std::string& out, uint32_t cp) {
    if (cp < 0x80) out += (char)cp;
    else if (cp < 0x800) {
        out += (char)(0xC0 | (cp >> 6));
        out += (char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += (char)(0xE0 | (cp >> 12));
        out += (char)(0x80 | ((cp >> 6) & 0x3F));
        out += (char)(0x80 | (cp & 0x3F));
    } else {
        out += (char)(0xF0 | (cp >> 18));
        out += (char)(0x80 | ((cp >> 12) & 0x3F));
        out += (char)(0x80 | ((cp >> 6) & 0x3F));
        out += (char)(0x80 | (cp & 0x3F));
    }
}

std::string latin1ToUtf8(const unsigned char* p, size_t n) {
    std::string out;
    for (size_t i = 0; i < n; i++) appendUtf8(out, p[i]);
    return out;
}

void trimEnds(std::string& s) {
    while (!s.empty() && (s.back() == ' ' || s.back() == '\0')) s.pop_back();
    size_t b = 0;
    while (b < s.size() && s[b] == ' ') b++;
    s.erase(0, b);
}

// Text of an ID3v2 text frame body (encoding byte already consumed by the
// caller). Takes the FIRST value: v2.4 separates multiple values with NUL.
std::string decodeId3Text(int enc, const unsigned char* p, size_t n) {
    std::string out;
    if (enc == 1 || enc == 2) {
        bool be = (enc == 2);
        size_t i = 0;
        if (enc == 1 && n >= 2) {
            if (p[0] == 0xFF && p[1] == 0xFE)      { be = false; i = 2; }
            else if (p[0] == 0xFE && p[1] == 0xFF) { be = true;  i = 2; }
        }
        for (; i + 2 <= n; i += 2) {
            uint32_t u = be ? ((p[i] << 8) | p[i + 1]) : ((p[i + 1] << 8) | p[i]);
            if (u == 0) break;
            if (u >= 0xD800 && u < 0xDC00 && i + 4 <= n) {
                uint32_t lo = be ? ((p[i + 2] << 8) | p[i + 3])
                                 : ((p[i + 3] << 8) | p[i + 2]);
                if (lo >= 0xDC00 && lo < 0xE000) {
                    u = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00);
                    i += 2;
                } else u = 0xFFFD;
            } else if (u >= 0xD800 && u < 0xE000) u = 0xFFFD;
            appendUtf8(out, u);
        }
    } else if (enc == 3) {
        size_t i = 0;
        if (n >= 3 && p[0] == 0xEF && p[1] == 0xBB && p[2] == 0xBF) i = 3;
        for (; i < n && p[i] != 0; i++) out += (char)p[i];
    } else {   // 0, and anything unknown, read as Latin-1
        size_t e = 0;
        while (e < n && p[e] != 0) e++;
        out = latin1ToUtf8(p, e);
    }
    trimEnds(out);
    return out;
}

const char* const kId3v1Genres[80] = {
    "Blues","Classic Rock","Country","Dance","Disco","Funk","Grunge","Hip-Hop",
    "Jazz","Metal","New Age","Oldies","Other","Pop","R&B","Rap","Reggae","Rock",
    "Techno","Industrial","Alternative","Ska","Death Metal","Pranks","Soundtrack",
    "Euro-Techno","Ambient","Trip-Hop","Vocal","Jazz+Funk","Fusion","Trance",
    "Classical","Instrumental","Acid","House","Game","Sound Clip","Gospel","Noise",
    "AlternRock","Bass","Soul","Punk","Space","Meditative","Instrumental Pop",
    "Instrumental Rock","Ethnic","Gothic","Darkwave","Techno-Industrial",
    "Electronic","Pop-Folk","Eurodance","Dream","Southern Rock","Comedy","Cult",
    "Gangsta","Top 40","Christian Rap","Pop/Funk","Jungle","Native American",
    "Cabaret","New Wave","Psychadelic","Rave","Showtunes","Trailer","Lo-Fi",
    "Tribal","Acid Punk","Acid Jazz","Polka","Retro","Musical","Rock & Roll",
    "Hard Rock"};

// TCON is free text, but very often "(17)", "(17)Rock" or a bare "17".
std::string resolveGenre(std::string g) {
    auto fromIndex = [](const std::string& digits) -> std::string {
        if (digits.empty() || digits.size() > 3) return {};
        int v = 0;
        for (char c : digits) {
            if (c < '0' || c > '9') return {};
            v = v * 10 + (c - '0');
        }
        return v < 80 ? kId3v1Genres[v] : std::string();
    };
    if (!g.empty() && g[0] == '(') {
        const size_t close = g.find(')');
        if (close != std::string::npos) {
            std::string rest = g.substr(close + 1);
            trimEnds(rest);
            if (!rest.empty()) return rest;
            return fromIndex(g.substr(1, close - 1));
        }
    }
    const std::string named = fromIndex(g);
    return named.empty() ? g : named;
}

bool syncsafeOk(const unsigned char* b) {
    return !((b[0] | b[1] | b[2] | b[3]) & 0x80);
}
uint32_t syncsafe(const unsigned char* b) {
    return ((uint32_t)b[0] << 21) | ((uint32_t)b[1] << 14) |
           ((uint32_t)b[2] << 7) | b[3];
}
uint32_t be32(const unsigned char* b) {
    return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) |
           ((uint32_t)b[2] << 8) | b[3];
}

struct Mp3Frame {
    bool ok = false;
    bool mpeg1 = false;
    bool crc = false;        // a 16-bit CRC follows the header
    bool mono = false;
    int  bitrate = 0;        // bits per second
    int  sampleRate = 0;
    int  samplesPerFrame = 0;
    size_t length = 0;
};

Mp3Frame parseMp3Header(const unsigned char* h) {
    Mp3Frame f;
    if (h[0] != 0xFF || (h[1] & 0xE0) != 0xE0) return f;
    const int ver   = (h[1] >> 3) & 3;      // 0 = 2.5, 1 reserved, 2 = 2, 3 = 1
    const int layer = (h[1] >> 1) & 3;      // 1 = Layer III
    if (ver == 1 || layer != 1) return f;
    const int bi = (h[2] >> 4) & 15;
    const int si = (h[2] >> 2) & 3;
    if (bi == 0 || bi == 15 || si == 3) return f;
    static const int br1[15] = {0,32,40,48,56,64,80,96,112,128,160,192,224,256,320};
    static const int br2[15] = {0,8,16,24,32,40,48,56,64,80,96,112,128,144,160};
    static const int sr1[3] = {44100, 48000, 32000};
    f.mpeg1 = (ver == 3);
    f.bitrate = (f.mpeg1 ? br1[bi] : br2[bi]) * 1000;
    f.sampleRate = (f.mpeg1 ? sr1[si] : sr1[si] / (ver == 2 ? 2 : 4));
    f.samplesPerFrame = f.mpeg1 ? 1152 : 576;
    f.crc = !(h[1] & 1);
    f.mono = ((h[3] >> 6) & 3) == 3;
    const int pad = (h[2] >> 1) & 1;
    f.length = (size_t)(f.samplesPerFrame / 8) * f.bitrate / f.sampleRate + pad;
    f.ok = f.length >= 4;
    return f;
}

} // namespace

static Track quickParseMP3(const std::string& path, int64_t size, int64_t mtime) {
    Track t;
    t.filePath = path;
    t.title = fs::path(fs::u8path(path)).stem().u8string();
    t.fileSize  = size;
    t.fileMtime = mtime;

    std::ifstream in(fs::u8path(path), std::ios::binary);
    if (!in || size <= 0) return t;

    auto readAt = [&](int64_t off, void* buf, size_t n) -> size_t {
        if (off < 0 || n == 0) return 0;
        in.clear();
        in.seekg(off, std::ios::beg);
        if (!in) return 0;
        in.read((char*)buf, (std::streamsize)n);
        return in.gcount() > 0 ? (size_t)in.gcount() : 0;
    };

    // ── ID3v2 ────────────────────────────────────────────────────────────
    std::string title, artist, albumArtist, album, genre;
    int trackNo = 0, discNo = 0, year = 0, yearTDRC = 0;
    int64_t audioStart = 0;

    unsigned char hdr[10];
    if (readAt(0, hdr, 10) == 10 && std::memcmp(hdr, "ID3", 3) == 0 &&
        hdr[3] != 0xFF && syncsafeOk(hdr + 6)) {
        const int major = hdr[3];
        const unsigned flags = hdr[5];
        const int64_t tagSize = syncsafe(hdr + 6);
        const bool footer = (major == 4) && (flags & 0x10);
        int64_t tagEnd = 10 + tagSize;
        audioStart = tagEnd + (footer ? 10 : 0);
        if (tagEnd > size) tagEnd = size;

        if (major == 3 || major == 4) {
            int64_t pos = 10;
            if (flags & 0x40) {   // extended header: skipped
                unsigned char eh[4];
                if (readAt(pos, eh, 4) == 4) {
                    int64_t ehs = (major == 4) ? (syncsafeOk(eh) ? syncsafe(eh) : 0)
                                               : (int64_t)be32(eh) + 4;
                    if (ehs >= 4 && pos + ehs <= tagEnd) pos += ehs;
                }
            }
            const bool tagUnsync = (major == 3) && (flags & 0x80);
            std::vector<unsigned char> buf;
            while (pos + 10 <= tagEnd) {
                unsigned char fh[10];
                if (readAt(pos, fh, 10) != 10) break;
                if (fh[0] == 0) break;   // padding
                bool idOk = true;
                for (int i = 0; i < 4; i++)
                    if (!((fh[i] >= 'A' && fh[i] <= 'Z') ||
                          (fh[i] >= '0' && fh[i] <= '9'))) idOk = false;
                if (!idOk) break;
                int64_t fsz = (major == 4 && syncsafeOk(fh + 4)) ? syncsafe(fh + 4)
                                                                  : be32(fh + 4);
                const int64_t body = pos + 10;
                if (fsz < 0 || body + fsz > tagEnd) break;
                pos = body + fsz;

                const unsigned f1 = fh[8], f2 = fh[9];
                bool unsync = tagUnsync, skip = false;
                size_t skipBytes = 0;
                if (major == 4) {
                    if (f2 & 0x0C) skip = true;           // compressed / encrypted
                    if (f2 & 0x02) unsync = true;
                    if (f2 & 0x01) skipBytes += 4;        // data length indicator
                    if (f2 & 0x40) skipBytes += 1;        // grouping identity
                } else {
                    if (f1 & 0xC0) skip = true;           // compressed / encrypted
                    if (f1 & 0x20) skipBytes += 1;        // grouping identity
                }
                if (skip || fsz < 2 || (size_t)fsz > kMaxTextFrame) continue;

                const char* id = (const char*)fh;
                enum { None, Title, Artist, AlbumArtist, Album, TrackNo, DiscNo,
                       Tyer, Tdrc, Genre } what = None;
                if      (!std::memcmp(id, "TIT2", 4)) what = Title;
                else if (!std::memcmp(id, "TPE1", 4)) what = Artist;
                else if (!std::memcmp(id, "TPE2", 4)) what = AlbumArtist;
                else if (!std::memcmp(id, "TALB", 4)) what = Album;
                else if (!std::memcmp(id, "TRCK", 4)) what = TrackNo;
                else if (!std::memcmp(id, "TPOS", 4)) what = DiscNo;
                else if (!std::memcmp(id, "TYER", 4)) what = Tyer;
                else if (!std::memcmp(id, "TDRC", 4)) what = Tdrc;
                else if (!std::memcmp(id, "TCON", 4)) what = Genre;
                if (what == None) continue;

                buf.resize((size_t)fsz);
                const size_t got = readAt(body, buf.data(), buf.size());
                if (got != buf.size() || skipBytes + 1 > got) continue;
                size_t n = got;
                if (unsync) {   // undo 0xFF 0x00 -> 0xFF
                    size_t w = 0;
                    for (size_t r = 0; r < n; r++) {
                        buf[w++] = buf[r];
                        if (buf[r] == 0xFF && r + 1 < n && buf[r + 1] == 0) r++;
                    }
                    n = w;
                    if (skipBytes + 1 > n) continue;
                }
                const unsigned char* d = buf.data() + skipBytes;
                const std::string text = decodeId3Text(d[0], d + 1, n - skipBytes - 1);
                switch (what) {
                    case Title:       title = text; break;
                    case Artist:      artist = text; break;
                    case AlbumArtist: albumArtist = text; break;
                    case Album:       album = text; break;
                    case TrackNo:     trackNo = parsePositionTag(text); break;
                    case DiscNo:      discNo = parsePositionTag(text); break;
                    case Tyer:        year = parseYearTag(text); break;
                    case Tdrc:        yearTDRC = parseYearTag(text); break;
                    case Genre:       genre = resolveGenre(text); break;
                    default: break;
                }
            }
        }
    }
    if (yearTDRC) year = yearTDRC;

    // ── ID3v1 fallback (last 128 bytes) ──────────────────────────────────
    int64_t audioEnd = size;
    if (size >= audioStart + 128) {
        unsigned char v1[128];
        if (readAt(size - 128, v1, 128) == 128 && !std::memcmp(v1, "TAG", 3)) {
            audioEnd = size - 128;
            auto field = [&](int off, int len) {
                int e = len;
                while (e > 0 && (v1[off + e - 1] == 0 || v1[off + e - 1] == ' ')) e--;
                // a NUL ends the field early in practice
                for (int i = 0; i < e; i++) if (v1[off + i] == 0) { e = i; break; }
                return latin1ToUtf8(v1 + off, (size_t)e);
            };
            if (title.empty())  title  = field(3, 30);
            if (artist.empty()) artist = field(33, 30);
            if (album.empty())  album  = field(63, 30);
            if (year == 0)      year   = parseYearTag(field(93, 4));
            if (trackNo == 0 && v1[125] == 0 && v1[126] != 0) trackNo = v1[126];
            if (genre.empty() && v1[127] < 80) genre = kId3v1Genres[v1[127]];
        }
    }

    if (!title.empty())       t.title = title;
    t.artist = artist;
    t.albumArtist = albumArtist;
    t.album = album;
    t.trackNumber = trackNo;
    t.discNumber = discNo;
    t.genre = genre;
    t.year = year;

    // ── First Layer III frame ────────────────────────────────────────────
    std::vector<unsigned char> win(kAudioWindow);
    const size_t have = readAt(audioStart, win.data(), win.size());
    for (size_t i = 0; i + 4 <= have; i++) {
        if (win[i] != 0xFF) continue;
        const Mp3Frame f = parseMp3Header(&win[i]);
        if (!f.ok) continue;
        // A lone 0xFF 0xFB in noise is easy to hit; the next frame must sync
        // too whenever it lies inside the window.
        if (i + f.length + 4 <= have && !parseMp3Header(&win[i + f.length]).ok)
            continue;

        t.sampleRate = f.sampleRate;
        t.channels = f.mono ? 1 : 2;

        // Xing/Info sits after the side info; VBRI at a fixed 32 bytes in.
        int64_t frames = 0;
        const size_t side = f.mpeg1 ? (f.mono ? 17 : 32) : (f.mono ? 9 : 17);
        const size_t offs[2] = {4 + side, 6 + side};
        for (size_t k = 0; k < (f.crc ? 2u : 1u) && !frames; k++) {
            const size_t x = i + offs[k];
            if (x + 12 <= have &&
                (!std::memcmp(&win[x], "Xing", 4) || !std::memcmp(&win[x], "Info", 4)) &&
                (win[x + 7] & 1))
                frames = be32(&win[x + 8]);
        }
        if (!frames) {
            const size_t x = i + 4 + 32;
            if (x + 18 <= have && !std::memcmp(&win[x], "VBRI", 4))
                frames = be32(&win[x + 14]);
        }
        if (frames > 0) {
            const int64_t ms = frames * f.samplesPerFrame * 1000 / f.sampleRate;
            if (ms > 0 && ms < 0x7FFFFFFF) t.durationMs = (int)ms;
        } else {
            const int64_t bytes = audioEnd - (audioStart + (int64_t)i);
            if (bytes > 0 && f.bitrate > 0) {
                const int64_t ms = bytes * 8 * 1000 / f.bitrate;
                if (ms < 0x7FFFFFFF) t.durationMs = (int)ms;
            }
        }
        break;
    }
    return t;
}

void readAlbumCreditTags(const std::vector<Track>& tracks,
                         std::vector<std::string>& out) {
    for (const Track& t : tracks) {
        std::string ext = fs::u8path(t.filePath).extension().u8string();
        lowerAscii(ext);
        if (ext != ".flac") continue;

        FLAC__Metadata_SimpleIterator* it = FLAC__metadata_simple_iterator_new();
        if (!it) continue;
        if (FLAC__metadata_simple_iterator_init(it, t.filePath.c_str(),
                                                /*read_only=*/true,
                                                /*preserve_file_stats=*/true)) {
            do {
                if (FLAC__metadata_simple_iterator_get_block_type(it) !=
                    FLAC__METADATA_TYPE_VORBIS_COMMENT)
                    continue;
                FLAC__StreamMetadata* block = FLAC__metadata_simple_iterator_get_block(it);
                if (!block) continue;
                const auto& vc = block->data.vorbis_comment;
                for (unsigned i = 0; i < vc.num_comments; i++) {
                    const char* entry = (const char*)vc.comments[i].entry;
                    const unsigned length = vc.comments[i].length;
                    const std::string_view s(entry, length);
                    const size_t eq = s.find('=');
                    if (eq == std::string_view::npos) continue;
                    if (!credits::isCreditTag(s.substr(0, eq))) continue;
                    out.emplace_back(s);
                }
                FLAC__metadata_object_delete(block);
            } while (FLAC__metadata_simple_iterator_next(it));
        }
        FLAC__metadata_simple_iterator_delete(it);
    }
}

// ── Directory walk ───────────────────────────────────────────────────────────

// The shared shape of every scan below: walk `root`, skip hidden directories,
// and hand every .flac/.wav/.mp3 file to `fn` with the size and mtime the walk
// already learned.
//
// It goes through arc::fs::walk() rather than std::filesystem directly, and
// that is not a cosmetic swap. The two-argument recursive_directory_iterator
// this used to build THROWS on an unreadable directory — both at construction
// and from operator++ — and the caller is a detached scan thread with no
// try/catch anywhere above it. A permission change, a card pulled mid-scan or
// a folder deleted underneath it took the whole process down. arc::fs::walk
// counts such a directory and steps over it.
//
// Passing size and mtime through is the other half. The walk already stat'ed
// every entry, and the parsers used to stat each file a SECOND time to fill
// Track::fileSize/fileMtime. Beyond the wasted syscall, the two answers had to
// agree exactly or the incremental scan would compare a walk-derived mtime
// against a parser-derived one, never match, and re-parse the whole library on
// every launch — a silent regression that looks like the cache simply not
// working. One source, one value.
enum class AudioKind { Flac, Wav, Mp3 };

static bool audioKindForExt(const std::string& lowerExt, AudioKind& kind) {
    if (lowerExt == ".flac")      kind = AudioKind::Flac;
    else if (lowerExt == ".wav")  kind = AudioKind::Wav;
    else if (lowerExt == ".mp3")  kind = AudioKind::Mp3;
    else return false;
    return true;
}

static Track quickParse(AudioKind kind, const std::string& path, int64_t size,
                        int64_t mtime) {
    switch (kind) {
        case AudioKind::Flac: return quickParseFLAC(path, size, mtime);
        case AudioKind::Mp3:  return quickParseMP3(path, size, mtime);
        case AudioKind::Wav:  break;
    }
    return quickParseWAV(path, size, mtime);
}

template <typename Fn>
static void forEachAudioFile(const std::string& root, Fn&& fn) {
    arc::fs::WalkOptions opts;
    opts.wantFileStats = true;   // the incremental compare is the whole point
    opts.skipHiddenDirs = true;  // e.g. a sibling .streamer/
    opts.reportDirs = false;

    auto result = arc::fs::walk(root, opts, [&](const arc::fs::Entry& e) {
        std::string ext = fs::u8path(e.path).extension().u8string();
        lowerAscii(ext);
        AudioKind kind;
        if (audioKindForExt(ext, kind))
            fn(e.path, kind, e.size, e.mtime);
        return arc::fs::WalkAction::Continue;
    });

    if (!result.ok()) {
        printf("[Scan][ERROR] %s\n", result.error().message.c_str());
        fflush(stdout);
    } else if (result.value().errors > 0) {
        // Not fatal, and not silent either: a scan that quietly skipped part of
        // the library is the kind of wrong that gets blamed on the library.
        printf("[Scan] %llu director%s could not be read under %s\n",
               (unsigned long long)result.value().errors,
               result.value().errors == 1 ? "y" : "ies", root.c_str());
        fflush(stdout);
    }
}

// ── Full scan (original interface, kept for compatibility) ───────────────────

// One file to parse. The extension is a bool rather than a second std::string
// per file — it only ever answers "FLAC or WAV", and the walk has already
// narrowed it to those two.
struct PendingParse {
    std::string path;
    AudioKind kind;
    int64_t size;    // from the walk — never re-stat'ed, see forEachAudioFile
    int64_t mtime;
};

// Parses `files` across every core and returns the tracks in no particular
// order (the caller regroups by folder anyway).
//
// Shared by both scans on purpose. It used to exist only inside
// scanLibraryParallel, so the incremental scan parsed its changed files one at
// a time on the scan thread — which mattered most in exactly the case it was
// built for, a handful of new albums dropped into a large library.
static std::vector<Track> parseTracksParallel(const std::vector<PendingParse>& files) {
    std::vector<Track> out;
    if (files.empty()) return out;

    unsigned numThreads = std::thread::hardware_concurrency();
    if (numThreads == 0) numThreads = 4;

    std::vector<std::future<std::vector<Track>>> futures;
    const size_t chunkSize = (files.size() + numThreads - 1) / numThreads;

    for (unsigned i = 0; i < numThreads; i++) {
        const size_t start = i * chunkSize;
        const size_t end   = std::min(start + chunkSize, files.size());
        if (start >= files.size()) break;

        futures.push_back(std::async(std::launch::async, [&files, start, end]() {
            std::vector<Track> tracks;
            tracks.reserve(end - start);
            for (size_t j = start; j < end; j++) {
                Track t = quickParse(files[j].kind, files[j].path,
                                     files[j].size, files[j].mtime);
                // A file that could not be OPENED is not a track.
                //
                // Both parsers build the Track first — path, and a title from
                // the stem — and only then try the file, so a failure to open
                // it falls straight through to a return with sampleRate,
                // channels, bitDepth and durationMs all still zero. Admitting
                // that put a row in the library that looks like music, lists
                // as its filename with no duration, and dead-ends in
                // Decoder::open when it is tapped.
                //
                // It is not hypothetical on a phone: MediaStore answers over
                // Binder and will happily name a file this process cannot open
                // — a storage grant that landed after the process was forked,
                // a card pulled, a path rewritten under us. Every one of those
                // produces exactly this shape.
                //
                // Keyed on sampleRate because it is the one field neither
                // parser can leave zero on success: a stream with no sample
                // rate is not decodable by anything downstream either.
                if (t.sampleRate <= 0) {
                    fprintf(stderr, "[Scan][WARN] unreadable, skipping: %s\n",
                            files[j].path.c_str());
                    continue;
                }
                tracks.push_back(std::move(t));
            }
            return tracks;
        }));
    }

    out.reserve(files.size());
    for (auto& f : futures) {
        auto tracks = f.get();
        for (auto& t : tracks) out.push_back(std::move(t));
    }
    return out;
}

std::vector<Album> scanLibrary(const std::string& rootPath) {
    const fs::path root = fs::u8path(rootPath);
    if (!fs::exists(root)) return {};

    std::map<std::string, std::vector<Track>> byFolder;
    forEachAudioFile(rootPath, [&](const std::string& filePath, AudioKind kind,
                                   int64_t size, int64_t mtime) {
        const std::string folder = fs::u8path(filePath).parent_path().u8string();
        byFolder[folder].push_back(quickParse(kind, filePath, size, mtime));
    });

    return buildAlbums(byFolder, rootPath);
}

// Groups everything gathered by an incremental scan into albums. Shared by the
// two candidate sources below so they cannot drift in how they assemble a
// result — only in how they decide what to open.
static IncrementalScanResult finishScan(const std::string& rootPath,
                                        IncrementalScanResult& result,
                                        std::vector<Track>& reused,
                                        std::vector<PendingParse>& pending) {
    std::map<std::string, std::vector<Track>> byFolder;
    for (auto& t : reused) {
        std::string folder = fs::u8path(t.filePath).parent_path().u8string();
        byFolder[folder].push_back(std::move(t));
    }
    for (auto& t : parseTracksParallel(pending)) {
        std::string folder = fs::u8path(t.filePath).parent_path().u8string();
        byFolder[folder].push_back(std::move(t));
    }
    result.albums = buildAlbums(byFolder, rootPath);
    return std::move(result);
}

// Fills `reused` and `pending` from the platform's media catalogue.
//
// Returns false when there is nothing usable to be had — no backend installed
// (every desktop build), a refused query, or an index that knows of no file
// under this root — and the caller then walks the tree. Returning false is a
// normal outcome, not a failure: the walk is the floor this whole design rests
// on, and it is why an unindexed folder is merely slower rather than invisible.
//
// A NOTE ON mtime, which is the subtle part. Track::fileMtime is an opaque
// change token, compared only against a value the same device wrote earlier —
// library.h says so. The walk fills it with std::filesystem's tick count and
// this fills it with MediaStore's unix seconds, and the two are NOT
// interchangeable. That is safe because a device uses one source or the other,
// not both. The one case where they meet is a device that had the index and
// then loses it (the storage grant revoked, say): every token then mismatches
// and the library is re-parsed once, after which it is stable again. That is
// the correct outcome, and it costs a single slow scan rather than silence.
static bool indexCandidates(const std::string& rootPath,
                            const std::map<std::string, Track>& cached,
                            IncrementalScanResult& result,
                            std::vector<Track>& reused,
                            std::vector<PendingParse>& pending) {
    if (!arc::fs::MediaIndex::available()) return false;

    auto answer = arc::fs::MediaIndex::query(rootPath);
    if (!answer.ok()) {
        printf("[Scan] media index unavailable (%s) -- walking instead\n",
               answer.error().message.c_str());
        fflush(stdout);
        return false;
    }
    const std::vector<arc::fs::MediaRecord>& records = answer.value();
    if (records.empty()) {
        printf("[Scan] media index knows nothing under %s -- walking instead\n",
               rootPath.c_str());
        fflush(stdout);
        return false;
    }

    for (const arc::fs::MediaRecord& r : records) {
        std::string ext = fs::u8path(r.path).extension().u8string();
        lowerAscii(ext);
        AudioKind kind;
        if (!audioKindForExt(ext, kind)) continue;   // the ones the parsers handle

        const auto it = cached.find(r.path);
        if (it != cached.end() && r.size == it->second.fileSize &&
            r.mtimeUnix == it->second.fileMtime) {
            result.filesSkipped++;
            reused.push_back(it->second);
            continue;
        }

        // The index gave the tags for free; what it cannot give is sample rate,
        // channel count and bit depth, and this app colours a release by them.
        // So the file is still opened — but only this one, and only because it
        // is new or changed.
        result.filesScanned++;
        pending.push_back({r.path, kind, r.size, r.mtimeUnix});
    }

    printf("[Scan] media index: %zu rows under %s\n", records.size(),
           rootPath.c_str());
    fflush(stdout);
    return true;
}

// ── Incremental scan ─────────────────────────────────────────────────────────

// Returns the WHOLE library under `rootPath`, having opened only the files
// whose size or mtime no longer match what `cached` says.
//
// The "whole" is the part that changed. This used to emit only the albums it
// had re-parsed, which is a partial view of the library and therefore unusable
// on its own — so the caller ran a full scanLibraryParallel() straight
// afterwards and threw the incremental result away, which meant every launch
// walked each root TWICE and re-opened and re-parsed every file regardless.
// The skip counter went up and nothing was saved by it.
//
// An unchanged file now contributes the Track the database already holds. That
// is the entire point: the metadata in a file that has not been touched cannot
// have changed either, and re-deriving it costs one open, one seek and a
// metadata-block parse per track — over Android's FUSE mount, the dominant
// cost of a scan.
IncrementalScanResult scanLibraryIncremental(
    const std::string& rootPath,
    const std::map<std::string, Track>& cached)
{
    IncrementalScanResult result;
    const fs::path root = fs::u8path(rootPath);
    if (!fs::exists(root)) return result;

    // Split the walk into "reuse" and "re-parse" before parsing anything, so
    // the re-parse can go wide. A first scan (empty cache) lands entirely in
    // the second list, which makes this the full parallel scan as well.
    std::vector<Track> reused;
    std::vector<PendingParse> pending;

    // Ask the platform's own catalogue first, where there is one. On Android
    // that is MediaStore: one query for the whole library instead of a readdir
    // and a stat per entry through FUSE. It answers with the tags too, which is
    // why a file it knows about and the cache does not still costs only the
    // open needed for sample rate and bit depth — no media index reports those.
    //
    // Anything other than a populated answer falls through to the walk below:
    // no backend (every desktop), a refused query (the storage grant not in
    // hand yet), or an empty result (a root the system scanner never indexed —
    // a .nomedia file, or files copied over MTP moments ago). The walk is
    // always the floor, and is what makes those three cases survivable rather
    // than each needing its own recovery.
    if (indexCandidates(rootPath, cached, result, reused, pending))
        return finishScan(rootPath, result, reused, pending);

    forEachAudioFile(rootPath, [&](const std::string& filePath, AudioKind kind,
                                   int64_t size, int64_t mtime) {
        // The walk already stat'ed this entry, so the "has it changed?" test
        // costs nothing beyond a map lookup. It used to stat a second time here.
        const auto it = cached.find(filePath);
        if (it != cached.end() && size == it->second.fileSize &&
            mtime == it->second.fileMtime) {
            result.filesSkipped++;
            reused.push_back(it->second);
            return;
        }

        result.filesScanned++;
        pending.push_back({filePath, kind, size, mtime});
    });

    return finishScan(rootPath, result, reused, pending);
}

// ── Parallel scan ────────────────────────────────────────────────────────────

std::vector<Album> scanLibraryParallel(const std::string& rootPath) {
    const fs::path root = fs::u8path(rootPath);
    if (!fs::exists(root)) return {};

    // Collect all audio file paths first, then fan the parsing out.
    std::vector<PendingParse> files;
    forEachAudioFile(rootPath, [&](const std::string& path, AudioKind kind,
                                   int64_t size, int64_t mtime) {
        files.push_back({path, kind, size, mtime});
    });

    std::map<std::string, std::vector<Track>> byFolder;
    for (auto& t : parseTracksParallel(files)) {
        std::string folder = fs::u8path(t.filePath).parent_path().u8string();
        byFolder[folder].push_back(std::move(t));
    }

    return buildAlbums(byFolder, rootPath);
}

// ── Stale file cleanup ───────────────────────────────────────────────────────

void purgeStaleFiles(std::vector<Album>& albums, int& removedCount) {
    removedCount = 0;
    for (auto& album : albums) {
        auto it = std::remove_if(album.tracks.begin(), album.tracks.end(),
            [&](const Track& t) {
                if (!fs::exists(fs::u8path(t.filePath))) { removedCount++; return true; }
                return false;
            });
        album.tracks.erase(it, album.tracks.end());
    }
    // Remove empty albums
    albums.erase(
        std::remove_if(albums.begin(), albums.end(),
            [](const Album& a) { return a.tracks.empty(); }),
        albums.end());
}

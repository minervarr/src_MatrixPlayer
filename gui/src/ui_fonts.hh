#pragma once
#include <string>

// The UI type family, in ONE place.
//
// PlayerWindow and ArtWindow each build their own RasterFont, and both must
// agree on every path — they used to carry duplicated string literals (and
// ArtWindow kept a third copy for its Windows branch), which is exactly how
// such things drift apart.
namespace ui_fonts {

// New Computer Modern — the same Computer Modern lineage as the Latin Modern
// faces this replaced, and already the source of the Greek/Cyrillic fallback
// coverage (see bakeFallbackGlyphs), so base text and fallback text are now
// one consistent design instead of two near-identical ones.
inline const char* regular() { return "fonts/newcomputermodern/NewCM10-Regular.otf"; }
inline const char* bold()    { return "fonts/newcomputermodern/NewCM10-Bold.otf"; }
inline const char* italic()  { return "fonts/newcomputermodern/NewCM10-Italic.otf"; }
// Repurposes the unused Math style slot for a monospace face (numeric readouts
// that must not jitter as digits change) — this app never renders math.
inline const char* mono()    { return "fonts/newcomputermodern/NewCMMono10-Regular.otf"; }

// The icon font as a FILE, for icon_preview and other tooling. The shipped
// player compiles the same bytes into the binary through ui_icons.gen.h, so a
// package that omits this file cannot leave the UI without icons.
inline const char* icons()   { return "fonts/icons/matrix-icons.otf"; }

// The suffix of the on-disk atlas caches that EARLIER versions of the app wrote
// (distance-field atlases, ~45 MB each). The current per-size raster atlas has
// no disk cache, so nothing writes these now; pruneStaleCaches() only SWEEPS
// them, once, from stateDir(). Deliberately just the suffix, not a prefix: it
// also catches caches written under the oldest naming. Nothing else written
// there uses this extension. Keep it as long as such files may still exist.
inline const char* legacyCacheSuffix() { return ".msdf.cache"; }

}  // namespace ui_fonts

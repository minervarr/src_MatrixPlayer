#pragma once
// Which codec hides behind A2DP's "vendor" codec id (0xFF).
//
// BlueZ reports LDAC, aptX and aptX HD all as codec 0xFF. They are told apart by
// the first six bytes of the transport's Configuration blob: a 32-bit vendor id
// then a 16-bit vendor codec id, both little endian (A2DP 1.3, section 4.7).
// Pure and header-only so a test can pin it without BlueZ.
#include <cstddef>
#include <cstdint>

namespace a2dpvendor {

enum class Vendor { Unknown, Ldac, AptX, AptXHd };

inline Vendor classify(const uint8_t* cfg, size_t n) {
    if (!cfg || n < 6) return Vendor::Unknown;
    const uint32_t vendor = uint32_t(cfg[0]) | uint32_t(cfg[1]) << 8 | uint32_t(cfg[2]) << 16 | uint32_t(cfg[3]) << 24;
    const uint16_t codec = uint16_t(cfg[4] | cfg[5] << 8);
    if (vendor == 0x0000012D && codec == 0x00AA) return Vendor::Ldac;     // Sony
    if (vendor == 0x0000004F && codec == 0x0001) return Vendor::AptX;     // Qualcomm
    if (vendor == 0x000000D7 && codec == 0x0024) return Vendor::AptXHd;   // Qualcomm
    return Vendor::Unknown;
}

}  // namespace a2dpvendor

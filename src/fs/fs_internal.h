// Gemeinsame Hilfen der Dateisystem-Leser (nur intern).
#pragma once

#include <cstring>

#include "catalog.h"

namespace fsr {

inline std::uint16_t U16(const std::uint8_t* p) { return static_cast<std::uint16_t>(p[0] | (p[1] << 8)); }
inline std::uint32_t U32(const std::uint8_t* p) {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}
inline std::uint64_t U64(const std::uint8_t* p) {
    return static_cast<std::uint64_t>(U32(p)) | (static_cast<std::uint64_t>(U32(p + 4)) << 32);
}

enum class FsType { Unknown, Fat, ExFat, Ntfs, BitLocker, Apfs, HfsPlus };

inline std::uint16_t BE16(const std::uint8_t* p) { return static_cast<std::uint16_t>((p[0] << 8) | p[1]); }
inline std::uint32_t BE32(const std::uint8_t* p) {
    return (static_cast<std::uint32_t>(p[0]) << 24) | (static_cast<std::uint32_t>(p[1]) << 16) |
           (static_cast<std::uint32_t>(p[2]) << 8) | p[3];
}
inline std::uint64_t BE64(const std::uint8_t* p) {
    return (static_cast<std::uint64_t>(BE32(p)) << 32) | BE32(p + 4);
}


// Erkennt ein Dateisystem am Bootsektor (512 Byte). volBytes = Größe laut Bootsektor.
FsType DetectFs(const std::uint8_t* sector, i64* volBytes);

// Fügt eine Extent-Liste zusammen (benachbarte Stücke verschmelzen)
void AddExtent(std::vector<Extent>& ex, i64 fileOff, i64 diskOff, i64 len);

// Die Leser hängen ihre Einträge unter 'root' in den Katalog.
// volOffset = Startposition des Dateisystems auf dem Datenträger (für absolute Extents).
bool ScanFat(Source& disk, i64 volOffset, i64 volSize, Catalog& cat, std::int32_t root, const ScanProgress& progress);
bool ScanExFat(Source& disk, i64 volOffset, i64 volSize, Catalog& cat, std::int32_t root, const ScanProgress& progress);
bool ScanNtfs(Source& disk, i64 volOffset, i64 volSize, Catalog& cat, std::int32_t root, const ScanProgress& progress);
bool ScanApfs(Source& disk, i64 volOffset, i64 volSize, Catalog& cat, std::int32_t root, const ScanProgress& progress);
bool ScanHfsPlus(Source& disk, i64 volOffset, i64 volSize, Catalog& cat, std::int32_t root, const ScanProgress& progress);

// Zählt gefundene Einträge und meldet Fortschritt höchstens alle ~200 Einträge.
class ProgressTicker {
public:
    ProgressTicker(const ScanProgress& p, Catalog& c) : p_(p), c_(c) {}
    bool tick(const std::string& status, bool force = false) {
        if (!p_) return true;
        if (!force && ++n_ % 200 != 0) return true;
        return p_(status, c_.fileCount());
    }

private:
    const ScanProgress& p_;
    Catalog& c_;
    std::size_t n_ = 0;
};

// Prüft, ob ein Bereich laut Belegungs-Bitmap frei ist (für gelöschte Dateien)
struct ClusterBitmap {
    std::vector<std::uint8_t> bits;
    bool valid = false;
    bool used(std::uint64_t cluster) const {
        std::uint64_t byte = cluster / 8;
        return byte < bits.size() && (bits[byte] >> (cluster % 8)) & 1;
    }
};

}  // namespace fsr

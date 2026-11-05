// FAT12/16/32: Ordner, lange Dateinamen, gelöschte Einträge.
#include <algorithm>
#include <array>
#include <deque>
#include <set>

#include "fs_internal.h"

namespace fsr {

namespace {

// Codepage 437/850 (obere Hälfte) für alte 8.3-Namen
const std::uint16_t kCp437[128] = {
    0x00C7, 0x00FC, 0x00E9, 0x00E2, 0x00E4, 0x00E0, 0x00E5, 0x00E7, 0x00EA, 0x00EB, 0x00E8, 0x00EF, 0x00EE, 0x00EC, 0x00C4, 0x00C5,
    0x00C9, 0x00E6, 0x00C6, 0x00F4, 0x00F6, 0x00F2, 0x00FB, 0x00F9, 0x00FF, 0x00D6, 0x00DC, 0x00A2, 0x00A3, 0x00A5, 0x20A7, 0x0192,
    0x00E1, 0x00ED, 0x00F3, 0x00FA, 0x00F1, 0x00D1, 0x00AA, 0x00BA, 0x00BF, 0x2310, 0x00AC, 0x00BD, 0x00BC, 0x00A1, 0x00AB, 0x00BB,
    0x2591, 0x2592, 0x2593, 0x2502, 0x2524, 0x2561, 0x2562, 0x2556, 0x2555, 0x2563, 0x2551, 0x2557, 0x255D, 0x255C, 0x255B, 0x2510,
    0x2514, 0x2534, 0x252C, 0x251C, 0x2500, 0x253C, 0x255E, 0x255F, 0x255A, 0x2554, 0x2569, 0x2566, 0x2560, 0x2550, 0x256C, 0x2567,
    0x2568, 0x2564, 0x2565, 0x2559, 0x2558, 0x2552, 0x2553, 0x256B, 0x256A, 0x2518, 0x250C, 0x2588, 0x2584, 0x258C, 0x2590, 0x2580,
    0x03B1, 0x00DF, 0x0393, 0x03C0, 0x03A3, 0x03C3, 0x00B5, 0x03C4, 0x03A6, 0x0398, 0x03A9, 0x03B4, 0x221E, 0x03C6, 0x03B5, 0x2229,
    0x2261, 0x00B1, 0x2265, 0x2264, 0x2320, 0x2321, 0x00F7, 0x2248, 0x00B0, 0x2219, 0x00B7, 0x221A, 0x207F, 0x00B2, 0x25A0, 0x00A0};

std::string OemToUtf8(const std::uint8_t* s, std::size_t n, bool lower) {
    std::vector<std::uint16_t> w;
    for (std::size_t i = 0; i < n; ++i) {
        std::uint8_t c = s[i];
        std::uint16_t u = c < 0x80 ? c : kCp437[c - 0x80];
        if (lower && u >= 'A' && u <= 'Z') u = static_cast<std::uint16_t>(u + 32);
        w.push_back(u);
    }
    return Utf16ToUtf8(w.data(), w.size());
}

std::uint8_t ShortChecksum(const std::uint8_t* name11) {
    std::uint8_t sum = 0;
    for (int i = 0; i < 11; ++i) sum = static_cast<std::uint8_t>(((sum & 1) << 7) + (sum >> 1) + name11[i]);
    return sum;
}

class FatVolume {
public:
    FatVolume(Source& disk, i64 volOff, Catalog& cat, std::int32_t root, const ScanProgress& p)
        : disk_(disk), volOff_(volOff), cat_(cat), root_(root), tick_(p, cat) {}

    bool scan();

private:
    struct Pending {
        std::uint32_t cluster;
        std::int32_t node;
        bool deleted;
        bool fixedRoot;
    };

    i64 clusterPos(std::uint32_t c) const {
        return volOff_ + (firstDataSector_ + static_cast<i64>(c - 2) * spc_) * bps_;
    }
    bool validCluster(std::uint32_t c) const { return c >= 2 && c < clusterCount_ + 2; }
    std::uint32_t next(std::uint32_t c) const { return c < fat_.size() ? fat_[c] : 0; }
    bool isEnd(std::uint32_t v) const { return v >= eoc_; }
    bool loadFat();
    void readDir(const Pending& d, std::deque<Pending>& queue);
    void fileExtents(Node& n, std::uint32_t first, bool deleted, bool isDir);

    Source& disk_;
    i64 volOff_;
    Catalog& cat_;
    std::int32_t root_;
    ProgressTicker tick_;

    int bits_ = 32;
    i64 bps_ = 512, spc_ = 1, rsvd_ = 0, nfats_ = 2, fatSz_ = 0, rootEnt_ = 0, firstDataSector_ = 0, rootDirSector_ = 0;
    std::uint32_t clusterCount_ = 0, rootClus_ = 0, eoc_ = 0x0FFFFFF8, badMark_ = 0x0FFFFFF7;
    i64 clusterSize_ = 512;
    std::vector<std::uint32_t> fat_;
    std::set<std::uint32_t> visitedDirs_;
    std::size_t fatBadSectors_ = 0;
    std::vector<std::size_t> badFatSectors_;  // Byte-Positionen unlesbarer FAT-Sektoren
    std::vector<std::uint8_t> entryBad_;      // 1 = FAT-Eintrag unlesbar
};

bool FatVolume::loadFat() {
    std::vector<std::uint8_t> raw(static_cast<std::size_t>(fatSz_ * bps_));
    const i64 fat1 = volOff_ + rsvd_ * bps_;
    const std::size_t chunk = 256 * 1024;
    std::vector<std::uint8_t> alt(static_cast<std::size_t>(bps_));
    for (std::size_t pos = 0; pos < raw.size(); pos += chunk) {
        std::size_t len = std::min(chunk, raw.size() - pos);
        if (disk_.read(fat1 + static_cast<i64>(pos), raw.data() + pos, len) == 0) continue;
        // defekte Sektoren aus der zweiten FAT-Kopie ersetzen
        for (std::size_t s = pos; s < pos + len; s += static_cast<std::size_t>(bps_)) {
            std::uint8_t* sec = raw.data() + s;
            if (disk_.read(fat1 + static_cast<i64>(s), sec, static_cast<std::size_t>(bps_)) == 0) continue;
            bool fixed = false;
            for (i64 copy = 1; copy < nfats_ && !fixed; ++copy) {
                if (disk_.read(fat1 + copy * fatSz_ * bps_ + static_cast<i64>(s), alt.data(), alt.size()) == 0) {
                    std::memcpy(sec, alt.data(), alt.size());
                    fixed = true;
                }
            }
            if (!fixed) {
                ++fatBadSectors_;
                badFatSectors_.push_back(s);
            }
        }
        if (!tick_.tick("Lese Dateizuordnungstabelle ...")) return false;
    }
    std::size_t entries = std::min<std::size_t>(clusterCount_ + 2, bits_ == 12 ? raw.size() * 2 / 3 : raw.size() * 8 / bits_);
    fat_.resize(entries);
    for (std::size_t c = 0; c < entries; ++c) {
        if (bits_ == 32) {
            fat_[c] = U32(&raw[c * 4]) & 0x0FFFFFFF;
        } else if (bits_ == 16) {
            fat_[c] = U16(&raw[c * 2]);
        } else {
            std::size_t o = c + c / 2;
            if (o + 1 >= raw.size()) break;
            std::uint16_t v = U16(&raw[o]);
            fat_[c] = (c & 1) ? (v >> 4) : (v & 0x0FFF);
        }
    }
    entryBad_.assign(fat_.size(), 0);
    for (std::size_t bsPos : badFatSectors_) {
        std::size_t from = bits_ == 12 ? bsPos * 2 / 3 : bsPos * 8 / bits_;
        std::size_t to = bits_ == 12 ? (bsPos + static_cast<std::size_t>(bps_)) * 2 / 3 + 1
                                     : (bsPos + static_cast<std::size_t>(bps_)) * 8 / bits_;
        for (std::size_t e = from; e < to && e < entryBad_.size(); ++e) entryBad_[e] = 1;
    }
    if (fatBadSectors_)
        cat_.notes.push_back("FAT: " + std::to_string(fatBadSectors_) + " Sektor(en) der Zuordnungstabelle unlesbar.");
    return true;
}

void FatVolume::fileExtents(Node& n, std::uint32_t first, bool deleted, bool isDir) {
    if (!validCluster(first)) {
        if (n.size > 0) n.flags |= NodeTruncated;
        return;
    }
    i64 need = isDir ? i64(1) << 40 : (n.size + clusterSize_ - 1) / clusterSize_;
    if (deleted) {
        // Kette ist gelöscht: zusammenhängende Ablage annehmen (bei Fotos/Videos meist richtig)
        n.flags |= NodeGuessed;
        for (i64 i = 0; i < need; ++i) {
            std::uint32_t c = first + static_cast<std::uint32_t>(i);
            if (!validCluster(c)) {
                n.flags |= NodeTruncated;
                break;
            }
            if (next(c) != 0) n.flags |= NodeOverwritten;
            AddExtent(n.extents, i * clusterSize_, clusterPos(c), clusterSize_);
        }
        return;
    }
    std::uint32_t c = first;
    i64 i = 0;
    std::set<std::uint32_t> seen;
    for (; i < need && validCluster(c); ++i) {
        AddExtent(n.extents, i * clusterSize_, clusterPos(c), clusterSize_);
        std::uint32_t nx = next(c);
        if (isEnd(nx) || nx == badMark_) {
            ++i;
            break;
        }
        if (isDir && c < entryBad_.size() && entryBad_[c] && (nx == 0 || !validCluster(nx)) && i < 16 &&
            validCluster(c + 1)) {
            // Ordner, dessen FAT-Eintrag unlesbar ist: die folgenden Cluster mitlesen (Ende-Markierung stoppt)
            n.flags |= NodeGuessed | NodeMetaDamaged;
            c = c + 1;
            continue;
        }
        if (nx == 0 || !validCluster(nx) || (isDir && !seen.insert(nx).second)) {
            // Kette kaputt: zusammenhängend weiter annehmen
            if (!isDir && i + 1 < need) {
                n.flags |= NodeGuessed | NodeMetaDamaged;
                for (i64 k = i + 1; k < need && validCluster(c + static_cast<std::uint32_t>(k - i)); ++k)
                    AddExtent(n.extents, k * clusterSize_, clusterPos(c + static_cast<std::uint32_t>(k - i)), clusterSize_);
                return;
            }
            ++i;
            break;
        }
        c = nx;
    }
    if (!isDir && i < need) n.flags |= NodeTruncated;
}

void FatVolume::readDir(const Pending& d, std::deque<Pending>& queue) {
    std::vector<std::uint8_t> data;
    if (d.fixedRoot) {
        data.resize(static_cast<std::size_t>(rootEnt_ * 32));
        if (disk_.read(volOff_ + rootDirSector_ * bps_, data.data(), data.size()))
            cat_.nodes[static_cast<std::size_t>(d.node)].flags |= NodeMetaDamaged;
    } else {
        Node tmp;
        fileExtents(tmp, d.cluster, d.deleted, !d.deleted);
        if (d.deleted) {
            tmp.extents.clear();
            // gelöschter Ordner: nur so lange lesen, wie Einträge folgen (max. 64 Cluster)
            for (int k = 0; k < 64 && validCluster(d.cluster + k); ++k)
                AddExtent(tmp.extents, k * clusterSize_, clusterPos(d.cluster + k), clusterSize_);
        }
        i64 total = 0;
        for (auto& e : tmp.extents) total += e.length;
        total = std::min<i64>(total, 64 << 20);
        data.resize(static_cast<std::size_t>(total));
        for (auto& e : tmp.extents) {
            if (e.fileOffset >= total) break;
            std::size_t len = static_cast<std::size_t>(std::min(e.length, total - e.fileOffset));
            if (disk_.read(e.diskOffset, data.data() + e.fileOffset, len))
                cat_.nodes[static_cast<std::size_t>(d.node)].flags |= NodeMetaDamaged;
        }
        if (d.deleted) {
            // muss mit "." beginnen, sonst ist der Inhalt längst überschrieben
            if (data.size() < 64 || std::memcmp(data.data(), ".          ", 11) != 0 || !(data[11] & 0x10)) return;
        }
    }

    std::vector<std::array<std::uint16_t, 13>> lfn;
    std::uint8_t lfnSum = 0;
    for (std::size_t off = 0; off + 32 <= data.size(); off += 32) {
        const std::uint8_t* e = &data[off];
        if (e[0] == 0x00) break;  // Ende des Ordners
        bool deleted = e[0] == 0xE5 || d.deleted;
        std::uint8_t attr = e[11];
        if (attr == 0x0F) {  // langer Dateiname
            if (!(e[0] == 0xE5) && (e[0] & 0x40)) lfn.clear();
            std::array<std::uint16_t, 13> part{};
            int k = 0;
            for (int i = 0; i < 5; ++i) part[k++] = U16(e + 1 + 2 * i);
            for (int i = 0; i < 6; ++i) part[k++] = U16(e + 14 + 2 * i);
            for (int i = 0; i < 2; ++i) part[k++] = U16(e + 28 + 2 * i);
            lfn.push_back(part);
            lfnSum = e[13];
            continue;
        }
        if (attr & 0x08) {  // Volume-Label
            if (d.node == root_ && e[0] != 0xE5 && !(attr & 0x10)) {
                std::string label = OemToUtf8(e, 11, false);
                while (!label.empty() && label.back() == ' ') label.pop_back();
                if (!label.empty()) cat_.nodes[static_cast<std::size_t>(root_)].name += " \xE2\x80\x9E" + label + "\xE2\x80\x9C";
            }
            lfn.clear();
            continue;
        }
        if (e[0] == '.' && (e[1] == ' ' || (e[1] == '.' && e[2] == ' '))) {
            lfn.clear();
            continue;
        }
        if (attr & 0xC0) {
            lfn.clear();
            continue;
        }
        // Namen bilden
        std::uint8_t sn[11];
        std::memcpy(sn, e, 11);
        if (sn[0] == 0x05) sn[0] = 0xE5;
        bool plausible = true;
        for (int i = (e[0] == 0xE5 ? 1 : 0); i < 11; ++i)
            if (sn[i] < 0x20 || sn[i] == '"' || sn[i] == '*' || sn[i] == '/' || sn[i] == ':' || sn[i] == '<' ||
                sn[i] == '>' || sn[i] == '?' || sn[i] == '\\' || sn[i] == '|')
                plausible = false;
        if (!plausible) {
            lfn.clear();
            continue;
        }
        std::string name;
        if (!lfn.empty() && (deleted || ShortChecksum(sn) == lfnSum)) {
            std::vector<std::uint16_t> w;
            for (auto it = lfn.rbegin(); it != lfn.rend(); ++it)
                for (std::uint16_t ch : *it) {
                    if (ch == 0 || ch == 0xFFFF) goto done;
                    w.push_back(ch);
                }
        done:
            // bei gelöschten Einträgen ist die Reihenfolge nicht garantiert -> nur bei vernünftigem Ergebnis
            name = Utf16ToUtf8(w.data(), w.size());
        }
        lfn.clear();
        if (name.empty()) {
            if (e[0] == 0xE5) sn[0] = '_';
            std::string base = OemToUtf8(sn, 8, (e[12] & 0x08) != 0);
            std::string ext = OemToUtf8(sn + 8, 3, (e[12] & 0x10) != 0);
            while (!base.empty() && base.back() == ' ') base.pop_back();
            while (!ext.empty() && ext.back() == ' ') ext.pop_back();
            name = ext.empty() ? base : base + "." + ext;
        }
        if (name.empty()) continue;

        Node n;
        n.name = name;
        n.parent = d.node;
        bool isDir = (attr & 0x10) != 0;
        if (isDir) n.flags |= NodeDir;
        if (deleted) n.flags |= NodeDeleted;
        if (attr & 0x02) n.flags |= NodeHidden;
        if (attr & 0x04) n.flags |= NodeSystem;
        n.size = isDir ? 0 : U32(e + 28);
        n.modified = DosTimeToFileTime(U16(e + 24), U16(e + 22));
        n.created = DosTimeToFileTime(U16(e + 16), U16(e + 14), e[13] * 10);
        n.accessed = DosTimeToFileTime(U16(e + 18), 0);
        std::uint32_t first = (bits_ == 32 ? (static_cast<std::uint32_t>(U16(e + 20)) << 16) : 0) | U16(e + 26);
        if (!isDir) fileExtents(n, first, deleted, false);
        std::int32_t idx = cat_.add(std::move(n));
        if (isDir && validCluster(first) && visitedDirs_.insert(first).second)
            queue.push_back(Pending{first, idx, deleted, false});
        if (!tick_.tick("Lese Ordner ...")) return;
    }
}

bool FatVolume::scan() {
    std::vector<std::uint8_t> bs(4096);
    disk_.read(volOff_, bs.data(), bs.size());
    bps_ = U16(&bs[11]);
    spc_ = bs[13];
    rsvd_ = U16(&bs[14]);
    nfats_ = bs[16];
    rootEnt_ = U16(&bs[17]);
    i64 totSec = U16(&bs[19]) ? U16(&bs[19]) : U32(&bs[32]);
    fatSz_ = U16(&bs[22]) ? U16(&bs[22]) : U32(&bs[36]);
    i64 rootDirSectors = (rootEnt_ * 32 + bps_ - 1) / bps_;
    firstDataSector_ = rsvd_ + nfats_ * fatSz_ + rootDirSectors;
    rootDirSector_ = rsvd_ + nfats_ * fatSz_;
    if (totSec <= firstDataSector_ || spc_ == 0) {
        cat_.notes.push_back("FAT: Bootsektor unplausibel.");
        return true;
    }
    clusterCount_ = static_cast<std::uint32_t>((totSec - firstDataSector_) / spc_);
    clusterSize_ = bps_ * spc_;
    if (clusterCount_ < 4085) {
        bits_ = 12;
        eoc_ = 0xFF8;
        badMark_ = 0xFF7;
    } else if (clusterCount_ < 65525) {
        bits_ = 16;
        eoc_ = 0xFFF8;
        badMark_ = 0xFFF7;
    } else {
        bits_ = 32;
        rootClus_ = U32(&bs[44]);
    }
    std::string label = bits_ == 32 ? "FAT32" : (bits_ == 16 ? "FAT16" : "FAT12");
    auto& rn = cat_.nodes[static_cast<std::size_t>(root_)].name;
    std::size_t p = rn.find("(FAT,");
    if (p != std::string::npos) rn.replace(p, 5, "(" + label + ",");

    if (!loadFat()) return false;

    std::deque<Pending> queue;
    if (bits_ == 32) {
        visitedDirs_.insert(rootClus_);
        queue.push_back(Pending{rootClus_, root_, false, false});
    } else {
        queue.push_back(Pending{0, root_, false, true});
    }
    while (!queue.empty()) {
        Pending d = queue.front();
        queue.pop_front();
        readDir(d, queue);
        if (!tick_.tick("Lese Ordner ...", true)) return false;
    }
    return true;
}

}  // namespace

bool ScanFat(Source& disk, i64 volOffset, i64, Catalog& cat, std::int32_t root, const ScanProgress& progress) {
    FatVolume v(disk, volOffset, cat, root, progress);
    return v.scan();
}

}  // namespace fsr

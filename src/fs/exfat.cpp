// exFAT (SDXC-Karten, große USB-Sticks): Ordner, Namen, gelöschte Einträge.
#include <algorithm>
#include <deque>
#include <set>

#include "fs_internal.h"

namespace fsr {

namespace {

class ExFatVolume {
public:
    ExFatVolume(Source& disk, i64 volOff, Catalog& cat, std::int32_t root, const ScanProgress& p)
        : disk_(disk), volOff_(volOff), cat_(cat), root_(root), tick_(p, cat) {}
    bool scan();

private:
    struct Pending {
        std::uint32_t cluster;
        i64 length;
        bool noFatChain;
        std::int32_t node;
        bool deleted;
    };
    bool valid(std::uint32_t c) const { return c >= 2 && c < clusterCount_ + 2; }
    i64 pos(std::uint32_t c) const { return heap_ + static_cast<i64>(c - 2) * cs_; }
    // Lage einer Datei; deleted = gelöscht (FAT-Kette evtl. weg)
    void extents(Node& n, std::uint32_t first, i64 length, bool noFatChain, bool deleted, bool isDir = false);
    std::uint32_t findDirContinuation(std::uint32_t c);
    void claim(const Node& n);
    void readDir(const Pending& d, std::deque<Pending>& queue, std::size_t startOff = 0);
    bool searchDirs_ = false;                                   // 2. Durchgang: Ordnerstücke suchen
    std::vector<std::pair<Pending, std::size_t>> redo_;          // Ordner mit unterbrochener Kette

    Source& disk_;
    i64 volOff_;
    Catalog& cat_;
    std::int32_t root_;
    ProgressTicker tick_;
    i64 heap_ = 0, cs_ = 0;
    std::uint32_t clusterCount_ = 0;
    std::vector<std::uint32_t> fat_;
    std::vector<std::uint8_t> fatBad_;  // 1 = FAT-Eintrag stammt aus einem unlesbaren Sektor
    ClusterBitmap bitmap_;
    std::set<std::uint32_t> visited_;
    std::vector<std::uint8_t> claimed_;  // Cluster, die bekannten Dateien gehören
};

std::uint16_t SetChecksum(const std::uint8_t* set, std::size_t count, bool forceInUse);

// Sieht der Sektor wie Ordnerdaten aus (Eintragssätze mit gültigen Typen)?
bool LooksLikeDirData(const std::uint8_t* b, std::size_t len) {
    int valid = 0, named = 0;
    for (std::size_t o = 0; o + 32 <= len; o += 32) {
        std::uint8_t t = b[o];
        if (t == 0x00) {
            for (std::size_t k = o; k < len; ++k)
                if (b[k]) return false;
            break;
        }
        switch (t) {
        case 0x81: case 0x82: case 0x83: case 0xA0: case 0xA1: case 0xA2: break;
        case 0x85: case 0x05: {
            std::size_t sc = b[o + 1];
            if (sc < 2 || sc > 18) return false;
            if (o + 32 * (sc + 1) <= len && SetChecksum(b + o, sc + 1, t == 0x05) != U16(b + o + 2)) return false;
            ++named;
            break;
        }
        case 0xC0: case 0x40:
            if (b[o + 3] == 0) return false;
            ++named;
            break;
        case 0xC1: case 0x41:
            if (b[o + 1] != 0) return false;
            ++named;
            break;
        default: return false;
        }
        ++valid;
    }
    return valid >= 2 && named > 0;
}

void ExFatVolume::claim(const Node& n) {
    for (const Extent& e : n.extents) {
        if (e.diskOffset < heap_) continue;
        i64 c0 = (e.diskOffset - heap_) / cs_ + 2;
        for (i64 k = 0; k * cs_ < e.length; ++k)
            if (static_cast<std::size_t>(c0 + k) < claimed_.size()) claimed_[static_cast<std::size_t>(c0 + k)] = 1;
    }
}

// Zuordnungstabelle unlesbar: das nächste Stück eines Ordners anhand seines Aufbaus suchen
std::uint32_t ExFatVolume::findDirContinuation(std::uint32_t c) {
    std::uint8_t buf[512];
    int reads = 0;
    for (std::uint32_t x = c + 1; valid(x) && reads < 512; ++x) {
        if (bitmap_.valid && !bitmap_.used(x - 2)) continue;
        if (x < claimed_.size() && claimed_[x]) continue;
        if (visited_.count(x)) continue;  // Anfang eines anderen Ordners
        ++reads;
        if (disk_.read(pos(x), buf, sizeof buf)) continue;
        if (LooksLikeDirData(buf, sizeof buf)) return x;
    }
    return 0;
}

void ExFatVolume::extents(Node& n, std::uint32_t first, i64 length, bool noFatChain, bool deleted, bool isDir) {
    if (length <= 0) return;
    if (!valid(first)) {
        n.flags |= NodeTruncated;
        return;
    }
    i64 need = (length + cs_ - 1) / cs_;
    bool chainOk = false;
    if (!noFatChain) {
        // FAT-Kette folgen
        std::vector<Extent> ex;
        std::uint32_t c = first;
        i64 i = 0;
        for (; i < need && valid(c); ++i) {
            AddExtent(ex, i * cs_, pos(c), cs_);
            std::uint32_t nx = c < fat_.size() ? fat_[c] : 0;
            if (nx == 0xFFFFFFFF || nx == 0xFFFFFFF7) {
                ++i;
                break;
            }
            if (!valid(nx)) {
                if (c < fatBad_.size() && fatBad_[c] && valid(c + 1)) {
                    // Eintrag unlesbar: Dateien liegen meist am Stück; Ordner wachsen verstreut -> suchen
                    n.flags |= NodeGuessed | NodeMetaDamaged;
                    std::uint32_t nextC = isDir ? (searchDirs_ ? findDirContinuation(c) : 0) : c + 1;
                    if (!nextC) {
                        ++i;
                        break;
                    }
                    c = nextC;
                    continue;
                }
                ++i;
                break;
            }
            c = nx;
        }
        if (i >= need) {
            chainOk = true;
            n.extents = std::move(ex);
        } else if (isDir && !deleted && (n.flags & NodeGuessed)) {
            // Ordner mit unterbrochener Kette (unlesbare Zuordnungstabelle): nur den sicheren Teil verwenden
            n.extents = std::move(ex);
            return;
        } else if (!deleted) {
            n.flags |= NodeMetaDamaged;
        }
    }
    if (!chainOk) {
        if (!noFatChain) n.flags |= NodeGuessed;
        n.extents.clear();
        for (i64 i = 0; i < need; ++i) {
            std::uint32_t c = first + static_cast<std::uint32_t>(i);
            if (!valid(c)) {
                n.flags |= NodeTruncated;
                break;
            }
            AddExtent(n.extents, i * cs_, pos(c), cs_);
        }
    }
    if (deleted && bitmap_.valid) {
        for (const Extent& e : n.extents) {
            std::uint32_t c0 = static_cast<std::uint32_t>((e.diskOffset - heap_) / cs_) + 2;
            for (i64 k = 0; k < e.length / cs_; ++k)
                if (bitmap_.used(c0 + static_cast<std::uint32_t>(k) - 2)) {
                    n.flags |= NodeOverwritten;
                    return;
                }
        }
    }
}

std::uint16_t SetChecksum(const std::uint8_t* set, std::size_t count, bool forceInUse) {
    std::uint16_t cs = 0;
    for (std::size_t i = 0; i < count * 32; ++i) {
        if (i == 2 || i == 3) continue;
        std::uint8_t b = set[i];
        if (forceInUse && i % 32 == 0) b |= 0x80;
        cs = static_cast<std::uint16_t>(((cs & 1) ? 0x8000 : 0) + (cs >> 1) + b);
    }
    return cs;
}

void ExFatVolume::readDir(const Pending& d, std::deque<Pending>& queue, std::size_t startOff) {
    Node tmp;
    extents(tmp, d.cluster, d.length, d.noFatChain, d.deleted, true);
    claim(tmp);
    i64 covered = 0;
    for (auto& e : tmp.extents) covered = std::max(covered, e.fileOffset + e.length);
    // Kette wegen unlesbarer Zuordnungstabelle unterbrochen: Rest im 2. Durchgang suchen
    bool broken = !searchDirs_ && covered < d.length && (tmp.flags & NodeGuessed);
    std::size_t resumeAt = 0;
    i64 total = std::min<i64>({d.length, covered, i64(64) << 20});
    std::vector<std::uint8_t> data(static_cast<std::size_t>(std::max<i64>(0, total)));
    for (auto& e : tmp.extents) {
        if (e.fileOffset >= total) break;
        std::size_t len = static_cast<std::size_t>(std::min(e.length, total - e.fileOffset));
        if (disk_.read(e.diskOffset, data.data() + e.fileOffset, len))
            cat_.nodes[static_cast<std::size_t>(d.node)].flags |= NodeMetaDamaged;
    }

    resumeAt = data.size();
    for (std::size_t off = startOff; off + 32 <= data.size();) {
        const std::uint8_t* e = &data[off];
        std::uint8_t type = e[0];
        if (type == 0x00) {
            resumeAt = data.size();
            broken = false;  // echtes Ende des Ordners
            break;
        }
        if (type == 0x83 && d.node == root_) {  // Volume-Label
            int n = std::min<int>(e[1], 11);
            std::vector<std::uint16_t> w;
            for (int i = 0; i < n; ++i) w.push_back(U16(e + 2 + 2 * i));
            std::string label = Utf16ToUtf8(w.data(), w.size());
            if (!label.empty()) cat_.nodes[static_cast<std::size_t>(root_)].name += " \xE2\x80\x9E" + label + "\xE2\x80\x9C";
        }
        if ((type & 0x7F) != 0x05) {
            off += 32;
            continue;
        }
        bool deleted = !(type & 0x80) || d.deleted;
        std::size_t sc = e[1];
        if (broken && sc >= 2 && sc <= 18 && off + 32 * (sc + 1) > data.size()) {
            resumeAt = off;  // Eintragssatz reicht ins fehlende Stück
            break;
        }
        if (sc < 2 || sc > 18 || off + 32 * (sc + 1) > data.size()) {
            off += 32;
            continue;
        }
        const std::uint8_t* st = e + 32;
        if ((st[0] & 0x7F) != 0x40) {
            off += 32;
            continue;
        }
        bool csOk = SetChecksum(e, sc + 1, !(type & 0x80)) == U16(e + 2);
        if (!csOk && !(type & 0x80)) {  // gelöschter Eintrag, der schon teilweise überschrieben ist
            off += 32;
            continue;
        }
        std::size_t nameLen = st[3];
        std::vector<std::uint16_t> w;
        for (std::size_t k = 2; k <= sc && w.size() < nameLen; ++k) {
            const std::uint8_t* ne = e + 32 * k;
            if ((ne[0] & 0x7F) != 0x41) break;
            for (int i = 0; i < 15 && w.size() < nameLen; ++i) w.push_back(U16(ne + 2 + 2 * i));
        }
        Node n;
        n.name = Utf16ToUtf8(w.data(), w.size());
        if (n.name.empty()) {
            off += 32 * (sc + 1);
            continue;
        }
        n.parent = d.node;
        std::uint16_t attr = U16(e + 4);
        bool isDir = (attr & 0x10) != 0;
        if (isDir) n.flags |= NodeDir;
        if (deleted) n.flags |= NodeDeleted;
        if (attr & 0x02) n.flags |= NodeHidden;
        if (attr & 0x04) n.flags |= NodeSystem;
        if (!csOk) n.flags |= NodeMetaDamaged;
        std::uint32_t ct = U32(e + 8), mt = U32(e + 12), at = U32(e + 16);
        n.created = DosTimeToFileTime(static_cast<std::uint16_t>(ct >> 16), static_cast<std::uint16_t>(ct), e[20] * 10);
        n.modified = DosTimeToFileTime(static_cast<std::uint16_t>(mt >> 16), static_cast<std::uint16_t>(mt), e[21] * 10);
        n.accessed = DosTimeToFileTime(static_cast<std::uint16_t>(at >> 16), static_cast<std::uint16_t>(at));
        bool noFatChain = (st[1] & 0x02) != 0;
        std::uint32_t first = U32(st + 20);
        i64 dataLen = static_cast<i64>(U64(st + 24));
        i64 validLen = static_cast<i64>(U64(st + 8));
        if (!isDir) {
            n.size = dataLen;
            extents(n, first, dataLen, noFatChain, deleted);
            if (validLen >= 0 && validLen < dataLen) {
                // hinter ValidDataLength stehen nur Nullen
                std::vector<Extent> cut;
                for (const Extent& x : n.extents) {
                    if (x.fileOffset >= validLen) break;
                    cut.push_back(Extent{x.fileOffset, x.diskOffset, std::min(x.length, validLen - x.fileOffset)});
                }
                cut.push_back(Extent{validLen, -1, dataLen - validLen});
                n.extents = std::move(cut);
            }
        }
        if (!isDir) claim(n);
        std::int32_t idx = cat_.add(std::move(n));
        if (isDir && valid(first) && dataLen > 0 && visited_.insert(first).second)
            queue.push_back(Pending{first, dataLen, noFatChain, idx, deleted});
        off += 32 * (sc + 1);
        if (!tick_.tick("Lese Ordner ...")) return;
    }
    if (broken) redo_.push_back({d, resumeAt});
}

bool ExFatVolume::scan() {
    std::uint8_t bs[512];
    disk_.read(volOff_, bs, sizeof bs);
    int bpsShift = bs[108], spcShift = bs[109];
    if (bpsShift < 9 || bpsShift > 12 || spcShift > 25) {
        cat_.notes.push_back("exFAT: Bootsektor unplausibel.");
        return true;
    }
    i64 bps = i64(1) << bpsShift;
    cs_ = bps << spcShift;
    i64 fatOff = static_cast<i64>(U32(bs + 80)) * bps;
    heap_ = volOff_ + static_cast<i64>(U32(bs + 88)) * bps;
    clusterCount_ = U32(bs + 92);
    std::uint32_t rootCluster = U32(bs + 96);

    // FAT laden (bei Fehlern zweite FAT versuchen, falls vorhanden)
    std::vector<std::uint8_t> raw(static_cast<std::size_t>(clusterCount_ + 2) * 4);
    const std::size_t chunk = 256 * 1024;
    fatBad_.assign(clusterCount_ + 2, 0);
    claimed_.assign(clusterCount_ + 2, 0);
    for (std::size_t p = 0; p < raw.size(); p += chunk) {
        std::size_t len = std::min(chunk, raw.size() - p);
        if (disk_.read(volOff_ + fatOff + static_cast<i64>(p), raw.data() + p, len)) {
            // sektorweise prüfen, welche Einträge unlesbar sind (ggf. aus der zweiten FAT)
            i64 fatLen = static_cast<i64>(U32(bs + 84)) * bps;
            for (std::size_t q = p; q < p + len; q += static_cast<std::size_t>(bps)) {
                std::size_t sl = std::min<std::size_t>(static_cast<std::size_t>(bps), p + len - q);
                if (disk_.read(volOff_ + fatOff + static_cast<i64>(q), raw.data() + q, sl) == 0) continue;
                if (bs[110] > 1 && disk_.read(volOff_ + fatOff + fatLen + static_cast<i64>(q), raw.data() + q, sl) == 0) continue;
                for (std::size_t e = q / 4; e < (q + sl) / 4 && e < fatBad_.size(); ++e) fatBad_[e] = 1;
            }
        }
        if (!tick_.tick("Lese Dateizuordnungstabelle ...")) return false;
    }
    std::size_t badEntries = static_cast<std::size_t>(std::count(fatBad_.begin(), fatBad_.end(), 1));
    if (badEntries) cat_.notes.push_back("exFAT: " + std::to_string(badEntries) + " Einträge der Zuordnungstabelle unlesbar – "
                                         "betroffene Dateien werden als zusammenhängend angenommen.");
    fat_.resize(clusterCount_ + 2);
    for (std::size_t c = 0; c < fat_.size(); ++c) fat_[c] = U32(&raw[c * 4]);

    // Wurzelordner: Länge über die FAT-Kette bestimmen
    i64 rootLen = 0;
    {
        std::uint32_t c = rootCluster;
        std::set<std::uint32_t> seen;
        while (valid(c) && seen.insert(c).second && rootLen < (i64(64) << 20)) {
            rootLen += cs_;
            std::uint32_t nx = fat_[c];
            if (!valid(nx)) {
                // Eintrag unlesbar: Ende des Ordners unbekannt, die folgenden Cluster mitlesen (Ende-Markierung stoppt)
                if (fatBad_[c] && valid(c + 1) && rootLen < 8 * cs_) {
                    c = c + 1;
                    continue;
                }
                break;
            }
            c = nx;
        }
    }
    if (rootLen == 0) {
        cat_.notes.push_back("exFAT: Wurzelordner nicht gefunden.");
        return true;
    }
    // Belegungs-Bitmap aus dem Wurzelordner holen (für gelöschte Dateien)
    {
        std::vector<std::uint8_t> rd(static_cast<std::size_t>(std::min<i64>(rootLen, cs_ * 4)));
        disk_.read(pos(rootCluster), rd.data(), std::min<std::size_t>(rd.size(), static_cast<std::size_t>(cs_)));
        for (std::size_t o = 0; o + 32 <= static_cast<std::size_t>(cs_) && o + 32 <= rd.size(); o += 32) {
            if (rd[o] == 0x81) {
                std::uint32_t bc = U32(&rd[o + 20]);
                i64 blen = static_cast<i64>(U64(&rd[o + 24]));
                if (valid(bc) && blen > 0 && blen <= (clusterCount_ / 8 + 1)) {
                    bitmap_.bits.resize(static_cast<std::size_t>(blen));
                    Node bn;
                    extents(bn, bc, blen, false, false);
                    for (auto& x : bn.extents) {
                        if (x.fileOffset >= blen) break;
                        disk_.read(x.diskOffset, bitmap_.bits.data() + x.fileOffset,
                                   static_cast<std::size_t>(std::min(x.length, blen - x.fileOffset)));
                    }
                    bitmap_.valid = true;
                }
                break;
            }
            if (rd[o] == 0) break;
        }
    }

    std::deque<Pending> queue;
    visited_.insert(rootCluster);
    queue.push_back(Pending{rootCluster, rootLen, false, root_, false});
    while (!queue.empty()) {
        Pending d = queue.front();
        queue.pop_front();
        readDir(d, queue);
        if (!tick_.tick("Lese Ordner ...", true)) return false;
    }
    // 2. Durchgang: Ordner, deren Kette durch die defekte Zuordnungstabelle unterbrochen ist.
    // Jetzt sind alle anderen Dateien bekannt, die Suche nach den restlichen Ordnerstücken ist zuverlässiger.
    if (!redo_.empty()) {
        searchDirs_ = true;
        auto redo = redo_;
        redo_.clear();
        for (auto& r : redo) {
            readDir(r.first, queue, r.second);
            while (!queue.empty()) {
                Pending d = queue.front();
                queue.pop_front();
                readDir(d, queue);
                if (!tick_.tick("Lese Ordner ...", true)) return false;
            }
        }
    }
    return true;
}

}  // namespace

bool ScanExFat(Source& disk, i64 volOffset, i64, Catalog& cat, std::int32_t root, const ScanProgress& progress) {
    ExFatVolume v(disk, volOffset, cat, root, progress);
    return v.scan();
}

}  // namespace fsr
